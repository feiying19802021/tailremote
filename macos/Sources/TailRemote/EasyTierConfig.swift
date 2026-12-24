import CryptoKit
import Darwin
import Foundation
import IOKit
import Security

/// EasyTier settings model.
///
/// Two connection modes are supported (see the accepted design):
///  - `.configServer`: one URL to a user-hosted `easytier-web` config server; every network
///    parameter (network name/secret, peers, virtual IPv4, mtu, ACL) is pushed by the server.
///  - `.manual`: peer list, network name and network secret are entered locally.
///
/// `Codable` conformance carries non-secret fields only: the network secret and the config-server
/// token live in the macOS Keychain (same privacy posture as `LocalKeyStore`, which keeps the
/// per-run local management key in a private 0600 file). Secrets never reach `settings.json`, logs
/// or `/api/status`.
struct EasyTierConfig: Codable, Equatable {
    /// Default EasyTier subnet used for stable virtual-IPv4 derivation and the WebRTC allowlist.
    static let defaultSubnetPrefix = 24
    static let defaultSubnet = "10.126.126.0/\(defaultSubnetPrefix)"
    /// Fixed rpc portal so `easytier-cli -p 127.0.0.1:<port>` always reaches the node.
    /// easytier-core binds 0.0.0.0 but only accepts loopback clients unless a wider
    /// `--rpc-portal-whitelist` is configured (rpc_service/api.rs:178, instance/instance.rs:203 in v2.6.4).
    static let rpcPortalPort: UInt16 = 15888
    /// Overlay HTTP port (unchanged from the tailnet path).
    static let remotePort: UInt16 = 7443
    /// Loopback management listener (unchanged).
    static let localPort: UInt16 = 17581
    /// Root-owned directory holding the shipped EasyTier binaries.
    static let installedBinaryDirectory = "/usr/local/libexec/tailremote"

    var enabled: Bool = false
    var mode: EasyTierMode = .manual
    /// Full config server URL (`scheme://host:port/<token>`); only the endpoint is persisted.
    var configServerURL: String = ""
    /// Peer endpoints, normalized to `scheme://host:port`.
    var peers: [String] = []
    var networkName: String = ""
    /// Keychain-backed; never encoded.
    var networkSecret: String = ""
    /// Manual-mode virtual IPv4. Empty means "derive it from the machine identity".
    var virtualIPv4: String = ""
    var subnet: String = EasyTierConfig.defaultSubnet
    /// Empty means "use the device name".
    var hostname: String = ""
    var mtu: Int? = nil

    enum CodingKeys: String, CodingKey {
        case enabled, mode, configServerEndpoint, peers, networkName
        case virtualIPv4, subnet, hostname, mtu
    }

    static func operatorDefaultHostname() -> String {
        Host.current().localizedName ?? ProcessInfo.processInfo.hostName
    }
}

enum EasyTierMode: String, Codable, Equatable, CaseIterable {
    case configServer = "config-server"
    case manual
}

struct EasyTierValidationError: Error, LocalizedError {
    let message: String
    init(_ message: String) { self.message = message }
    var errorDescription: String? { message }
}

// MARK: - Codable (non-secret fields only)

extension EasyTierConfig {
    init(from decoder: Decoder) throws {
        let container = try decoder.container(keyedBy: CodingKeys.self)
        enabled = try container.decodeIfPresent(Bool.self, forKey: .enabled) ?? false
        mode = try container.decodeIfPresent(EasyTierMode.self, forKey: .mode) ?? .manual
        networkName = try container.decodeIfPresent(String.self, forKey: .networkName) ?? ""
        peers = try container.decodeIfPresent([String].self, forKey: .peers) ?? []
        virtualIPv4 = try container.decodeIfPresent(String.self, forKey: .virtualIPv4) ?? ""
        subnet = try container.decodeIfPresent(String.self, forKey: .subnet) ?? EasyTierConfig.defaultSubnet
        hostname = try container.decodeIfPresent(String.self, forKey: .hostname) ?? ""
        mtu = try container.decodeIfPresent(Int.self, forKey: .mtu)
        let endpoint = try container.decodeIfPresent(String.self, forKey: .configServerEndpoint) ?? ""
        networkSecret = ""
        configServerURL = endpoint.isEmpty
            ? ""
            : EasyTierConfig.rebuildConfigServerURL(endpoint: endpoint, token: EasyTierSecretStore.configServerToken ?? "")
    }

