import Darwin
import Foundation
import XCTest
@testable import TailRemote

/// Control plane between the app and the root LaunchDaemon: request encoding, the daemon's reply,
/// and the fact that EasyTier control frames ride the same socket as HID input without ever being
/// mistaken for input events.
final class EasyTierDaemonProtocolTests: XCTestCase {
    func testPrivilegedChildPathIsOutsideTheAppBundle() {
        XCTAssertEqual(EasyTierDaemon.coreExecutable, "/usr/local/libexec/tailremote/easytier-core")
        XCTAssertEqual(EasyTierSupervisor.installedCLIURL.path, "/usr/local/libexec/tailremote/easytier-cli")
        XCTAssertEqual(EasyTierConfig.installedBinaryDirectory, "/usr/local/libexec/tailremote")
    }

    func testStartRequestCarriesArgsAndFingerprint() throws {
        let request = EasyTierDaemon.Request(
            action: .start,
            args: ["--network-name", "office", "-r", "15888"],
            fingerprint: "abc123"
        )
        let line = try XCTUnwrap(request.encodedLine())
        XCTAssertTrue(line.hasSuffix("\n"))
        let body = String(line.dropLast())
        XCTAssertFalse(body.contains("\n"))
        XCTAssertFalse(body.contains("\r"))

        let object = try XCTUnwrap(JSONSerialization.jsonObject(with: Data(body.utf8)) as? [String: Any])
        XCTAssertEqual(object[EasyTierDaemon.key] as? String, "start")
        XCTAssertEqual(object["args"] as? [String], ["--network-name", "office", "-r", "15888"])
        XCTAssertEqual(object["fingerprint"] as? String, "abc123")
    }

    func testStopAndStatusRequestsCarryNoArgs() throws {
        for action in [EasyTierDaemon.Action.stop, .status] {
            let line = try XCTUnwrap(EasyTierDaemon.Request(action: action).encodedLine())
            let object = try XCTUnwrap(JSONSerialization.jsonObject(with: Data(String(line.dropLast()).utf8)) as? [String: Any])
            XCTAssertEqual(object[EasyTierDaemon.key] as? String, action.rawValue)
            XCTAssertNil(object["args"])
        }
    }

    func testStatusReplyDecodesWithDefaults() throws {
        let status = try XCTUnwrap(EasyTierDaemon.Status.decode([
            EasyTierDaemon.key: "status",
            "running": true,
            "pid": 4242,
            "fingerprint": "f1",
            "restarts": 3,
            "lastError": "easytier-core exited"
        ] as [String: Any]))
        XCTAssertEqual(status.running, true)
        XCTAssertEqual(status.pid, 4242)
        XCTAssertEqual(status.fingerprint, "f1")
        XCTAssertEqual(status.restarts, 3)
        XCTAssertEqual(status.lastError, "easytier-core exited")

        let minimal = try XCTUnwrap(EasyTierDaemon.Status.decode([EasyTierDaemon.key: "status"]))
        XCTAssertEqual(minimal.running, false)
        XCTAssertEqual(minimal.pid, 0)
        XCTAssertNil(minimal.lastError)

        XCTAssertNil(EasyTierDaemon.Status.decode(["session": "s1"]))
    }

