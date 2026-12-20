import Foundation

// MARK: - Host settings (user-facing, stored in settings.json)

struct EasyTierHostConfig: Equatable, Sendable {
    /// When true, TailRemote asks the privileged daemon to run easytier-core
    /// (TUN mode) with the fixed contract: --hostname <id> --config-server <url>.
    var enabled: Bool = false
    /// Operator-supplied config server (empty until the user enters one; enabling
    /// hosting without it is rejected).
    var configServer: String = ""
    /// easytier --hostname; empty means the machine's local name.
    var hostname: String = ""
    /// easytier-core path; empty means the first installed candidate.
    var binPath: String = ""
    /// Port peers serve Direct signaling on (discovery connects here).
    var peerPort: UInt16 = DirectNetworkConfig.defaultPort

    var dictionary: [String: Any] {
        ["enabled": enabled, "configServer": configServer, "hostname": hostname,
         "binPath": binPath, "peerPort": Int(peerPort)]
    }

    init() {}

    init(dictionary dict: [String: Any]) {
        self.enabled = JSONObject.bool(dict, "enabled") ?? false
        self.configServer = dict["configServer"] as? String ?? ""
        self.hostname = dict["hostname"] as? String ?? ""
        self.binPath = dict["binPath"] as? String ?? ""
        if let port = JSONObject.int(dict, "peerPort"), port > 0, port <= 65535 {
            self.peerPort = UInt16(port)
        }
    }
}

extension SettingsStore {
    static func loadEasyTierHost(from url: URL = defaultURL) -> EasyTierHostConfig {
        guard let sub = readDictionary(from: url)["easytierHost"] as? [String: Any] else {
            return EasyTierHostConfig()
        }
        return EasyTierHostConfig(dictionary: sub)
    }

    static func saveEasyTierHost(_ config: EasyTierHostConfig, to url: URL = defaultURL) throws {
        try update(at: url) { root in
            root["easytierHost"] = config.dictionary
        }
    }
}

// MARK: - Control protocol (app -> root daemon, unix socket, line-delimited JSON)

enum EasyTierControl {
    static let socketPath = "/var/run/tailremote/easytier.sock"
    /// Root-owned desired state so the daemon re-launches core after restarts.
    static let desiredConfigPath = "/var/db/tailremote/easytier.json"

    struct Status: Sendable {
        let running: Bool
        let pid: Int?
        let desired: Bool
    }

    struct ControlError: LocalizedError {
        let message: String
        var errorDescription: String? { message }
    }

    static func request(_ command: [String: Any], timeout: TimeInterval = 4) -> Result<[String: Any], Error> {
        guard let payload = try? JSONSerialization.data(withJSONObject: command),
              let line = String(data: payload, encoding: .utf8) else {
            return .failure(ControlError(message: "Bad request."))
        }
        var addr = sockaddr_un()
        addr.sun_family = sa_family_t(AF_UNIX)
        let sunPathSize = MemoryLayout.size(ofValue: addr.sun_path)
        _ = withUnsafeMutablePointer(to: &addr.sun_path.0) { ptr in
            socketPath.withCString { strncpy(ptr, $0, sunPathSize - 1) }
        }
        let fd = Darwin.socket(AF_UNIX, SOCK_STREAM, 0)
        guard fd >= 0 else { return .failure(ControlError(message: "socket() failed.")) }
        defer { Darwin.close(fd) }
        let connectOK = withUnsafePointer(to: &addr) {
            $0.withMemoryRebound(to: sockaddr.self, capacity: 1) {
                Darwin.connect(fd, $0, socklen_t(MemoryLayout<sockaddr_un>.size))
            }
        }
        guard connectOK == 0 else {
            return .failure(ControlError(message: "easytier control socket unavailable (daemon not installed?)"))
        }
        var tv = timeval(tv_sec: Int(timeout), tv_usec: 0)
        setsockopt(fd, SOL_SOCKET, SO_RCVTIMEO, &tv, socklen_t(MemoryLayout<timeval>.size))
        setsockopt(fd, SOL_SOCKET, SO_SNDTIMEO, &tv, socklen_t(MemoryLayout<timeval>.size))
        var out = line + "\n"
        let sent = out.withCString { Darwin.send(fd, $0, strlen($0), 0) }
        guard sent == strlen(line) + 1 else { return .failure(ControlError(message: "send() failed.")) }
        var buffer = [UInt8](repeating: 0, count: 4096)
        var received = ""
        while true {
            let n = Darwin.recv(fd, &buffer, buffer.count, 0)
            if n <= 0 { break }
            received += String(decoding: buffer[0..<n], as: UTF8.self)
            if received.contains("\n") { break }
        }
        guard let resp = try? JSONSerialization.jsonObject(with: Data(received.utf8)) as? [String: Any] else {
            return .failure(ControlError(message: "Bad daemon response."))
        }
        return .success(resp)
    }