    func encode(to encoder: Encoder) throws {
        var container = encoder.container(keyedBy: CodingKeys.self)
        try container.encode(enabled, forKey: .enabled)
        try container.encode(mode, forKey: .mode)
        try container.encode(EasyTierConfig.configServerEndpoint(configServerURL), forKey: .configServerEndpoint)
        try container.encode(peers, forKey: .peers)
        try container.encode(networkName, forKey: .networkName)
        try container.encode(virtualIPv4, forKey: .virtualIPv4)
        try container.encode(subnet, forKey: .subnet)
        try container.encode(hostname, forKey: .hostname)
        try container.encodeIfPresent(mtu, forKey: .mtu)
        // networkSecret and the config-server token are intentionally never encoded.
    }
}

// MARK: - Validation & normalization

extension EasyTierConfig {
    static let configServerSchemes = ["udp", "tcp", "ws", "wss"]
    static let peerSchemes = ["tcp", "udp", "ws", "wss"]

    /// Validates the EasyTier config-server grammar: `udp://|tcp://|ws://|wss://host:port[/<token>]`.
    /// A bare user name (which easytier-core expands to the official shared server,
    /// web_client/mod.rs:243) is rejected: TailRemote only talks to a server the operator runs.
    static func validateConfigServerURL(_ raw: String) -> String? {
        let value = raw.trimmingCharacters(in: .whitespacesAndNewlines)
        if value.isEmpty { return "Enter the config server URL, for example udp://10.0.0.5:22020/<token>." }
        guard let separator = value.range(of: "://") else {
            return "Config server URL must start with udp://, tcp://, ws:// or wss:// (a bare user name is not accepted)."
        }
        let scheme = String(value[..<separator.lowerBound]).lowercased()
        guard configServerSchemes.contains(scheme) else {
            return "Unsupported config server scheme: \(scheme)."
        }
        let rest = String(value[separator.upperBound...])
        guard !rest.contains(" ") else { return "Config server URL must not contain spaces." }
        guard let url = URL(string: value), let host = url.host, !host.isEmpty else {
            return "Config server URL has no host."
        }
        guard let port = url.port, (1...65535).contains(port) else {
            return "Config server URL must include a port, for example \(scheme)://\(host):22020/<token>."
        }
        let segments = url.pathComponents.filter { $0 != "/" }
        guard segments.count <= 1 else {
            return "Config server URL may only carry one token segment after host:port."
        }
        if let token = segments.first,
           EasyTierConfig.decodeToken(token).trimmingCharacters(in: .whitespacesAndNewlines).isEmpty {
            return "Config server token is empty."
        }
        return nil
    }

    /// Percent-decoded token of a config server URL ("" when it carries none).
    static func configServerToken(_ url: String) -> String {
        guard let parsed = URL(string: url.trimmingCharacters(in: .whitespacesAndNewlines)) else { return "" }
        return decodeToken(parsed.pathComponents.filter { $0 != "/" }.last ?? "")
    }

    private static func decodeToken(_ segment: String) -> String {
        segment.removingPercentEncoding ?? segment
    }

    /// `scheme://host:port` without the token segment.
    static func configServerEndpoint(_ url: String) -> String {
        let value = url.trimmingCharacters(in: .whitespacesAndNewlines)
        guard let parsed = URL(string: value), let scheme = parsed.scheme, let host = parsed.host else { return value }
        let port = parsed.port.map { ":\($0)" } ?? ""
        return "\(scheme)://\(host)\(port)"
    }

