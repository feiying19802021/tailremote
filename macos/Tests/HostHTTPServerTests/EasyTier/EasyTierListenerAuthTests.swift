import Darwin
import Foundation
import XCTest
@testable import TailRemote

/// Overlay listener auth contract: bound to the node's virtual address, only reachable from current
/// EasyTier peers, token-gated with the Direct-mode passcode, and never trusting forwarding headers.
///
/// Both fixture listeners bind to 127.0.0.1 on their own ephemeral ports (macOS has no implicit
/// loopback aliases, so binding 127.0.0.2 would fail with EADDRNOTAVAIL). The TCP source address is
/// therefore 127.0.0.1, and the peer/self address sets carry the virtual addresses a real
/// `EasyTierAccess` would report - including 127.0.0.1 when a test wants the "this is my own Mac"
/// case, because that is the source the listener actually sees.
final class EasyTierListenerAuthTests: XCTestCase {
    private var root: URL!
    private var server: HostHTTPServer!
    private var runTask: Task<Void, Error>?
    private let bindIPv4 = "127.0.0.1"
    private let peerIP = "127.0.0.1"
    private let selfIP = "127.0.0.9"
    private let secret = "ABC123"
    /// The local management listener's ephemeral port (the overlay fixture connects elsewhere).
    private var port: UInt16 = 0
    /// The overlay listener's own port. It cannot share the management listener's port number even
    /// on a different alias, so the fixture asks for an ephemeral one and reads it back.
    private var overlayPort: UInt16 = 0
    private var authority: String { "\(bindIPv4):\(overlayPort)" }
    private var origin: String { "http://\(authority)" }

    override func setUp() async throws {
        root = FileManager.default.temporaryDirectory.appendingPathComponent("TailRemote-overlay-\(UUID())")
        let webRoot = root.appendingPathComponent("Web")
        try FileManager.default.createDirectory(at: webRoot, withIntermediateDirectories: true)
        try Data("<!doctype html><html><head></head><body><script></script></body></html>".utf8)
            .write(to: webRoot.appendingPathComponent("index.html"))

        server = HostHTTPServer(
            webRoot: webRoot,
            port: 0,
            handler: { request in
                try .json([
                    "path": request.path,
                    "method": request.method,
                    "local": request.local,
                    "direct": request.direct,
                    "overlay": request.overlay,
                    "clientIP": request.clientIP ?? "",
                    "host": request.hostHeader ?? "",
                    "token": request.directToken ?? "",
                    "paired": request.paired
                ])
            },
            createUpload: { _, _, _, _, _, _ in throw SocketFailure("unused") },
            downloadLookup: { _ in nil }
        )
        let instance = server!
        runTask = Task { try await instance.run() }
        try await instance.waitUntilListening()
        let bound = await instance.listeningPort
        port = try XCTUnwrap(bound)
    }

    override func tearDown() async throws {
        await server?.stop()
        runTask?.cancel()
        _ = await runTask?.result
        if let root { try? FileManager.default.removeItem(at: root) }
    }

    private func configureOverlay(peers: Set<String>, selfIPv4s: Set<String>, enabled: Bool = true, token: String? = nil) async throws {
        var config = HostHTTPServer.OverlayListenerConfig()
        config.enabled = enabled
        config.bindIPv4 = bindIPv4
        config.port = 0
        config.token = token ?? secret
        config.selfIPv4s = selfIPv4s
        try await server.configureOverlay(config, peerIPv4s: peers)
        if enabled {
            let boundOverlay = await server.overlayListeningPort()
            overlayPort = try XCTUnwrap(boundOverlay, "the overlay listener did not start")
        }
    }

