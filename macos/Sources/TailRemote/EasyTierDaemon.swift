import Darwin
import Foundation
import CryptoKit
import Security

/// Control plane between the (unprivileged) TailRemote app and the root LaunchDaemon, which is the
/// only process allowed to start and stop `easytier-core`.
///
/// Messages ride the existing privileged daemon socket
/// (`/var/run/tailremote/input.sock`) as one extra NDJSON key, and the daemon keeps validating the
/// caller's code signature and console ownership exactly like the HID input path does
/// (`PrivilegedInputDaemon.authenticatedTailRemotePeerUID`).
///
///   {"easytier":"start","args":[...],"fingerprint":"<argv hash>"}
///   {"easytier":"stop"} | {"easytier":"restart","args":[...],"fingerprint":"..."} | {"easytier":"status"}
///
/// Every control message is answered with one status line.
enum EasyTierDaemon {
    static let key = "easytier"
    static let coreExecutable = "\(EasyTierConfig.installedBinaryDirectory)/easytier-core"

    enum Action: String {
        case start, stop, restart, status
    }

    struct Request {
        let action: Action
        var args: [String] = []
        var fingerprint: String = ""
        /// Secret-bearing parameters for the child (ET_NETWORK_SECRET / ET_CONFIG_SERVER). They are
        /// never argv - macOS exposes every process's command line to every local account - and the
        /// daemon never logs them.
        var environment: [String: String] = [:]

        func encodedLine() -> String? {
            var payload: [String: Any] = [EasyTierDaemon.key: action.rawValue]
            if action == .start || action == .restart {
                payload["args"] = args
                payload["fingerprint"] = fingerprint
                payload["env"] = environment
            }
            guard JSONSerialization.isValidJSONObject(payload),
                  let data = try? JSONSerialization.data(withJSONObject: payload),
                  let json = String(data: data, encoding: .utf8),
                  !json.contains("\n"), !json.contains("\r") else {
                return nil
            }
            return json + "\n"
        }
    }

    struct Status {
        let running: Bool
        let pid: Int
        let fingerprint: String
        let restarts: Int
        let lastError: String?
        let message: String?

        static func decode(_ object: [String: Any]) -> Status? {
            guard (object[EasyTierDaemon.key] as? String) == "status" else { return nil }
            return Status(
                running: JSONObject.bool(object, "running") ?? false,
                pid: JSONObject.int(object, "pid") ?? 0,
                fingerprint: (object["fingerprint"] as? String) ?? "",
                restarts: JSONObject.int(object, "restarts") ?? 0,
                lastError: object["lastError"] as? String,
                message: object["message"] as? String
            )
        }
    }
}

/// App-side client for the EasyTier control messages.
final class EasyTierDaemonClient: @unchecked Sendable {
    static let shared = EasyTierDaemonClient()

    private let lock = NSLock()
    private var fd: Int32 = -1

    private init() {}

    private func connect() -> Int32 {
        lock.lock()
        defer { lock.unlock() }
        if fd >= 0 { return fd }
        let sock = Darwin.socket(AF_UNIX, SOCK_STREAM, 0)
        guard sock >= 0 else { return -1 }
        var noSigPipe: Int32 = 1
        setsockopt(sock, SOL_SOCKET, SO_NOSIGPIPE, &noSigPipe, socklen_t(MemoryLayout<Int32>.size))
        var timeout = timeval(tv_sec: 3, tv_usec: 0)
        setsockopt(sock, SOL_SOCKET, SO_RCVTIMEO, &timeout, socklen_t(MemoryLayout<timeval>.size))
        setsockopt(sock, SOL_SOCKET, SO_SNDTIMEO, &timeout, socklen_t(MemoryLayout<timeval>.size))
        var addr = sockaddr_un()
        addr.sun_family = sa_family_t(AF_UNIX)
        let path = PrivilegedDaemonService.socketPath
        let maxLen = MemoryLayout.size(ofValue: addr.sun_path)
        guard path.utf8.count < maxLen else {
            Darwin.close(sock)
            return -1
        }
        _ = withUnsafeMutablePointer(to: &addr.sun_path.0) { ptr in
            path.withCString { cstr in strncpy(ptr, cstr, maxLen - 1) }
        }
        let result = withUnsafePointer(to: &addr) {
            $0.withMemoryRebound(to: sockaddr.self, capacity: 1) {
                Darwin.connect(sock, $0, socklen_t(MemoryLayout<sockaddr_un>.size))
            }
        }
        if result != 0 {
            Darwin.close(sock)
            return -1
        }
        fd = sock
        return sock
    }