    /// Rebuilds the full URL from an endpoint plus the secret token.
    static func rebuildConfigServerURL(endpoint: String, token: String) -> String {
        if token.isEmpty { return endpoint }
        let trimmed = endpoint.hasSuffix("/") ? String(endpoint.dropLast()) : endpoint
        let encoded = token.addingPercentEncoding(withAllowedCharacters: .urlPathAllowed) ?? token
        return "\(trimmed)/\(encoded)"
    }

    /// Normalizes one manual-mode node entry. Accepts `tcp://h:p`, `udp://h:p`, `ws://h:p`,
    /// `wss://h:p` and bare `h:p`; easytier-core requires a scheme (core.rs:925 parses a URL),
    /// so a bare host:port is normalized to `tcp://`.
    static func normalizePeer(_ raw: String) -> String? {
        let value = raw.trimmingCharacters(in: .whitespacesAndNewlines)
        if value.isEmpty { return nil }
        if let separator = value.range(of: "://") {
            let scheme = String(value[..<separator.lowerBound]).lowercased()
            guard peerSchemes.contains(scheme) else { return nil }
            let rest = String(value[separator.upperBound...])
            guard isPeerAuthority(rest) else { return nil }
            return "\(scheme)://\(rest)"
        }
        guard isPeerAuthority(value) else { return nil }
        return "tcp://\(value)"
    }

    private static func isPeerAuthority(_ value: String) -> Bool {
        guard !value.isEmpty, !value.contains("/"), !value.contains(" "),
              let colon = value.lastIndex(of: ":") else { return false }
        let host = String(value[..<colon])
        let portText = String(value[value.index(after: colon)...])
        guard !host.isEmpty, let port = Int(portText), (1...65535).contains(port) else { return false }
        return true
    }

    static func normalizedPeers(_ raw: [String]) -> [String] {
        var out: [String] = []
        for entry in raw {
            guard let peer = normalizePeer(entry) else { continue }
            if !out.contains(peer) { out.append(peer) }
        }
        return out
    }

    /// Validates the config and normalizes it in place; throws `EasyTierValidationError` with
    /// operator-facing guidance.
    mutating func normalizeAndValidate() throws {
        peers = EasyTierConfig.normalizedPeers(peers)
        hostname = hostname.trimmingCharacters(in: .whitespacesAndNewlines)
        networkName = networkName.trimmingCharacters(in: .whitespacesAndNewlines)
        virtualIPv4 = virtualIPv4.trimmingCharacters(in: .whitespacesAndNewlines)
        subnet = subnet.trimmingCharacters(in: .whitespacesAndNewlines)
        configServerURL = configServerURL.trimmingCharacters(in: .whitespacesAndNewlines)

        if let mtu, !(576...9000).contains(mtu) {
            throw EasyTierValidationError("MTU must be between 576 and 9000.")
        }
        if mode == .configServer {
            if let message = EasyTierConfig.validateConfigServerURL(configServerURL) {
                throw EasyTierValidationError(message)
            }
            return
        }
        let rejected = peers.filter { EasyTierConfig.normalizePeer($0) == nil }
        if !rejected.isEmpty {
            let list = rejected.joined(separator: ", ")
            throw EasyTierValidationError(
                "Unrecognized node address: \(list). Use host:port, tcp://host:port, udp://host:port or ws(s)://host:port."
            )
        }
        if networkName.isEmpty {
            throw EasyTierValidationError("Enter the EasyTier network name.")
        }
        if subnet.isEmpty { subnet = EasyTierConfig.defaultSubnet }
        if EasyTierConfig.parseSubnet(subnet) == nil {
            throw EasyTierValidationError("Invalid subnet: \(subnet). Use CIDR notation, for example 10.126.126.0/24.")
        }
        if !virtualIPv4.isEmpty, EasyTierConfig.parseIPv4(virtualIPv4) == nil {
            throw EasyTierValidationError("Invalid virtual IPv4 address: \(virtualIPv4).")
        }
    }

    // MARK: IPv4 / CIDR helpers