    func testControlFrameIsAnsweredAndNeverDispatchedAsInput() throws {
        var fds: [Int32] = [-1, -1]
        XCTAssertEqual(socketpair(AF_UNIX, SOCK_STREAM, 0, &fds), 0)
        let serverFD = fds[0]
        let clientFD = fds[1]
        defer { Darwin.close(clientFD); Darwin.close(serverFD) }

        let lock = NSLock()
        var received: [String: Any] = [:]
        var dispatchedInput: [Data] = []
        let handled = expectation(description: "control frame handled")

        DispatchQueue.global(qos: .userInitiated).async {
            PrivilegedInputDaemon.processClientStream(
                fd: serverFD,
                peerUID: 501,
                isAuthorized: { _ in true },
                onRelease: { _ in },
                onDispatch: { _, _, payload in
                    lock.withLock { dispatchedInput.append(payload) }
                },
                onReleaseAll: {},
                onControl: { message in
                    lock.withLock { received = message }
                    handled.fulfill()
                    return [EasyTierDaemon.key: "status", "running": true, "pid": 77, "restarts": 0]
                }
            )
        }

        let request = EasyTierDaemon.Request(action: .start, args: ["-w", "udp://et.example.com:22020/tok"], fingerprint: "fp")
        let line = try XCTUnwrap(request.encodedLine())
        let bytes = Array(line.utf8)
        XCTAssertEqual(Darwin.write(clientFD, bytes, bytes.count), bytes.count)

        wait(for: [handled], timeout: 2.0)

        var reply = Data()
        var chunk = [UInt8](repeating: 0, count: 4096)
        var timeout = timeval(tv_sec: 2, tv_usec: 0)
        setsockopt(clientFD, SOL_SOCKET, SO_RCVTIMEO, &timeout, socklen_t(MemoryLayout<timeval>.size))
        while reply.firstIndex(of: 0x0A) == nil {
            let count = Darwin.read(clientFD, &chunk, chunk.count)
            if count <= 0 { break }
            reply.append(chunk, count: count)
        }
        let object = try XCTUnwrap(JSONSerialization.jsonObject(with: reply) as? [String: Any])
        XCTAssertEqual(object[EasyTierDaemon.key] as? String, "status")
        XCTAssertEqual((object["running"] as? NSNumber)?.boolValue, true)
        XCTAssertEqual((object["pid"] as? NSNumber)?.intValue, 77)

        lock.withLock {
            XCTAssertEqual(received[EasyTierDaemon.key] as? String, "start")
            XCTAssertEqual(received["args"] as? [String], ["-w", "udp://et.example.com:22020/tok"])
            XCTAssertTrue(dispatchedInput.isEmpty, "a control frame must not reach the input dispatcher")
        }
    }

    func testSupervisorRefusesToRunWhenNoArgsAreSupplied() {
        // Root-only behaviour (exec, backoff, SIGTERM/SIGKILL) needs the installed binary, so the
        // disabled path is what stays unit-testable: it must not mark the node desired or running.
        let supervisor = EasyTierSupervisor.Supervisor()
        let state = supervisor.start(args: [], fingerprint: "empty")
        XCTAssertEqual(state.running, false)
        XCTAssertEqual(state.lastError, "EasyTier is disabled.")
        supervisor.stop()
        XCTAssertEqual(supervisor.state.running, false)
    }

    // MARK: - Root-side hardening: argv allowlist + binary code signature

    func testArgvAllowlistMatchesTheAppArgumentBuilder() throws {
        // Whatever the app's own builder emits must be accepted, in both config modes.
        var config = EasyTierConfig()
        config.mode = .manual
        config.networkName = "office"
        config.peers = ["tcp://10.0.0.9:11010", "udp://10.0.0.8:22020"]
        config.subnet = "10.126.126.0/24"
        config.hostname = "studio-mac"
        config.mtu = 1400
        let manual = config.easyTierCoreArguments(networkSecret: "s3cret", machineID: "m-1")
        XCTAssertFalse(manual.isEmpty)
        XCTAssertNil(EasyTierSupervisor.argvRejection(for: manual), "\(manual)")

        config.mode = .configServer
        config.configServerURL = "udp://et.example.com:22020/token"
        let pushed = config.easyTierCoreArguments(networkSecret: "", machineID: "m-1")
        XCTAssertFalse(pushed.isEmpty)
        XCTAssertNil(EasyTierSupervisor.argvRejection(for: pushed), "\(pushed)")

        // A user-typed value that starts with '-' travels as `flag=value` (clap would otherwise
        // treat it as the next flag) and still clears the gate. The secret itself is env-only.
        var dashedConfig = EasyTierConfig()
        dashedConfig.mode = .manual
        dashedConfig.networkName = "-edge-"
        dashedConfig.subnet = "10.126.126.0/24"
        dashedConfig.hostname = "studio-mac"
        let argv = dashedConfig.easyTierCoreArguments(networkSecret: "-edge-secret-", machineID: "m-1")
        XCTAssertTrue(argv.contains("--network-name=-edge-"), "\(argv)")
        XCTAssertFalse(argv.contains { $0.contains("edge-secret") }, "secret must stay out of argv: \(argv)")
        XCTAssertEqual(dashedConfig.easyTierCoreEnvironment(networkSecret: "-edge-secret-"),
                       ["ET_NETWORK_SECRET": "-edge-secret-"])
        XCTAssertNil(EasyTierSupervisor.argvRejection(for: argv), "\(argv)")
    }