    private func closeConnection() {
        lock.lock()
        defer { lock.unlock() }
        if fd >= 0 {
            Darwin.close(fd)
            fd = -1
        }
    }

    /// Sends one control request and returns the daemon's status reply (nil when the daemon is
    /// not installed or not running).
    @discardableResult
    func send(_ request: EasyTierDaemon.Request) -> EasyTierDaemon.Status? {
        guard let line = request.encodedLine(), let payload = line.data(using: .utf8) else { return nil }
        for attempt in 0..<2 {
            let socket = connect()
            guard socket >= 0 else {
                if attempt == 0 { closeConnection() }
                continue
            }
            let sent = payload.withUnsafeBytes { raw in
                Darwin.send(socket, raw.baseAddress, raw.count, 0)
            }
            if sent == payload.count, let reply = readReply(socket) {
                return reply
            }
            closeConnection()
        }
        return nil
    }

    private func readReply(_ socket: Int32) -> EasyTierDaemon.Status? {
        var buffer = Data()
        var chunk = [UInt8](repeating: 0, count: 4096)
        while buffer.firstIndex(of: 0x0A) == nil {
            let count = Darwin.recv(socket, &chunk, chunk.count, 0)
            if count <= 0 { return nil }
            buffer.append(chunk, count: count)
            if buffer.count > 64 * 1024 { return nil }
        }
        let line = buffer.prefix(upTo: buffer.firstIndex(of: 0x0A)!)
        guard let object = try? JSONSerialization.jsonObject(with: Data(line)) as? [String: Any] else { return nil }
        return EasyTierDaemon.Status.decode(object)
    }

    func start(args: [String], environment: [String: String] = [:], fingerprint: String) -> EasyTierDaemon.Status? {
        send(EasyTierDaemon.Request(action: .start, args: args, fingerprint: fingerprint, environment: environment))
    }

    func restart(args: [String], environment: [String: String] = [:], fingerprint: String) -> EasyTierDaemon.Status? {
        send(EasyTierDaemon.Request(action: .restart, args: args, fingerprint: fingerprint, environment: environment))
    }

    func stop() -> EasyTierDaemon.Status? {
        send(EasyTierDaemon.Request(action: .stop))
    }

    func status() -> EasyTierDaemon.Status? {
        send(EasyTierDaemon.Request(action: .status))
    }
}

/// Root-side supervisor for the `easytier-core` child. Lives inside `TailRemote --daemon`.
enum EasyTierSupervisor {
    /// Environment for the supervised child: the daemon's environment, the secret values the app
    /// sent (`ET_NETWORK_SECRET` / `ET_CONFIG_SERVER`), and a PATH that always contains the system
    /// admin directories. A launchd system daemon does not necessarily carry `/sbin`, and
    /// `easytier-core` configures its macOS TUN interface by shelling out to `ifconfig` - without it
    /// the node starts, creates the interface, then dies with "sh: ifconfig: command not found".
    static let requiredChildPathDirectories = ["/usr/sbin", "/sbin", "/usr/bin", "/bin"]

    static func mergedEnvironment(base: [String: String], secrets: [String: String]) -> [String: String] {
        var env = base
        let existing = (env["PATH"] ?? "").split(separator: ":").map(String.init)
        env["PATH"] = (requiredChildPathDirectories + existing.filter { !requiredChildPathDirectories.contains($0) })
            .joined(separator: ":")
        for (key, value) in secrets { env[key] = value }
        return env
    }

    /// Counts child exits that happened before the run was considered stable. Repeated instant exits
    /// are a configuration fault, not a transient one - measured against 2.6.4, "Address already in
    /// use" (another EasyTier node owns the listener port) or an unusable TUN makes `easytier-core`
    /// exit within moments - so after `maxConsecutiveShortExits` the supervisor stops respawning and
    /// reports instead of churning TUN devices and the log forever. A run that stayed up resets it.
    struct ExitLedger {
        static let maxConsecutiveShortExits = 5
        private(set) var consecutiveShortExits = 0
        private(set) var gaveUp = false

