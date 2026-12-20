import CryptoKit
import Foundation

/// EasyTier access module (counterpart of TSAccess for the Tailscale path).
///
/// The easytier-core daemon is provisioned outside TailRemote (systemd unit on Linux,
/// LaunchDaemon/privileged helper on macOS) and joins the network purely via the
/// operator's config server, e.g.:
///
///   easytier-core --hostname <device-id> --config-server <operator-url>
///
/// Network name/secret, entry peers and DHCP settings are delivered by the config
/// server, so TailRemote never handles them. This module only *observes* the running
/// core through `easytier-cli -o json` and exposes:
///   - own virtual IPv4 (host ICE candidates),
///   - peer nodes (viewer identification + Hub list),
///   - per-peer path info (cost "p2p" -> direct, otherwise relay).
///
/// EasyTier has no Serve/MagicDNS equivalent: HTTPS signaling is not available on
/// this path. Signaling reuses the DirectNetwork token pipeline (HTTP + short token)
/// bound to the easytier interface.
struct ETAccess: Sendable {
    let addresses: [String]   // own virtual IPv4 (empty IPv6 support for now)
    let peers: [Node]
    let selfNode: SelfNode

    struct ETError: LocalizedError, Equatable {
        let errorDescription: String?
        let isTransient: Bool

        init(_ message: String, isTransient: Bool = false) {
            self.errorDescription = message
            self.isTransient = isTransient
        }

        static let notRunning = ETError(
            "easytier-core is not running. Start it with --config-server, or use Tailscale/Direct Network.",
            isTransient: true
        )
        static let noIPv4 = ETError(
            "easytier-core has no virtual IPv4 (running with --no-tun?). Enable TUN mode on this host."
        )
    }

    // MARK: - Config (startup contract for the provisioned daemon)

    struct Config: Equatable, Sendable {
        /// Operator-supplied config server (no built-in default; required to join).
        var configServer: String = ""
        /// easytier --hostname; empty means the system local name.
        var hostname: String = ""

        func launchArguments(defaultHostname: String) -> [String] {
            var args = [
                "--hostname", hostname.isEmpty ? defaultHostname : hostname
            ]
            if !configServer.isEmpty { args += ["--config-server", configServer] }
            return args
        }
    }

    // MARK: - Node models (easytier-cli JSON)

    struct Node: Sendable {
        let id: String          // numeric peer id
        let hostname: String
        let ipv4: String?       // nil when the peer is TUN-less
        let cost: String        // "Local" | "p2p" | "relay"
        let latencyMs: Double?
        let tunnelProto: String?

        var networkPath: String? {
            switch cost.lowercased() {
            case "p2p": return "direct"
            case "relay": return "relay"
            default: return nil
            }
        }
    }

    struct SelfNode: Sendable {
        let peerID: String
        let hostname: String
        let ipv4: String?
        let version: String?
        /// Network identity delivered by the config server (used to derive the
        /// network-wide share token; nil when unavailable).
        let networkName: String?
        let networkSecret: String?

        /// Deterministic per-network token (same value on every node of the network),
        /// accepted by the Direct signaling path alongside the host's own token.
        var shareToken: String? {
            guard let name = networkName, !name.isEmpty,
                  let secret = networkSecret, !secret.isEmpty else { return nil }
            return ETAccess.deriveShareToken(networkName: name, networkSecret: secret)
        }
    }

    struct Link: Sendable {
        let hostIPs: [String]
        let viewer: Node
    }

    // MARK: - Executable discovery

    static func bundleHelper(_ name: String) -> String? {
        let path = Bundle.main.bundleURL
            .appendingPathComponent("Contents/Helpers")
            .appendingPathComponent(name).path
        return FileManager.default.isExecutableFile(atPath: path) ? path : nil
    }

    static var defaultCandidatePaths: [String] {
        ([bundleHelper("easytier-cli") ?? ""] + [
            "/opt/easytier/easytier-cli",
            "/usr/local/bin/easytier-cli",
            "/opt/homebrew/bin/easytier-cli"
        ]).filter { !$0.isEmpty }
    }

    static func cliCandidates(_ candidates: [String]? = nil) -> [String] {
        candidates ?? defaultCandidatePaths
    }

