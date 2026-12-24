// Unit tests for the bundled EasyTier overlay: settings validation, stable virtual
// IPv4 derivation, easytier-cli JSON parsing and the internal status mapping.
//
// Build & run through CTest with -UnitTests, or standalone:
//   clang++ -std=c++20 -c windows/tests/test_easytier.cpp  (Windows-only: needs Winsock/DPAPI)
#include "EasyTier.h"
#include "EasyTierConfig.h"
#include "WakeOnLAN.h"

#include <algorithm>
#include <cstdio>
#include <cstdlib>
#include <string>
#include <vector>

using namespace tv;
using namespace tv::easytier;

static int g_checks = 0;

#define CHECK(cond)                                                                      \
    do {                                                                                 \
        ++g_checks;                                                                      \
        if (!(cond)) {                                                                   \
            std::fprintf(stderr, "FAIL %s:%d: %s\n", __FILE__, __LINE__, #cond);         \
            std::exit(1);                                                                \
        }                                                                                \
    } while (0)

static void testConfigServerUrlValidation() {
    std::string err;
    // Accepted: every scheme easytier-core's `-w` understands (core.rs:90-95,
    // IpScheme::Tcp/Udp/Ws/Wss), with an explicit host:port and an optional token path.
    CHECK(isValidConfigServerUrl("udp://et.example.com:22020/secret-token", &err));
    CHECK(isValidConfigServerUrl("tcp://192.168.4.20:22020/abc123", &err));
    CHECK(isValidConfigServerUrl("ws://10.0.0.5:22020/tok", &err));
    CHECK(isValidConfigServerUrl("wss://et.example.com:22020", &err));
    CHECK(isValidConfigServerUrl("udp://[2001:db8::1]:22020/tok", &err));
    CHECK(isValidConfigServerUrl("  udp://host.example:22020/tok  ", &err));

    // Rejected: the official bare-user-name shortcut and anything else that is not a
    // full URL (v1 accepts full URLs only).
    err.clear();
    CHECK(!isValidConfigServerUrl("myname", &err));
    CHECK(!err.empty());
    CHECK(!isValidConfigServerUrl("", &err));
    CHECK(!isValidConfigServerUrl("udp://host", &err));              // port required
    CHECK(!isValidConfigServerUrl("udp://host:0/x", &err));
    CHECK(!isValidConfigServerUrl("udp://host:65536/x", &err));
    CHECK(!isValidConfigServerUrl("http://host:22020/x", &err));     // not a core scheme
    CHECK(!isValidConfigServerUrl("ring://host:1/x", &err));
    CHECK(!isValidConfigServerUrl("udp://:22020/x", &err));
    CHECK(!isValidConfigServerUrl("udp://host:22020/a/b", &err));    // single token segment
    CHECK(!isValidConfigServerUrl("udp://host:22020/tok?x=1", &err));
    CHECK(!isValidConfigServerUrl("udp://host:22020/#frag", &err));

    // Redaction keeps the host/port but hides the token.
    CHECK(redactConfigServerUrl("udp://et.example.com:22020/s3cr3t") == "udp://et.example.com:22020/***");
    CHECK(redactConfigServerUrl("wss://et.example.com:22020") == "wss://et.example.com:22020");
}

static void testPeerNormalization() {
    auto tcp = normalizePeerEndpoint("1.2.3.4:11010");
    CHECK(tcp && *tcp == "tcp://1.2.3.4:11010");
    CHECK(normalizePeerEndpoint(" TCP://Example.COM:11010 ") &&
          *normalizePeerEndpoint(" TCP://Example.COM:11010 ") == "tcp://Example.COM:11010");
    CHECK(normalizePeerEndpoint("udp://et.example.com:11010") &&
          *normalizePeerEndpoint("udp://et.example.com:11010") == "udp://et.example.com:11010");
    CHECK(normalizePeerEndpoint("wss://et.example.com:11010") &&
          *normalizePeerEndpoint("wss://et.example.com:11010") == "wss://et.example.com:11010");
    CHECK(normalizePeerEndpoint("tcp://[2001:db8::5]:11010"));
    CHECK(!normalizePeerEndpoint("wg://host:11010"));
    CHECK(!normalizePeerEndpoint("1.2.3.4"));
    CHECK(!normalizePeerEndpoint("1.2.3.4:0"));
    CHECK(!normalizePeerEndpoint("host:port"));
    CHECK(!normalizePeerEndpoint("tcp://host:11010/extra"));
    CHECK(!normalizePeerEndpoint(""));

    const std::vector<std::string> expected{"tcp://1.2.3.4:11010", "udp://5.6.7.8:11011"};
    CHECK(parsePeerEndpoints("1.2.3.4:11010\nudp://5.6.7.8:11011") == expected);
    CHECK(parsePeerEndpoints("1.2.3.4:11010, udp://5.6.7.8:11011") == expected);
    CHECK(parsePeerEndpoints("1.2.3.4:11010; 1.2.3.4:11010\nudp://5.6.7.8:11011") == expected);
    std::string invalid;
    CHECK(parsePeerEndpoints("1.2.3.4:11010\nbogus-value", &invalid).size() == 1);
    CHECK(invalid == "bogus-value");
    CHECK(isNormalizedPeerEndpoint("tcp://1.2.3.4:11010"));
    CHECK(!isNormalizedPeerEndpoint("1.2.3.4:11010"));
}

static void testFieldValidation() {
    CHECK(isValidNetworkName("office-net_1.2"));
    CHECK(!isValidNetworkName(""));
    CHECK(!isValidNetworkName("office network"));
    CHECK(!isValidNetworkName(std::string(65, 'a')));
    CHECK(isValidHostname("Studio Mac"));
    CHECK(!isValidHostname("bad*name"));
    CHECK(isValidSubnet("10.126.126.0/24"));
    CHECK(!isValidSubnet("10.126.126.0/33"));
    CHECK(isValidVirtualIpv4("10.126.126.7", "10.126.126.0/24"));
    CHECK(!isValidVirtualIpv4("10.126.126.0", "10.126.126.0/24"));   // network address
    CHECK(!isValidVirtualIpv4("10.126.126.255", "10.126.126.0/24")); // broadcast
    CHECK(!isValidVirtualIpv4("10.126.127.7", "10.126.126.0/24"));   // outside
    CHECK(isValidMtu(kDefaultMtu) && isValidMtu(0) && isValidMtu(1360));
    CHECK(!isValidMtu(100) && !isValidMtu(1600));
}

static void testStableIPv4() {
    const std::vector<uint32_t> none;
    uint32_t first = 0, again = 0;
    CHECK(deriveStableIPv4("{1f2e3d4c-5b6a-7988-99aa-bbccddeeff00}", kDefaultSubnet, none, first));
    CHECK(deriveStableIPv4("{1f2e3d4c-5b6a-7988-99aa-bbccddeeff00}", kDefaultSubnet, none, again));
    CHECK(first == again);
    // The derived address is always a usable host address inside the subnet.
    CHECK(first != 0u);
    uint32_t net = 0, mask = 0;
    uint8_t prefix = 0;
    CHECK(wol::parseCIDR(kDefaultSubnet, net, mask, prefix));
    CHECK((first & mask) == net);
    CHECK(first != net && first != (net | ~mask));

    // A different machine identity lands somewhere else in the same range.
    uint32_t other = 0;
    CHECK(deriveStableIPv4("{00000000-0000-0000-0000-000000000001}", kDefaultSubnet, none, other));
    CHECK(other != first);

    // Collisions are skipped by probing forward inside the usable range.
    uint32_t moved = 0;
    CHECK(deriveStableIPv4("{1f2e3d4c-5b6a-7988-99aa-bbccddeeff00}", kDefaultSubnet, {first}, moved));
    CHECK(moved != first);
    CHECK((moved & mask) == net && moved != net && moved != (net | ~mask));
    CHECK(deriveStableIPv4("{1f2e3d4c-5b6a-7988-99aa-bbccddeeff00}", kDefaultSubnet, {moved}, again));
    CHECK(again == first);  // skipping the neighbour lands back on the own address

    // A full range fails cleanly instead of looping forever.
    std::vector<uint32_t> all;
    for (uint32_t i = 1; i < 255; ++i) all.push_back(net + i);
    uint32_t unused = 0;
    CHECK(!deriveStableIPv4("{1f2e3d4c-5b6a-7988-99aa-bbccddeeff00}", kDefaultSubnet, all, unused));

    CHECK(!deriveStableIPv4("", kDefaultSubnet, none, unused));
    CHECK(!deriveStableIPv4("id", "not-a-cidr", none, unused));

    // Configured override wins over the derived address.
    Config cfg;
    cfg.subnet = kDefaultSubnet;
    cfg.virtualIpv4 = "10.126.126.77";
    CHECK(assignedVirtualIPv4(cfg, "machine", none) == "10.126.126.77");
    cfg.virtualIpv4 = "192.168.1.5";  // outside the range: ignored, derivation wins
    CHECK(assignedVirtualIPv4(cfg, "machine", none) == assignedVirtualIPv4(Config{}, "machine", none));

    // Configured endpoints' addresses are handed to the derivation as "taken".
    Config pcfg;
    pcfg.peers = {"tcp://10.126.126.9:11010", "udp://203.0.113.7:11010"};
    auto taken = peerAddressHostOrders(pcfg.peers);
    uint32_t takenAddr = 0;
    CHECK(wol::parseIPv4("10.126.126.9", takenAddr));
    CHECK(taken.size() == 2);
    CHECK(std::find(taken.begin(), taken.end(), takenAddr) != taken.end());
    uint32_t derived = 0;
    CHECK(deriveStableIPv4("machine", kDefaultSubnet, taken, derived));
    CHECK(derived != takenAddr);
}

static void testLaunchPlan() {
    const std::string machine = "{1f2e3d4c-5b6a-7988-99aa-bbccddeeff00}";
    Config cfg;
    cfg.enabled = false;
    auto off = buildLaunchPlan(cfg, machine, {});
    CHECK(!off.ok());
    CHECK(!off.error.empty());

    cfg = Config{};
    cfg.enabled = true;
    cfg.mode = ConfigMode::ConfigServer;
    cfg.configServerUrl = "udp://et.example.com:22020/tok";
    auto server = buildLaunchPlan(cfg, machine, {});
    CHECK(server.ok());
    // Mode A sends only the config server plus the fixed RPC portal: everything else
    // (name/secret, peers, IPv4, mtu, ACL) is pushed by the config server.
    CHECK(server.args.size() == 4);
    CHECK(server.args[0] == "-r" && server.args[1] == "15888");
    CHECK(server.args[2] == "-w" && server.args[3] == "udp://et.example.com:22020/tok");
    CHECK(server.virtualIpv4.empty());

    cfg.configServerUrl = "nope";
    auto bad = buildLaunchPlan(cfg, machine, {});
    CHECK(!bad.ok());

    cfg = Config{};
    cfg.enabled = true;
    cfg.mode = ConfigMode::Manual;
    cfg.networkName = "office";
    cfg.networkSecret = "shh";
    cfg.peers = {"tcp://1.2.3.4:11010", "udp://5.6.7.8:11011"};
    cfg.hostname = "Studio PC";
    auto manual = buildLaunchPlan(cfg, machine, {});
    CHECK(manual.ok());
    auto valueOf = [&](std::string_view flag) -> std::string {
        for (size_t i = 0; i + 1 < manual.args.size(); ++i)
            if (manual.args[i] == flag) return manual.args[i + 1];
        return {};
    };
    CHECK(valueOf("-p") == "tcp://1.2.3.4:11010,udp://5.6.7.8:11011");
    CHECK(valueOf("--network-name") == "office");
    CHECK(valueOf("--network-secret") == "shh");
    CHECK(valueOf("--hostname") == "Studio PC");
    CHECK(valueOf("-r") == "15888");
    const std::string ipv4 = valueOf("-i");
    CHECK(!ipv4.empty() && wol::ipInSubnet(ipv4, kDefaultSubnet));
    CHECK(manual.virtualIpv4 == ipv4);
    // The default MTU matches easytier-core, so it is not passed explicitly.
    CHECK(valueOf("--mtu").empty());
    cfg.mtu = 1360;
    auto withMtu = buildLaunchPlan(cfg, machine, {});
    std::string mtuArg;
    for (size_t i = 0; i + 1 < withMtu.args.size(); ++i)
        if (withMtu.args[i] == "--mtu") mtuArg = withMtu.args[i + 1];
    CHECK(mtuArg == "1360");

    cfg.peers.clear();
    cfg.networkSecret.clear();
    auto lone = buildLaunchPlan(cfg, machine, {});
    CHECK(lone.ok());  // a node with no peers can still be dialed by others
    for (const auto& a : lone.args) CHECK(a != "-p" && a != "--network-secret");

    Config bad2;
    bad2.enabled = true;
    bad2.networkName = "";
    CHECK(!buildLaunchPlan(bad2, machine, {}).ok());
}

static void testConfigUpdateParsing() {
    auto doc = JsonDoc::parse(R"JSON({
        "enabled": true,
        "mode": "configServer",
        "configServerUrl": "udp://et.example.com:22020/tok",
        "peers": ["1.2.3.4:11010", "udp://5.6.7.8:11011"],
        "networkName": "office",
        "networkSecret": "shh",
        "subnet": "10.20.30.0/24",
        "virtualIpv4": "10.20.30.9",
        "hostname": "Studio",
        "mtu": 1360
    })JSON");
    Update update;
    std::string err;
    CHECK(parseUpdate(doc.root(), update, &err));
    CHECK(update.enabled && *update.enabled);
    CHECK(update.mode && *update.mode == ConfigMode::ConfigServer);
    CHECK(update.peers && update.peers->size() == 2);
    CHECK(update.peers && (*update.peers)[0] == "tcp://1.2.3.4:11010");
    CHECK(update.networkSecret && *update.networkSecret == "shh");
    CHECK(update.mtu && *update.mtu == 1360);

    Config cfg;
    applyUpdate(cfg, update);
    CHECK(cfg.enabled && cfg.mode == ConfigMode::ConfigServer);
    CHECK(cfg.virtualIpv4 == "10.20.30.9");
    CHECK(validate(cfg, &err));

    // Invalid values are rejected with a message instead of being stored.
    auto badDoc = JsonDoc::parse(R"JSON({"subnet":"10.20.30.0/40"})JSON");
    Update badUpdate;
    Config badCfg;
    CHECK(parseUpdate(badDoc.root(), badUpdate, &err));
    applyUpdate(badCfg, badUpdate);
    CHECK(!validate(badCfg, &err));
    CHECK(!err.empty());

    auto badMode = JsonDoc::parse(R"JSON({"mode":"vpn"})JSON");
    Update ignored;
    CHECK(!parseUpdate(badMode.root(), ignored, &err));

    // Peers may also arrive as one text block (the panel's multi-line field).
    auto textDoc = JsonDoc::parse(R"JSON({"peers":"1.2.3.4:11010\n tcp://5.6.7.8:11011\n"})JSON");
    Update textUpdate;
    CHECK(parseUpdate(textDoc.root(), textUpdate, &err));
    CHECK(textUpdate.peers && textUpdate.peers->size() == 2);

    auto badPeer = JsonDoc::parse(R"JSON({"peers":["not-a-node"]})JSON");
    Update badPeerUpdate;
    CHECK(!parseUpdate(badPeer.root(), badPeerUpdate, &err));
    CHECK(err.find("not-a-node") != std::string::npos);
}

static void testCostToNetworkPath() {
    // easytier-cli renders cost as "p2p" for cost == 1 and "relay(<n>)" above that
    // (utils/string.rs:1-7), and the local row as "Local".
    CHECK(networkPathForCost("p2p", "studio") == "direct");
    CHECK(networkPathForCost("relay(2)", "gateway-host") == "relay:gateway-host");
    CHECK(networkPathForCost("relay(3)", "") == "relay");
    CHECK(networkPathForCost("Local", "this PC").empty());
    CHECK(networkPathForCost("", "x") == "relay");
    // Latency strings come back as "12.34" from the CLI table item.
    CHECK(parseLatencyMs("12.34") && *parseLatencyMs("12.34") == 12);
    CHECK(parseLatencyMs("0") && *parseLatencyMs("0") == 1);
    CHECK(!parseLatencyMs("-"));
    CHECK(!parseLatencyMs(""));
    CHECK(!parseLatencyMs("n/a"));
}

static void testPeerJsonParsing() {
    // Canned payload using the exact `easytier-cli -o json peer` field names
    // (PeerTableItem: cidr, ipv4, hostname, cost, lat_ms, loss_rate, rx_bytes,
    // tx_bytes, tunnel_proto, nat_type, id, version - easytier-cli.rs:1307-1345).
    const char* json = R"JSON([
      {"cidr":"10.126.126.5/32","ipv4":"10.126.126.5","hostname":"This PC","cost":"Local",
       "lat_ms":"-","loss_rate":"-","rx_bytes":"-","tx_bytes":"-","tunnel_proto":"-",
       "nat_type":"Unknown","id":"33879320","version":"v2.6.4"},
      {"cidr":"10.126.126.9/32","ipv4":"10.126.126.9","hostname":"studio-mac","cost":"p2p",
       "lat_ms":"8.42","loss_rate":"0.0%","rx_bytes":"1.2 MB","tx_bytes":"3.4 MB",
       "tunnel_proto":"udp","nat_type":"PortRestricted","id":"17774201","version":"v2.6.4"},
      {"cidr":"10.126.126.11/32","ipv4":"10.126.126.11","hostname":"kitchen-pc","cost":"relay(2)",
       "lat_ms":"42.00","loss_rate":"1.5%","rx_bytes":"0 B","tx_bytes":"0 B",
       "tunnel_proto":"kcp","nat_type":"Symmetric","id":"25594710","version":"v2.6.4"},
      {"cidr":"","ipv4":"","hostname":"","cost":"p2p","lat_ms":"0.00","loss_rate":"0.0%",
       "rx_bytes":"0 B","tx_bytes":"0 B","tunnel_proto":"","nat_type":"Unknown","id":"1","version":"unknown"}
    ])JSON";
    std::vector<PeerRow> rows;
    std::string err;
    CHECK(parsePeerJson(json, rows, &err));
    CHECK(rows.size() == 3);  // the empty row is dropped defensively
    CHECK(rows[0].ipv4 == "10.126.126.5" && rows[0].cost == "Local");
    CHECK(rows[0].id == "33879320");
    CHECK(rows[1].hostname == "studio-mac" && rows[1].tunnelProto == "udp");
    CHECK(rows[1].natType == "PortRestricted" && rows[1].version == "v2.6.4");
    CHECK(rows[2].lossRate == "1.5%" && rows[2].latMs == "42.00");
    CHECK(networkPathForCost(rows[1].cost, rows[1].hostname) == "direct");
    CHECK(networkPathForCost(rows[2].cost, rows[2].hostname) == "relay:kitchen-pc");

    // A numeric id (older/other renderings) is still accepted.
    CHECK(parsePeerJson(R"JSON([{"ipv4":"10.126.126.12","hostname":"n","id":42,"cost":"p2p"}])JSON", rows, &err));
    CHECK(rows.size() == 1 && rows[0].id == "42");

    // Defensive: wrong shapes never throw and are reported instead.
    CHECK(!parsePeerJson("{}", rows, &err));
    CHECK(!parsePeerJson("not json", rows, &err));
    CHECK(!err.empty());
    CHECK(parsePeerJson("[]", rows, &err));
    CHECK(rows.empty());
}