        /// `stable`: the process survived longer than the stable-runtime window.
        /// `expected`: the exit came from the process the supervisor still considers current
        /// (a late handler from an already-replaced child must not change policy).
        mutating func record(stable: Bool, expected: Bool) {
            if stable {
                consecutiveShortExits = 0
                gaveUp = false
            } else if expected {
                consecutiveShortExits &+= 1
                if consecutiveShortExits >= Self.maxConsecutiveShortExits { gaveUp = true }
            }
        }
    }
    static let shared = Supervisor()

    /// Where `macos/build.sh` stages the pinned binaries inside the app bundle.
    static let bundleSubdirectory = "EasyTier"
    static let coreFileName = "easytier-core"
    static let cliFileName = "easytier-cli"

    /// Copies of the bundled binaries that the daemon keeps under root ownership and execs.
    static var installedCoreURL: URL {
        URL(fileURLWithPath: EasyTierConfig.installedBinaryDirectory).appendingPathComponent(coreFileName)
    }

    static var installedCLIURL: URL {
        URL(fileURLWithPath: EasyTierConfig.installedBinaryDirectory).appendingPathComponent(cliFileName)
    }

    static func bundleURL(_ fileName: String) -> URL? {
        guard let resources = Bundle.main.resourceURL else { return nil }
        let candidate = resources.appendingPathComponent(bundleSubdirectory).appendingPathComponent(fileName)
        return FileManager.default.isExecutableFile(atPath: candidate.path) ? candidate : nil
    }

    /// The only flags the root-owned child may ever receive. argv is produced by
    /// `EasyTierConfig.easyTierCoreArguments` in the unprivileged app; re-checking it here keeps a
    /// patched app, a stale build, or a forged control frame from driving root-level flags such as
    /// `--listeners`, `--vpn-portal`, `--accept-dns` or `-d/--daemon`.
    static let allowedCoreFlags: Set<String> = [
        "--network-name", "-p", "-i", "--hostname", "-r", "--mtu", "--machine-id"
    ]

    /// Returns a human-readable reason when argv is not a sequence of `flag` / `flag value` pairs
    /// drawn from `allowedCoreFlags`, otherwise nil. `flag=value` form is accepted because the app's
    /// builder uses it when a user-typed value would otherwise look like a flag.
    static func argvRejection(for args: [String]) -> String? {
        var index = 0
        while index < args.count {
            let token = args[index]
            guard token.hasPrefix("-") else { return "unexpected positional argument" }
            let flag = token.contains("=") ? String(token.prefix(while: { $0 != "=" })) : token
            guard allowedCoreFlags.contains(flag) else { return "flag not permitted: \(flag)" }
            if token.contains("=") {
                if token.split(separator: "=", omittingEmptySubsequences: false).count != 2 {
                    return "malformed value for \(flag)"
                }
                index += 1
                continue
            }
            guard index + 1 < args.count else { return "missing value for \(flag)" }
            let value = args[index + 1]
            // A value that looks like a flag would be mis-parsed by clap ("missing value"), which in
            // a supervised child means an endless restart loop - reject it instead.
            if value.hasPrefix("-") && !isNegativeNumberish(value) { return "invalid value for \(flag)" }
            index += 2
        }
        return nil
    }

    private static func isNegativeNumberish(_ value: String) -> Bool {
        guard value.hasPrefix("-"), value.count > 1 else { return false }
        return value.dropFirst().allSatisfy { $0.isNumber }
    }

    /// Team Identifier of a Mach-O file on disk, or nil when it carries no code information
    /// (not a Mach-O, unsigned, or unreadable).
    static func signingTeam(of url: URL) -> String? {
        var code: SecStaticCode?
        guard SecStaticCodeCreateWithPath(url as CFURL, SecCSFlags(), &code) == errSecSuccess, let code else {
            return nil
        }
        var info: CFDictionary?
        guard SecCodeCopySigningInformation(code, SecCSFlags(rawValue: kSecCSSigningInformation), &info) == errSecSuccess,
              let dict = info as? [String: Any]
        else {
            return nil
        }
        // Unsigned and ad-hoc builds carry no team identifier: report "no signing information"
        // rather than an empty team, so callers cannot mistake "no team" for "trusted".
        guard let team = dict[kSecCodeInfoTeamIdentifier as String] as? String, !team.isEmpty else { return nil }
        return team
    }

