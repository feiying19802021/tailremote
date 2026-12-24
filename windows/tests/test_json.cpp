#include "../host/json/Json.h"

#include <cmath>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <limits>
#include <string>
#include <vector>

using namespace tv;

static int g_checks = 0;

#define CHECK(cond)                                                                      \
    do {                                                                                 \
        ++g_checks;                                                                      \
        if (!(cond)) {                                                                   \
            std::fprintf(stderr, "FAIL %s:%d: %s\n", __FILE__, __LINE__, #cond);         \
            std::exit(1);                                                                \
        }                                                                                \
    } while (0)

static void testEasyTierCliJsonRoundTrip() {
    // Shapes parsed by EasyTier.cpp: `easytier-cli -o json peer` (array) and
    // `node -o json` (NodeInfo object), plus an id-keyed instance map.
    const std::string peerRows = R"JSON([
  {"cidr":"10.126.126.9/32","ipv4":"10.126.126.9","hostname":"studio-mac","cost":"p2p",
   "lat_ms":"8.42","loss_rate":"0.0%","rx_bytes":123456789012,"tx_bytes":9876543210,
   "tunnel_proto":"udp","nat_type":"PortRestricted","id":"17774201","version":"v2.6.4"},
  {"cidr":"10.126.126.11/32","ipv4":"10.126.126.11","hostname":"kitchen-pc","cost":"relay(2)",
   "lat_ms":"42.00","loss_rate":"1.5%","rx_bytes":0,"tx_bytes":0,
   "tunnel_proto":"kcp","nat_type":"Symmetric","id":25594710,"version":"v2.6.4"},
  {"cidr":"","ipv4":"","hostname":"","cost":"p2p","lat_ms":"0","loss_rate":"0%",
   "tunnel_proto":null,"nat_type":"Unknown","id":"1","version":"unknown"}
])JSON";

    auto doc = JsonDoc::parse(peerRows);
    CHECK(static_cast<bool>(doc));
    CHECK(doc.isArray());
    CHECK(!doc.isObject());

    auto root = doc.root();
    CHECK(root.size() == 3);
    std::vector<JsonVal> rows;
    root.forEachArray([&](JsonVal row) {
        CHECK(row.isObject());
        rows.push_back(row);
    });
    CHECK(rows.size() == 3);
    CHECK(rows[0].str("ipv4") == "10.126.126.9");
    CHECK(rows[0].str("hostname") == "studio-mac");
    CHECK(rows[0].str("id") == "17774201");
    CHECK(rows[0]["rx_bytes"].isInt());
    CHECK(rows[0].i64("rx_bytes") == 123456789012LL);
    CHECK(rows[0].i64("tx_bytes") == 9876543210LL);
    // The peer id may also be rendered as a number.
    CHECK(rows[1].str("cost") == "relay(2)");
    CHECK(rows[1]["id"].isInt());
    CHECK(rows[1].i64("id") == 25594710LL);
    // Null members behave like missing ones for the defensive parser.
    CHECK(rows[2]["tunnel_proto"].isNull());
    CHECK(rows[2].str("tunnel_proto", "-") == "-");
    CHECK(!rows[2].contains("NonExistent"));
    CHECK(rows[2]["NonExistent"].isNull());

    // `node -o json` (NodeInfo): nested objects, string arrays and integers.
    const std::string node = R"JSON({
  "peer_id": 33879320,
  "ipv4_addr": "10.126.126.5/24",
  "proxy_cidrs": ["192.168.40.0/24", ""],
  "hostname": "this-pc",
  "inst_id": "c1b0a1f2-1111-2222-3333-444455556666",
  "listeners": ["tcp://0.0.0.0:11010"],
  "stun_info": { "udp_nat_type": "PortRestricted", "public_ip": ["203.0.113.9"], "latency_ms": 12 },
  "version": "v2.6.4"
})JSON";
    auto nodeDoc = JsonDoc::parse(node);
    CHECK(nodeDoc.isObject());
    auto n = nodeDoc.root();
    CHECK(n.i64("peer_id") == 33879320LL);
    CHECK(n.str("ipv4_addr") == "10.126.126.5/24");
    std::vector<std::string> cidrs;
    n["proxy_cidrs"].forEachArray([&](JsonVal v) {
        CHECK(v.isString());
        cidrs.push_back(v.str());
    });
    CHECK(cidrs.size() == 2);
    CHECK(cidrs[0] == "192.168.40.0/24");
    CHECK(n["stun_info"].isObject());
    CHECK(n["stun_info"].str("udp_nat_type") == "PortRestricted");
    CHECK(n["stun_info"].i32("latency_ms") == 12);
    CHECK(n["stun_info"]["public_ip"].size() == 1);

    // Round-trip compact and pretty
    auto compact = doc.dump(false);
    auto pretty = doc.dump(true);
    auto reparsed1 = JsonDoc::parse(compact);
    auto reparsed2 = JsonDoc::parse(pretty);
    CHECK(static_cast<bool>(reparsed1));
    CHECK(static_cast<bool>(reparsed2));
    CHECK(reparsed1.dump(false) == compact);
    CHECK(reparsed2.dump(true) == pretty);
}