    func testArgvAllowlistRejectsForeignFlagsAndShapes() {
        // Flags that would change what the root-owned node exposes or how it persists.
        for flag in ["-l", "--listeners", "--vpn-portal", "--accept-dns", "-d", "--daemon",
                     "--config-dir", "--socks5", "--port-forward", "--no-tun"] {
            XCTAssertNotNil(EasyTierSupervisor.argvRejection(for: [flag, "x"]), flag)
        }
        XCTAssertNotNil(EasyTierSupervisor.argvRejection(for: ["-r"]))                 // missing value
        XCTAssertNotNil(EasyTierSupervisor.argvRejection(for: ["10.0.0.9:11010"]))     // positional
        XCTAssertNotNil(EasyTierSupervisor.argvRejection(for: ["-i", "--hostname"]))    // value looks like a flag
        XCTAssertNil(EasyTierSupervisor.argvRejection(for: ["--mtu", "-1"]))            // negative number is a value
    }

    func testEasyTierBinarySignatureTrustRejectsUnsignedFiles() throws {
        let dir = URL(fileURLWithPath: NSTemporaryDirectory())
            .appendingPathComponent("TailRemote-easytier-signature-\(UUID().uuidString)")
        try FileManager.default.createDirectory(at: dir, withIntermediateDirectories: true)
        defer { try? FileManager.default.removeItem(at: dir) }

        // A file with no code information at all is rejected, whatever build we are running.
        let unsigned = dir.appendingPathComponent("easytier-core")
        try Data("#!/bin/sh\nexit 0\n".utf8).write(to: unsigned)
        try FileManager.default.setAttributes([.posixPermissions: 0o755], ofItemAtPath: unsigned.path)
        XCTAssertNil(EasyTierSupervisor.signingTeam(of: unsigned))
        XCTAssertFalse(EasyTierSupervisor.isTrustedEasyTierBinary(unsigned, ourTeam: "ABCDEFGHIJ"))
        XCTAssertFalse(EasyTierSupervisor.isTrustedEasyTierBinary(unsigned, ourTeam: ""))

        // A foreign team never matches the official-build policy.
        let own = URL(fileURLWithPath: CommandLine.arguments[0])
        XCTAssertFalse(EasyTierSupervisor.isTrustedEasyTierBinary(own, ourTeam: "FOREIGNTEAM"))

        // A Developer-ID build trusts its own team; an ad-hoc/unsigned local build has no team to
        // match, and then the policy is refusal (an administrator can opt into "any signed tool"
        // through /etc/tailremote/allow-unsigned-easytier, which the tests do not create).
        let ourTeam = EasyTierSupervisor.ourTeamIdentifier()
        if ourTeam.isEmpty {
            XCTAssertFalse(EasyTierSupervisor.isTrustedEasyTierBinary(own, ourTeam: ourTeam),
                           "an unsigned build must not hand root an unverifiable tool")
            XCTAssertTrue(EasyTierSupervisor.isTrustedEasyTierBinary(own, ourTeam: ourTeam, developerTrust: true),
                          "the administrator's marker is the documented local-build opt-in")
        } else {
            XCTAssertTrue(EasyTierSupervisor.isTrustedEasyTierBinary(own, ourTeam: ourTeam))
            XCTAssertFalse(EasyTierSupervisor.isTrustedEasyTierBinary(unsigned, ourTeam: ourTeam),
                           "a foreign or teamless tool never matches an official build")
        }
    }
}
