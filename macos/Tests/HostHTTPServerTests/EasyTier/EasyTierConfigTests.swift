import Darwin
import Foundation
import XCTest
@testable import TailRemote

/// Settings model: config-server URL grammar, node normalization, and the stable virtual-IPv4
/// derivation (including the collision skip) that keeps a host's overlay address predictable.
final class EasyTierConfigTests: XCTestCase {

    // MARK: - Config server URL grammar

    func testValidConfigServerURLs() {
        for url in [
            "udp://10.0.0.5:22020/secret-token",
            "tcp://config.example.com:22020/tok%20en",
            "ws://127.0.0.1:22020/abc",
            "wss://et.example.com:443/abc",
            "udp://et.example.com:22020"
        ] {
            XCTAssertNil(EasyTierConfig.validateConfigServerURL(url), "expected \(url) to be accepted")
        }
    }

    func testBareUsernameAndMalformedConfigServerURLsAreRejected() {
        // easytier-core would expand a bare name to the official shared server; TailRemote does not.
        XCTAssertNotNil(EasyTierConfig.validateConfigServerURL("alice"))
        XCTAssertNotNil(EasyTierConfig.validateConfigServerURL(""))
        XCTAssertNotNil(EasyTierConfig.validateConfigServerURL("http://10.0.0.5:22020/tok"))
        XCTAssertNotNil(EasyTierConfig.validateConfigServerURL("udp://10.0.0.5"))
        XCTAssertNotNil(EasyTierConfig.validateConfigServerURL("udp://10.0.0.5:0/tok"))
        XCTAssertNotNil(EasyTierConfig.validateConfigServerURL("smb://host:22020/tok"))
        XCTAssertNotNil(EasyTierConfig.validateConfigServerURL("udp://10.0.0.5:22020/one/two"))
        XCTAssertNotNil(EasyTierConfig.validateConfigServerURL("udp://10.0.0.5:22020/%20"))
    }

    func testConfigServerTokenAndEndpointSplit() {
        let url = "udp://et.example.com:22020/s3cr3t"
        XCTAssertEqual(EasyTierConfig.configServerToken(url), "s3cr3t")
        XCTAssertEqual(EasyTierConfig.configServerEndpoint(url), "udp://et.example.com:22020")
        XCTAssertEqual(EasyTierConfig.rebuildConfigServerURL(endpoint: "udp://et.example.com:22020", token: "s3cr3t"), url)
        XCTAssertTrue(EasyTierConfig.masked("s3cr3t").contains("•"))
        XCTAssertFalse(EasyTierConfig.masked("s3cr3t").contains("3cr3t"))
    }

    // MARK: - Node normalization

    func testPeerNormalization() {
        XCTAssertEqual(EasyTierConfig.normalizePeer("10.0.0.9:11010"), "tcp://10.0.0.9:11010")
        XCTAssertEqual(EasyTierConfig.normalizePeer(" tcp://host.example:11010 "), "tcp://host.example:11010")
        XCTAssertEqual(EasyTierConfig.normalizePeer("udp://10.0.0.9:11010"), "udp://10.0.0.9:11010")
        XCTAssertEqual(EasyTierConfig.normalizePeer("ws://10.0.0.9:11010"), "ws://10.0.0.9:11010")
        XCTAssertEqual(EasyTierConfig.normalizePeer("WSS://10.0.0.9:11010"), "wss://10.0.0.9:11010")
        XCTAssertNil(EasyTierConfig.normalizePeer("http://10.0.0.9:11010"))
        XCTAssertNil(EasyTierConfig.normalizePeer("10.0.0.9"))
        XCTAssertNil(EasyTierConfig.normalizePeer("10.0.0.9:0"))
        XCTAssertNil(EasyTierConfig.normalizePeer("10.0.0.9:notaport"))
        XCTAssertNil(EasyTierConfig.normalizePeer(""))

        XCTAssertEqual(
            EasyTierConfig.normalizedPeers(["10.0.0.9:11010", "tcp://10.0.0.9:11010", "udp://10.0.0.8:11010", "bad"]),
            ["tcp://10.0.0.9:11010", "udp://10.0.0.8:11010"]
        )
    }