static void testLatestJsonUnicodeAndEscapes() {
    // Realistic latest.json with CJK, emoji, quotes, backslashes, surrogate pairs
    const std::string utf8Json =
        "{\"version\":\"1.2.3\",\"notes\":\"\xE6\x9B\xB4\xE6\x96\xB0\xE6\x97\xA5\xE5\xBF\x97: "
        "\xF0\x9F\x9A\x80 \xE6\x97\xA5\xE6\x9C\xAC\xE8\xAA\x9E \xED\x95\x9C\xEA\xB5\xAD\xEC\x96\xB4\\n"
        "Line 2 \\\"quoted\\\" C:\\\\Program Files\\\\TailRemote\\/bin\\t\\b\\f\\r\","
        "\"surrogate\":\"\\uD83D\\uDE80\\u4E2D\\u6587\","
        "\"urls\":[\"https://example.com/a\",\"https://example.com/b\"]}";

    auto doc = JsonDoc::parse(utf8Json);
    CHECK(static_cast<bool>(doc));
    CHECK(doc["version"].str() == "1.2.3");
    CHECK(doc["surrogate"].str() == "\xF0\x9F\x9A\x80\xE4\xB8\xAD\xE6\x96\x87");
    CHECK(doc["notes"].str().find("\"quoted\"") != std::string::npos);
    CHECK(doc["notes"].str().find("C:\\Program Files\\TailRemote/bin\t\b\f\r") != std::string::npos);

    // Re-parse dumped UTF-8 JSON and verify exact UTF-8 equality
    auto reparsed = JsonDoc::parse(doc.dump(false));
    CHECK(static_cast<bool>(reparsed));
    CHECK(reparsed["notes"].str() == doc["notes"].str());
    CHECK(reparsed["surrogate"].str() == doc["surrogate"].str());

    // Embedded NUL and control characters
    auto nulDoc = JsonDoc::parse(R"({"s":"a\u0000b\u0001c\u001fd"})");
    CHECK(static_cast<bool>(nulDoc));
    std::string expected = std::string("a", 1) + std::string("\0", 1) + "b\x01" + "c\x1f" + "d";
    CHECK(nulDoc["s"].str() == expected);
    auto nulDumped = nulDoc.dump(false);
    CHECK(nulDumped == R"({"s":"a\u0000b\u0001c\u001fd"})");
    auto nulReparsed = JsonDoc::parse(nulDumped);
    CHECK(static_cast<bool>(nulReparsed));
    CHECK(nulReparsed["s"].str() == expected);
}