    private func request(
        _ path: String = "/",
        method: String = "GET",
        headers: [String: String] = [:],
        body: Data = Data()
    ) throws -> WireResponse {
        // Connect to the alias the overlay listener is bound to, so the Host default matches it.
        let client = try TCPClient(host: bindIPv4, port: overlayPort)
        var fields = headers
        if !fields.keys.contains(where: { $0.lowercased() == "host" }) {
            fields["Host"] = authority
        }
        if !fields.keys.contains(where: { $0.lowercased() == "content-length" }) {
            fields["Content-Length"] = String(body.count)
        }
        try client.write("\(method) \(path) HTTP/1.1\r\n" + fields.map { "\($0.key): \($0.value)\r\n" }.joined() + "\r\n")
        try client.write(body)
        return try client.response(head: method == "HEAD")
    }

    private func withCookie() throws -> WireResponse {
        let bootstrap = try request("/t/\(secret)")
        XCTAssertEqual(bootstrap.status, 302)
        let cookie = try XCTUnwrap(bootstrap.headers["set-cookie"])
        XCTAssertTrue(cookie.contains("tr_direct=\(secret)"))
        XCTAssertTrue(cookie.contains("HttpOnly"))
        return try request("/api/state", headers: ["Cookie": "tr_direct=\(secret)"])
    }

    // MARK: - Peer discovery probes

    func testOverlayIdentityProbeNeedsNoPasscodeButStaysPeerGated() async throws {
        try await configureOverlay(peers: [peerIP], selfIPv4s: [selfIP])
        let probe = try request("/api/device")
        XCTAssertEqual(probe.status, 200)
        // The harness handler echoes the request it received, which is what this test is about:
        // the probe reaches the handler on the overlay listener without a passcode, gated only by
        // the peer-address check and the exact Host (the real /api/device payload is covered by
        // HostController-level tests).
        XCTAssertEqual(probe.json["path"] as? String, "/api/device")
        XCTAssertEqual(probe.json["overlay"] as? Bool, true)
        XCTAssertEqual(probe.json["local"] as? Bool, false)
        XCTAssertEqual(probe.json["direct"] as? Bool, false)
        XCTAssertEqual(probe.json["clientIP"] as? String, peerIP)

        let state = try request("/api/control-state")
        XCTAssertEqual(state.status, 200)

        // A host that is not a current peer cannot enumerate devices this way.
        try await configureOverlay(peers: ["10.126.126.44"], selfIPv4s: [selfIP])
        XCTAssertEqual(try request("/api/device").status, 403)
    }

    /// `GET /api/device` answers on the overlay without a passcode so hosts can find each other, but
    /// the LAN/MAC payload behind it is pairing-only: it appears once this address has proven the
    /// passcode, and keeps appearing for later unpaired-looking probes from the same address.
    func testPasscodeVisitPairsTheOverlayAddressForThePayload() async throws {
        try await configureOverlay(peers: [peerIP], selfIPv4s: [selfIP])
        let probe = try request("/api/device")
        XCTAssertEqual(probe.status, 200)
        XCTAssertEqual(probe.json["paired"] as? Bool, false, "a discovery probe may not see the LAN payload")

        let authenticated = try withCookie()
        XCTAssertEqual(authenticated.status, 200)
        XCTAssertEqual(authenticated.json["paired"] as? Bool, true, "a session that proved the passcode may")

        let afterVisit = try request("/api/device")
        XCTAssertEqual(afterVisit.status, 200)
        XCTAssertEqual(afterVisit.json["paired"] as? Bool, true,
                       "the address stays paired, which is what lets the Wake-on-LAN cache fill after a real visit")
    }

    func testMutatingControlStateStillRequiresThePasscode() async throws {
        try await configureOverlay(peers: [peerIP], selfIPv4s: [selfIP])
        let unauthenticated = try request("/api/control-state", method: "POST",
                                         headers: ["Origin": origin], body: Data("{}".utf8))
        XCTAssertEqual(unauthenticated.status, 401)
        let authenticated = try request("/api/control-state", method: "POST",
                                        headers: ["Origin": origin, "Cookie": "tr_direct=\(secret)"],
                                        body: Data("{}".utf8))
        XCTAssertEqual(authenticated.status, 200)
    }

    // MARK: - Peer gate