    // MARK: - Stable virtual IPv4

    private let subnet = EasyTierConfig.defaultSubnet

    func testDerivedAddressIsDeterministicAndInsideSubnet() {
        let first = EasyTierConfig.derivedVirtualIPv4(subnet: subnet, machineID: "CF0B1E20-AAAA-BBBB-CCCC-000000000001")
        let second = EasyTierConfig.derivedVirtualIPv4(subnet: subnet, machineID: "CF0B1E20-AAAA-BBBB-CCCC-000000000001")
        XCTAssertEqual(first, second)
        guard let first else { return XCTFail("expected a derived address") }
        XCTAssertTrue(EasyTierConfig.isIPv4(first, inSubnet: subnet))
        XCTAssertFalse(first.hasSuffix(".0"), "network address must stay unused")
        XCTAssertFalse(first.hasSuffix(".255"), "broadcast address must stay unused")
    }

    func testDerivedAddressSkipsAddressesTakenByPeers() {
        let machineID = "CF0B1E20-AAAA-BBBB-CCCC-000000000002"
        let base = EasyTierConfig.derivedVirtualIPv4(subnet: subnet, machineID: machineID)
        let taken = EasyTierConfig.derivedVirtualIPv4(subnet: subnet, machineID: machineID, takenIPv4: [base ?? ""])
        XCTAssertNotNil(taken)
        XCTAssertNotEqual(taken, base, "a peer already holding the address must be skipped")
        XCTAssertTrue(EasyTierConfig.isIPv4(taken ?? "", inSubnet: subnet))

        // Taking the whole subnet leaves nothing.
        var all: Set<String> = []
        for host in 1...254 { all.insert("10.126.126.\(host)") }
        XCTAssertNil(EasyTierConfig.derivedVirtualIPv4(subnet: subnet, machineID: machineID, takenIPv4: all))
    }

    func testUserOverrideWins() {
        let overridden = EasyTierConfig.derivedVirtualIPv4(
            subnet: subnet,
            machineID: "any",
            takenIPv4: ["192.168.9.9"],
            override: "192.168.9.9"
        )
        XCTAssertEqual(overridden, "192.168.9.9")
        // A non-address override is ignored and the deterministic value is used.
        XCTAssertEqual(
            EasyTierConfig.derivedVirtualIPv4(subnet: subnet, machineID: "any", override: "not-an-ip"),
            EasyTierConfig.derivedVirtualIPv4(subnet: subnet, machineID: "any")
        )
    }

    func testSubnetParsingMasksAndIPv4Formatting() {
        let parsed = EasyTierConfig.parseSubnet("10.126.126.0/24")
        XCTAssertEqual(parsed?.network, 0x0A7E7E00)
        XCTAssertEqual(parsed?.prefix, 24)
        XCTAssertNil(EasyTierConfig.parseSubnet("10.126.126.5/24"))
        XCTAssertNil(EasyTierConfig.parseSubnet("10.126.126.0"))
        XCTAssertNil(EasyTierConfig.parseSubnet("10.126.126.0/33"))
        XCTAssertEqual(EasyTierConfig.formatIPv4(0x0A7E7E00), "10.126.126.0")
        XCTAssertTrue(EasyTierConfig.isIPv4("10.126.126.7", inSubnet: subnet))
        XCTAssertFalse(EasyTierConfig.isIPv4("10.126.127.7", inSubnet: subnet))
    }

    // MARK: - easytier-core argv

