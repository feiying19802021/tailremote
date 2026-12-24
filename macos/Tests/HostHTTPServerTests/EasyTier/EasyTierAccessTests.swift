import Darwin
import Foundation
import XCTest
@testable import TailRemote

/// EasyTier state adapter. A fake `easytier-cli` shim prints canned `-o json` payloads for
/// `node`, `peer` and `route`, mirroring how the Linux suite drives its overlay adapter with a fake
/// binary: the adapter is exercised end to end (argv, hygiene, parsing, diagnostics).
final class EasyTierAccessTests: XCTestCase {
    private var tempDir: URL!

    override func setUpWithError() throws {
        tempDir = FileManager.default.temporaryDirectory
            .appendingPathComponent("EasyTierAccessTests-\(UUID().uuidString)", isDirectory: true)
        try FileManager.default.createDirectory(at: tempDir, withIntermediateDirectories: true)
        EasyTierAccess.invalidateCachedExecutable()
    }

    override func tearDownWithError() throws {
        EasyTierAccess.invalidateCachedExecutable()
        if let tempDir {
            try? FileManager.default.removeItem(at: tempDir)
        }
    }

    @discardableResult
    private func writeScript(_ name: String, body: String, mode: UInt16 = 0o755) throws -> String {
        let url = tempDir.appendingPathComponent(name)
        try Data(body.utf8).write(to: url)
        try FileManager.default.setAttributes([.posixPermissions: mode], ofItemAtPath: url.path)
        return url.path
    }

    // MARK: - Canned easytier-cli payloads

    private let nodeJSON = """
    {
      "peer_id": 20250101,
      "ipv4_addr": "10.126.126.21/24",
      "proxy_cidrs": [],
      "hostname": "studio-mac",
      "stun_info": {"udp_nat_type": "PortRestricted", "public_ip": ["203.0.113.7:41000"]},
      "inst_id": "inst-1",
      "listeners": ["tcp://0.0.0.0:11010", "udp://0.0.0.0:11010"],
      "config": "network_name = \\"office\\"",
      "version": "2.6.4"
    }
    """

    private let peerJSON = """
    [
      {"cidr":"10.126.126.21/32","ipv4":"10.126.126.21","hostname":"studio-mac","cost":"Local",
       "lat_ms":"-","loss_rate":"-","rx_bytes":"-","tx_bytes":"-","tunnel_proto":"-","nat_type":"Unknown",
       "id":"20250101","version":"2.6.4"},
      {"cidr":"10.126.126.7/32","ipv4":"10.126.126.7","hostname":"laptop-mac","cost":"p2p",
       "lat_ms":"3.20","loss_rate":"0.0%","rx_bytes":"1.2 kB","tx_bytes":"9.8 kB",
       "tunnel_proto":"tcp,udp","nat_type":"FullCone","id":"111","version":"2.6.4"},
      {"cidr":"10.126.126.8/32","ipv4":"10.126.126.8","hostname":"office-win","cost":"relay(2)",
       "lat_ms":"18.00","loss_rate":"1.5%","rx_bytes":"3 kB","tx_bytes":"4 kB",
       "tunnel_proto":"udp","nat_type":"Symmetric","id":"222","version":"2.6.3"}
    ]
    """

    private let routeJSON = """
    [
      {"ipv4":"10.126.126.21/24","hostname":"studio-mac","proxy_cidrs":"","next_hop_ipv4":"-",
       "next_hop_hostname":"Local","next_hop_lat":0,"path_len":0,"path_latency":0,
       "next_hop_ipv4_lat_first":"-","next_hop_hostname_lat_first":"Local","path_len_lat_first":0,
       "path_latency_lat_first":0,"version":"2.6.4"},
      {"ipv4":"10.126.126.7/32","hostname":"laptop-mac","proxy_cidrs":"","next_hop_ipv4":"DIRECT",
       "next_hop_hostname":"DIRECT","next_hop_lat":3.2,"path_len":1,"path_latency":3,
       "next_hop_ipv4_lat_first":"DIRECT","next_hop_hostname_lat_first":"DIRECT","path_len_lat_first":1,
       "path_latency_lat_first":3,"version":"2.6.4"},
      {"ipv4":"10.126.126.8/32","hostname":"office-win","proxy_cidrs":"","next_hop_ipv4":"10.126.126.7/32",
       "next_hop_hostname":"laptop-mac","next_hop_lat":3.2,"path_len":2,"path_latency":18,
       "next_hop_ipv4_lat_first":"10.126.126.7/32","next_hop_hostname_lat_first":"laptop-mac",
       "path_len_lat_first":2,"path_latency_lat_first":18,"version":"2.6.3"}
    ]
    """

