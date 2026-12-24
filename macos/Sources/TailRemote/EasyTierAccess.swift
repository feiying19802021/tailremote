import Darwin
import Foundation
import os

/// EasyTier overlay adapter.
///
/// Replaces the previous VPN-adapter with the same internal shape the rest of the app uses:
/// self identity, peers, share URL, per-peer network path and diagnostics. State comes from the
/// shipped `easytier-cli` talking JSON to the fixed rpc portal of the supervised `easytier-core`
/// (`easytier-cli -p 127.0.0.1:15888 -o json node|peer|route`).
///
/// Verified against EasyTier 2.6.4 (`easytier/src/easytier-cli.rs`):
///  - `-p/--rpc_portal` (default `127.0.0.1:15888`, easytier-cli.rs:87) and `-o json` (easytier-cli.rs:100).
///  - `node` prints `NodeInfo` (api_instance.proto:93): `peer_id`, `ipv4_addr`, `hostname`,
///    `proxy_cidrs`, `inst_id`, `listeners`, `version`, `stun_info`.
///  - `peer` prints rows with `cidr`, `ipv4`, `hostname`, `cost` ("p2p" / "relay(N)" / "Local"),
///    `lat_ms`, `loss_rate`, `rx_bytes`, `tx_bytes`, `tunnel_proto`, `nat_type`, `id`, `version`
///    (easytier-cli.rs:1307).
///  - `route` prints rows with `ipv4`, `hostname`, `proxy_cidrs`, `next_hop_ipv4`,
///    `next_hop_hostname`, `next_hop_lat`, `path_len`, `path_latency`, `version` (easytier-cli.rs:1704).
/// Output is a single JSON value for one instance (easytier-cli.rs:757) and keys may be renamed
/// between releases, so decoding is defensive with defaults and the last good snapshot is cached.
struct EasyTierAccess: Sendable {
    /// Loopback management listener (the local UI, `tailremote`, and the updater talk to it).
    static let localPort: UInt16 = EasyTierConfig.localPort
    static let localAuthority = "127.0.0.1:\(localPort)"
    static let localURL = URL(string: "http://\(localAuthority)")!
    /// Overlay HTTP port served on the node's virtual IPv4.
    static let remotePort: UInt16 = EasyTierConfig.remotePort
    static let rpcPortalAddress = "127.0.0.1:\(EasyTierConfig.rpcPortalPort)"

    let hostname: String
    let url: URL
    /// Virtual addresses of this node (IPv4 first, then IPv6 when present).
    let addresses: [String]
    let peers: [Peer]
    let subnet: String?
    /// True when the node is running and has a usable virtual address.
    let online: Bool
    /// Diagnostics replacing the old BackendState / TUN / CertDomains gating.
    let healthy: Bool
    let problem: String?

    init(
        hostname: String,
        url: URL,
        addresses: [String],
        peers: [Peer],
        subnet: String? = nil,
        online: Bool = true,
        healthy: Bool = true,
        problem: String? = nil
    ) {
        self.hostname = hostname
        self.url = url
        self.addresses = addresses
        self.peers = peers
        self.subnet = subnet
        self.online = online
        self.healthy = healthy
        self.problem = problem
    }

    struct AccessError: LocalizedError, Equatable {
        let errorDescription: String?
        let isTransient: Bool

        init(_ message: String, isTransient: Bool = false) {
            self.errorDescription = message
            self.isTransient = isTransient
        }

        static let notRunning = AccessError("Start EasyTier")
        static let noVirtualAddress = AccessError("EasyTier has no virtual address")
        static let noPeers = AccessError("No EasyTier peers")
        static let reconnecting = AccessError("EasyTier is reconnecting...", isTransient: true)

        static let diagnostics: [String] = [
            notRunning.errorDescription!,
            noVirtualAddress.errorDescription!,
            noPeers.errorDescription!
        ]
    }

    /// Localized guidance for the three overlay prerequisites; nil for anything else.
    @MainActor
    static func problemHint(for error: String) -> String? {
        switch error {
        case AccessError.notRunning.errorDescription!: return AppLanguage.t("easytier.notRunning")
        case AccessError.noVirtualAddress.errorDescription!: return AppLanguage.t("easytier.noVirtualAddress")
        case AccessError.noPeers.errorDescription!: return AppLanguage.t("easytier.noPeers")
        default: return nil
        }
    }