static void testPrettyPrinting() {
    auto doc = MutJsonDoc::object();
    auto r = doc.root();
    r.set("a", 1);
    r.addObj("emptyObj");
    r.addArr("emptyArr");
    auto arr = r.addArr("items");
    arr.push("x").push(true);
    auto sub = arr.pushObj();
    sub.set("k", "v");

    const std::string expectedPretty =
        "{\n"
        "  \"a\": 1,\n"
        "  \"emptyObj\": {},\n"
        "  \"emptyArr\": [],\n"
        "  \"items\": [\n"
        "    \"x\",\n"
        "    true,\n"
        "    {\n"
        "      \"k\": \"v\"\n"
        "    }\n"
        "  ]\n"
        "}";
    CHECK(doc.dump(true) == expectedPretty);

    const std::string expectedCompact =
        R"({"a":1,"emptyObj":{},"emptyArr":[],"items":["x",true,{"k":"v"}]})";
    CHECK(doc.dump(false) == expectedCompact);
}

static void testNumbers() {
    const std::string j = R"({
        "zero": 0,
        "negZero": -0,
        "i64Min": -9223372036854775808,
        "i64Max": 9223372036854775807,
        "u64Mid": 9223372036854775808,
        "u64Max": 18446744073709551615,
        "bigPos": 18446744073709551616,
        "bigNeg": -9223372036854775809,
        "pi": 3.141592653589793,
        "sciPos": 1.5e+10,
        "sciNeg": -2.5E-6,
        "underflow": 1e-400
    })";
    auto doc = JsonDoc::parse(j);
    CHECK(static_cast<bool>(doc));
    CHECK(doc["zero"].isInt());
    CHECK(doc["zero"].i64() == 0);
    CHECK(doc["negZero"].isInt());
    CHECK(doc["negZero"].i64() == 0);
    CHECK(doc["i64Min"].isInt());
    CHECK(doc["i64Min"].i64() == std::numeric_limits<int64_t>::min());
    CHECK(doc["i64Max"].isInt());
    CHECK(doc["i64Max"].i64() == std::numeric_limits<int64_t>::max());
    CHECK(doc["u64Mid"].isInt());
    CHECK(doc["u64Max"].isInt());
    CHECK(doc["bigPos"].isNum() && !doc["bigPos"].isInt());
    CHECK(doc["bigNeg"].isNum() && !doc["bigNeg"].isInt());
    CHECK(std::abs(doc["pi"].num() - 3.141592653589793) < 1e-15);
    CHECK(doc["pi"].i32() == 3);
    CHECK(std::abs(doc["sciPos"].num() - 1.5e10) < 1.0);
    CHECK(std::abs(doc["sciNeg"].num() - (-2.5e-6)) < 1e-15);
    CHECK(doc["underflow"].num() == 0.0);

    // Check uint64_t exact round-trip in dump
    auto dumped = doc.dump(false);
    CHECK(dumped.find("18446744073709551615") != std::string::npos);
    CHECK(dumped.find("-9223372036854775808") != std::string::npos);

    // Huge mantissa with negative exponent still overflows -> must reject; tiny decimal without exponent -> 0.0
    std::string hugeNegExp = "1" + std::string(400, '0') + "e-1";
    CHECK(!static_cast<bool>(JsonDoc::parse(hugeNegExp)));
    std::string tinyFrac = "0." + std::string(400, '0') + "1";
    auto tinyDoc = JsonDoc::parse(tinyFrac);
    CHECK(static_cast<bool>(tinyDoc) && tinyDoc.root().num() == 0.0);

    // NaN / +Inf / -Inf serialize as null
    auto m = MutJsonDoc::object();
    m.root()
        .set("nan", std::numeric_limits<double>::quiet_NaN())
        .set("inf", std::numeric_limits<double>::infinity())
        .set("ninf", -std::numeric_limits<double>::infinity())
        .set("u16", static_cast<uint16_t>(65535))
        .set("u64", std::numeric_limits<uint64_t>::max());
    CHECK(m.dump(false) ==
          R"({"nan":null,"inf":null,"ninf":null,"u16":65535,"u64":18446744073709551615})");
}