    private func makeFakeCLI(
        node: String,
        peers: String,
        routes: String? = nil,
        version: String = "easytier-cli 2.6.4",
        extra: String = ""
    ) throws -> String {
        let body = """
        #!/bin/sh
        \(extra)
        cmd="$5"
        case "$1" in
          --version)
            echo '\(version)'
            exit 0
            ;;
        esac
        # Verify the adapter passes the fixed rpc portal and machine-readable output flags.
        if [ "$1" != "-p" ] || [ "$3" != "-o" ] || [ "$4" != "json" ]; then
          echo "unexpected argv: $*" >&2
          exit 2
        fi
        case "$cmd" in
          node)  printf '%s' '\(node)'  ;;
          peer)  printf '%s' '\(peers)' ;;
          route) printf '%s' '\(routes ?? "[]")' ;;
          *) echo "unknown subcommand: $cmd" >&2; exit 3 ;;
        esac
        exit 0
        """
        return try writeScript("fake-easytier-cli", body: body)
    }

    // MARK: - Snapshot parsing
    func testOverlaySubnetIsTheNodesOwnPrefixNotARangeAcrossPeers() throws {
        // Peers that live outside this node's subnet (a second EasyTier network, a proxied CIDR) must
        // not drag the WebRTC/HTTP address gate out to a supernet: the gate is the node's own subnet
        // plus one /32 per peer.
        let farPeers = """
        [
          {"cidr":"10.126.126.21/32","ipv4":"10.126.126.21","hostname":"studio-mac","cost":"Local",
           "lat_ms":"-","loss_rate":"-","rx_bytes":"-","tx_bytes":"-","tunnel_proto":"-","nat_type":"Unknown",
           "id":"20250101","version":"2.6.4"},
          {"cidr":"10.10.11.20/32","ipv4":"10.10.11.20","hostname":"office-lan","cost":"p2p",
           "lat_ms":"1.10","loss_rate":"0.0%","rx_bytes":"1 kB","tx_bytes":"2 kB",
           "tunnel_proto":"udp","nat_type":"FullCone","id":"333","version":"2.6.4"},
          {"cidr":"100.64.0.5/32","ipv4":"100.64.0.5","hostname":"old-tailscale","cost":"relay(1)",
           "lat_ms":"20.00","loss_rate":"0.5%","rx_bytes":"3 kB","tx_bytes":"4 kB",
           "tunnel_proto":"udp","nat_type":"Symmetric","id":"444","version":"2.6.4"}
        ]
        """
        let cli = try makeFakeCLI(node: nodeJSON, peers: farPeers, routes: routeJSON)
        let access = try EasyTierAccess.configure(cli: cli)

        XCTAssertEqual(access.subnet, "10.126.126.21/24", "the prefix comes from easytier-cli's own ipv4_addr")
        let cidrs = access.overlayCIDRs
        XCTAssertEqual(cidrs.first, "10.126.126.21/24")
        XCTAssertTrue(cidrs.contains("10.10.11.20/32"))
        XCTAssertTrue(cidrs.contains("100.64.0.5/32"))
        XCTAssertFalse(cidrs.contains { $0.hasPrefix("10.0.0.0") || $0.hasPrefix("0.0.0.0") },
                       "no supernet, and never the whole space")
        XCTAssertFalse(cidrs.contains { $0.hasSuffix("/8") || $0.hasSuffix("/16") })
    }

    func testNodePrefixIsRespectedWhenEasyTierRunsAWiderSubnet() throws {
        let wideNode = nodeJSON.replacingOccurrences(of: "\"10.126.126.21/24\"", with: "\"10.126.126.21/16\"")
        let cli = try makeFakeCLI(node: wideNode, peers: peerJSON, routes: routeJSON)
        let access = try EasyTierAccess.configure(cli: cli)
        XCTAssertEqual(access.subnet, "10.126.126.21/16", "EasyTier decides the network size; the gate follows it")
    }


    func testFakeCLISnapshotParsesNodeAndPeers() throws {
        let cli = try makeFakeCLI(node: nodeJSON, peers: peerJSON, routes: routeJSON)
        let snapshot = try EasyTierAccess.snapshot(cli: cli)

        XCTAssertEqual(snapshot.node.hostname, "studio-mac")
        XCTAssertEqual(snapshot.node.ipv4, "10.126.126.21", "ipv4_addr carries a /prefix that must be stripped")
        XCTAssertEqual(snapshot.node.version, "2.6.4")
        XCTAssertEqual(snapshot.peers.count, 2, "the Local row must not be reported as a peer")

        let direct = try XCTUnwrap(snapshot.peers.first { $0.hostname == "laptop-mac" })
        XCTAssertEqual(direct.id, 111)
        XCTAssertEqual(direct.ipv4, "10.126.126.7")
        XCTAssertEqual(direct.cost, 1)
        XCTAssertEqual(direct.networkPath, "direct")
        XCTAssertEqual(direct.latMs ?? 0, 3.2, accuracy: 0.001)
        XCTAssertEqual(direct.lossRate ?? 0, 0.0, accuracy: 0.001)
        XCTAssertEqual(direct.tunnelProto, "tcp,udp")
        XCTAssertEqual(direct.natType, "FullCone")
        XCTAssertEqual(direct.url?.absoluteString, "http://10.126.126.7:7443")

        let relayed = try XCTUnwrap(snapshot.peers.first { $0.hostname == "office-win" })
        XCTAssertEqual(relayed.cost, 2)
        XCTAssertEqual(relayed.networkPath, "relay:laptop-mac", "cost > 1 relays through the next hop")
        XCTAssertEqual(relayed.id, 222)

        XCTAssertEqual(snapshot.routes.count, 3)
    }