    static func isTransientError(_ error: Error) -> Bool {
        (error as? AccessError)?.isTransient == true
    }

    /// Overlay CIDRs handed to tailrtc: the node's subnet plus a `/32` (or `/128`) per current peer.
    var overlayCIDRs: [String] {
        var cidrs: [String] = []
        if let subnet, !subnet.isEmpty { cidrs.append(subnet) }
        for peer in peers {
            if let ipv4 = peer.ipv4, !ipv4.isEmpty {
                let entry = "\(ipv4)/32"
                if !cidrs.contains(entry) { cidrs.append(entry) }
            }
            if let ipv6 = peer.ipv6, !ipv6.isEmpty {
                let entry = "\(ipv6)/128"
                if !cidrs.contains(entry) { cidrs.append(entry) }
            }
        }
        for address in addresses where !address.contains(":") {
            let entry = "\(address)/32"
            if !cidrs.contains(entry) { cidrs.append(entry) }
        }
        return cidrs
    }

    // MARK: - Peer model

    struct Peer: Sendable, Equatable {
        /// Stable EasyTier peer id (uint32); the join key for peer menus and the WoL MAC cache.
        let id: UInt32
        let hostname: String
        let ipv4: String?
        let ipv6: String?
        /// Hop count: 1 is a direct peer, greater than 1 is relayed.
        let cost: Int
        let online: Bool
        let latMs: Double?
        let lossRate: Double?
        let tunnelProto: String?
        let natType: String?
        let version: String
        let proxyCIDRs: [String]
        let nextHopHostname: String?

        var idString: String { String(id) }

        var url: URL? {
            guard let ipv4, !ipv4.isEmpty else { return nil }
            return URL(string: "http://\(ipv4):\(EasyTierAccess.remotePort)")
        }

        var networkPath: String? {
            if cost <= 1 { return "direct" }
            if let hop = nextHopHostname?.trimmingCharacters(in: .whitespacesAndNewlines),
               !hop.isEmpty, hop != "DIRECT" {
                return "relay:\(hop)"
            }
            return "relay"
        }

        var activeNetworkPath: String? { networkPath }
    }

    struct NodeInfo: Sendable, Equatable {
        let peerID: UInt32
        let hostname: String
        let ipv4: String?
        /// Prefix length reported with `ipv4_addr` ("10.126.126.1/24" -> 24). This is the node's
        /// real overlay subnet; the WebRTC/HTTP allowlists must use it rather than a range derived
        /// from all peers, which would silently widen the gate to whatever else is nearby.
        let prefix: Int?
        let version: String
        let proxyCIDRs: [String]
        let instanceID: String
        let listeners: [String]
    }

    struct RouteRow: Sendable {
        let ipv4: String?
        let hostname: String
        let nextHopIPv4: String?
        let nextHopHostname: String?
        /// Hop count for this route (easytier `path_len`).
        let pathLen: Int
        let proxyCIDRs: [String]
        let version: String
    }

    struct Snapshot: Sendable {
        let node: NodeInfo
        let peers: [Peer]
        let routes: [RouteRow]
    }

    // MARK: - Connection

    static func connect() async throws -> EasyTierAccess {
        try await Task.detached(priority: .utility) { try configure() }.value
    }

    /// Connects with a single-retry grace window for transient failures (sleep/wake blips,
    /// a CLI call that timed out while the node was already up).
    static func connectWithGrace(
        wasConnected: Bool,
        graceDelay: Duration = reconnectGraceDelay,
        connect: () async throws -> EasyTierAccess = { try await EasyTierAccess.connect() },
        sleep: (Duration) async throws -> Void = { try await Task.sleep(for: $0) }
    ) async throws -> EasyTierAccess {
        let access: EasyTierAccess
        do {
            access = try await connect()
        } catch {
            guard wasConnected, isTransientError(error) else { throw error }
            try await sleep(graceDelay)
            return try await connect()
        }
        guard wasConnected, !access.online else { return access }
        try await sleep(graceDelay)
        return try await connect()
    }