    static func ensureRunning(_ config: EasyTierHostConfig, defaultHostname: String) -> Result<Status, Error> {
        let bin = config.binPath.isEmpty
            ? (ETAccess.resolveCoreExecutable() ?? "")
            : config.binPath
        guard !bin.isEmpty else {
            return .failure(ControlError(message: "easytier-core not found (install to /opt/easytier or set binPath)."))
        }
        let args = config.launchArguments(defaultHostname: defaultHostname)
        return request(["cmd": "start", "bin": bin, "args": args]).flatMap { decode($0) }
    }

    static func stop() -> Result<Status, Error> {
        request(["cmd": "stop"]).flatMap(decode)
    }

    static func status() -> Result<Status, Error> {
        request(["cmd": "status"]).flatMap(decode)
    }

    private static func decode(_ dict: [String: Any]) -> Result<Status, Error> {
        guard JSONObject.bool(dict, "ok") == true else {
            return .failure(ControlError(message: dict["error"] as? String ?? "Daemon rejected the command."))
        }
        return .success(Status(
            running: JSONObject.bool(dict, "running") ?? false,
            pid: JSONObject.int(dict, "pid"),
            desired: JSONObject.bool(dict, "desired") ?? false
        ))
    }
}

extension EasyTierHostConfig {
    func launchArguments(defaultHostname: String) -> [String] {
        var args = [
            "--hostname", hostname.isEmpty ? defaultHostname : hostname
        ]
        if !configServer.isEmpty { args += ["--config-server", configServer] }
        return args
    }
}

// MARK: - Daemon side (root, runs inside `TailRemote --daemon`)

enum EasyTierDaemon {
    private static let lock = NSLock()
    nonisolated(unsafe) private static var child: Process?
    nonisolated(unsafe) private static var desiredCommand: [String: Any]?
    nonisolated(unsafe) private static var restartDelay: TimeInterval = 5
    nonisolated(unsafe) private static var lastStart: Date = .distantPast

    static func autostartDesired() {
        guard let (bin, args) = loadDesired() else { return }
        // A previous daemon generation (app update, launchd kickstart) may have
        // left its spawned core orphaned. We own that exact binary path: reap it
        // so autostart never creates a second conflicting instance.
        reapOrphans(matching: bin)
        _ = start(bin: bin, args: args, persist: false)
    }

    private static func reapOrphans(matching bin: String) {
        let p = Process()
        p.executableURL = URL(fileURLWithPath: "/usr/bin/pkill")
        p.arguments = ["-TERM", "-f", bin]
        p.standardOutput = FileHandle.nullDevice
        p.standardError = FileHandle.nullDevice
        try? p.run()
        p.waitUntilExit()
    }

    static func serve() {
        let dir = PrivilegedDaemonService.socketDirectory
        mkdir(dir, 0o755)
        let path = EasyTierControl.socketPath
        unlink(path)
        let serverFD = Darwin.socket(AF_UNIX, SOCK_STREAM, 0)
        guard serverFD >= 0 else {
            NSLog("TailRemote daemon: easytier socket() failed (%d)", errno)
            return
        }
        var addr = sockaddr_un()
        addr.sun_family = sa_family_t(AF_UNIX)
        let sunPathSize = MemoryLayout.size(ofValue: addr.sun_path)
        _ = withUnsafeMutablePointer(to: &addr.sun_path.0) { ptr in
            path.withCString { strncpy(ptr, $0, sunPathSize - 1) }
        }
        let bound = withUnsafePointer(to: &addr) {
            $0.withMemoryRebound(to: sockaddr.self, capacity: 1) {
                Darwin.bind(serverFD, $0, socklen_t(MemoryLayout<sockaddr_un>.size))
            }
        }
        guard bound == 0, Darwin.listen(serverFD, 4) == 0 else {
            NSLog("TailRemote daemon: easytier bind/listen failed (%d)", errno)
            Darwin.close(serverFD)
            return
        }
        chmod(path, 0o666)
        NSLog("TailRemote daemon: easytier control listening on %@", path)
        DispatchQueue(label: "com.reddawn.tailremote.easytier.accept", qos: .utility).async {
            while true {
                let clientFD = Darwin.accept(serverFD, nil, nil)
                guard clientFD >= 0 else { continue }
                guard PrivilegedInputDaemon.authenticatedTailRemotePeerUID(clientFD) != nil else {
                    Darwin.close(clientFD)
                    continue
                }
                handleClient(clientFD)
            }
        }
    }