static void testMalformedJsonRejection() {
    const char* bad[] = {
        "",
        "   \t\r\n  ",
        "{",
        "}",
        "[",
        "]",
        "{}{}",
        "123 456",
        "true false",
        "[1,]",
        "{\"a\":1,}",
        "{\"a\"}",
        "{\"a\":}",
        "{a:1}",
        "'hello'",
        "01",
        "-01",
        "00",
        "+1",
        "1.",
        ".5",
        "-",
        "1e",
        "1e+",
        "1E-",
        "1e400",
        "-1e400",
        "NaN",
        "Infinity",
        "-Infinity",
        "undefined",
        "True",
        "FALSE",
        "NULL",
        "\"unterminated",
        "\"line\nbreak\"",
        "\"tab\there\"",
        "\"ctrl\x01\"",
        "\"\\a\"",
        "\"\\x20\"",
        "\"\\'\"",
        "\"\\u123\"",
        "\"\\u123g\"",
        "\"\\uD800\"",
        "\"\\uD83Dabc\"",
        "\"\\uDC00\"",
        "\"\\uD800\\u0041\"",
        "\x0b{}",
        "\x0c{}",
        "[,]",
        "{\"a\":1 \"b\":2}",
    };
    for (const char* s : bad) {
        auto d = JsonDoc::parse(s);
        if (static_cast<bool>(d)) {
            std::fprintf(stderr, "Should have rejected: %s\n", s);
            CHECK(false);
        }
    }
}

static void testNestingDepthGuard() {
    auto makeNestedArrays = [](int depth) {
        std::string s(static_cast<size_t>(depth), '[');
        s.append(static_cast<size_t>(depth), ']');
        return s;
    };
    auto makeNestedObjects = [](int depth) {
        std::string s;
        for (int i = 0; i < depth; ++i) s += "{\"a\":";
        s += "1";
        s.append(static_cast<size_t>(depth), '}');
        return s;
    };

    CHECK(static_cast<bool>(JsonDoc::parse(makeNestedArrays(64))));
    CHECK(!static_cast<bool>(JsonDoc::parse(makeNestedArrays(65))));
    CHECK(!static_cast<bool>(JsonDoc::parse(makeNestedArrays(500))));

    CHECK(static_cast<bool>(JsonDoc::parse(makeNestedObjects(64))));
    CHECK(!static_cast<bool>(JsonDoc::parse(makeNestedObjects(65))));
    CHECK(!static_cast<bool>(JsonDoc::parse(makeNestedObjects(500))));
}

static void testDuplicateKeys() {
    auto doc = JsonDoc::parse(R"({"a":1,"b":2,"a":3,"c":4,"b":5})");
    CHECK(static_cast<bool>(doc));
    CHECK(doc.root().size() == 3);
    CHECK(doc["a"].i32() == 3);
    CHECK(doc["b"].i32() == 5);
    CHECK(doc["c"].i32() == 4);
    CHECK(doc.dump(false) == R"({"a":3,"b":5,"c":4})");
}

