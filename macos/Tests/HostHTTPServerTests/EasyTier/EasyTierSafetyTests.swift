import Foundation
import XCTest
@testable import TailRemote

/// The safety policies around the EasyTier overlay, independent of sockets and processes:
/// secrets travel as environment (never argv), a misconfigured node stops the root-side respawn
/// loop instead of thrashing, an overlay session never installs an empty ICE allowlist, and an
/// overlay address stays paired only for a bounded time.
final class EasyTierSafetyTests: XCTestCase {

    // MARK: - Secrets reach the child as environment

    func testSecretsAreLayeredOntoTheDaemonEnvironment() {
        let base = ["PATH": "/usr/bin:/bin:/opt/homebrew/bin", "HOME": "/var/root", "ET_NETWORK_SECRET": "stale"]
        let merged = EasyTierSupervisor.mergedEnvironment(
            base: base,
            secrets: ["ET_NETWORK_SECRET": "office-secret", "ET_CONFIG_SERVER": "udp://et.example.com:22020/token"]
        )
        XCTAssertEqual(merged["ET_NETWORK_SECRET"], "office-secret", "the app's secret wins over an inherited value")
        XCTAssertEqual(merged["ET_CONFIG_SERVER"], "udp://et.example.com:22020/token")
        XCTAssertEqual(merged["HOME"], "/var/root")
        let pathParts = (merged["PATH"] ?? "").split(separator: ":").map(String.init)
        XCTAssertEqual(pathParts.prefix(4), ["/usr/sbin", "/sbin", "/usr/bin", "/bin"],
                       "easytier-core configures the macOS TUN with ifconfig, which lives in /sbin")
        XCTAssertTrue(pathParts.contains("/opt/homebrew/bin"), "the daemon's own non-system PATH entries are kept")
    }

    func testChildEnvironmentAlwaysCarriesTheSystemPath() {
        let merged = EasyTierSupervisor.mergedEnvironment(base: ["PATH": "/usr/bin:/bin"], secrets: [:])
        XCTAssertTrue(merged["PATH"]!.split(separator: ":").contains("/sbin")
                      && merged["PATH"]!.contains("/usr/sbin"),
                      "a launchd daemon without /sbin still gives the child a usable PATH")
        let bare = EasyTierSupervisor.mergedEnvironment(base: [:], secrets: [:])
        XCTAssertEqual(bare["PATH"], "/usr/sbin:/sbin:/usr/bin:/bin")
    }

    func testDaemonFrameCarriesTheEnvironmentOutOfArgv() throws {
        let request = EasyTierDaemon.Request(
            action: .start,
            args: ["--network-name", "office", "-r", "15888"],
            fingerprint: "fp-1",
            environment: ["ET_NETWORK_SECRET": "office-secret"]
        )
        let line = try XCTUnwrap(request.encodedLine())
        XCTAssertFalse(line.contains("--network-secret"), "argv stays secret-free on the wire too")

        let decoded = try XCTUnwrap(JSONSerialization.jsonObject(with: Data(line.utf8)) as? [String: Any])
        let env = try XCTUnwrap(decoded["env"] as? [String: String])
        XCTAssertEqual(env, ["ET_NETWORK_SECRET": "office-secret"])
        XCTAssertEqual(decoded["args"] as? [String], ["--network-name", "office", "-r", "15888"])
    }

    // MARK: - Restart policy: give up on a configuration fault

    func testRepeatedShortExitsStopTheRespawnLoop() {
        var ledger = EasyTierSupervisor.ExitLedger()
        for _ in 0..<(EasyTierSupervisor.ExitLedger.maxConsecutiveShortExits - 1) {
            ledger.record(stable: false, expected: true)
            XCTAssertFalse(ledger.gaveUp, "a transient exit keeps retrying")
        }
        ledger.record(stable: false, expected: true)
        XCTAssertTrue(ledger.gaveUp, "five instant exits in a row is a configuration fault (port busy / bad TUN)")
    }

    func testASurvivingRunResetsTheLedger() {
        var ledger = EasyTierSupervisor.ExitLedger()
        ledger.record(stable: false, expected: true)
        ledger.record(stable: false, expected: true)
        ledger.record(stable: true, expected: true)
        XCTAssertEqual(ledger.consecutiveShortExits, 0)
        for _ in 0..<(EasyTierSupervisor.ExitLedger.maxConsecutiveShortExits - 1) {
            ledger.record(stable: false, expected: true)
        }
        XCTAssertFalse(ledger.gaveUp, "counting restarts from a healthy node, not from the last crash years ago")
    }

    func testLateExitFromAReplacedChildChangesNothing() {
        var ledger = EasyTierSupervisor.ExitLedger()
        for _ in 0..<EasyTierSupervisor.ExitLedger.maxConsecutiveShortExits {
            ledger.record(stable: false, expected: false)  // terminationHandler of an already-restarted process
        }
        XCTAssertFalse(ledger.gaveUp, "a stale handler must not give up the live child")
        XCTAssertEqual(ledger.consecutiveShortExits, 0)
    }

    // MARK: - WebRTC ICE allowlist fails closed