    /// Development escape hatch, owned by the machine's administrator and never by the app: when
    /// `/etc/tailremote/allow-unsigned-easytier` exists (only root can create it), the daemon will
    /// stage a **local build**'s bundled tools instead of insisting on a Developer ID team match.
    /// "Any signed tool" would be no gate at all - every Mach-O on macOS carries at least an ad-hoc
    /// signature - so the opt-in plus the root-owned 0755 staging checks are what stand in for team
    /// matching. Official builds never consult it.
    static let developerTrustMarker = "/etc/tailremote/allow-unsigned-easytier"
    static var developerTrustAllowed: Bool {
        FileManager.default.fileExists(atPath: developerTrustMarker)
    }

    static func ourTeamIdentifier() -> String {
        guard let executable = Bundle.main.executableURL, let team = signingTeam(of: executable) else { return "" }
        return team
    }

    /// Trust rule for the EasyTier binaries the root daemon copies and execs: an official build
    /// (Developer ID, team present) only accepts binaries signed by the SAME team, which is what
    /// stops a local user from replacing the staged binaries inside a user-writable .app (drag
    /// installs land in ~/Applications) and having root execute the substitute. A development build
    /// signed ad-hoc has no team to compare against, so the gate degrades to "carries code
    /// information" there rather than rejecting our own staged binaries.
    static func isTrustedEasyTierBinary(_ url: URL, ourTeam: String,
                                        developerTrust: Bool = EasyTierSupervisor.developerTrustAllowed) -> Bool {
        if ourTeam.isEmpty {
            // Our own binary is unsigned/ad-hoc (a local build): nothing identifies the bundled tools
            // as ours, so the default is refusal and only the administrator's marker opts in.
            return developerTrust
        }
        return signingTeam(of: url) == ourTeam
    }

    static func sha256(of url: URL) -> String? {
        guard let handle = try? FileHandle(forReadingFrom: url) else { return nil }
        defer { try? handle.close() }
        var digest = SHA256()
        while autoreleasepool(invoking: {
            let chunk = (try? handle.read(upToCount: 1 << 20)) ?? Data()
            if chunk.isEmpty { return false }
            digest.update(data: chunk)
            return true
        }) {}
        return digest.finalize().map { String(format: "%02x", $0) }.joined()
    }

    /// Installs (or refreshes) the root-owned copy of the bundled binaries. The daemon never execs
    /// from inside the .app, and an app update is picked up here: a hash mismatch re-installs.
    /// Returns true when the installed copy changed.
    @discardableResult
    static func syncInstalledCopy() -> Bool {
        let fileManager = FileManager.default
        let directory = EasyTierConfig.installedBinaryDirectory
        var isDirectory: ObjCBool = false
        if !fileManager.fileExists(atPath: directory, isDirectory: &isDirectory) {
            try? fileManager.createDirectory(atPath: directory, withIntermediateDirectories: true)
        }
        guard fileManager.fileExists(atPath: directory, isDirectory: &isDirectory), isDirectory.boolValue else {
            NSLog("TailRemote daemon: cannot create %@", directory)
            return false
        }
        // The daemon runs as root: re-assert the staging directory's own ownership and mode every
        // sync, so an inherited group-writable /usr/local (Homebrew on Intel) can never make the
        // exec path user-writable.
        _ = Darwin.chown(directory, 0, 0)
        _ = Darwin.chmod(directory, mode_t(0o755))
        var refreshed = false
        let ourTeam = ourTeamIdentifier()
        for name in [coreFileName, cliFileName] {
            guard let source = bundleURL(name) else {
                NSLog("TailRemote daemon: bundled EasyTier %@ is missing", name)
                continue
            }
            guard isTrustedEasyTierBinary(source, ourTeam: ourTeam) else {
                // A user-writable .app must not be able to hand a foreign binary to root.
                NSLog("TailRemote daemon: bundled EasyTier %@ is not signed by this build; refusing to install", name)
                continue
            }
            let destination = URL(fileURLWithPath: directory).appendingPathComponent(name)
            let needsCopy: Bool
            if !fileManager.fileExists(atPath: destination.path) {
                needsCopy = true
            } else {
                needsCopy = sha256(of: source) != sha256(of: destination)
            }
            if needsCopy {
                do {
                    let temporary = destination.appendingPathExtension("new")
                    try? fileManager.removeItem(at: temporary)
                    try fileManager.copyItem(at: source, to: temporary)
                    _ = Darwin.chmod(temporary.path, mode_t(0o755))
                    // chown clears the copy's write bits on some filesystems, so set them after.
                    if Darwin.rename(temporary.path, destination.path) != 0 {
                        try? fileManager.removeItem(at: temporary)
                        throw CocoaError(.fileWriteUnknown)
                    }
                    _ = Darwin.chown(destination.path, 0, 0)
                    _ = Darwin.chmod(destination.path, mode_t(0o755))
                    refreshed = true
                } catch {
                    NSLog("TailRemote daemon: could not install %@ (%@)", destination.path, error.localizedDescription)
                }
            }
        }
        if refreshed {
            EasyTierSupervisor.shared.invalidateInstalledExecutable()
        }
        return refreshed
    }