    static let reconnectGraceDelay: Duration = .seconds(2)

    static func configure(cli: String? = nil, rpcPortal: String = rpcPortalAddress) throws -> EasyTierAccess {
        let snapshot = try snapshot(cli: cli, rpcPortal: rpcPortal)
        guard let ipv4 = snapshot.node.ipv4, !ipv4.isEmpty else {
            throw AccessError.noVirtualAddress
        }
        guard let url = URL(string: "http://\(ipv4):\(remotePort)") else {
            throw AccessError.noVirtualAddress
        }
        let subnet = "\(ipv4)/\(snapshot.node.prefix ?? EasyTierConfig.defaultSubnetPrefix)"
        // The node's own virtual addresses: easytier-cli only reports an IPv4 for the local node
        // (api_instance.proto:93), so the IPv4 stays the single SDP host candidate for overlay sessions.
        let addresses = [ipv4]
        return EasyTierAccess(
            hostname: snapshot.node.hostname,
            url: url,
            addresses: addresses,
            peers: snapshot.peers,
            subnet: subnet,
            online: true,
            healthy: !snapshot.peers.isEmpty,
            problem: snapshot.peers.isEmpty ? AccessError.noPeers.errorDescription : nil
        )
    }

    static func snapshot(cli: String? = nil, rpcPortal: String = rpcPortalAddress) throws -> Snapshot {
        let path = try cli ?? cachedExecutable()
        let nodeData = try run(path, ["-p", rpcPortal, "-o", "json", "node"])
        let peerData = try run(path, ["-p", rpcPortal, "-o", "json", "peer"])
        let routeData = try? run(path, ["-p", rpcPortal, "-o", "json", "route"])
        let snapshot = try EasyTierAccess.decode(node: nodeData, peers: peerData, routes: routeData ?? Data())
        lastGoodSnapshot.withLock { $0 = snapshot }
        return snapshot
    }
    private static let lastGoodSnapshot = OSAllocatedUnfairLock<Snapshot?>(initialState: nil)

    /// Last successfully parsed snapshot, for diagnostics when the node goes away.
    static var cachedSnapshot: Snapshot? { lastGoodSnapshot.withLock { $0 } }

    // MARK: - JSON decoding (defensive)

    static func decode(node nodeData: Data, peers peerData: Data, routes routeData: Data) throws -> Snapshot {
        guard let nodeObject = try? JSONSerialization.jsonObject(with: nodeData) as? [String: Any] else {
            throw AccessError("Unexpected easytier-cli node output.")
        }
        let node = NodeInfo(
            peerID: UInt32(truncatingIfNeeded: EasyTierAccess.integer(from: nodeObject["peer_id"]) ?? 0),
            hostname: (nodeObject["hostname"] as? String) ?? "",
            ipv4: EasyTierAccess.address(from: nodeObject["ipv4_addr"] as? String),
            prefix: EasyTierAccess.prefix(from: nodeObject["ipv4_addr"] as? String),
            version: (nodeObject["version"] as? String) ?? "",
            proxyCIDRs: (nodeObject["proxy_cidrs"] as? [String]) ?? [],
            instanceID: (nodeObject["inst_id"] as? String) ?? "",
            listeners: (nodeObject["listeners"] as? [String]) ?? []
        )

        let routeRows = EasyTierAccess.routeRows(from: routeData)
        let peerRows = rows(from: peerData)

        // Route rows are keyed by the peer's address so cost and next hop can be merged in.
        var routeByAddress: [String: RouteRow] = [:]
        for row in routeRows {
            if let address = row.ipv4, !address.isEmpty { routeByAddress[address] = row }
        }

        var peers: [Peer] = []
        for row in peerRows {
            let hostname = (row["hostname"] as? String) ?? ""
            let ipv4 = EasyTierAccess.address(from: row["ipv4"] as? String)
                ?? EasyTierAccess.address(from: row["cidr"] as? String)
            // The local node is listed first with cost "Local" (easytier-cli.rs:1370).
            if let costText = row["cost"] as? String, costText.lowercased() == "local" { continue }
            if let id = EasyTierAccess.integer(from: row["peer_id"]), UInt32(truncatingIfNeeded: id) == node.peerID, ipv4 == node.ipv4 {
                continue
            }
            let route = ipv4.flatMap { routeByAddress[$0] }
            let cost = route?.pathLen ?? EasyTierAccess.cost(from: row)
            let nextHop = route?.nextHopHostname
            let peer = Peer(
                id: UInt32(truncatingIfNeeded: EasyTierAccess.integer(from: row["id"])
                    ?? EasyTierAccess.integer(from: row["peer_id"]) ?? 0),
                hostname: hostname,
                ipv4: ipv4,
                // v2.6.4 does not emit a peer IPv6; decode it if a later release adds the key.
                ipv6: EasyTierAccess.address(from: row["ipv6"] as? String),
                cost: cost ?? 1,
                online: true,
                latMs: EasyTierAccess.number(from: row["lat_ms"]),
                lossRate: EasyTierAccess.percent(from: row["loss_rate"]),
                tunnelProto: row["tunnel_proto"] as? String,
                natType: row["nat_type"] as? String,
                version: (row["version"] as? String) ?? "",
                proxyCIDRs: route?.proxyCIDRs ?? EasyTierAccess.cidrList(from: row["proxy_cidrs"]),
                nextHopHostname: nextHop
            )
            if peer.ipv4 == nil, peer.ipv6 == nil { continue }
            peers.append(peer)
        }
        let snapshot = Snapshot(node: node, peers: peers, routes: routeRows)
        return snapshot
    }