    static func parseIPv4(_ text: String) -> UInt32? {
        var value = text.trimmingCharacters(in: .whitespacesAndNewlines)
        if let slash = value.firstIndex(of: "/") { value = String(value[..<slash]) }
        var addr = in_addr()
        guard inet_pton(AF_INET, value, &addr) == 1 else { return nil }
        let parsed = UInt32(bigEndian: addr.s_addr)
        return formatIPv4(parsed) == value ? parsed : nil
    }

    static func formatIPv4(_ value: UInt32) -> String {
        "\((value >> 24) & 0xFF).\((value >> 16) & 0xFF).\((value >> 8) & 0xFF).\(value & 0xFF)"
    }

    /// Parses a CIDR into (network address, prefix length).
    static func parseSubnet(_ text: String) -> (network: UInt32, prefix: Int)? {
        let value = text.trimmingCharacters(in: .whitespacesAndNewlines)
        guard let slash = value.firstIndex(of: "/") else { return nil }
        let prefixText = String(value[value.index(after: slash)...])
        guard let prefix = Int(prefixText), (8...30).contains(prefix) else { return nil }
        guard let base = parseIPv4(String(value[..<slash])) else { return nil }
        let shift = UInt32(32 - prefix)
        let network = (base >> shift) << shift
        guard network == base else { return nil }
        return (network, prefix)
    }

    static func isIPv4(_ text: String, inSubnet subnet: String) -> Bool {
        guard let (network, prefix) = parseSubnet(subnet), let ip = parseIPv4(text) else { return false }
        let shift = UInt32(32 - prefix)
        return (ip >> shift) == (network >> shift)
    }

    /// Host-order netmask for a prefix length.
    static func subnetMask(_ prefix: Int) -> UInt32 {
        prefix <= 0 ? 0 : ~UInt32(0) << UInt32(32 - prefix)
    }

    // MARK: - Stable virtual IPv4

    /// Deterministic host octet for a machine identity inside the subnet's usable range:
    /// `base + (H mod (size - 2))`, matching the accepted design. Network/broadcast addresses are
    /// excluded, addresses already used by current peers are skipped forward (wrapping), and an
    /// explicit user override always wins.
    static func derivedVirtualIPv4(
        subnet: String,
        machineID: String,
        takenIPv4: Set<String> = [],
        override: String = ""
    ) -> String? {
        let trimmedOverride = override.trimmingCharacters(in: .whitespacesAndNewlines)
        if !trimmedOverride.isEmpty, let overridden = parseIPv4(trimmedOverride) {
            return formatIPv4(overridden)
        }
        guard let (network, prefix) = parseSubnet(subnet) else { return nil }
        let hostCount = (UInt64(1) << UInt64(32 - prefix)) - 2
        guard hostCount > 0 else { return nil }
        let base = UInt64(network)
        var index = stableHash(machineID) % hostCount
        for _ in 0..<hostCount {
            let candidate = UInt32(truncatingIfNeeded: base &+ 1 &+ index)
            let text = formatIPv4(candidate)
            if !takenIPv4.contains(text) { return text }
            index = (index + 1) % hostCount
        }
        return nil
    }

    /// Deterministic 64-bit digest of a machine identity (FNV-1a over SHA-256 bytes).
    static func stableHash(_ text: String) -> UInt64 {
        let digest = SHA256.hash(data: Data(text.utf8))
        var hash: UInt64 = 0xcbf2_9ce4_8422_2325
        for byte in digest {
            hash ^= UInt64(byte)
            hash = hash &* 0x0000_0100_0000_01b3
        }
        return hash
    }

    /// `IOPlatformUUID` — stable across reboots, app updates and reinstalls.
    static func platformMachineID() -> String {
        let service = IOServiceGetMatchingService(kIOMainPortDefault, IOServiceMatching("IOPlatformExpertDevice"))
        defer { if service != IO_OBJECT_NULL { IOObjectRelease(service) } }
        guard service != IO_OBJECT_NULL,
              let value = IORegistryEntryCreateCFProperty(service, "IOPlatformUUID" as CFString, kCFAllocatorDefault, 0)?
                .takeRetainedValue() as? String,
              !value.isEmpty else {
            return ""
        }
        return value
    }