    /// PIDs of running TailRemote-managed easytier-core executables (matched by executable path),
    /// optionally excluding one PID. Used to reclaim nodes orphaned by a previous daemon generation.
    static func easyTierCorePIDs(excluding pid: Int32?) -> [Int32] {
        let target = EasyTierDaemon.coreExecutable
        var needed = proc_listpids(UInt32(PROC_ALL_PIDS), 0, nil, 0)
        guard needed > 0 else { return [] }
        let capacity = Int(needed) / MemoryLayout<pid_t>.stride + 16
        var buffer = [pid_t](repeating: 0, count: capacity)
        needed = proc_listpids(UInt32(PROC_ALL_PIDS), 0, &buffer,
                               pid_t(capacity * MemoryLayout<pid_t>.stride))
        let count = min(Int(needed) / MemoryLayout<pid_t>.stride, capacity)
        var result: [Int32] = []
        for index in 0..<count {
            let candidate = buffer[index]
            if candidate <= 0 || (pid.map { $0 == candidate } ?? false) { continue }
            var path = [CChar](repeating: 0, count: Int(PATH_MAX))
            let length = proc_pidpath(candidate, &path, UInt32(path.count))
            if length > 0, String(cString: path) == target { result.append(candidate) }
        }
        return result
    }

    final class Supervisor: @unchecked Sendable {
        static let maxBackoff: TimeInterval = 30
        static let baseBackoff: TimeInterval = 1
        static let terminateGracePeriod: TimeInterval = 5
        /// A run longer than this counts as healthy, so the backoff resets.
        static let stableRuntime: TimeInterval = 60

        private let lock = NSLock()
        private var process: Process?
        private var args: [String] = []
        private var childEnvironment: [String: String] = [:]
        private var fingerprint = ""
        private var exits = EasyTierSupervisor.ExitLedger()
        private var desiredRunning = false
        private var restarts = 0
        private var lastError: String?
        private var startedAt: TimeInterval = 0
        private var killTask: Task<Void, Never>?
        private var restartTask: Task<Void, Never>?

        private(set) var cachedExecutable: String?

        /// Terminate easytier-core processes this supervisor does not own. When the daemon restarts,
        /// the node its predecessor spawned is re-parented to launchd and keeps the mesh up, but the
        /// new daemon's `process` reference is nil - so stop()/start() alone would never see it and
        /// the service switch would appear dead. Reconciling by executable path makes the switch
        /// authoritative again. SIGTERM first, SIGKILL after the grace period.
        func terminateStrays() {
            lock.lock()
            let tracked = process?.processIdentifier
            lock.unlock()
            let strays = EasyTierSupervisor.easyTierCorePIDs(excluding: tracked)
            guard !strays.isEmpty else { return }
            NSLog("TailRemote daemon: reclaiming %d orphaned easytier-core process(es)", strays.count)
            let grace = Self.terminateGracePeriod
            for pid in strays { kill(pid, SIGTERM) }
            DispatchQueue.global().asyncAfter(deadline: .now() + grace) {
                for pid in EasyTierSupervisor.easyTierCorePIDs(excluding: tracked) {
                    kill(pid, SIGKILL)
                }
            }
        }