    /// `easytier-cli route -o json` rows (easytier-cli.rs:1704).
    static func routeRows(from data: Data) -> [RouteRow] {
        rows(from: data).map { row in
            RouteRow(
                ipv4: EasyTierAccess.address(from: row["ipv4"] as? String),
                hostname: (row["hostname"] as? String) ?? "",
                nextHopIPv4: EasyTierAccess.address(from: row["next_hop_ipv4"] as? String),
                nextHopHostname: (row["next_hop_hostname"] as? String),
                pathLen: EasyTierAccess.integer(from: row["path_len"]) ?? 1,
                proxyCIDRs: EasyTierAccess.cidrList(from: row["proxy_cidrs"]),
                version: (row["version"] as? String) ?? ""
            )
        }
    }

    /// `easytier-cli` prints `id` as a decimal string (`route` prints numbers), so both forms are read.
    static func integer(from value: Any?) -> Int? {
        if let number = value as? NSNumber, CFGetTypeID(number) != CFBooleanGetTypeID() {
            return Int(exactly: number) ?? Int(number.int64Value)
        }
        if let text = value as? String {
            return Int(text.trimmingCharacters(in: .whitespacesAndNewlines))
        }
        return nil
    }

    private static func rows(from data: Data) -> [[String: Any]] {
        guard let decoded = try? JSONSerialization.jsonObject(with: data) else { return [] }
        if let array = decoded as? [[String: Any]] { return array }
        if let dict = decoded as? [String: Any] {
            if let array = dict["result"] as? [[String: Any]] { return array }
            return [dict]
        }
        return []
    }

    /// "10.126.126.7/32" or "10.126.126.7" -> "10.126.126.7"
    static func address(from text: String?) -> String? {
        guard let raw = text?.trimmingCharacters(in: .whitespacesAndNewlines), !raw.isEmpty else { return nil }
        if let slash = raw.firstIndex(of: "/") { return String(raw[..<slash]) }
        return raw
    }

    /// Prefix length of a `address/prefix` string, nil when absent or unparsable.
    static func prefix(from text: String?) -> Int? {
        guard let raw = text?.trimmingCharacters(in: .whitespacesAndNewlines),
              let slash = raw.firstIndex(of: "/"),
              let value = Int(raw[raw.index(after: slash)...]),
              (0...128).contains(value)
        else { return nil }
        return value
    }