    func testOverlaySessionRefusesToRunWithoutAddresses() {
        XCTAssertThrowsError(try TailRTCSession.overlayICEAllowlist(overlayCIDRs: [], viewerIPv4: "10.126.126.7"),
                             "an overlay session with no address filter would accept ICE from anywhere") { error in
            XCTAssertTrue(error is MediaError)
        }
        // Empty strings from a half-initialised node count as nothing available.
        XCTAssertThrowsError(try TailRTCSession.overlayICEAllowlist(overlayCIDRs: [""], viewerIPv4: nil))
    }

    func testViewerRouteSurvivesALargerPeerSet() throws {
        let peers = (1...70).map { "10.126.126.\($0 % 250 + 2)/32" }
        let cidrs = try TailRTCSession.overlayICEAllowlist(overlayCIDRs: ["10.126.126.21/24"] + peers,
                                                           viewerIPv4: "10.126.126.99")
        XCTAssertTrue(cidrs.contains("10.126.126.99/32"), "the connecting viewer must survive the cap")
        XCTAssertEqual(cidrs.first, "10.126.126.21/24", "the node's own subnet stays first")
        XCTAssertEqual(cidrs[1], "10.126.126.99/32", "then the viewer that is actually connecting")
        XCTAssertLessThan(cidrs.count, 71, "the list is capped, not unbounded")
        let wider = try TailRTCSession.overlayICEAllowlist(
            overlayCIDRs: ["10.126.126.21/24"] + (1...300).map { "10.126.\($0 % 250).\($0 % 250 + 2)/32" },
            viewerIPv4: "10.126.126.99")
        XCTAssertEqual(wider.count, cidrs.count, "the cap is the same no matter how many peers exist")
        XCTAssertTrue(wider.contains("10.126.126.99/32"))
        XCTAssertEqual(Set(cidrs).count, cidrs.count, "no duplicates")
    }

    func testAlreadyPresentViewerIsNotDuplicated() throws {
        let cidrs = try TailRTCSession.overlayICEAllowlist(overlayCIDRs: ["10.126.126.21/24", "10.126.126.7/32"],
                                                           viewerIPv4: "10.126.126.7")
        XCTAssertEqual(cidrs, ["10.126.126.21/24", "10.126.126.7/32"])
    }

    // MARK: - Overlay pairing lifetime (the gate on the LAN/MAC payload)

    private func makeServer() throws -> HostHTTPServer {
        let webRoot = FileManager.default.temporaryDirectory
            .appendingPathComponent("EasyTierSafetyTests-\(UUID().uuidString)", isDirectory: true)
        try FileManager.default.createDirectory(at: webRoot, withIntermediateDirectories: true)
        addedWebRoots.append(webRoot)
        return HostHTTPServer(
            webRoot: webRoot,
            port: 0,
            handler: { _ in try .json(["ok": true]) },
            createUpload: { _, _, _, _, _, _ in throw SocketFailure("unused") },
            downloadLookup: { _ in nil }
        )
    }

    private var addedWebRoots: [URL] = []

    func testOverlayPairingExpires() async throws {
        defer { for url in addedWebRoots { try? FileManager.default.removeItem(at: url) } }
        let server = try makeServer()
        // `await` cannot sit inside an XCTAssert autoclosure, so each read is hoisted into a local.
        let unknown = await server.isOverlayPaired("10.126.126.7")
        XCTAssertFalse(unknown)
        await server.pairOverlayAddress("10.126.126.7")
        let pairedNow = await server.isOverlayPaired("10.126.126.7")
        XCTAssertTrue(pairedNow)

        let oneHour = await server.isOverlayPaired("10.126.126.7", now: Date().addingTimeInterval(60 * 60))
        XCTAssertTrue(oneHour)
        let oneMonth = await server.isOverlayPaired("10.126.126.7", now: Date().addingTimeInterval(31 * 24 * 60 * 60))
        XCTAssertFalse(oneMonth, "a visit from a peer long ago is not pairing forever")
        let otherAddress = await server.isOverlayPaired("10.126.126.8")
        XCTAssertFalse(otherAddress, "pairing is per address, not per network")

        await server.pairOverlayAddress("", at: Date())
        let empty = await server.isOverlayPaired("")
        XCTAssertFalse(empty, "an empty client IP never becomes a pairing key")
    }

    func testPairingListStaysBounded() async throws {
        defer { for url in addedWebRoots { try? FileManager.default.removeItem(at: url) } }
        let server = try makeServer()
        let start = Date(timeIntervalSince1970: 1_700_000_000)
        for index in 0..<80 {
            await server.pairOverlayAddress("10.126.126.\(index + 1)", at: start.addingTimeInterval(TimeInterval(index)))
        }
        let newest = await server.isOverlayPaired("10.126.126.80", now: start.addingTimeInterval(1_000))
        XCTAssertTrue(newest)
        let oldest = await server.isOverlayPaired("10.126.126.1", now: start.addingTimeInterval(1_000))
        XCTAssertFalse(oldest, "the list evicts its oldest entries instead of growing forever")
    }
}