        /// Binary hygiene for the privileged child: root ownership, no group/world write, trusted
        /// parents, a `--version` probe, and a cached path that is invalidated on failure.
        func resolveCoreExecutable() -> String? {
            let url = URL(fileURLWithPath: EasyTierDaemon.coreExecutable)
            let ourTeam = EasyTierSupervisor.ourTeamIdentifier()
            lock.lock()
            let cached = cachedExecutable
            lock.unlock()
            if let cached, FileManager.default.isExecutableFile(atPath: cached),
               EasyTierAccess.isTrustedRootExecutable(at: cached),
               EasyTierSupervisor.isTrustedEasyTierBinary(URL(fileURLWithPath: cached), ourTeam: ourTeam) {
                return cached
            }
            let path = EasyTierDaemon.coreExecutable
            guard FileManager.default.isExecutableFile(atPath: path),
                  EasyTierAccess.isTrustedRootExecutable(at: path),
                  EasyTierSupervisor.isTrustedEasyTierBinary(url, ourTeam: ourTeam),
                  Self.probeVersion(path) else {
                lock.withLock { cachedExecutable = nil }
                return nil
            }
            lock.withLock { cachedExecutable = path }
            return path
        }

        func invalidateInstalledExecutable() {
            lock.withLock { cachedExecutable = nil }
        }

        static func probeVersion(_ path: String) -> Bool {
            let task = Process()
            task.executableURL = URL(fileURLWithPath: path)
            task.arguments = ["--version"]
            task.standardOutput = FileHandle.nullDevice
            task.standardError = FileHandle.nullDevice
            do {
                try task.run()
                task.waitUntilExit()
                return task.terminationStatus == 0
            } catch {
                return false
            }
        }

        struct State {
            let running: Bool
            let pid: Int
            let fingerprint: String
            let restarts: Int
            let lastError: String?
        }

        var state: State {
            lock.lock()
            defer { lock.unlock() }
            return State(
                running: process?.isRunning == true,
                pid: Int(process?.processIdentifier ?? -1),
                fingerprint: fingerprint,
                restarts: restarts,
                lastError: lastError
            )
        }

        func handle(_ request: EasyTierDaemon.Request) -> [String: Any] {
            switch request.action {
            case .start:
                return reply(start(args: request.args, environment: request.environment, fingerprint: request.fingerprint))
            case .restart:
                return reply(restart(args: request.args, environment: request.environment, fingerprint: request.fingerprint))
            case .stop:
                return reply(stop())
            case .status:
                return reply(statusSnapshot())
            }
        }

        private func reply(_ state: State, _ message: String? = nil) -> [String: Any] {
            var payload: [String: Any] = [
                EasyTierDaemon.key: "status",
                "running": state.running,
                "pid": state.pid,
                "fingerprint": state.fingerprint,
                "restarts": state.restarts,
                "desired": desiredLocked()
            ]
            if let lastError = state.lastError { payload["lastError"] = lastError }
            if let message { payload["message"] = message }
            return payload
        }

        private func desiredLocked() -> Bool {
            lock.lock()
            defer { lock.unlock() }
            return desiredRunning
        }