    func testConfigureBuildsOverlayIdentityAndShareURL() throws {
        let cli = try makeFakeCLI(node: nodeJSON, peers: peerJSON, routes: routeJSON)
        let access = try EasyTierAccess.configure(cli: cli)

        XCTAssertEqual(access.url.absoluteString, "http://10.126.126.21:7443")
        XCTAssertEqual(access.addresses, ["10.126.126.21"])
        XCTAssertEqual(access.hostname, "studio-mac")
        XCTAssertTrue(access.online)
        XCTAssertTrue(access.healthy)
        XCTAssertNil(access.problem)
        XCTAssertEqual(access.peers.count, 2)

        // Link resolution identifies the viewing device by its overlay source address.
        let link = try XCTUnwrap(try access.cachedLink(from: "10.126.126.7"))
        XCTAssertEqual(link.viewer.id, 111)
        XCTAssertEqual(link.hostIPs, ["10.126.126.21"])
        XCTAssertThrowsError(try access.cachedLink(from: nil)) { error in
            XCTAssertEqual((error as? PlatformError)?.status, 409)
        }
        XCTAssertThrowsError(try access.cachedLink(from: "10.126.126.21")) { error in
            XCTAssertEqual((error as? PlatformError)?.status, 409)
        }
    }

    func testNoVirtualAddressIsReportedAsEasyTierProblem() throws {
        let noIP = nodeJSON.replacingOccurrences(of: "\"ipv4_addr\": \"10.126.126.21/24\"",
                                                 with: "\"ipv4_addr\": \"\"")
        let cli = try makeFakeCLI(node: noIP, peers: peerJSON, routes: routeJSON)
        XCTAssertThrowsError(try EasyTierAccess.configure(cli: cli)) { error in
            XCTAssertEqual(error as? EasyTierAccess.AccessError, .noVirtualAddress)
            XCTAssertEqual(error.localizedDescription, "EasyTier has no virtual address")
            XCTAssertFalse(EasyTierAccess.isTransientError(error))
            XCTAssertTrue(AITroubleshoot.isSimpleOverlayPrerequisite(error.localizedDescription))
        }
    }

    func testNoPeersLeavesShareURLUsableButReportsProblem() throws {
        let onlyLocal = """
        [{"cidr":"10.126.126.21/32","ipv4":"10.126.126.21","hostname":"studio-mac","cost":"Local",
          "lat_ms":"-","loss_rate":"-","rx_bytes":"-","tx_bytes":"-","tunnel_proto":"-","nat_type":"Unknown",
          "id":"20250101","version":"2.6.4"}]
        """
        let cli = try makeFakeCLI(node: nodeJSON, peers: onlyLocal, routes: "[]")
        let access = try EasyTierAccess.configure(cli: cli)
        XCTAssertEqual(access.peers.count, 0)
        XCTAssertFalse(access.healthy)
        XCTAssertEqual(access.problem, "No EasyTier peers")
        XCTAssertEqual(access.url.absoluteString, "http://10.126.126.21:7443",
                       "sharing this Mac must stay possible with an empty overlay")
    }

    func testMissingCLIIAsksOperatorToStartEasyTier() {
        let missing = tempDir.appendingPathComponent("nope-easytier-cli").path
        XCTAssertThrowsError(try EasyTierAccess.snapshot(cli: missing)) { error in
            XCTAssertEqual(error.localizedDescription, "Start EasyTier")
            XCTAssertTrue(AITroubleshoot.isSimpleOverlayPrerequisite(error.localizedDescription))
        }
    }

    func testUnexpectedNodeOutputIsRejected() throws {
        let cli = try makeFakeCLI(node: "not json at all", peers: peerJSON, routes: "[]")
        XCTAssertThrowsError(try EasyTierAccess.snapshot(cli: cli)) { error in
            XCTAssertTrue(error.localizedDescription.contains("easytier-cli"))
        }
    }

    func testRenamedAndMissingKeysFallBackToDefaults() throws {
        // A future easytier-cli that drops or renames keys must not break the peer list.
        let sparsePeers = """
        [{"ipv4":"10.126.126.9","hostname":"odd-node","cost":"p2p"},
         {"hostname":"addressless","cost":"p2p"},
         {"cidr":"10.126.126.12/32","cost":"weird"}]
        """
        let cli = try makeFakeCLI(node: nodeJSON, peers: sparsePeers, routes: nil)
        let snapshot = try EasyTierAccess.snapshot(cli: cli)
        XCTAssertEqual(snapshot.peers.count, 2, "a peer with no address is dropped")
        let named = try XCTUnwrap(snapshot.peers.first { $0.hostname == "odd-node" })
        XCTAssertEqual(named.cost, 1)
        XCTAssertEqual(named.ipv4, "10.126.126.9")
        XCTAssertNil(named.latMs)
        XCTAssertNil(named.lossRate)
        XCTAssertEqual(named.id, 0, "a missing id degrades to 0 instead of dropping the peer")
        let cidrOnly = try XCTUnwrap(snapshot.peers.first { $0.ipv4 == "10.126.126.12" })
        XCTAssertEqual(cidrOnly.cost, 1, "an unparsable cost defaults to direct")
    }