    private static func cost(from row: [String: Any]) -> Int? {
        if let numeric = EasyTierAccess.integer(from: row["path_len"]) ?? EasyTierAccess.integer(from: row["cost"]) { return numeric }
        guard let text = row["cost"] as? String else { return nil }
        let lowered = text.lowercased()
        if lowered == "p2p" { return 1 }
        if lowered.hasPrefix("relay("), let end = lowered.firstIndex(of: ")") {
            let digits = String(lowered[lowered.index(lowered.startIndex, offsetBy: 6)..<end])
            return Int(digits)
        }
        return Int(lowered)
    }

    private static func number(from value: Any?) -> Double? {
        if let text = value as? String { return Double(text) }
        return JSONObject.double(["v": value as Any], "v")
    }

    private static func percent(from value: Any?) -> Double? {
        guard let text = value as? String else { return number(from: value) }
        return Double(text.replacingOccurrences(of: "%", with: ""))
    }

    private static func cidrList(from value: Any?) -> [String] {
        if let array = value as? [String] { return array }
        if let text = value as? String {
            return text.split(separator: ",").map { $0.trimmingCharacters(in: .whitespaces) }.filter { !$0.isEmpty }
        }
        return []
    }

    // MARK: - Trusted binary resolution

    /// The root-owned copy installed by `macos/install.sh` and the release installer. Running the
    /// GUI never execs a binary from inside its own bundle.
    static let defaultCandidatePaths = [
        "\(EasyTierConfig.installedBinaryDirectory)/easytier-cli"
    ]

    private static let executableCache = OSAllocatedUnfairLock<String?>(initialState: nil)
    private static let adminGroupID: gid_t = 80

    private static func canonicalPath(_ path: String) -> String? {
        guard let cstr = Darwin.realpath(path, nil) else { return nil }
        defer { free(cstr) }
        return String(cString: cstr)
    }

    private static func hasTrustedParentDirectories(for path: String, uid: uid_t) -> Bool {
        let rawDir = URL(fileURLWithPath: path).deletingLastPathComponent().path
        guard var dir = canonicalPath(rawDir) else { return false }
        while !dir.isEmpty {
            var st = stat()
            guard Darwin.lstat(dir, &st) == 0,
                  (st.st_mode & S_IFMT) == S_IFDIR,
                  st.st_uid == 0 || st.st_uid == uid,
                  (st.st_mode & 0o002) == 0 else {
                return false
            }
            if (st.st_mode & 0o020) != 0 && st.st_gid != 0 && st.st_gid != adminGroupID {
                return false
            }
            if dir == "/" { break }
            let parent = URL(fileURLWithPath: dir).deletingLastPathComponent().path
            if parent == dir { break }
            dir = parent
        }
        return true
    }

    /// Binary hygiene: real file, owned by root (or the calling user), not group/world writable,
    /// with trusted parent directories all the way up.
    static func isTrustedExecutable(at path: String) -> Bool {
        guard path.hasPrefix("/") else { return false }
        let uid = geteuid()
        guard hasTrustedParentDirectories(for: path, uid: uid),
              let resolved = canonicalPath(path) else {
            return false
        }
        var st = stat()
        guard Darwin.lstat(resolved, &st) == 0,
              (st.st_mode & S_IFMT) == S_IFREG,
              st.st_uid == 0 || st.st_uid == uid,
              (st.st_mode & 0o111) != 0,
              (st.st_mode & 0o022) == 0 else {
            return false
        }
        return hasTrustedParentDirectories(for: resolved, uid: uid)
    }