    /// The machine identity is constant for the process, so the IORegistry lookup runs once.
    static var machineID: String {
        if let override = ProcessInfo.processInfo.environment["TAILREMOTE_MACHINE_ID"], !override.isEmpty {
            return override
        }
        return cachedMachineID
    }

    private static let cachedMachineID: String = platformMachineID()

    // MARK: - easytier-core argv

    /// Argument vector for the supervised `easytier-core` child.
    ///
    /// Every flag exists in EasyTier 2.6.4 (verified in `easytier/src/core.rs`):
    /// `-w/--config-server` (core.rs:89), `--network-name` (core.rs:145), `--network-secret`
    /// (core.rs:152), `-p/--peers` (comma separated via `value_delimiter = ','`, core.rs:209),
    /// `-i/--ipv4` (core.rs:159), `--hostname` (core.rs:263), `-r/--rpc-portal` (core.rs:763),
    /// `--mtu` (core.rs:342). `-d/--daemon` (core.rs:136) is never passed: the root daemon
    /// supervises the child directly.
    func easyTierCoreArguments(
        networkSecret: String,
        machineID: String,
        takenIPv4: Set<String> = []
    ) -> [String] {
        var args: [String] = []
        // A value that begins with '-' would be read as the next flag by clap, so emit `flag=value`
        // for those. The root daemon's argv gate accepts both forms.
        func add(_ flag: String, _ value: String) {
            args.append(value.hasPrefix("-") ? "\(flag)=\(value)" : flag)
            if !value.hasPrefix("-") { args.append(value) }
        }
        // The network secret and the config-server URL (its token is part of the URL) are NEVER
        // argv: macOS shows the argv of every process to every local account, so they travel as
        // ET_NETWORK_SECRET / ET_CONFIG_SERVER environment values instead (`easytier-core --help`:
        // both flags read those env vars). See `easyTierCoreEnvironment`.
        // (In config-server mode the server pushes name/secret/peers/address; the node still needs
        // an explicit machine id and the rpc portal - see below.)
        if mode == .manual {
            add("--network-name", networkName)
            if !peers.isEmpty {
                add("-p", peers.joined(separator: ","))
            }
            if let ip = EasyTierConfig.derivedVirtualIPv4(subnet: subnet, machineID: machineID, takenIPv4: takenIPv4, override: virtualIPv4),
               let (_, prefix) = EasyTierConfig.parseSubnet(subnet) {
                // The mask keeps every peer address inside the subnet routed into the TUN interface.
                add("-i", "\(ip)/\(prefix)")
            }
            add("--hostname", effectiveHostname)
        }
        if mode == .configServer {
            // The web client identifies this node by a machine id. Left unspecified, easytier-core
            // resolves it from a $HOME state directory ("HOME is not set, cannot resolve machine id
            // state directory") - but the root launchd daemon's child has no HOME, so the config
            // server connection never starts. Pass the stable IOPlatformUUID-derived id explicitly.
            add("--machine-id", machineID)
        }
        add("-r", String(EasyTierConfig.rpcPortalPort))
        if let mtu, (576...9000).contains(mtu) {
            add("--mtu", String(mtu))
        }
        return args
    }

    /// Environment for the supervised child: the secret-bearing parameters that must not appear in
    /// argv. 2.6.4 reads ET_CONFIG_SERVER (core.rs `-w`) and ET_NETWORK_SECRET (core.rs
    /// `--network-secret`), so nothing is lost by keeping them out of the command line.
    func easyTierCoreEnvironment(networkSecret: String) -> [String: String] {
        var env: [String: String] = [:]
        if mode == .configServer {
            if !configServerURL.isEmpty { env["ET_CONFIG_SERVER"] = configServerURL }
        } else if !networkSecret.isEmpty {
            env["ET_NETWORK_SECRET"] = networkSecret
        }
        return env
    }