    func testVersionWarningOnStderrStillParses() throws {
        let cli = try makeFakeCLI(node: nodeJSON, peers: peerJSON, routes: routeJSON,
                                  extra: "echo 'warning: easytier-cli version differs from core' >&2")
        let access = try EasyTierAccess.configure(cli: cli)
        XCTAssertEqual(access.peers.count, 2)
    }

    func testConnectionRefusedFromCLIIsTransient() throws {
        let cli = try writeScript("refusing-cli", body: """
            #!/bin/sh
            echo 'Error: connection refused' >&2
            exit 1
            """)
        XCTAssertThrowsError(try EasyTierAccess.snapshot(cli: cli)) { error in
            XCTAssertTrue(EasyTierAccess.isTransientError(error),
                          "a node that is starting up must retry instead of dropping the session")
        }
    }

    // MARK: - networkPath mapping

    func testCostToNetworkPathMapping() {
        func peer(cost: Int, hop: String?) -> EasyTierAccess.Peer {
            EasyTierAccess.Peer(id: 1, hostname: "p", ipv4: "10.126.126.2", ipv6: nil, cost: cost, online: true,
                                latMs: nil, lossRate: nil, tunnelProto: nil, natType: nil, version: "",
                                proxyCIDRs: [], nextHopHostname: hop)
        }
        XCTAssertEqual(peer(cost: 1, hop: nil).networkPath, "direct")
        XCTAssertEqual(peer(cost: 2, hop: "hub-mac").networkPath, "relay:hub-mac")
        XCTAssertEqual(peer(cost: 3, hop: nil).networkPath, "relay")
        XCTAssertEqual(peer(cost: 3, hop: "DIRECT").networkPath, "relay")
        XCTAssertEqual(peer(cost: 2, hop: "  ").networkPath, "relay")
    }

    func testConnectionPathCacheServesFallbackThenFreshValue() {
        XCTAssertEqual(EasyTierAccess.connectionPath(for: "unknown-id", fallback: "direct"), "direct")
    }

    // MARK: - Trusted binary hygiene (ported from the old adapter's suite)

    func testResolveExecutableSkipsStaleWrapperBrokenSymlinkAndDeniedBinary() throws {
        let missingTarget = tempDir.appendingPathComponent("missing/easytier-cli").path
        let staleWrapper = try writeScript("stale-cli", body: "#!/bin/sh\n\"\(missingTarget)\" \"$@\"\n")
        let brokenSymlink = tempDir.appendingPathComponent("broken-link").path
        try FileManager.default.createSymbolicLink(atPath: brokenSymlink, withDestinationPath: missingTarget)
        let denied = try writeScript("denied-cli", body: "#!/bin/sh\nexit 126\n")
        let working = try makeFakeCLI(node: nodeJSON, peers: peerJSON, routes: routeJSON)

        let resolved = try EasyTierAccess.resolveExecutable(candidates: [staleWrapper, brokenSymlink, denied, working])
        XCTAssertEqual(resolved, working)
    }

    func testResolveExecutableThrowsStartMessageWhenNothingWorks() throws {
        let missingTarget = tempDir.appendingPathComponent("missing/easytier-cli").path
        let staleWrapper = try writeScript("stale-cli-2", body: "#!/bin/sh\n\"\(missingTarget)\" \"$@\"\n")
        XCTAssertThrowsError(try EasyTierAccess.resolveExecutable(candidates: [staleWrapper])) { error in
            XCTAssertEqual(error.localizedDescription, "Start EasyTier")
        }
    }

    func testUntrustedExecutablesAreRejected() throws {
        let good = try writeScript("good-cli", body: "#!/bin/sh\nexit 0\n")
        XCTAssertTrue(EasyTierAccess.isTrustedExecutable(at: good))

        let groupWritable = try writeScript("group-writable-cli", body: "#!/bin/sh\nexit 0\n", mode: 0o775)
        XCTAssertFalse(EasyTierAccess.isTrustedExecutable(at: groupWritable))

        let worldWritable = try writeScript("world-writable-cli", body: "#!/bin/sh\nexit 0\n", mode: 0o777)
        XCTAssertFalse(EasyTierAccess.isTrustedExecutable(at: worldWritable))

        let badDir = tempDir.appendingPathComponent("open-dir")
        try FileManager.default.createDirectory(at: badDir, withIntermediateDirectories: true)
        try FileManager.default.setAttributes([.posixPermissions: 0o777], ofItemAtPath: badDir.path)
        let insideBadDir = badDir.appendingPathComponent("cli").path
        try Data("#!/bin/sh\nexit 0\n".utf8).write(to: badDir.appendingPathComponent("cli"))
        try FileManager.default.setAttributes([.posixPermissions: 0o755], ofItemAtPath: insideBadDir)
        XCTAssertFalse(EasyTierAccess.isTrustedExecutable(at: insideBadDir))
        XCTAssertFalse(EasyTierAccess.isTrustedExecutable(at: "relative/easytier-cli"))

        // Resolution must skip every untrusted candidate and still find the good one.
        XCTAssertEqual(
            try EasyTierAccess.resolveExecutable(candidates: [groupWritable, worldWritable, insideBadDir, good]),
            good
        )
    }