    func testManualModeArgumentsMatchVerifiedFlagSet() throws {
        var config = EasyTierConfig()
        config.mode = .manual
        config.networkName = "office"
        config.networkSecret = "shh"
        config.peers = ["10.0.0.9:11010", "udp://10.0.0.8:22020"]
        config.hostname = "studio-mac"
        config.mtu = 1400
        try config.normalizeAndValidate()

        let args = config.easyTierCoreArguments(networkSecret: "shh", machineID: "machine-1")
        XCTAssertEqual(args.first, "--network-name")
        XCTAssertEqual(args[1], "office")
        // The secret must never reach argv: every local account can read another user's command
        // line on macOS. It travels as ET_NETWORK_SECRET instead.
        XCTAssertFalse(args.contains("shh"), "network secret must not appear in argv")
        XCTAssertFalse(args.contains("--network-secret"))
        XCTAssertFalse(args.contains { $0.hasPrefix("--network-secret=") })
        XCTAssertEqual(config.easyTierCoreEnvironment(networkSecret: "shh"), ["ET_NETWORK_SECRET": "shh"])
        XCTAssertEqual(args[args.firstIndex(of: "-p")! + 1], "tcp://10.0.0.9:11010,udp://10.0.0.8:22020")
        let ip = args[args.firstIndex(of: "-i")! + 1]
        XCTAssertTrue(ip.hasPrefix("10.126.126.") && ip.hasSuffix("/24"), "subnet mask keeps peer routes in the TUN")
        XCTAssertEqual(args[args.firstIndex(of: "--hostname")! + 1], "studio-mac")
        XCTAssertEqual(args[args.firstIndex(of: "-r")! + 1], "15888")
        XCTAssertEqual(args[args.firstIndex(of: "--mtu")! + 1], "1400")
        XCTAssertFalse(args.contains("-d"), "the root daemon supervises the child, never easytier-core -d")
        XCTAssertFalse(args.contains("--daemon"))
        XCTAssertFalse(args.contains("--subnet"), "EasyTier has no --subnet flag")
    }

    func testConfigServerModeArgumentsDelegateNetworkToTheServer() throws {
        var config = EasyTierConfig()
        config.mode = .configServer
        config.configServerURL = "udp://et.example.com:22020/token123"
        try config.normalizeAndValidate()

        let args = config.easyTierCoreArguments(networkSecret: "unused", machineID: "machine-1")
        // Config-server mode: the server pushes name/secret/peers/address, and the URL (token inside)
        // is passed as ET_CONFIG_SERVER, never as argv. The node still gets an explicit --machine-id:
        // without it the web client tries to resolve a $HOME state directory that does not exist for
        // the root launchd daemon and never connects to the config server.
        XCTAssertEqual(args, ["--machine-id", "machine-1", "-r", "15888"])
        XCTAssertTrue(args.contains("--machine-id"), "the web client needs an explicit machine id")
        XCTAssertFalse(args.contains("-w"))
        XCTAssertFalse(args.contains("--network-name"), "the server pushes the network name")
        XCTAssertEqual(config.easyTierCoreEnvironment(networkSecret: "unused"),
                       ["ET_CONFIG_SERVER": "udp://et.example.com:22020/token123"])
    }

    func testManualModeDoesNotPassMachineId() throws {
        var config = EasyTierConfig()
        config.mode = .manual
        config.networkName = "office"
        config.subnet = "10.126.126.0/24"
        try config.normalizeAndValidate()
        let args = config.easyTierCoreArguments(networkSecret: "shh", machineID: "machine-1")
        // Manual mode has no web client, so no machine id is needed (and none should leak in).
        XCTAssertFalse(args.contains("--machine-id"), "\(args)")
    }

    func testFingerprintChangesOnlyWithArgv() {
        var config = EasyTierConfig()
        config.networkName = "office"
        config.peers = ["10.0.0.9:11010"]
        let before = config.fingerprint(networkSecret: "s", machineID: "m")
        config.peers = ["10.0.0.9:11011"]
        XCTAssertNotEqual(before, config.fingerprint(networkSecret: "s", machineID: "m"))
        XCTAssertEqual(before, EasyTierConfig(peers: ["10.0.0.9:11010"], networkName: "office")
            .fingerprint(networkSecret: "s", machineID: "m"))
    }

    func testFingerprintChangesWithConfigServerToken() {
        // The config-server URL (token included) rides in ET_CONFIG_SERVER, not argv. Changing it
        // must still change the fingerprint, otherwise the daemon reuses the stale node and the
        // machine never joins the new network.
        var config = EasyTierConfig()
        config.mode = .configServer
        config.configServerURL = "tcp://et.example.com:8002/user"
        let userFingerprint = config.fingerprint(networkSecret: "", machineID: "m")
        config.configServerURL = "tcp://et.example.com:8002/test"
        XCTAssertNotEqual(userFingerprint, config.fingerprint(networkSecret: "", machineID: "m"),
                          "a token change must restart the node onto the new network")
        config.configServerURL = "tcp://et.example.com:8002/user"
        XCTAssertEqual(userFingerprint, config.fingerprint(networkSecret: "", machineID: "m"),
                       "the same config must reproduce the same fingerprint")
    }