    /// Stricter check used by the root daemon before it forks the privileged child: the binary
    /// itself must be root-owned (wheel group allowed) and non-writable by group/world, and no
    /// directory on the path may be group/world writable. Parent ownership is deliberately NOT
    /// required: on Intel Macs Homebrew owns /usr/local with the admin user, and the staging
    /// directory is created and re-chowned by the root daemon itself.
    static func isTrustedRootExecutable(at path: String) -> Bool {
        guard path.hasPrefix("/") else { return false }
        var walking = URL(fileURLWithPath: path).standardizedFileURL.path
        while !walking.isEmpty {
            var st = stat()
            guard Darwin.lstat(walking, &st) == 0 else { return false }
            if walking != path {
                guard (st.st_mode & S_IFMT) == S_IFDIR, (st.st_mode & 0o022) == 0 else { return false }
            }
            if walking == "/" { break }
            let parent = URL(fileURLWithPath: walking).deletingLastPathComponent().path
            if parent == walking { break }
            walking = parent
        }
        guard let resolved = canonicalPath(path) else { return false }
        var st = stat()
        guard Darwin.lstat(resolved, &st) == 0,
              (st.st_mode & S_IFMT) == S_IFREG,
              st.st_uid == 0,
              st.st_gid == 0 || st.st_gid == 3, // wheel
              (st.st_mode & 0o022) == 0,
              (st.st_mode & 0o111) != 0 else {
            return false
        }
        return true
    }

    static func resolveExecutable(candidates: [String] = defaultCandidatePaths) throws -> String {
        for path in candidates where FileManager.default.isExecutableFile(atPath: path) {
            guard isTrustedExecutable(at: path) else { continue }
            if (try? run(path, ["--version"])) != nil {
                return path
            }
        }
        throw AccessError.notRunning
    }

    static func cachedExecutable(candidates: [String] = defaultCandidatePaths) throws -> String {
        if let cached = executableCache.withLock({ $0 }),
           candidates.contains(cached),
           FileManager.default.isExecutableFile(atPath: cached),
           isTrustedExecutable(at: cached) {
            return cached
        }
        let resolved = try resolveExecutable(candidates: candidates)
        executableCache.withLock { $0 = resolved }
        return resolved
    }

    static func invalidateCachedExecutable(_ path: String? = nil) {
        executableCache.withLock { cached in
            if path == nil || cached == path { cached = nil }
        }
    }

    // MARK: - CLI invocation

    static func run(_ executable: String, _ arguments: [String]) throws -> Data {
        let task = Process()
        task.executableURL = URL(fileURLWithPath: executable)
        task.arguments = arguments
        // easytier-cli keeps its machine-readable output identical without a terminal.
        var environment = ProcessInfo.processInfo.environment
        environment["TERM"] = "dumb"
        task.environment = environment
        task.standardInput = FileHandle.nullDevice
        let pipe = Pipe()
        task.standardOutput = pipe
        let errors = Pipe()
        task.standardError = errors

        let errBox = LockedData()
        let errDone = DispatchSemaphore(value: 0)
        DispatchQueue.global(qos: .userInitiated).async {
            errBox.set(errors.fileHandleForReading.readDataToEndOfFile())
            errDone.signal()
        }
        do {
            try task.run()
        } catch {
            invalidateCachedExecutable(executable)
            throw AccessError.notRunning
        }
        // A wedged TUN or a half-dead node (macOS sleep/wake) must never stall the UI refresh.
        let timeout = DispatchSource.makeTimerSource(queue: DispatchQueue.global(qos: .utility))
        timeout.schedule(deadline: .now() + .seconds(EasyTierAccess.cliTimeoutSeconds))
        timeout.setEventHandler { [weak task] in
            guard let task, task.isRunning else { return }
            task.terminate()
        }
        timeout.resume()
        let output = pipe.fileHandleForReading.readDataToEndOfFile()
        errDone.wait()
        let detail = errBox.get()
        task.waitUntilExit()
        timeout.cancel()
        guard task.terminationStatus == 0 else {
            invalidateCachedExecutable(executable)
            let message = String(decoding: detail + output, as: UTF8.self).trimmingCharacters(in: .whitespacesAndNewlines)
            if message.lowercased().contains("connection refused") || message.lowercased().contains("timed out") {
                throw AccessError.reconnecting
            }
            throw AccessError(message.isEmpty ? "easytier-cli exited with code \(task.terminationStatus)." : message)
        }
        return output
    }

    static let cliTimeoutSeconds = 5

    // MARK: - Sessions

    struct Link: Sendable {
        let hostIPs: [String]
        let viewer: Peer
    }