    func testOverlayPeerWithTokenIsAcceptedAndTaggedAsOverlay() async throws {
        try await configureOverlay(peers: [peerIP], selfIPv4s: [selfIP])
        let accepted = try withCookie()
        XCTAssertEqual(accepted.status, 200)
        XCTAssertEqual(accepted.json["overlay"] as? Bool, true)
        XCTAssertEqual(accepted.json["direct"] as? Bool, false)
        XCTAssertEqual(accepted.json["local"] as? Bool, false)
        XCTAssertEqual(accepted.json["clientIP"] as? String, peerIP)
        XCTAssertEqual(accepted.json["host"] as? String, authority)
        XCTAssertEqual(accepted.json["token"] as? String, secret)
    }

    func testQueryTokenBootstrapAuthenticatesOverlaySession() async throws {
        try await configureOverlay(peers: [peerIP], selfIPv4s: [selfIP])
        let page = try request("/?token=\(secret)")
        XCTAssertEqual(page.status, 200)
        XCTAssertEqual(page.headers["set-cookie"]?.contains("tr_direct=\(secret)"), true)
        XCTAssertEqual(page.headers["referrer-policy"], "no-referrer")
        let body = String(decoding: page.body, as: UTF8.self)
        XCTAssertTrue(body.contains("window.__trInitialStatus"), "an authenticated overlay page embeds status")
    }

    func testLowercaseShortTokenStillMatchesOverlayPasscode() async throws {
        try await configureOverlay(peers: [peerIP], selfIPv4s: [selfIP])
        let bootstrap = try request("/t/abc123")
        XCTAssertEqual(bootstrap.status, 302)
        XCTAssertEqual(bootstrap.headers["set-cookie"]?.contains("tr_direct=\(secret)"), true)
    }

    func testNonPeerSourceAddressIsRejected() async throws {
        try await configureOverlay(peers: ["10.126.126.9"], selfIPv4s: [selfIP])
        let denied = try request("/?token=\(secret)")
        XCTAssertEqual(denied.status, 403)
        XCTAssertTrue(denied.json["error"] as? String == "This device is not an EasyTier peer of this host.")
    }

    func testPeerSetIsLiveWithoutRebinding() async throws {
        try await configureOverlay(peers: ["10.126.126.9"], selfIPv4s: [selfIP])
        XCTAssertEqual(try request("/?token=\(secret)").status, 403)
        await server.updateOverlayPeers([peerIP])
        XCTAssertEqual(try request("/?token=\(secret)").status, 200)
    }

    func testOwnVirtualAddressIsRejectedAsSameDevice() async throws {
        try await configureOverlay(peers: [peerIP], selfIPv4s: [peerIP])
        let sameDevice = try request("/")
        XCTAssertEqual(sameDevice.status, 409)
        XCTAssertTrue((sameDevice.json["error"] as? String)?.contains("own Mac") == true)
    }

    // MARK: - Authority and header guards

    func testWrongHostHeaderIsRejected() async throws {
        try await configureOverlay(peers: [peerIP], selfIPv4s: [selfIP])
        for host in ["evil.example:7443", "127.0.0.1:\(port)", "\(bindIPv4):9999", ""] {
            let denied = try request("/?token=\(secret)", headers: ["Host": host])
            XCTAssertEqual(denied.status, 403, "Host: \(host)")
        }
    }

    func testForwardingHeadersAreRejectedOnOverlayListener() async throws {
        try await configureOverlay(peers: [peerIP], selfIPv4s: [selfIP])
        XCTAssertEqual(try request("/?token=\(secret)", headers: ["X-Forwarded-For": "10.126.126.9"]).status, 403)
        XCTAssertEqual(try request("/?token=\(secret)", headers: ["X-Forwarded-Proto": "https"]).status, 403)
    }