    private static func handleClient(_ fd: Int32) {
        defer { Darwin.close(fd) }
        var buffer = [UInt8](repeating: 0, count: 8192)
        var request = ""
        while true {
            let n = Darwin.recv(fd, &buffer, buffer.count, 0)
            if n <= 0 { break }
            request += String(decoding: buffer[0..<n], as: UTF8.self)
            if request.contains("\n") { break }
        }
        var response: [String: Any] = ["ok": false, "error": "Bad request."]
        let trimmed = request.trimmingCharacters(in: .whitespacesAndNewlines)
        if let payload = try? JSONSerialization.jsonObject(with: Data(trimmed.utf8)) as? [String: Any],
           let cmd = payload["cmd"] as? String {
            switch cmd {
            case "start":
                if let bin = payload["bin"] as? String, let args = payload["args"] as? [String] {
                    response = start(bin: bin, args: args, persist: true)
                } else {
                    response = ["ok": false, "error": "start requires bin and args."]
                }
            case "stop":
                response = stop()
            case "status":
                response = statusPayload()
            default:
                response = ["ok": false, "error": "Unknown cmd."]
            }
        }
        response["running"] = isRunning()
        response["desired"] = desiredCommand != nil
        if let out = try? JSONSerialization.data(withJSONObject: response),
           var text = String(data: out, encoding: .utf8) {
            text += "\n"
            text.withCString { Darwin.send(fd, $0, strlen($0), 0) }
        }
    }

    @discardableResult
    private static func start(bin: String, args: [String], persist: Bool) -> [String: Any] {
        lock.lock()
        defer { lock.unlock() }
        if let child, child.isRunning {
            let same = (desiredCommand?["bin"] as? String) == bin && (desiredCommand?["args"] as? [String]) == args
            if same {
                if persist { persistDesiredLocked(bin: bin, args: args) }
                return ["ok": true, "pid": child.processIdentifier]
            }
            // Config changed (e.g. config server / hostname): restart the core.
            desiredCommand = ["bin": bin, "args": args]
            child.terminate()
            self.child = nil
        }
        guard FileManager.default.isExecutableFile(atPath: bin) else {
            return ["ok": false, "error": "not executable: \(bin)"]
        }
        let process = Process()
        process.executableURL = URL(fileURLWithPath: bin)
        process.arguments = args
        // launchd gives daemons no HOME/PATH; easytier-core requires HOME for its
        // machine-id state directory. Provide a minimal root environment.
        process.environment = [
            "HOME": "/var/root",
            "PATH": "/usr/bin:/bin:/usr/sbin:/sbin",
            "USER": "root", "LOGNAME": "root", "TMPDIR": "/var/tmp"
        ]
        process.terminationHandler = { _ in
            // KeepAlive: relaunch the desired command with escalating backoff.
            lock.lock()
            let crashedFast = Date().timeIntervalSince(lastStart) < 10
            restartDelay = crashedFast ? min(restartDelay * 2, 60) : 5
            let delay = restartDelay
            lock.unlock()
            DispatchQueue.global(qos: .utility).asyncAfter(deadline: .now() + delay) {
                lock.lock()
                let desired = desiredCommand
                let stillDown = child.map { !$0.isRunning } ?? true
                lock.unlock()
                guard stillDown, let desired,
                      let bin = desired["bin"] as? String,
                      let args = desired["args"] as? [String] else { return }
                _ = start(bin: bin, args: args, persist: false)
            }
        }
        do {
            try process.run()
        } catch {
            return ["ok": false, "error": "spawn failed: \(error.localizedDescription)"]
        }
        child = process
        lastStart = Date() // already inside the lock held by start()
        if persist { persistDesiredLocked(bin: bin, args: args) }
        NSLog("TailRemote daemon: easytier-core started pid=%d args=%d", process.processIdentifier, args.count)
        return ["ok": true, "pid": process.processIdentifier]
    }

    private static func stop() -> [String: Any] {
        lock.lock()
        desiredCommand = nil
        let process = child
        child = nil
        lock.unlock()
        try? FileManager.default.removeItem(atPath: EasyTierControl.desiredConfigPath)
        process?.terminate()
        return ["ok": true]
    }

    private static func statusPayload() -> [String: Any] {
        lock.lock()
        let pid = child?.isRunning == true ? child?.processIdentifier : nil
        lock.unlock()
        return ["ok": true, "pid": pid as Any]
    }

    private static func isRunning() -> Bool {
        lock.lock()
        defer { lock.unlock() }
        return child?.isRunning == true
    }

    private static func persistDesiredLocked(bin: String, args: [String]) {
        let url = URL(fileURLWithPath: EasyTierControl.desiredConfigPath)
        try? FileManager.default.createDirectory(at: url.deletingLastPathComponent(),
                                                 withIntermediateDirectories: true)
        if let data = try? JSONSerialization.data(withJSONObject: ["bin": bin, "args": args]) {
            try? data.write(to: url, options: .atomic)
            chmod(EasyTierControl.desiredConfigPath, 0o600)
        }
    }

    private static func loadDesired() -> (String, [String])? {
        guard let data = try? Data(contentsOf: URL(fileURLWithPath: EasyTierControl.desiredConfigPath)),
              let dict = try? JSONSerialization.jsonObject(with: data) as? [String: Any],
              let bin = dict["bin"] as? String,
              let args = dict["args"] as? [String] else { return nil }
        lock.lock()
        desiredCommand = ["bin": bin, "args": args]
        lock.unlock()
        return (bin, args)
    }
}