    func cachedLink(from clientIP: String?) throws -> Link? {
        guard !addresses.isEmpty else { return nil }
        guard let clientIP, !addresses.contains(clientIP) else {
            throw PlatformError("This is your own Mac. Choose another desktop from the TailRemote menu.", status: 409)
        }
        guard let viewer = peers.first(where: { $0.ipv4 == clientIP || $0.ipv6 == clientIP }) else {
            return nil
        }
        let hostIPs = addresses.filter { !$0.contains(":") } + addresses.filter { $0.contains(":") }
        return Link(hostIPs: hostIPs, viewer: viewer)
    }

    static func linkSync(from clientIP: String?, cli: String? = nil) throws -> Link {
        let access = try configure(cli: cli)
        guard let clientIP, !access.addresses.contains(clientIP) else {
            throw PlatformError("This is your own Mac. Choose another desktop from the TailRemote menu.", status: 409)
        }
        guard let viewer = access.peers.first(where: { $0.ipv4 == clientIP || $0.ipv6 == clientIP }) else {
            throw AccessError("Could not identify the viewing device on EasyTier.")
        }
        let hostIPs = access.addresses.filter { !$0.contains(":") } + access.addresses.filter { $0.contains(":") }
        return Link(hostIPs: hostIPs, viewer: viewer)
    }

    static func link(from clientIP: String?, completion: @escaping @Sendable (Result<Link, Error>) -> Void) {
        DispatchQueue.global(qos: .userInitiated).async {
            completion(Result { try linkSync(from: clientIP) })
        }
    }

    static func peersSync(cli: String? = nil) throws -> [Peer] {
        try snapshot(cli: cli).peers
    }

    static func peers(completion: @escaping @Sendable (Result<[Peer], Error>) -> Void) {
        DispatchQueue.global(qos: .utility).async {
            completion(Result { try peersSync() })
        }
    }

    // MARK: - Network path cache

    private final class PathCache: @unchecked Sendable {
        private let lock = NSLock()
        private var fetchedAt: Date = .distantPast
        private var refreshing = false
        private var paths: [String: String] = [:]

        func path(for viewerID: String, fallback: String?) -> String? {
            let now = Date()
            let (cached, shouldRefresh) = lock.withLock { () -> (String?, Bool) in
                let hit = paths[viewerID]
                if !refreshing && now.timeIntervalSince(fetchedAt) >= 5 {
                    refreshing = true
                    return (hit, true)
                }
                return (hit, false)
            }
            if shouldRefresh {
                DispatchQueue.global(qos: .utility).async {
                    let peers = try? EasyTierAccess.peersSync()
                    self.lock.withLock {
                        if let peers {
                            var next: [String: String] = [:]
                            for peer in peers {
                                if let path = peer.networkPath { next[peer.idString] = path }
                            }
                            self.paths = next
                        }
                        self.fetchedAt = Date()
                        self.refreshing = false
                    }
                }
            }
            return cached ?? fallback
        }
    }

    private static let pathCache = PathCache()

    static func connectionPath(for viewerID: String, fallback: String? = nil) -> String? {
        pathCache.path(for: viewerID, fallback: fallback)
    }
}

private final class LockedData: @unchecked Sendable {
    private let lock = NSLock()
    private var data = Data()
    func set(_ value: Data) { lock.withLock { data = value } }
    func get() -> Data { lock.withLock { data } }
}

/// Manages bounded EasyTier reconnection retries after disconnects, wake, or network changes.
@MainActor
final class EasyTierRecoveryController {
    nonisolated static let defaultWakeDelay: Duration = .seconds(2)
    nonisolated static let defaultNetworkDebounceDelay: Duration = .seconds(1)
    nonisolated static let defaultFastRetryInterval: Duration = .seconds(5)
    nonisolated static let defaultFastRetryCount = 6
    nonisolated static let defaultSlowRetryInterval: Duration = .seconds(30)

    private let wakeDelay: Duration
    private let networkDebounceDelay: Duration
    private let fastRetryInterval: Duration
    private let fastRetryCount: Int
    private let slowRetryInterval: Duration
    private let sync: @MainActor () async -> Bool
    private let sleep: @MainActor (Duration) async throws -> Void