    static func isTransientError(_ error: Error) -> Bool {
        (error as? ETError)?.isTransient == true
    }

    /// Cheap presence check (no subprocess) used to gate periodic refreshes.
    static func isInstalled(candidates: [String]? = nil) -> Bool {
        cliCandidates(candidates).contains { FileManager.default.isExecutableFile(atPath: $0) }
    }

    static var defaultCoreCandidatePaths: [String] {
        ([bundleHelper("easytier-core") ?? ""] + [
            "/opt/easytier/easytier-core",
            "/usr/local/bin/easytier-core",
            "/opt/homebrew/bin/easytier-core"
        ]).filter { !$0.isEmpty }
    }

    static func resolveCoreExecutable(candidates: [String]? = nil) -> String? {
        let paths = candidates ?? defaultCoreCandidatePaths
        return paths.first { FileManager.default.isExecutableFile(atPath: $0) }
    }

    /// Synthesizes a TSAccess.Node from an EasyTier peer so existing session/attribution
    /// pipelines (viewer, networkPath, sessions payload) work unchanged.
    static func tailnetNode(for peer: Node) -> TSAccess.Node? {
        guard let ipv4 = peer.ipv4 else { return nil }
        var dict: [String: Any] = [
            "ID": peer.id,
            "DNSName": peer.hostname,
            "OS": "",
            "Online": true,
            "TailscaleIPs": [ipv4]
        ]
        switch peer.cost.lowercased() {
        case "p2p": dict["CurAddr"] = "easytier"
        case "relay":
            dict["Active"] = true
            dict["Relay"] = "easytier"
        default: break
        }
        return TSAccess.Node(dictionary: dict)
    }

    static func resolveExecutable(candidates: [String]? = nil) throws -> String {
        for path in cliCandidates(candidates) where FileManager.default.isExecutableFile(atPath: path) {
            if (try? run(path, ["--version"])) != nil {
                return path
            }
        }
        throw ETError.notRunning
    }

    // MARK: - Status

    static func connect() async throws -> ETAccess {
        try await Task.detached(priority: .utility) { try configure() }.value
    }

    static func configure(cli: String) throws -> ETAccess {
        let node = try SelfNode(data: run(cli, ["-o", "json", "node", "info"]))
        guard let ipv4 = node.ipv4, !ipv4.isEmpty else {
            // Reachable core without a virtual IPv4 means TUN mode is off (--no-tun).
            throw ETError.noIPv4
        }
        let peers = try peerNodes(data: run(cli, ["-o", "json", "peer"]))
        return ETAccess(addresses: [ipv4], peers: peers, selfNode: node)
    }

    private static func configure() throws -> ETAccess {
        try configure(cli: try resolveExecutable())
    }

    static func peersSync() throws -> [Node] {
        try peerNodes(data: run(try resolveExecutable(), ["-o", "json", "peer"]))
    }

    static func peers(completion: @escaping @Sendable (Result<[Node], Error>) -> Void) {
        DispatchQueue.global(qos: .utility).async {
            completion(Result { try peersSync() })
        }
    }

    // MARK: - Viewer identification (clientIP == peer virtual IPv4)

    static func link(from clientIP: String?, addresses: [String], peers: [Node]) throws -> Link {
        guard let clientIP else { throw ETError("EasyTier link requires the viewer address.") }
        guard !addresses.contains(clientIP) else {
            throw PlatformError("This is your own Mac. Choose another desktop from the TailRemote menu.", status: 409)
        }
        guard let viewer = peers.first(where: { $0.ipv4 == clientIP }) else {
            throw ETError("Could not identify the viewing device on EasyTier.")
        }
        return Link(hostIPs: addresses, viewer: viewer)
    }

    // MARK: - Share token derivation

    /// Maps the first 30 bits of SHA-256(namespace/name/secret) to 6 Crockford
    /// characters — the same alphabet/length as Direct Network short tokens, so the
    /// /t/<token> bootstrap, QR links and normalizer work unchanged.
    static func deriveShareToken(networkName: String, networkSecret: String) -> String {
        let digest = SHA256.hash(data: Data("tailremote/easytier/\(networkName)/\(networkSecret)".utf8))
        let bytes = Array(digest.prefix(4))
        let value = UInt32(bytes[0]) << 24 | UInt32(bytes[1]) << 16 | UInt32(bytes[2]) << 8 | UInt32(bytes[3])
        let alphabet = Array("0123456789ABCDEFGHJKMNPQRSTVWXYZ")
        var out = ""
        for i in stride(from: 25, through: 0, by: -5) {
            out.append(alphabet[Int((value >> UInt32(i)) & 31)])
        }
        return out
    }