        @discardableResult
        func start(args: [String], environment: [String: String] = [:], fingerprint: String) -> State {
            // argv arrives from the unprivileged app: reject anything the app's own builder would
            // never emit before it can reach a root-owned exec.
            if let rejection = EasyTierSupervisor.argvRejection(for: args) {
                let message = "EasyTier request rejected: \(rejection)"
                lock.lock()
                lastError = message
                lock.unlock()
                return State(running: false, pid: -1, fingerprint: fingerprint, restarts: restarts,
                             lastError: message)
            }
            // Keep the root-owned copy current before deciding anything: an updated app may have
            // shipped updated binaries while the requested argv stayed identical.
            let refreshed = EasyTierSupervisor.syncInstalledCopy()
            // Reclaim any node orphaned by a previous daemon generation so the fresh launch owns the
            // listener/rpc ports (the backoff retries if an orphan is still exiting).
            terminateStrays()
            lock.lock()
            childEnvironment = environment
            if args.isEmpty {
                lastError = "EasyTier is disabled."
                lock.unlock()
                return State(running: false, pid: -1, fingerprint: fingerprint, restarts: restarts, lastError: lastError)
            }
            desiredRunning = true
            if fingerprint == self.fingerprint, process?.isRunning == true {
                if refreshed {
                    self.args = args
                    self.fingerprint = fingerprint
                    lock.unlock()
                    return restart(args: args, environment: environment, fingerprint: fingerprint)
                }
                let snapshot = State(running: true, pid: Int(process?.processIdentifier ?? -1),
                                     fingerprint: fingerprint, restarts: restarts, lastError: lastError)
                lock.unlock()
                return snapshot
            }
            if self.fingerprint != fingerprint, process?.isRunning == true {
                // Config change: replace the running node.
                self.args = args
                self.fingerprint = fingerprint
                lock.unlock()
                return restart(args: args, environment: environment, fingerprint: fingerprint)
            }
            self.args = args
            self.fingerprint = fingerprint
            lock.unlock()
            return launch()
        }

        @discardableResult
        func restart(args: [String], environment: [String: String] = [:], fingerprint: String) -> State {
            lock.lock()
            restartTask?.cancel()
            restartTask = nil
            let runningProcess = process
            process = nil
            desiredRunning = !args.isEmpty
            self.args = args
            self.fingerprint = fingerprint
            childEnvironment = environment
            lock.unlock()

            if let runningProcess, runningProcess.isRunning {
                terminate(runningProcess)
            }
            if args.isEmpty {
                return State(running: false, pid: -1, fingerprint: fingerprint, restarts: restarts, lastError: nil)
            }
            EasyTierSupervisor.syncInstalledCopy()
            return launch()
        }

        @discardableResult
        func stop() -> State {
            lock.lock()
            desiredRunning = false
            restartTask?.cancel()
            restartTask = nil
            let runningProcess = process
            process = nil
            lock.unlock()
            if let runningProcess, runningProcess.isRunning {
                terminate(runningProcess)
            }
            // Also stop any node orphaned by a previous daemon generation: "off" must bring the mesh
            // down even when the current daemon never spawned it.
            terminateStrays()
            return State(running: false, pid: -1, fingerprint: fingerprintLocked(), restarts: restarts, lastError: nil)
        }

        private func fingerprintLocked() -> String {
            lock.lock()
            defer { lock.unlock() }
            return fingerprint
        }

        private func statusSnapshot() -> State {
            lock.lock()
            defer { lock.unlock() }
            return State(
                running: process?.isRunning == true,
                pid: Int(process?.processIdentifier ?? -1),
                fingerprint: fingerprint,
                restarts: restarts,
                lastError: lastError
            )
        }

        private func launch() -> State {
            /*
             * Single enforcement point for argv: every path that can exec the child (start, restart
             * frame, backoff restart, wake repair) passes here, so a `.restart` frame carrying flags
             * the app would never emit is rejected before the root-owned exec.
             */
            lock.lock()
            let pendingArgs = args
            lock.unlock()
            if let rejection = EasyTierSupervisor.argvRejection(for: pendingArgs) {
                lock.lock()
                desiredRunning = false
                lastError = "EasyTier request rejected: \(rejection)"
                lock.unlock()
                return statusSnapshot()
            }
            guard let executable = resolveCoreExecutable() else {
                lock.lock()
                lastError = "EasyTier binary is missing or not trusted at \(EasyTierDaemon.coreExecutable). Reinstall TailRemote."
                lock.unlock()
                return statusSnapshot()
            }
            let task = Process()
            task.executableURL = URL(fileURLWithPath: executable)
            lock.lock()
            task.arguments = args
            // The secret-bearing parameters travel here, not in argv. `Process.environment` replaces
            // the whole environment, so start from the daemon's and layer the secrets on top.
            task.environment = EasyTierSupervisor.mergedEnvironment(base: ProcessInfo.processInfo.environment,
                                                                     secrets: childEnvironment)
            startedAt = ProcessInfo.processInfo.systemUptime
            process = task
            lock.unlock()

            task.standardInput = FileHandle.nullDevice
            let logHandle = EasyTierSupervisor.openLogHandle()
            task.standardOutput = logHandle ?? FileHandle.nullDevice
            task.standardError = logHandle ?? FileHandle.nullDevice
            task.terminationHandler = { [weak self] finished in
                self?.noteExit(finished)
            }
            do {
                try task.run()
            } catch {
                lock.lock()
                process = nil
                lastError = error.localizedDescription
                lock.unlock()
                scheduleBackoffRestart()
            }
            return statusSnapshot()
        }