    func testFingerprintChangesWithNetworkSecret() {
        var config = EasyTierConfig()
        config.mode = .manual
        config.networkName = "office"
        let first = config.fingerprint(networkSecret: "alpha", machineID: "m")
        XCTAssertNotEqual(first, config.fingerprint(networkSecret: "beta", machineID: "m"),
                          "the secret rides in ET_NETWORK_SECRET; changing it must restart the node")
    }

    // MARK: - Validation & persistence

    func testNormalizeAndValidateRejectsIncompleteManualConfig() {
        var empty = EasyTierConfig()
        empty.mode = .manual
        XCTAssertThrowsError(try empty.normalizeAndValidate()) { error in
            XCTAssertTrue(error.localizedDescription.contains("network name"))
        }

        var badSubnet = EasyTierConfig()
        badSubnet.networkName = "office"
        badSubnet.subnet = "10.126.126.7/24"
        XCTAssertThrowsError(try badSubnet.normalizeAndValidate()) { error in
            XCTAssertTrue(error.localizedDescription.contains("Invalid subnet"))
        }

        var badIP = EasyTierConfig()
        badIP.networkName = "office"
        badIP.virtualIPv4 = "10.126.126.300"
        XCTAssertThrowsError(try badIP.normalizeAndValidate()) { error in
            XCTAssertTrue(error.localizedDescription.contains("Invalid virtual IPv4"))
        }

        var badMTU = EasyTierConfig()
        badMTU.networkName = "office"
        badMTU.mtu = 64
        XCTAssertThrowsError(try badMTU.normalizeAndValidate()) { error in
            XCTAssertTrue(error.localizedDescription.contains("MTU"))
        }
    }

    func testCodableNeverCarriesSecrets() throws {
        var config = EasyTierConfig()
        config.enabled = true
        config.mode = .configServer
        config.configServerURL = "udp://et.example.com:22020/supersecret"
        config.networkName = "office"
        config.networkSecret = "network-secret-value"
        config.peers = ["10.0.0.9:11010"]
        config.mtu = 1380

        let data = try JSONEncoder().encode(config)
        let json = String(decoding: data, as: UTF8.self)
        XCTAssertFalse(json.contains("network-secret-value"))
        XCTAssertFalse(json.contains("supersecret"))
        XCTAssertTrue(json.contains("\"configServerEndpoint\":\"udp:\\/\\/et.example.com:22020\"")
            || json.contains("et.example.com:22020"))

        let decoded = try JSONDecoder().decode(EasyTierConfig.self, from: data)
        XCTAssertEqual(decoded.mode, .configServer)
        XCTAssertEqual(decoded.networkName, "office")
        XCTAssertEqual(decoded.mtu, 1380)
        // The token is not round-tripped through JSON; it lives in the 0600 secrets file.
        XCTAssertEqual(decoded.networkSecret, "")
        XCTAssertEqual(EasyTierConfig.configServerEndpoint(decoded.configServerURL), "udp://et.example.com:22020")
    }

    func testSettingsRoundTripKeepsSecretOutOfSettingsJSON() throws {
        let url = FileManager.default.temporaryDirectory
            .appendingPathComponent("tailremote-easytier-settings-\(UUID().uuidString)")
        defer {
            try? FileManager.default.removeItem(at: url)
            // Hermetic: clear the secrets beside the temp settings file, not the installed app's,
            // so running the suite never wipes the live config-server token.
            EasyTierSecretStore.clear(account: EasyTierSecretStore.networkSecretAccount, settingsURL: url)
            EasyTierSecretStore.clear(account: EasyTierSecretStore.configServerTokenAccount, settingsURL: url)
        }

        var config = EasyTierConfig()
        config.enabled = true
        config.mode = .manual
        config.networkName = "office"
        config.networkSecret = "persisted-secret"
        config.peers = ["10.0.0.9:11010"]
        try EasyTierSettingsStore.save(config, to: url)

        let written = try String(contentsOf: url, encoding: .utf8)
        XCTAssertFalse(written.contains("persisted-secret"), "settings.json must not carry the network secret")
        XCTAssertTrue(written.contains("\"office\""))

        let loaded = EasyTierSettingsStore.load(from: url)
        XCTAssertEqual(loaded.enabled, true)
        XCTAssertEqual(loaded.networkName, "office")
        XCTAssertEqual(loaded.peers, ["tcp://10.0.0.9:11010"])
        XCTAssertEqual(loaded.subnet, EasyTierConfig.defaultSubnet)
    }