    var effectiveHostname: String {
        let value = hostname.trimmingCharacters(in: .whitespacesAndNewlines)
        return value.isEmpty ? EasyTierConfig.operatorDefaultHostname() : value
    }

    /// Stable fingerprint of the child's argv *and* environment so any config change forces a
    /// restart. The config-server URL and the network secret ride in the environment (never argv),
    /// so hashing argv alone would let a token/secret change slip through and leave the node running
    /// with the stale server or secret.
    func fingerprint(networkSecret: String, machineID: String) -> String {
        let argv = easyTierCoreArguments(networkSecret: networkSecret, machineID: machineID)
            .joined(separator: "\u{1}")
        let environment = easyTierCoreEnvironment(networkSecret: networkSecret)
            .sorted { $0.key < $1.key }
            .map { "\($0.key)=\($0.value)" }
            .joined(separator: "\u{1}")
        return String(EasyTierConfig.stableHash(argv + "\u{2}" + environment), radix: 16)
    }

    // MARK: - Redaction

    /// Snapshot safe for `/api/status`, logs and `tailremote status`: the network name is masked and
    /// the network secret / config-server token never appear.
    func redactedSnapshot(running: Bool, effectiveIPv4: String?, peers onlinePeers: [[String: Any]]) -> [String: Any] {
        var payload: [String: Any] = [
            "enabled": enabled,
            "mode": mode.rawValue,
            "running": running,
            "networkName": EasyTierConfig.masked(networkName),
            "subnet": subnet,
            "hostname": effectiveHostname,
            "peers": onlinePeers
        ]
        payload["configServerHost"] = mode == .configServer
            ? EasyTierConfig.configServerEndpoint(configServerURL)
            : ""
        if mode == .configServer {
            payload["hasConfigServerToken"] = !EasyTierConfig.configServerToken(configServerURL).isEmpty
        } else {
            payload["assignedIPv4"] = effectiveIPv4 ?? ""
        }
        if let mtu { payload["mtu"] = mtu }
        return payload
    }

    /// Mask for secrets and identifiers that must never reach logs, `/api/status` or the CLI.
    static func masked(_ value: String) -> String {
        let trimmed = value.trimmingCharacters(in: .whitespacesAndNewlines)
        if trimmed.isEmpty { return "" }
        if trimmed.count <= 2 { return String(repeating: "•", count: trimmed.count) }
        return "\(trimmed.prefix(1))\(String(repeating: "•", count: min(8, trimmed.count - 1)))"
    }
}

// MARK: - File-backed secret store

/// Stores the EasyTier secrets (the manual network secret and the config-server token) in a 0600
/// file next to `local.key` and `settings.json`.
///
/// These used to live in the macOS Keychain, but a keychain item's default access control is tied
/// to the signature of the app that created it: every ad-hoc re-sign (each local rebuild)
/// invalidated that, the read came back empty, and the next settings save then *cleared* the stored
/// secret - so the config-server token kept vanishing and `easytier-core` failed with "empty
/// token". A user-owned 0600 file has the same privacy posture as `local.key` and survives
/// re-signing. EasyTier itself is new in this release, so there are no keychain items to migrate.
enum EasyTierSecretStore {
    static let networkSecretAccount = "networkSecret"
    static let configServerTokenAccount = "configServerToken"

    /// The secrets file that sits beside a given settings.json, so a non-default settings file (a
    /// test fixture, a second profile) keeps its secrets with it instead of touching the installed
    /// app's.
    static func storeURL(for settingsURL: URL) -> URL {
        settingsURL.deletingLastPathComponent().appendingPathComponent("easytier.secrets")
    }

    private static func readStore(at url: URL) -> [String: String] {
        guard let data = try? Data(contentsOf: url),
              let object = (try? JSONSerialization.jsonObject(with: data)) as? [String: Any] else {
            return [:]
        }
        var result: [String: String] = [:]
        for (key, value) in object {
            if let string = value as? String, !string.isEmpty { result[key] = string }
        }
        return result
    }