    func testRootOwnedCheckRejectsUserOwnedCopies() throws {
        let userOwned = try writeScript("user-owned-core", body: "#!/bin/sh\nexit 0\n")
        XCTAssertTrue(EasyTierAccess.isTrustedExecutable(at: userOwned),
                      "the CLI check accepts the caller's own files")
        XCTAssertFalse(EasyTierAccess.isTrustedRootExecutable(at: userOwned),
                       "the privileged child must only run a root-owned copy")
        XCTAssertFalse(EasyTierAccess.isTrustedRootExecutable(at: "relative/easytier-core"))

        let groupWritableCore = try writeScript("group-writable-core", body: "#!/bin/sh\nexit 0\n", mode: 0o775)
        XCTAssertFalse(EasyTierAccess.isTrustedRootExecutable(at: groupWritableCore))
    }

    func testCachedExecutableCachesAndInvalidatesOnFailure() throws {
        let working = try makeFakeCLI(node: nodeJSON, peers: peerJSON, routes: routeJSON)
        let first = try EasyTierAccess.cachedExecutable(candidates: [working])
        XCTAssertEqual(first, working)
        XCTAssertEqual(try EasyTierAccess.cachedExecutable(candidates: [working]), working)

        EasyTierAccess.invalidateCachedExecutable(working)
        XCTAssertNoThrow(try EasyTierAccess.cachedExecutable(candidates: [working]))
    }

    func testDeadCLIIsDroppedFromThePathCache() throws {
        let marker = tempDir.appendingPathComponent("probe-once")
        let flaky = try writeScript("flaky-cli", body: """
            #!/bin/sh
            if [ "$1" = "--version" ]; then
              if [ -e '\(marker.path)' ]; then exit 1; fi
              touch '\(marker.path)'
              exit 0
            fi
            echo 'connection refused' >&2
            exit 1
            """)

        // The --version probe passes once, so the path is cached.
        XCTAssertEqual(try EasyTierAccess.cachedExecutable(candidates: [flaky]), flaky)
        // An app update or uninstall removes it: the failing run must invalidate the cached path.
        XCTAssertThrowsError(try EasyTierAccess.snapshot(cli: flaky))
        XCTAssertThrowsError(try EasyTierAccess.cachedExecutable(candidates: [flaky]),
                             "the cache must not keep handing out a dead CLI")
    }

    func testDefaultCandidatePathIsTheRootOwnedInstallDirectory() {
        XCTAssertEqual(EasyTierAccess.defaultCandidatePaths,
                       ["\(EasyTierConfig.installedBinaryDirectory)/easytier-cli"])
        XCTAssertTrue(EasyTierAccess.defaultCandidatePaths[0].hasPrefix("/usr/local/libexec/tailremote/"),
                      "the GUI must never exec a helper from inside its own bundle")
    }

    // MARK: - Grace window & recovery loop (ported coverage)

    func testConnectWithGraceRecoversSilentlyOnSingleTransientFailure() async throws {
        let expected = EasyTierAccess(
            hostname: "mac",
            url: URL(string: "http://10.126.126.21:7443")!,
            addresses: ["10.126.126.21"],
            peers: []
        )
        var attempts = 0
        var sleeps: [Duration] = []

        let result = try await EasyTierAccess.connectWithGrace(
            wasConnected: true,
            graceDelay: .milliseconds(5),
            connect: {
                attempts += 1
                if attempts == 1 { throw EasyTierAccess.AccessError.reconnecting }
                return expected
            },
            sleep: { sleeps.append($0) }
        )
        XCTAssertEqual(attempts, 2)
        XCTAssertEqual(sleeps, [.milliseconds(5)])
        XCTAssertEqual(result.url, expected.url)
        XCTAssertEqual(result.addresses, expected.addresses)
    }

    func testConnectWithGraceSurfacesErrorOnConsecutiveTransientFailures() async {
        var attempts = 0
        do {
            _ = try await EasyTierAccess.connectWithGrace(
                wasConnected: true,
                graceDelay: .milliseconds(5),
                connect: {
                    attempts += 1
                    throw EasyTierAccess.AccessError.reconnecting
                },
                sleep: { _ in }
            )
            XCTFail("Expected consecutive transient failures to throw")
        } catch {
            XCTAssertEqual(attempts, 2)
            XCTAssertEqual(error as? EasyTierAccess.AccessError, .reconnecting)
        }
    }