    private var recoveryTask: Task<Void, Never>?
    private var activeSyncTask: Task<Bool, Never>?
    private var activeSyncGeneration: UInt64 = 0
    private var generation: UInt64 = 0
    private var stopped = false

    init(
        wakeDelay: Duration = defaultWakeDelay,
        networkDebounceDelay: Duration = defaultNetworkDebounceDelay,
        fastRetryInterval: Duration = defaultFastRetryInterval,
        fastRetryCount: Int = defaultFastRetryCount,
        slowRetryInterval: Duration = defaultSlowRetryInterval,
        sync: @escaping @MainActor () async -> Bool,
        sleep: @escaping @MainActor (Duration) async throws -> Void = { try await Task.sleep(for: $0) }
    ) {
        self.wakeDelay = wakeDelay
        self.networkDebounceDelay = networkDebounceDelay
        self.fastRetryInterval = fastRetryInterval
        self.fastRetryCount = max(0, fastRetryCount)
        self.slowRetryInterval = slowRetryInterval
        self.sync = sync
        self.sleep = sleep
    }

    var isRecovering: Bool { recoveryTask != nil }
    var currentGeneration: UInt64 { generation }

    @discardableResult
    func performSync(requireFreshGeneration: Bool = false) async -> Bool {
        while let existing = activeSyncTask {
            let existingGen = activeSyncGeneration
            let result = await existing.value
            if !requireFreshGeneration || existingGen == generation {
                return result
            }
            if Task.isCancelled || stopped {
                return false
            }
        }
        guard !stopped, !Task.isCancelled else { return false }

        let syncGen = generation
        let task = Task { @MainActor [weak self] () -> Bool in
            guard let self else { return false }
            defer {
                if self.activeSyncTask != nil && self.activeSyncGeneration == syncGen {
                    self.activeSyncTask = nil
                }
            }
            let connected = await self.sync()
            guard !Task.isCancelled, !self.stopped else { return connected }
            self.updateConnectionState(connected: connected, generation: syncGen)
            return connected
        }
        activeSyncGeneration = syncGen
        activeSyncTask = task
        return await task.value
    }

    func updateConnectionState(connected: Bool, generation expectedGeneration: UInt64? = nil) {
        guard !stopped else { return }
        if connected {
            if expectedGeneration == nil || expectedGeneration == generation {
                cancelRecovery()
            }
        } else if recoveryTask == nil {
            startLoop(initialDelay: nil, syncImmediately: false)
        }
    }

    func handleWake() {
        guard !stopped else { return }
        startLoop(initialDelay: wakeDelay, syncImmediately: true)
    }

    func handleNetworkSatisfied(isConnected: Bool) {
        guard !stopped, !isConnected else { return }
        startLoop(initialDelay: networkDebounceDelay, syncImmediately: true)
    }

    func stop() {
        stopped = true
        activeSyncTask?.cancel()
        activeSyncTask = nil
        cancelRecovery()
    }

    private func cancelRecovery() {
        generation &+= 1
        recoveryTask?.cancel()
        recoveryTask = nil
    }

    private func startLoop(initialDelay: Duration?, syncImmediately: Bool) {
        generation &+= 1
        let currentGen = generation
        recoveryTask?.cancel()
        recoveryTask = Task { @MainActor [weak self] in
            defer {
                if let self, self.generation == currentGen {
                    self.recoveryTask = nil
                }
            }
            guard let self else { return }
            if let initialDelay {
                do { try await self.sleep(initialDelay) }
                catch { return }
            }
            guard !Task.isCancelled, !self.stopped else { return }

            if syncImmediately {
                if await self.performSync(requireFreshGeneration: true) { return }
                guard !Task.isCancelled, !self.stopped else { return }
            }

            var fastAttempts = 0
            while !Task.isCancelled && !self.stopped {
                let delay = fastAttempts < self.fastRetryCount ? self.fastRetryInterval : self.slowRetryInterval
                if fastAttempts < self.fastRetryCount {
                    fastAttempts += 1
                }
                do { try await self.sleep(delay) }
                catch { return }
                guard !Task.isCancelled, !self.stopped else { return }
                if await self.performSync(requireFreshGeneration: true) { return }
            }
        }
    }
}