    func testMissingTokenKeepsStaticPageButGatesAPI() async throws {
        try await configureOverlay(peers: [peerIP], selfIPv4s: [selfIP])
        let page = try request("/")
        XCTAssertEqual(page.status, 200)
        let gated = try request("/api/state")
        XCTAssertEqual(gated.status, 401)
        XCTAssertEqual(gated.json["authRequired"] as? Bool, true)
        let auth = try request("/api/auth", method: "POST",
                              headers: ["Origin": origin],
                              body: Data("{\"token\":\"\(secret)\"}".utf8))
        XCTAssertEqual(auth.status, 200)
        XCTAssertEqual(auth.headers["set-cookie"]?.contains("tr_direct=\(secret)"), true)
    }

    func testOriginMismatchRejectedOnMutatingOverlayRequests() async throws {
        try await configureOverlay(peers: [peerIP], selfIPv4s: [selfIP])
        let cookie = ["Cookie": "tr_direct=\(secret)"]
        var wrongOrigin = cookie
        wrongOrigin["Origin"] = "http://attacker.test"
        XCTAssertEqual(try request("/api/offer", method: "POST", headers: wrongOrigin, body: Data("{}".utf8)).status, 403)
        XCTAssertEqual(try request("/api/offer", method: "POST", headers: cookie, body: Data("{}".utf8)).status, 403,
                       "a missing Origin on a mutating request is rejected too")
        var goodOrigin = cookie
        goodOrigin["Origin"] = origin
        XCTAssertEqual(try request("/api/offer", method: "POST", headers: goodOrigin, body: Data("{}".utf8)).status, 200)
        var upperOrigin = cookie
        upperOrigin["Origin"] = origin.uppercased()
        XCTAssertEqual(try request("/api/offer", method: "POST", headers: upperOrigin, body: Data("{}".utf8)).status, 200,
                       "Origin comparison stays case-insensitive")
    }

    func testDisabledOverlayListenerReleasesItsSocket() async throws {
        try await configureOverlay(peers: [peerIP], selfIPv4s: [selfIP])
        XCTAssertEqual(try request("/?token=\(secret)").status, 200)
        try await configureOverlay(peers: [peerIP], selfIPv4s: [selfIP], enabled: false)
        let bound = await server.overlayListeningPort()
        XCTAssertNil(bound, "a disabled overlay listener must not hold a socket")
        XCTAssertThrowsError(try request("/?token=\(secret)"))
    }

    func testWrongTokenIsRateLimitedPerSourceAddress() async throws {
        try await configureOverlay(peers: [peerIP], selfIPv4s: [selfIP])
        for _ in 0..<HostHTTPServer.authMaxFailures {
            XCTAssertEqual(try request("/t/WONG9").status, 302)
        }
        let limited = try request("/api/state", headers: ["Cookie": "tr_direct=WONG9"])
        XCTAssertEqual(limited.status, 429)
        XCTAssertNotNil(limited.headers["retry-after"])
    }

    // MARK: - Direct listener stays independent

    func testOverlayListenerDoesNotChangeDirectListenerRules() async throws {
        try await configureOverlay(peers: [peerIP], selfIPv4s: [selfIP])
        try await server.configureDirect(DirectNetworkConfig(enabled: false, port: port, token: secret))
        // The overlay session token never authenticates as a Direct session and vice versa:
        // only the overlay listener is live here, and it reports overlay == true.
        let accepted = try withCookie()
        XCTAssertEqual(accepted.json["overlay"] as? Bool, true)
        XCTAssertEqual(accepted.json["direct"] as? Bool, false)
    }

    // MARK: - Link shape

    func testOverlayShareURLGoldenSample() {
        XCTAssertEqual(
            DirectNetwork.shareURL(ip: "10.126.126.21", port: EasyTierConfig.remotePort, token: "ABC123"),
            "http://10.126.126.21:7443/t/ABC123"
        )
        XCTAssertEqual(
            DirectNetwork.qrURL(ip: "10.126.126.21", port: EasyTierConfig.remotePort, token: "ABC123"),
            "HTTP://10.126.126.21:7443/T/ABC123"
        )
        XCTAssertEqual(
            DirectNetwork.baseURL(ip: "10.126.126.21", port: EasyTierConfig.remotePort),
            "http://10.126.126.21:7443"
        )
    }
}