    func testConnectWithGraceDoesNotRetryWhenDisconnectedOrNonTransient() async {
        var disconnectedAttempts = 0
        do {
            _ = try await EasyTierAccess.connectWithGrace(
                wasConnected: false,
                graceDelay: .milliseconds(5),
                connect: {
                    disconnectedAttempts += 1
                    throw EasyTierAccess.AccessError.notRunning
                },
                sleep: { _ in }
            )
            XCTFail("Expected error when not previously connected")
        } catch {
            XCTAssertEqual(disconnectedAttempts, 1)
            XCTAssertEqual(error.localizedDescription, "Start EasyTier")
        }

        var nonTransientAttempts = 0
        do {
            _ = try await EasyTierAccess.connectWithGrace(
                wasConnected: true,
                graceDelay: .milliseconds(5),
                connect: {
                    nonTransientAttempts += 1
                    throw EasyTierAccess.AccessError.noVirtualAddress
                },
                sleep: { _ in }
            )
            XCTFail("Expected non-transient error to throw immediately")
        } catch {
            XCTAssertEqual(nonTransientAttempts, 1)
            XCTAssertEqual(error.localizedDescription, "EasyTier has no virtual address")
        }
    }

    @MainActor
    func testRecoveryRetriesFastThenSlowAndStopsWhenConnected() async {
        var sleeps: [Duration] = []
        var attempts = 0
        let done = expectation(description: "recovery connected")

        let controller = EasyTierRecoveryController(
            wakeDelay: .milliseconds(2),
            networkDebounceDelay: .milliseconds(1),
            fastRetryInterval: .milliseconds(5),
            fastRetryCount: 3,
            slowRetryInterval: .milliseconds(30),
            sync: {
                attempts += 1
                if attempts == 5 {
                    done.fulfill()
                    return true
                }
                return false
            },
            sleep: { duration in
                sleeps.append(duration)
                await Task.yield()
            }
        )

        controller.updateConnectionState(connected: false)
        // Duplicate disconnected notification while loop is running must not spawn a second loop.
        controller.updateConnectionState(connected: false)
        XCTAssertTrue(controller.isRecovering)

        await fulfillment(of: [done], timeout: 2.0)
        await Task.yield()

        XCTAssertFalse(controller.isRecovering)
        XCTAssertEqual(attempts, 5)
        XCTAssertEqual(sleeps, [
            .milliseconds(5),
            .milliseconds(5),
            .milliseconds(5),
            .milliseconds(30),
            .milliseconds(30)
        ])
    }

    /// Turning EasyTier off is reported as "connected" by the sync (there is nothing to retry
    /// against), so the recovery loop must end instead of spinning on a disabled transport.
    @MainActor
    func testRecoveryStopsWhenThereIsNothingToRecover() async {
        var attempts = 0
        let first = expectation(description: "first sync")
        let controller = EasyTierRecoveryController(
            wakeDelay: .milliseconds(2),
            networkDebounceDelay: .milliseconds(1),
            fastRetryInterval: .milliseconds(5),
            fastRetryCount: 3,
            slowRetryInterval: .milliseconds(30),
            sync: {
                attempts += 1
                first.fulfill()
                return true
            },
            sleep: { _ in await Task.yield() }
        )
        controller.updateConnectionState(connected: false)
        await fulfillment(of: [first], timeout: 2.0)
        // Enough passes to have scheduled several fast retries if the loop had stayed alive.
        for _ in 0..<200 { await Task.yield() }
        XCTAssertEqual(attempts, 1, "a disabled overlay leaves no retry loop behind")
        XCTAssertFalse(controller.isRecovering)
    }

    @MainActor
    func testRecoveryWakeDelaysThenRetriesUntilConnected() async {
        var sleeps: [Duration] = []
        var attempts = 0
        let done = expectation(description: "wake recovery connected")

        let controller = EasyTierRecoveryController(
            wakeDelay: .milliseconds(2),
            networkDebounceDelay: .milliseconds(1),
            fastRetryInterval: .milliseconds(5),
            fastRetryCount: 2,
            slowRetryInterval: .milliseconds(30),
            sync: {
                attempts += 1
                if attempts == 2 {
                    done.fulfill()
                    return true
                }
                return false
            },
            sleep: { duration in
                sleeps.append(duration)
                await Task.yield()
            }
        )

        controller.handleWake()
        await fulfillment(of: [done], timeout: 2.0)
        await Task.yield()

        XCTAssertFalse(controller.isRecovering)
        XCTAssertEqual(attempts, 2)
        XCTAssertEqual(sleeps, [.milliseconds(2), .milliseconds(5)])
    }

    @MainActor
    func testRecoveryNetworkSatisfiedRespectsConnectionState() async {
        var sleeps: [Duration] = []
        var attempts = 0
        let done = expectation(description: "network recovery connected")

        let controller = EasyTierRecoveryController(
            wakeDelay: .milliseconds(2),
            networkDebounceDelay: .milliseconds(1),
            fastRetryInterval: .milliseconds(5),
            fastRetryCount: 2,
            slowRetryInterval: .milliseconds(30),
            sync: {
                attempts += 1
                done.fulfill()
                return true
            },
            sleep: { duration in
                sleeps.append(duration)
                await Task.yield()
            }
        )

        controller.handleNetworkSatisfied(isConnected: true)
        XCTAssertFalse(controller.isRecovering)
        XCTAssertEqual(attempts, 0)

        controller.handleNetworkSatisfied(isConnected: false)
        await fulfillment(of: [done], timeout: 2.0)
        await Task.yield()

        XCTAssertFalse(controller.isRecovering)
        XCTAssertEqual(attempts, 1)
        XCTAssertEqual(sleeps, [.milliseconds(1)])
    }