static void testMutCopyRawAndMutations() {
    auto statusDoc = JsonDoc::parse(R"({"name":"PC","networkError":"old","displays":[{"id":1}]})");
    CHECK(static_cast<bool>(statusDoc));

    auto enriched = MutJsonDoc::parseObjectOrEmpty(R"({"name":"PC","networkError":"old","displays":[{"id":1}]})");
    auto root = enriched.root();
    root.erase("networkError");
    root.set("running", true).set("ready", true);
    root.set("name", "PC-Renamed"); // overwrite in place
    auto arr = root.addArr("actionRequired");
    arr.push("step1").push(std::string_view("step2"));

    // Pointer stability when adding many sibling objects (forces vector reallocation)
    auto first = root.addObj("first");
    for (int i = 0; i < 64; ++i) {
        std::string k = "pad_" + std::to_string(i);
        root.set(k.c_str(), i);
    }
    first.set("stillValid", true);

    auto out = enriched.dump(false);
    auto reparsed = JsonDoc::parse(out);
    CHECK(static_cast<bool>(reparsed));
    CHECK(reparsed["name"].str() == "PC-Renamed");
    CHECK(!reparsed.root().contains("networkError"));
    CHECK(reparsed["running"].boolean() == true);
    CHECK(reparsed["first"]["stillValid"].boolean() == true);
    CHECK(reparsed["actionRequired"].size() == 2);

    // Empty doc dump
    JsonDoc emptyDoc;
    CHECK(emptyDoc.dump() == "{}");

    // MutJsonDoc::parseObjectOrEmpty
    auto m1 = MutJsonDoc::parseObjectOrEmpty(R"({"k":1})");
    m1.root().set("k2", 2);
    CHECK(m1.dump() == R"({"k":1,"k2":2})");

    auto m2 = MutJsonDoc::parseObjectOrEmpty("[1,2,3]");
    CHECK(m2.dump() == "{}");
    auto m3 = MutJsonDoc::parseObjectOrEmpty("{invalid");
    CHECK(m3.dump() == "{}");
    auto m4 = MutJsonDoc::parseObjectOrEmpty("");
    CHECK(m4.dump() == "{}");

    // Move semantics
    auto movedDoc = std::move(statusDoc);
    CHECK(!static_cast<bool>(statusDoc));
    CHECK(static_cast<bool>(movedDoc));
    CHECK(movedDoc["name"].str() == "PC");
}

static void testInvalidUtf8Rejection() {
    const std::string bad[] = {
        std::string("\"\x80\""),                 // lone continuation byte
        std::string("\"\xC0\xAF\""),             // overlong 2-byte '/'
        std::string("\"\xC1\xBF\""),             // overlong 2-byte
        std::string("\"\xE0\x80\xAF\""),         // overlong 3-byte
        std::string("\"\xED\xA0\x80\""),         // UTF-8 encoded high surrogate U+D800
        std::string("\"\xED\xBF\xBF\""),         // UTF-8 encoded low surrogate U+DFFF
        std::string("\"\xF0\x80\x80\xAF\""),     // overlong 4-byte
        std::string("\"\xF4\x90\x80\x80\""),     // U+110000 (> U+10FFFF)
        std::string("\"\xF5\x80\x80\x80\""),     // invalid lead >= 0xF5
        std::string("\"\xC2\""),                 // truncated 2-byte
        std::string("\"\xE2\x82\""),             // truncated 3-byte
        std::string("\"\xF0\x9F\x98\""),         // truncated 4-byte
    };
    for (const auto& s : bad) {
        CHECK(!static_cast<bool>(JsonDoc::parse(s)));
    }
    // Valid boundary code points: U+0080, U+07FF, U+0800, U+D7FF, U+E000, U+10000, U+10FFFF
    const std::string good = "\"\xC2\x80\xDF\xBF\xE0\xA0\x80\xED\x9F\xBF\xEE\x80\x80\xF0\x90\x80\x80\xF4\x8F\xBF\xBF\"";
    CHECK(static_cast<bool>(JsonDoc::parse(good)));
}

int main() {
    testEasyTierCliJsonRoundTrip();
    testLatestJsonUnicodeAndEscapes();
    testPrettyPrinting();
    testNumbers();
    testMalformedJsonRejection();
    testInvalidUtf8Rejection();
    testNestingDepthGuard();
    testDuplicateKeys();
    testMutCopyRawAndMutations();
    std::printf("PASS: %d checks passed.\n", g_checks);
    return 0;
}
