import Foundation
import XCTest
@testable import TailRemote

/// Fixtures captured from a live config-server join (EasyTier 2.6.4, 2026-12-19).
final class ETAccessTests: XCTestCase {
    private let nodeInfoJSON = """
    {
      "peer_id": 4013995673,
      "ipv4_addr": "10.10.10.99/24",
      "proxy_cidrs": [],
      "hostname": "tailremote-test-mac",
      "inst_id": "e310ed4d-a724-4b7d-a25f-725b4fc54c6f",
      "listeners": ["tcp://0.0.0.0:11010", "udp://0.0.0.0:11010"],
      "config": "hostname = \"tailremote-test-mac\"\ninstance_name = \"pr-test-net\"\ndhcp = true\n\n[network_identity]\nnetwork_name = \"pr-test-net\"\nnetwork_secret = \"pr-test-secret\"\n\n[[peer]]\nuri = \"tcp://relay.example:11010\"\n",
      "version": "2.6.4-8428a89d"
    }
    """

    private let peerJSON = """
    [
      {
        "cidr": "10.10.10.1/24",
        "ipv4": "10.10.10.1",
        "hostname": "tpe304s",
        "cost": "p2p",
        "lat_ms": "0.72",
        "loss_rate": "0.0%",
        "rx_bytes": "1.54 kB",
        "tx_bytes": "1.89 kB",
        "tunnel_proto": "tcp",
        "nat_type": "PortRestricted",
        "id": "3763624618",
        "version": "2.6.4-8428a89d"
      },
      {
        "cidr": "",
        "ipv4": "",
        "hostname": "PublicServer_relay-example",
        "cost": "p2p",
        "lat_ms": "-",
        "loss_rate": "-",
        "rx_bytes": "8.46 kB",
        "tx_bytes": "10.04 kB",
        "tunnel_proto": "tcp",
        "nat_type": "PortRestricted",
        "id": "46183220",
        "version": "2.6.4-8428a89d"
      },
      {
        "cidr": "10.10.10.3/24",
        "ipv4": "10.10.10.3",
        "hostname": "hermes",
        "cost": "relay",
        "lat_ms": "-",
        "loss_rate": "0.0%",
        "rx_bytes": "972 B",
        "tx_bytes": "1.16 kB",
        "tunnel_proto": "",
        "nat_type": "PortRestricted",
        "id": "3629458845",
        "version": "2.6.4-8428a89d"
      }
    ]
    """

    func testParseSelfNode() throws {
        let node = try ETAccess.parseSelfNode(Data(nodeInfoJSON.utf8))
        XCTAssertEqual(node.peerID, "4013995673")
        XCTAssertEqual(node.hostname, "tailremote-test-mac")
        XCTAssertEqual(node.ipv4, "10.10.10.99")
        XCTAssertEqual(node.version, "2.6.4-8428a89d")
    }

    func testParseSelfNodeEmptyIPv4IsNil() throws {
        let json = nodeInfoJSON.replacingOccurrences(of: "\"ipv4_addr\": \"10.10.10.99\"", with: "\"ipv4_addr\": \"\"")
        let node = try ETAccess.parseSelfNode(Data(json.utf8))
        XCTAssertNil(node.ipv4)
    }

    func testParsePeers() throws {
        let peers = try ETAccess.parsePeers(Data(peerJSON.utf8))
        XCTAssertEqual(peers.count, 3)

        let tpe = peers[0]
        XCTAssertEqual(tpe.hostname, "tpe304s")
        XCTAssertEqual(tpe.ipv4, "10.10.10.1")
        XCTAssertEqual(tpe.networkPath, "direct")
        XCTAssertEqual(tpe.latencyMs, 0.72)
        XCTAssertEqual(tpe.tunnelProto, "tcp")

        // TUN-less peer has no ipv4.
        XCTAssertNil(peers[1].ipv4)

        let relay = peers[2]
        XCTAssertEqual(relay.ipv4, "10.10.10.3")
        XCTAssertEqual(relay.networkPath, "relay")
        XCTAssertNil(relay.tunnelProto)
    }

    func testTailnetNodeSynthesis() throws {
        let peers = try ETAccess.parsePeers(Data(peerJSON.utf8))
        let node = try XCTUnwrap(ETAccess.tailnetNode(for: peers[0]))
        XCTAssertEqual(node.ID, "3763624618")
        XCTAssertEqual(node.DNSName, "tpe304s")
        XCTAssertEqual(node.TailscaleIPs, ["10.10.10.1"])
        XCTAssertEqual(node.networkPath, "direct")
        XCTAssertEqual(node.activeNetworkPath, "direct")

        let relayNode = try XCTUnwrap(ETAccess.tailnetNode(for: peers[2]))
        XCTAssertEqual(relayNode.networkPath, "relay:easytier")
        XCTAssertEqual(relayNode.activeNetworkPath, "relay:easytier")

        XCTAssertNil(ETAccess.tailnetNode(for: peers[1]))
    }

    func testLinkIdentifiesViewerByVirtualIP() throws {
        let peers = try ETAccess.parsePeers(Data(peerJSON.utf8))
        let link = try ETAccess.link(from: "10.10.10.1", addresses: ["10.10.10.99"], peers: peers)
        XCTAssertEqual(link.hostIPs, ["10.10.10.99"])
        XCTAssertEqual(link.viewer.hostname, "tpe304s")

        XCTAssertThrowsError(try ETAccess.link(from: "10.10.10.99", addresses: ["10.10.10.99"], peers: peers)) { error in
            XCTAssertEqual((error as? PlatformError)?.status, 409)
        }
        XCTAssertThrowsError(try ETAccess.link(from: "10.10.10.77", addresses: ["10.10.10.99"], peers: peers))
    }

    func testShareTokenDerivation() throws {
        let node = try ETAccess.parseSelfNode(Data(nodeInfoJSON.utf8))
        XCTAssertEqual(node.networkName, "pr-test-net")
        XCTAssertEqual(node.networkSecret, "pr-test-secret")
        let token = try XCTUnwrap(node.shareToken)
        XCTAssertEqual(token.count, DirectNetworkConfig.shortTokenLength)
        XCTAssertTrue(DirectNetworkConfig.isShortToken(token))
        // Deterministic: any node on the same network derives the same token.
        XCTAssertEqual(token, ETAccess.deriveShareToken(networkName: "pr-test-net", networkSecret: "pr-test-secret"))
    }

    func testLaunchArgumentsMatchDeploymentContract() {
        var config = ETAccess.Config()
        config.configServer = "tcp://relay.example:8002/user"
        XCTAssertEqual(
            config.launchArguments(defaultHostname: "feiying-mac"),
            ["--hostname", "feiying-mac", "--config-server", "tcp://relay.example:8002/user"]
        )
        // No built-in config server: enabling hosting without one is rejected upstream,
        // and the argument builder never emits a --config-server flag for an empty value.
        XCTAssertEqual(ETAccess.Config().launchArguments(defaultHostname: "m"), ["--hostname", "m"])
    }
}