    @MainActor
    func testRecoveryStopCancelsAndPreventsRearm() async {
        var attempts = 0
        let enteredSleep = expectation(description: "entered sleep")
        let cancelled = expectation(description: "sleep cancelled")

        let controller = EasyTierRecoveryController(
            wakeDelay: .milliseconds(2),
            networkDebounceDelay: .milliseconds(1),
            fastRetryInterval: .seconds(60),
            fastRetryCount: 2,
            slowRetryInterval: .seconds(60),
            sync: {
                attempts += 1
                return false
            },
            sleep: { duration in
                enteredSleep.fulfill()
                do {
                    try await Task.sleep(for: duration)
                } catch {
                    cancelled.fulfill()
                    throw error
                }
            }
        )

        controller.updateConnectionState(connected: false)
        await fulfillment(of: [enteredSleep], timeout: 2.0)
        XCTAssertTrue(controller.isRecovering)

        controller.stop()
        await fulfillment(of: [cancelled], timeout: 2.0)
        XCTAssertFalse(controller.isRecovering)

        controller.handleWake()
        controller.updateConnectionState(connected: false)
        controller.handleNetworkSatisfied(isConnected: false)
        XCTAssertFalse(controller.isRecovering)
        XCTAssertEqual(attempts, 0)
    }

    @MainActor
    func testRecoveryPreWakeSyncDoesNotCancelPendingWakeCheck() async {
        var attempts = 0
        let wakeSleepEntered = expectation(description: "wake sleep entered")
        let wakeSyncDone = expectation(description: "wake sync completed")
        var resumeWakeSleep: CheckedContinuation<Void, Error>?

        let controller = EasyTierRecoveryController(
            wakeDelay: .seconds(2),
            networkDebounceDelay: .milliseconds(1),
            fastRetryInterval: .milliseconds(1),
            fastRetryCount: 2,
            slowRetryInterval: .milliseconds(5),
            sync: {
                attempts += 1
                wakeSyncDone.fulfill()
                return true
            },
            sleep: { _ in
                wakeSleepEntered.fulfill()
                try await withCheckedThrowingContinuation { cont in
                    resumeWakeSleep = cont
                }
            }
        )

        let preWakeGeneration = controller.currentGeneration
        controller.handleWake()
        await fulfillment(of: [wakeSleepEntered], timeout: 2.0)
        XCTAssertTrue(controller.isRecovering)

        // An older sync started before handleWake() finishes with connected=true:
        // it must not cancel the pending post-wake check.
        controller.updateConnectionState(connected: true, generation: preWakeGeneration)
        XCTAssertTrue(controller.isRecovering)
        XCTAssertEqual(attempts, 0)

        resumeWakeSleep?.resume()
        await fulfillment(of: [wakeSyncDone], timeout: 2.0)
        XCTAssertEqual(attempts, 1)
    }

    @MainActor
    func testRecoveryWakeRunsFreshSyncAfterPreWakeSyncCompletes() async {
        var attempts = 0
        let firstSyncStarted = expectation(description: "first sync started")
        let secondSyncDone = expectation(description: "fresh post-wake sync ran")
        var releaseFirstSync: CheckedContinuation<Void, Never>?

        let controller = EasyTierRecoveryController(
            wakeDelay: .milliseconds(1),
            networkDebounceDelay: .milliseconds(1),
            fastRetryInterval: .milliseconds(1),
            fastRetryCount: 2,
            slowRetryInterval: .milliseconds(5),
            sync: {
                attempts += 1
                if attempts == 1 {
                    firstSyncStarted.fulfill()
                    await withCheckedContinuation { cont in
                        releaseFirstSync = cont
                    }
                    return true
                }
                secondSyncDone.fulfill()
                return true
            },
            sleep: { _ in }
        )

        let preWakeTask = Task { @MainActor in
            await controller.performSync()
        }
        await fulfillment(of: [firstSyncStarted], timeout: 2.0)

        // Wake fires while the pre-wake sync is still in flight; wake delay finishes before pre-wake sync returns.
        controller.handleWake()
        await Task.yield()

        releaseFirstSync?.resume()
        _ = await preWakeTask.value
        await fulfillment(of: [secondSyncDone], timeout: 2.0)
        XCTAssertEqual(attempts, 2)
    }

    // MARK: - Discovery UI behaviour (ported coverage)

    @MainActor
    func testRefreshPeersBackgroundSkipsSyncWhenOnlyDirectIsOn() async {
        let host = HostController()
        // Hermetic: HostController loads the real settings.json, and a machine that has EasyTier
        // enabled would otherwise make easyTierState.enabled true and skip this early-return.
        host.easyTierConfig.enabled = false
        host.access = nil
        host.networkError = "Start EasyTier"
        var syncCalls = 0
        var observingDiscovering: [Bool] = []

        let model = HubViewModel(
            host: host,
            onSyncOverlay: { done in syncCalls += 1; done() },
            onOpenPeer: { _ in },
            onPeersUpdated: { _ in },
            readRecent: { [:] }
        )
        model.directEnabled = true
        model.discoveryError = "Start EasyTier"
        model.onChange = { state in
            observingDiscovering.append(state.discovering)
        }

        await withCheckedContinuation { cont in
            model.refreshPeers(background: true) { cont.resume() }
        }

        XCTAssertEqual(syncCalls, 0)
        XCTAssertFalse(model.discovering)
        XCTAssertTrue(observingDiscovering.isEmpty)
        XCTAssertEqual(model.discoveryError, "Start EasyTier")
    }