    private static func writeStore(_ store: [String: String], at url: URL) -> Bool {
        do {
            let data = try JSONSerialization.data(withJSONObject: store,
                                                  options: [.prettyPrinted, .sortedKeys])
            try data.write(to: url, options: [.atomic])
            try FileManager.default.setAttributes([.posixPermissions: 0o600], ofItemAtPath: url.path)
            return true
        } catch {
            NSLog("TailRemote: could not write the EasyTier secrets store: %@", error.localizedDescription)
            return false
        }
    }

    static func read(account: String, from settingsURL: URL = SettingsStore.defaultURL) -> String? {
        readStore(at: storeURL(for: settingsURL))[account]
    }

    @discardableResult
    static func write(_ value: String, account: String,
                      settingsURL: URL = SettingsStore.defaultURL) -> Bool {
        let url = storeURL(for: settingsURL)
        var store = readStore(at: url)
        let trimmed = value.trimmingCharacters(in: .whitespacesAndNewlines)
        if trimmed.isEmpty {
            store.removeValue(forKey: account)
        } else {
            store[account] = trimmed
        }
        return writeStore(store, at: url)
    }

    static func clear(account: String, settingsURL: URL = SettingsStore.defaultURL) {
        _ = write("", account: account, settingsURL: settingsURL)
    }

    static var networkSecret: String? { read(account: networkSecretAccount) }
    static var configServerToken: String? { read(account: configServerTokenAccount) }
}

// MARK: - settings.json persistence (non-secret fields only)

enum EasyTierSettingsStore {
    static func load(from url: URL = SettingsStore.defaultURL) -> EasyTierConfig {
        let root = SettingsStore.readDictionary(from: url)
        var config = EasyTierConfig()
        if let section = root["easytier"] as? [String: Any],
           let data = try? JSONSerialization.data(withJSONObject: section) {
            config = (try? JSONDecoder().decode(EasyTierConfig.self, from: data)) ?? EasyTierConfig()
        } else if let legacy = root["easytierEnabled"] as? Bool {
            // Earlier previews stored only an on/off flag.
            config.enabled = legacy
        }
        if config.subnet.isEmpty { config.subnet = EasyTierConfig.defaultSubnet }
        // A hand-edited settings.json gets the same peer normalization the UI/CLI applies, so the
        // argv handed to the root daemon is always scheme-qualified.
        config.peers = EasyTierConfig.normalizedPeers(config.peers)
        // Secrets live beside their settings.json: re-attach them from *this* file's store. The
        // decoder filled networkSecret/configServerURL from the installed app's default store, which
        // is wrong for a non-default settings file.
        config.networkSecret = EasyTierSecretStore.read(
            account: EasyTierSecretStore.networkSecretAccount, from: url) ?? ""
        let endpoint = EasyTierConfig.configServerEndpoint(config.configServerURL)
        if !endpoint.isEmpty {
            let token = EasyTierSecretStore.read(
                account: EasyTierSecretStore.configServerTokenAccount, from: url) ?? ""
            config.configServerURL = EasyTierConfig.rebuildConfigServerURL(endpoint: endpoint, token: token)
        }
        return config
    }

    static func save(_ config: EasyTierConfig, to url: URL = SettingsStore.defaultURL) throws {
        EasyTierSecretStore.write(config.networkSecret, account: EasyTierSecretStore.networkSecretAccount,
                                  settingsURL: url)
        EasyTierSecretStore.write(
            EasyTierConfig.configServerToken(config.configServerURL),
            account: EasyTierSecretStore.configServerTokenAccount,
            settingsURL: url
        )
        let data = try JSONEncoder().encode(config)
        guard let object = try? JSONSerialization.jsonObject(with: data) as? [String: Any] else {
            throw EasyTierValidationError("Could not store EasyTier settings.")
        }
        try SettingsStore.update(at: url) { root in
            root["easytier"] = object
            root.removeValue(forKey: "easytierEnabled")
        }
    }
}