    // MARK: - JSON parsing

    static func parseNetworkConfig(_ config: String) -> (name: String?, secret: String?) {
        func value(_ key: String) -> String? {
            for prefix in ["\(key) = \"", "\(key)=\""] {
                guard let r = config.range(of: prefix) else { continue }
                guard let end = config.range(of: "\"", range: r.upperBound..<config.endIndex) else { continue }
                return String(config[r.upperBound..<end.lowerBound])
            }
            return nil
        }
        return (value("network_name"), value("network_secret"))
    }

    static func parseSelfNode(_ data: Data) throws -> SelfNode {
        try SelfNode(data: data)
    }

    static func parsePeers(_ data: Data) throws -> [Node] {
        try peerNodes(data: data)
    }

    private static func peerNodes(data: Data) throws -> [Node] {
        guard let array = try? JSONSerialization.jsonObject(with: data) as? [[String: Any]] else {
            throw ETError("Unexpected easytier-cli peer output.", isTransient: true)
        }
        return array.compactMap { Node(dictionary: $0) }
    }

    // MARK: - CLI execution

    @discardableResult
    private static func run(_ executable: String, _ arguments: [String]) throws -> Data {
        let task = Process()
        task.executableURL = URL(fileURLWithPath: executable)
        task.arguments = arguments
        task.standardInput = FileHandle.nullDevice
        let pipe = Pipe()
        task.standardOutput = pipe
        let errors = Pipe()
        task.standardError = errors
        do {
            try task.run()
        } catch {
            throw ETError.notRunning
        }
        let output = pipe.fileHandleForReading.readDataToEndOfFile()
        let errData = errors.fileHandleForReading.readDataToEndOfFile()
        task.waitUntilExit()
        guard task.terminationStatus == 0 else {
            let message = String(decoding: errData + output, as: UTF8.self)
                .trimmingCharacters(in: .whitespacesAndNewlines)
            // easytier-cli reports a not-yet-ready instance as an error; treat as transient.
            throw ETError(message.isEmpty ? "easytier-cli exited with code \(task.terminationStatus)." : message,
                          isTransient: true)
        }
        return output
    }
}

extension ETAccess.SelfNode {
    fileprivate init(data: Data) throws {
        let dict = try JSONObject.decode(data)
        guard let peerID = JSONObject.int(dict, "peer_id") else {
            throw ETAccess.ETError("Unexpected easytier-cli node output.", isTransient: true)
        }
        // TUN mode reports "10.10.10.2/24"; peer entries report bare IPv4s —
        // normalize self to a bare address so link/viewer matching works.
        let ipv4 = (dict["ipv4_addr"] as? String)
            .map { $0.split(separator: "/").first.map(String.init) ?? "" }
            .flatMap { $0.isEmpty ? nil : $0 }
        let network = (dict["config"] as? String).map { ETAccess.parseNetworkConfig($0) }
        self.init(
            peerID: String(peerID),
            hostname: dict["hostname"] as? String ?? "",
            ipv4: ipv4,
            version: dict["version"] as? String,
            networkName: network?.name,
            networkSecret: network?.secret
        )
    }
}

extension ETAccess.Node {
    fileprivate init?(dictionary dict: [String: Any]) {
        guard let id = dict["id"] as? String ?? JSONObject.int(dict, "id").map(String.init) else { return nil }
        let ipv4 = (dict["ipv4"] as? String).flatMap { $0.isEmpty ? nil : $0 }
        // "lat_ms" is "-" when not measured; keep it optional.
        let lat = (dict["lat_ms"] as? String).flatMap { Double($0) }
        self.init(
            id: id,
            hostname: dict["hostname"] as? String ?? "",
            ipv4: ipv4,
            cost: dict["cost"] as? String ?? "",
            latencyMs: lat,
            tunnelProto: (dict["tunnel_proto"] as? String).flatMap { $0.isEmpty ? nil : $0 }
        )
    }
}