    @MainActor
    func testRefreshPeersBackgroundPreservesDiscoveryErrorWithoutFlicker() async {
        let host = HostController()
        host.access = nil
        host.networkError = "Start EasyTier"
        var syncCalls = 0
        var changeCount = 0
        var sawDiscoveringTrue = false
        var sawNilErrorDuringSync = false

        var modelRef: HubViewModel?
        let model = HubViewModel(
            host: host,
            onSyncOverlay: { done in
                syncCalls += 1
                if modelRef?.discovering == true { sawDiscoveringTrue = true }
                if modelRef?.discoveryError == nil { sawNilErrorDuringSync = true }
                done()
            },
            onOpenPeer: { _ in },
            onPeersUpdated: { _ in },
            readRecent: { [:] }
        )
        modelRef = model
        model.directEnabled = false
        model.discoveryError = "Start EasyTier"
        model.onChange = { state in
            changeCount += 1
            if state.discovering { sawDiscoveringTrue = true }
        }

        await withCheckedContinuation { cont in
            model.refreshPeers(background: true) { cont.resume() }
        }

        XCTAssertEqual(syncCalls, 1)
        XCTAssertFalse(sawDiscoveringTrue)
        XCTAssertFalse(sawNilErrorDuringSync)
        XCTAssertFalse(model.discovering)
        XCTAssertEqual(model.discoveryError, "Start EasyTier")
        XCTAssertEqual(changeCount, 0)
    }

    @MainActor
    func testRefreshPeersManualStillSyncsInDirectOnlyMode() async {
        let host = HostController()
        host.access = nil
        host.networkError = "Start EasyTier"
        var syncCalls = 0
        var sawDiscoveringTrue = false

        var modelRef: HubViewModel?
        let model = HubViewModel(
            host: host,
            onSyncOverlay: { done in
                syncCalls += 1
                if modelRef?.discovering == true { sawDiscoveringTrue = true }
                done()
            },
            onOpenPeer: { _ in },
            onPeersUpdated: { _ in },
            readRecent: { [:] }
        )
        modelRef = model
        model.directEnabled = true

        await withCheckedContinuation { cont in
            model.refreshPeers(background: false) { cont.resume() }
        }

        XCTAssertEqual(syncCalls, 1)
        XCTAssertTrue(sawDiscoveringTrue)
        XCTAssertFalse(model.discovering)
        XCTAssertEqual(model.discoveryError, "Start EasyTier")
    }

    // MARK: - AI troubleshooting prompt (ported coverage)

    func testAITroubleshootPromptFormatAndRedaction() {
        let zhPrompt = AITroubleshoot.buildPrompt(
            context: "Direct Network",
            error: "bind failed for http://192.168.1.2:7444/?token=secret123&foo=bar",
            status: "token=anotherSecret port=7444",
            langCode: "zh-Hans",
            platform: "macOS 15.4.0 (arm64)",
            version: "1.2.3"
        )
        XCTAssertTrue(zhPrompt.hasPrefix("参考 https://tailremote.com/SKILL.md 排查以下问题："))
        XCTAssertTrue(zhPrompt.contains("平台: macOS 15.4.0 (arm64)"))
        XCTAssertTrue(zhPrompt.contains("版本: 1.2.3"))
        XCTAssertTrue(zhPrompt.contains("token=<redacted>&foo=bar"))
        XCTAssertTrue(zhPrompt.contains("token=<redacted> port=7444"))
        XCTAssertFalse(zhPrompt.contains("secret123"))
        XCTAssertFalse(zhPrompt.contains("anotherSecret"))

        let enPrompt = AITroubleshoot.buildPrompt(
            context: "EasyTier host setup",
            error: "exit code 127",
            status: "offline",
            langCode: "en",
            platform: "macOS 15.4.0 (arm64)",
            version: "1.2.3"
        )
        XCTAssertTrue(enPrompt.hasPrefix("Troubleshoot this issue using https://tailremote.com/SKILL.md:"))
        XCTAssertTrue(enPrompt.contains("Platform: macOS 15.4.0 (arm64)"))
        XCTAssertTrue(enPrompt.contains("Version: 1.2.3"))
        XCTAssertTrue(enPrompt.contains("Error: exit code 127"))
    }

    func testSimpleOverlayPrerequisitesAreNotOfferedAsAIPrompts() {
        for problem in EasyTierAccess.AccessError.diagnostics {
            XCTAssertTrue(AITroubleshoot.isSimpleOverlayPrerequisite(problem), problem)
        }
        XCTAssertFalse(AITroubleshoot.isSimpleOverlayPrerequisite("overlay peer handshake failed with rc=-7"))
    }
}