static void testNodeJsonParsing() {
    // `node -o json` serializes the NodeInfo proto (proto/api_instance.proto:93-107) and its
    // `ipv4_addr` carries the subnet prefix - measured in
    // .thinkrail/context/_work/et/evidence/v-node-info.json. The adapter must hand the bare
    // address to the listener bind, the Host check and the share URL.
    NodeRow node;
    std::string err;
    const char* json = R"JSON({
      "peer_id": 33879320,
      "ipv4_addr": "10.126.126.5/24",
      "proxy_cidrs": ["192.168.40.0/24"],
      "hostname": "this-pc",
      "inst_id": "c1b0a1f2-1111-2222-3333-444455556666",
      "listeners": ["tcp://0.0.0.0:11010"],
      "version": "v2.6.4"
    })JSON";
    CHECK(parseNodeJson(json, node, &err));
    CHECK(node.peerId == 33879320u);
    CHECK(node.ipv4 == "10.126.126.5");
    CHECK(node.hostname == "this-pc");
    CHECK(node.instanceId.size() > 0);
    CHECK(node.proxyCidrs.size() == 1 && node.proxyCidrs[0] == "192.168.40.0/24");

    // A bare address stays as-is; a malformed one is dropped rather than passed downstream.
    NodeRow bare;
    CHECK(parseNodeJson(R"JSON({"ipv4_addr":"10.126.126.5"})JSON", bare, &err));
    CHECK(bare.ipv4 == "10.126.126.5");
    NodeRow junk;
    CHECK(parseNodeJson(R"JSON({"ipv4_addr":"not-an-ip/24"})JSON", junk, &err));
    CHECK(junk.ipv4.empty());
    NodeRow empty;
    CHECK(!parseNodeJson("[]", empty, &err));
    CHECK(parseNodeJson(R"JSON({"hostname":"x"})JSON", empty, &err));
    CHECK(empty.ipv4.empty());
}