    func testRedactedSnapshotMasksSecrets() {
        var config = EasyTierConfig()
        config.enabled = true
        config.mode = .manual
        config.networkName = "office-network"
        config.networkSecret = "topsecret"
        config.configServerURL = "udp://et.example.com:22020/tokenvalue"
        let payload = config.redactedSnapshot(running: true, effectiveIPv4: "10.126.126.21", peers: [])
        let serialized = (try? JSONSerialization.data(withJSONObject: payload)).flatMap { String(decoding: $0, as: UTF8.self) } ?? ""
        XCTAssertFalse(serialized.contains("topsecret"))
        XCTAssertFalse(serialized.contains("tokenvalue"))
        XCTAssertEqual(payload["assignedIPv4"] as? String, "10.126.126.21")
        XCTAssertTrue((payload["networkName"] as? String)?.contains("•") == true)
    }

    func testOverlayCIDRsCoverSubnetAndEveryPeerHost() {
        let access = EasyTierAccess(
            hostname: "mac",
            url: URL(string: "http://10.126.126.21:7443")!,
            addresses: ["10.126.126.21"],
            peers: [
                EasyTierAccess.Peer(id: 1, hostname: "a", ipv4: "10.126.126.7", ipv6: nil, cost: 1, online: true,
                                    latMs: nil, lossRate: nil, tunnelProto: nil, natType: nil, version: "", proxyCIDRs: [], nextHopHostname: nil),
                EasyTierAccess.Peer(id: 2, hostname: "b", ipv4: "10.126.126.8", ipv6: "et6::8", cost: 2, online: true,
                                    latMs: nil, lossRate: nil, tunnelProto: nil, natType: nil, version: "", proxyCIDRs: [], nextHopHostname: "relay-host")
            ],
            subnet: EasyTierConfig.defaultSubnet
        )
        let cidrs = access.overlayCIDRs
        XCTAssertTrue(cidrs.contains("10.126.126.0/24"))
        XCTAssertTrue(cidrs.contains("10.126.126.7/32"))
        XCTAssertTrue(cidrs.contains("10.126.126.8/32"))
        XCTAssertTrue(cidrs.contains("et6::8/128"))
        XCTAssertTrue(cidrs.contains("10.126.126.21/32"))
        XCTAssertEqual(Set(cidrs).count, cidrs.count, "allowlist must not repeat entries")
    }

    // MARK: - ShareTab migration (legacy stored value)

    @MainActor
    func testLegacyShareTabValueMapsToEasyTierOnce() {
        XCTAssertEqual(HubViewModel.shareTab(fromStoredValue: "tailscale"), .easytier)
        XCTAssertEqual(HubViewModel.shareTab(fromStoredValue: "easytier"), .easytier)
        XCTAssertEqual(HubViewModel.shareTab(fromStoredValue: "direct"), .direct)
        XCTAssertEqual(HubViewModel.shareTab(fromStoredValue: nil), .easytier)

        let suiteName = "TailRemoteShareTab-\(UUID().uuidString)"
        guard let defaults = UserDefaults(suiteName: suiteName) else { return XCTFail("no UserDefaults suite") }
        defer { defaults.removePersistentDomain(forName: suiteName) }
        defaults.set("tailscale", forKey: HubViewModel.shareTabKey)
        XCTAssertEqual(HubViewModel.loadedShareTab(defaults: defaults), .easytier)
        XCTAssertEqual(defaults.string(forKey: HubViewModel.shareTabKey), "easytier")
        XCTAssertTrue(defaults.bool(forKey: HubViewModel.migratedShareTabKey))
    }
}