        private func noteExit(_ finished: Process) {
            lock.lock()
            let current = process
            let expected = current === finished
            if expected { process = nil }
            let uptime = ProcessInfo.processInfo.systemUptime
            let stable = uptime - startedAt > Self.stableRuntime
            exits.record(stable: stable, expected: expected)
            if stable { restarts = 0 }
            if expected && exits.gaveUp {
                // Repeated instant exits are a configuration fault, not a transient one: measured
                // against 2.6.4, "Address already in use" (another EasyTier node owns 11010) or an
                // unusable TUN makes core exit within moments. Stop the root-side respawn loop and
                // tell the app why, instead of churning TUN devices and the log file forever.
                desiredRunning = false
                restartTask?.cancel()
                restartTask = nil
                lastError = "EasyTier keeps stopping as soon as it starts. Another EasyTier node may already run on this Mac (listener port 11010), or the configuration is invalid. Fix it and re-enable EasyTier."
                lock.unlock()
                NSLog("TailRemote daemon: easytier-core gave up after %d short runs", exits.consecutiveShortExits)
                return
            }
            let shouldRestart = desiredRunning && expected
            lock.unlock()

            let code = finished.terminationStatus
            NSLog("TailRemote daemon: easytier-core exited (status=%d)", code)
            if shouldRestart {
                scheduleBackoffRestart()
            }
        }

        private func scheduleBackoffRestart() {
            lock.lock()
            restartTask?.cancel()
            let attempt = restarts
            restarts = restarts &+ 1
            let delay = min(Self.maxBackoff, Self.baseBackoff * pow(2, Double(attempt)))
            let task = Task { [weak self] in
                try? await Task.sleep(nanoseconds: UInt64(delay * 1_000_000_000))
                guard let self, !Task.isCancelled else { return }
                let (desired, running, args, fingerprint, environment) = self.lock.withLock {
                    (self.desiredRunning, self.process?.isRunning == true, self.args, self.fingerprint, self.childEnvironment)
                }
                if desired && !running {
                    _ = self.start(args: args, environment: environment, fingerprint: fingerprint)
                }
            }
            restartTask = task
            lock.unlock()
        }

        private func terminate(_ runningProcess: Process) {
            runningProcess.terminate()
            let pid = runningProcess.processIdentifier
            killTask?.cancel()
            // Capture the Process STRONGLY: stop() nils the stored reference before returning, so a
            // weak capture would deallocate the Process mid-flight and `isRunning` would read nil -
            // skipping the SIGKILL escalation and leaving a node that ignores or drags on SIGTERM
            // running forever (the observed "off doesn't stop the mesh" bug). The pid is also kept
            // as a fallback in case the Process object is torn down before the deadline.
            killTask = Task { [runningProcess] in
                let deadline = Date().addingTimeInterval(Self.terminateGracePeriod)
                while runningProcess.isRunning, Date() < deadline {
                    try? await Task.sleep(nanoseconds: 100_000_000)
                }
                if runningProcess.isRunning || kill(pid, 0) == 0 {
                    kill(pid, SIGKILL)
                }
            }
        }
    }

    /// Child logs so a broken overlay is diagnosable from a root shell.
    private static func openLogHandle() -> FileHandle? {
        let path = "/var/log/tailremote-easytier.log"
        let fd = Darwin.open(path, O_WRONLY | O_CREAT | O_APPEND | O_NOFOLLOW, 0o640)
        guard fd >= 0 else { return nil }
        return FileHandle(fileDescriptor: fd, closeOnDealloc: true)
    }
}