static void testOverlayUrlsAndAllowlist() {
    CHECK(overlayBaseURL("10.126.126.5") == "http://10.126.126.5:7443");
    CHECK(overlayShareURL("10.126.126.5", "A3K9M7") == "http://10.126.126.5:7443/t/A3K9M7");
    CHECK(overlayQRURL("10.126.126.5", "A3K9M7") == "HTTP://10.126.126.5:7443/T/A3K9M7");
    CHECK(overlayShareURL("", "A3K9M7").empty());
    CHECK(peerDeviceProbeURL("10.126.126.9") == "http://10.126.126.9:7443/api/device");

    Config cfg;
    cfg.subnet = "10.126.126.0/24";
    Overlay o;
    o.peerIpv4s = {"10.126.126.9", "10.126.126.11"};
    auto cidrs = allowlistCidrs(cfg, o, "10.126.126.5");
    CHECK(cidrs.size() == 4);  // subnet + two peers + own /32
    bool hasSubnet = false, hasPeer = false, hasOwn = false;
    for (const auto& c : cidrs) {
        if (c == "10.126.126.0/24") hasSubnet = true;
        if (c == "10.126.126.9/32") hasPeer = true;
        if (c == "10.126.126.5/32") hasOwn = true;
    }
    CHECK(hasSubnet && hasPeer && hasOwn);

    // The allowlist is capped at the tailrtc limit.
    Overlay many;
    for (int i = 1; i <= 200; ++i) many.peerIpv4s.push_back("10.126.126." + std::to_string(i % 250 + 2));
    auto capped = allowlistCidrs(cfg, many, "10.126.126.5");
    CHECK(capped.size() <= 64);
    CHECK(!capped.empty());

    // Invalid subnet config still yields a usable (peer-only) list.
    Config broken;
    broken.subnet = "nonsense";
    auto fallback = allowlistCidrs(broken, o, "10.126.126.5");
    CHECK(fallback.size() == 3);
}

int main() {
    testConfigServerUrlValidation();
    testPeerNormalization();
    testFieldValidation();
    testStableIPv4();
    testLaunchPlan();
    testConfigUpdateParsing();
    testCostToNetworkPath();
    testPeerJsonParsing();
    testNodeJsonParsing();
    testOverlayUrlsAndAllowlist();
    std::printf("test_easytier: %d checks passed\n", g_checks);
    return 0;
}
