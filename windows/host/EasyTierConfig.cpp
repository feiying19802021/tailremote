// DPAPI (CryptProtectData / CRYPTPROTECT_LOCAL_SYSTEM) is only declared by wincrypt.h for
// Vista+ SDK guards, and this target does not set _WIN32_WINNT itself - pin it before any
// header can pull the SDK defaults in.
#ifndef _WIN32_WINNT
#define _WIN32_WINNT 0x0A00
#endif
#ifndef NTDDI_VERSION
#define NTDDI_VERSION 0x0A000000
#endif
#include "EasyTierConfig.h"
#include "Preferences.h"
#include "SettingsStore.h"
#include "WakeOnLAN.h"
#include "I18n.h"
#include <winsock2.h>
#include <ws2tcpip.h>
#include <windows.h>
#include <iphlpapi.h>
#include <wincrypt.h>
#include "WinFs.h"
#include <algorithm>
#include <cctype>
#include <cstdio>
#include <cstdlib>
#include <optional>
#include <vector>

namespace tv::easytier {
namespace {

std::string toLowerAscii(std::string_view s) {
    std::string out;
    out.reserve(s.size());
    for (unsigned char c : s) out.push_back(static_cast<char>(std::tolower(c)));
    return out;
}

std::string trimAscii(std::string_view s) {
    size_t a = s.find_first_not_of(" \t\r\n");
    if (a == std::string_view::npos) return {};
    const size_t b = s.find_last_not_of(" \t\r\n");
    return std::string(s.substr(a, b - a + 1));
}

bool isNameChar(unsigned char c) {
    return (c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z') || (c >= '0' && c <= '9') ||
           c == '-' || c == '.' || c == '_';
}

// A DNS label sequence or a literal IPv4 address.
bool isDnsHost(std::string_view host) {
    if (host.empty() || host.size() > 253) return false;
    size_t label = 0;
    for (size_t i = 0; i < host.size(); ++i) {
        const unsigned char c = static_cast<unsigned char>(host[i]);
        if (c == '.') {
            if (label == 0 || label > 63) return false;
            label = 0;
            continue;
        }
        if (!((c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z') || (c >= '0' && c <= '9') || c == '-')) return false;
        ++label;
    }
    return label > 0 && label <= 63;
}

bool isIPv4(std::string_view text) {
    uint32_t addr = 0;
    return wol::parseIPv4(text, addr);
}

bool isIPv6(std::string_view text) {
    if (text.empty() || text.size() > 45) return false;
    char buf[64]{};
    std::memcpy(buf, text.data(), text.size());
    in6_addr addr{};
    return ::InetPtonA(AF_INET6, buf, &addr) == 1;
}

// Splits `host:port` (bracketed IPv6 allowed) and validates both halves.
bool splitHostPort(std::string_view value, std::string& hostOut, std::string& portOut) {
    hostOut.clear();
    portOut.clear();
    if (value.empty()) return false;
    std::string_view host = value;
    std::string_view port;
    if (value.front() == '[') {
        const size_t close = value.find(']');
        if (close == std::string_view::npos) return false;
        host = value.substr(0, close + 1);
        const std::string_view rest = value.substr(close + 1);
        if (rest.size() < 2 || rest[0] != ':') return false;
        port = rest.substr(1);
    } else {
        const size_t colon = value.rfind(':');
        if (colon == std::string_view::npos || colon == 0 || colon + 1 >= value.size()) return false;
        host = value.substr(0, colon);
        port = value.substr(colon + 1);
    }
    if (host.empty() || host.size() > 255 || port.empty() || port.size() > 5) return false;
    for (char c : port) {
        if (c < '0' || c > '9') return false;
    }
    const int portNum = std::atoi(std::string(port).c_str());
    if (portNum < 1 || portNum > 65535) return false;
    std::string bareHost(host);
    if (bareHost.front() == '[') bareHost = bareHost.substr(1, bareHost.size() - 2);
    if (!(isDnsHost(bareHost) || isIPv4(bareHost) || isIPv6(bareHost))) return false;
    hostOut = std::string(host);
    portOut = std::to_string(portNum);
    return true;
}

bool hasTokenPath(std::string_view path) {
    if (path.empty()) return true;  // no path at all is allowed; the token is optional
    if (path.front() != '/') return false;
    const std::string_view token = path.substr(1);
    if (token.empty()) return true;
    if (token.find('/') != std::string_view::npos) return false;
    for (size_t i = 0; i < token.size(); ++i) {
        const unsigned char c = static_cast<unsigned char>(token[i]);
        const bool ok = isNameChar(c) || c == '%';
        if (!ok) return false;
    }
    return true;
}

bool isEndpointScheme(std::string_view scheme) {
    return scheme == "tcp" || scheme == "udp" || scheme == "ws" || scheme == "wss";
}

// The peer endpoint schemes supported by easytier-core v2.6.4 for `-p`
// (IpScheme::Tcp/Udp/Ws/Wss, tunnel/mod.rs:290-303).
std::optional<std::string> canonicalEndpoint(std::string_view scheme, std::string_view hostPort) {
    std::string host, port;
    if (!splitHostPort(hostPort, host, port)) return std::nullopt;
    return toLowerAscii(scheme) + "://" + host + ":" + port;
}

struct Secrets {
    std::string networkSecret;
    std::string configServerUrl;   // full URL, token included
    bool empty() const { return networkSecret.empty() && configServerUrl.empty(); }
};

constexpr char kSecretEntropy[] = "TailRemote/easytier/v1";

DATA_BLOB makeBlob(std::string& text) {
    DATA_BLOB blob{};
    blob.cbData = DWORD(text.size());
    blob.pbData = reinterpret_cast<BYTE*>(text.data());
    return blob;
}

std::string protect(std::string_view plain) {
    if (plain.empty()) return {};
    std::string input(plain);
    std::string entropy(kSecretEntropy);
    DATA_BLOB in = makeBlob(input);
    DATA_BLOB ent = makeBlob(entropy);
    DATA_BLOB out{};
    // LOCAL_SYSTEM keeps the blob decryptable by the TailRemote service (LocalSystem)
    // and by the user who wrote it, which covers both the service and portable modes.
    const BOOL ok = CryptProtectData(&in, L"TailRemote EasyTier", &ent, nullptr, nullptr,
                                     CRYPTPROTECT_UI_FORBIDDEN | CRYPTPROTECT_LOCAL_SYSTEM, &out);
    if (!ok || !out.pbData) return {};
    std::string encoded;
    encoded.reserve(out.cbData * 2);
    static constexpr char kHex[] = "0123456789abcdef";
    for (DWORD i = 0; i < out.cbData; ++i) {
        encoded.push_back(kHex[out.pbData[i] >> 4]);
        encoded.push_back(kHex[out.pbData[i] & 0x0F]);
    }
    CryptMemFree(out.pbData);
    return encoded;
}

std::string unprotect(std::string_view hex) {
    if (hex.empty()) return {};
    if (hex.size() % 2 != 0) return {};
    auto nibble = [](char c) -> int {
        if (c >= '0' && c <= '9') return c - '0';
        if (c >= 'a' && c <= 'f') return c - 'a' + 10;
        if (c >= 'A' && c <= 'F') return c - 'A' + 10;
        return -1;
    };
    std::string raw;
    raw.reserve(hex.size() / 2);
    for (size_t i = 0; i < hex.size(); i += 2) {
        const int hi = nibble(hex[i]), lo = nibble(hex[i + 1]);
        if (hi < 0 || lo < 0) return {};
        raw.push_back(static_cast<char>((hi << 4) | lo));
    }
    std::string entropy(kSecretEntropy);
    DATA_BLOB in = makeBlob(raw);
    DATA_BLOB ent = makeBlob(entropy);
    DATA_BLOB out{};
    const BOOL ok = CryptUnprotectData(&in, nullptr, &ent, nullptr, nullptr,
                                       CRYPTPROTECT_UI_FORBIDDEN | CRYPTPROTECT_LOCAL_SYSTEM, &out);
    if (!ok || !out.pbData) return {};
    std::string plain(reinterpret_cast<const char*>(out.pbData), out.cbData);
    CryptMemFree(out.pbData);
    return plain;
}

Secrets readSecrets() {
    Secrets s;
    const std::string blob = settings::readProtectedFile(kSecretFileName);
    if (blob.empty()) return s;
    // The sidecar stores the DPAPI payload directly as hex.
    const std::string json = unprotect(trimAscii(blob));
    if (json.empty()) return s;
    auto doc = JsonDoc::parse(json);
    auto root = doc.root();
    if (!root.isObject()) return s;
    s.networkSecret = root.str("networkSecret");
    s.configServerUrl = root.str("configServerUrl");
    return s;
}

bool writeSecrets(const Secrets& secrets, std::string* err) {
    if (secrets.empty()) return settings::eraseProtectedFile(kSecretFileName);
    auto doc = MutJsonDoc::object();
    doc.root().set("networkSecret", secrets.networkSecret).set("configServerUrl", secrets.configServerUrl);
    const std::string blob = protect(doc.dump());
    if (blob.empty()) {
        if (err) *err = "Could not encrypt the EasyTier secret with DPAPI";
        return false;
    }
    return settings::writeProtectedFile(kSecretFileName, blob, err);
}

std::vector<uint32_t> peerAddressHostOrders(const std::vector<std::string>& endpoints) {
    std::vector<uint32_t> out;
    for (const auto& ep : endpoints) {
        const size_t scheme = ep.find("://");
        std::string_view hostPort = scheme == std::string_view::npos
            ? std::string_view(ep)
            : std::string_view(ep).substr(scheme + 3);
        std::string host, port;
        if (!splitHostPort(hostPort, host, port)) continue;
        if (!host.empty() && host.front() == '[') continue;  // IPv6 never collides with the IPv4 pool
        uint32_t addr = 0;
        if (wol::parseIPv4(host, addr) && std::find(out.begin(), out.end(), addr) == out.end()) out.push_back(addr);
    }
    return out;
}

} // namespace

const char* modeName(ConfigMode mode) {
    return mode == ConfigMode::ConfigServer ? "configServer" : "manual";
}

std::optional<ConfigMode> parseMode(std::string_view value) {
    const std::string low = toLowerAscii(trimAscii(value));
    if (low == "configserver" || low == "config-server" || low == "server" || low == "web") return ConfigMode::ConfigServer;
    if (low == "manual" || low == "network") return ConfigMode::Manual;
    return std::nullopt;
}

bool isValidConfigServerUrl(std::string_view url, std::string* err) {
    auto fail = [&](const char* msg) {
        if (err) *err = msg;
        return false;
    };
    const std::string value = trimAscii(url);
    if (value.empty()) return fail("Enter the config server address, for example udp://your-server:22020/<token>.");
    const size_t sep = value.find("://");
    if (sep == std::string::npos) {
        return fail("Use the full config server URL (udp://, tcp://, ws:// or wss://host:port/<token>).");
    }
    const std::string scheme = toLowerAscii(std::string_view(value).substr(0, sep));
    if (!isEndpointScheme(scheme)) return fail("Config server scheme must be udp, tcp, ws or wss.");
    const std::string_view rest = std::string_view(value).substr(sep + 3);
    if (rest.empty()) return fail("Config server URL is missing the host and port.");
    const size_t slash = rest.find('/');
    const std::string_view authority = slash == std::string_view::npos ? rest : rest.substr(0, slash);
    const std::string_view path = slash == std::string_view::npos ? std::string_view{} : rest.substr(slash);
    if (path.find('?') != std::string_view::npos || path.find('#') != std::string_view::npos) {
        return fail("Config server URL must not contain a query string or fragment.");
    }
    std::string host, port;
    if (!splitHostPort(authority, host, port)) return fail("Config server URL needs a host and port, for example udp://1.2.3.4:22020/<token>.");
    if (!hasTokenPath(path)) return fail("Config server token may only contain letters, digits, '-', '_', '.' or '%'.");
    if (err) err->clear();
    return true;
}

std::string redactConfigServerUrl(std::string_view url) {
    const std::string value = trimAscii(url);
    const size_t sep = value.find("://");
    if (sep == std::string::npos) return value;
    const size_t slash = value.find('/', sep + 3);
    if (slash == std::string::npos) return value;
    return value.substr(0, slash + 1) + "***";
}

std::optional<std::string> normalizePeerEndpoint(std::string_view raw) {
    const std::string value = trimAscii(raw);
    if (value.empty()) return std::nullopt;
    const size_t sep = value.find("://");
    if (sep != std::string::npos) {
        const std::string scheme = toLowerAscii(std::string_view(value).substr(0, sep));
        if (!isEndpointScheme(scheme)) return std::nullopt;
        return canonicalEndpoint(scheme, std::string_view(value).substr(sep + 3));
    }
    return canonicalEndpoint("tcp", std::string_view(value));
}

std::vector<std::string> parsePeerEndpoints(std::string_view text, std::string* invalidOut) {
    std::vector<std::string> out;
    std::string token;
    auto flush = [&]() {
        const std::string trimmed = trimAscii(token);
        token.clear();
        if (trimmed.empty()) return;
        if (auto norm = normalizePeerEndpoint(trimmed)) {
            if (std::find(out.begin(), out.end(), *norm) == out.end()) out.push_back(*norm);
        } else if (invalidOut && invalidOut->empty()) {
            *invalidOut = trimmed;
        }
    };
    for (char c : text) {
        if (c == '\n' || c == '\r' || c == ',' || c == ';') flush();
        else token.push_back(c);
    }
    flush();
    return out;
}

bool isNormalizedPeerEndpoint(std::string_view endpoint) {
    auto norm = normalizePeerEndpoint(endpoint);
    return norm && *norm == endpoint;
}

bool isValidNetworkName(std::string_view name) {
    if (name.empty() || name.size() > 64) return false;
    for (unsigned char c : name) {
        if (!isNameChar(c)) return false;
    }
    return true;
}

bool isValidHostname(std::string_view hostname) {
    if (hostname.empty() || hostname.size() > 64) return false;
    for (unsigned char c : hostname) {
        if (c == ' ') continue;
        if (!isNameChar(c)) return false;
    }
    return !trimAscii(hostname).empty();
}

bool isValidSubnet(std::string_view subnet) {
    uint32_t net = 0, mask = 0;
    uint8_t prefix = 0;
    return wol::parseCIDR(subnet, net, mask, prefix);
}

bool isValidVirtualIpv4(std::string_view ip, std::string_view subnet) {
    uint32_t addr = 0, net = 0, mask = 0;
    uint8_t prefix = 0;
    if (!wol::parseIPv4(ip, addr) || !wol::parseCIDR(subnet, net, mask, prefix)) return false;
    if ((addr & mask) != net) return false;
    const uint32_t broadcast = net | ~mask;
    return addr != net && addr != broadcast;
}

bool isValidMtu(int mtu) {
    return mtu == 0 || (mtu >= kMinMtu && mtu <= kMaxMtu);
}

uint64_t machineIdHash(std::string_view machineId) {
    // FNV-1a 64: deterministic across processes and reboots.
    uint64_t hash = 1469598103934665603ULL;
    for (unsigned char c : machineId) {
        hash ^= c;
        hash *= 1099511628211ULL;
    }
    return hash;
}

bool deriveStableIPv4(std::string_view machineId, std::string_view subnet,
                      const std::vector<uint32_t>& takenHostOrder, uint32_t& outHostOrder) {
    outHostOrder = 0;
    uint32_t net = 0, mask = 0;
    uint8_t prefix = 0;
    if (!wol::parseCIDR(subnet, net, mask, prefix)) return false;
    if (machineId.empty()) return false;
    const uint32_t size = ~mask + 1u;          // parseCIDR caps the prefix at /30, so size >= 4
    if (size < 4u) return false;
    const uint32_t usable = size - 2u;         // skip the network and broadcast address
    const uint64_t hash = machineIdHash(machineId);
    const uint32_t start = static_cast<uint32_t>(hash % usable);
    for (uint32_t step = 0; step < usable; ++step) {
        const uint32_t candidate = net + 1u + ((start + step) % usable);
        if (candidate == net || candidate == (net | ~mask)) continue;
        if (std::find(takenHostOrder.begin(), takenHostOrder.end(), candidate) != takenHostOrder.end()) continue;
        outHostOrder = candidate;
        return true;
    }
    return false;
}

std::string assignedVirtualIPv4(const Config& cfg, std::string_view machineId,
                                const std::vector<uint32_t>& takenHostOrder) {
    if (!cfg.virtualIpv4.empty() && isValidVirtualIpv4(cfg.virtualIpv4, cfg.subnet)) return cfg.virtualIpv4;
    uint32_t addr = 0;
    if (deriveStableIPv4(machineId, cfg.subnet, takenHostOrder, addr)) return wol::formatIPv4(addr);
    return {};
}

std::string joinPeerEndpoints(const std::vector<std::string>& peers) {
    std::string out;
    for (const auto& p : peers) {
        if (!out.empty()) out.push_back(',');
        out += p;
    }
    return out;
}

LaunchPlan buildLaunchPlan(const Config& cfg, std::string_view machineId,
                           const std::vector<uint32_t>& takenHostOrder) {
    LaunchPlan plan;
    auto fail = [&](std::string_view msg) {
        plan.error = std::string(msg);
        return plan;
    };
    if (!cfg.enabled) return fail("EasyTier is disabled.");
    // `-r 15888` pins the RPC portal so easytier-cli can query this instance;
    // core binds 0.0.0.0 but only answers loopback clients (rpc_service/api.rs:202).
    plan.args.push_back("-r");
    plan.args.push_back(std::to_string(kRpcPortalPort));
    if (cfg.mode == ConfigMode::ConfigServer) {
        std::string err;
        if (!isValidConfigServerUrl(cfg.configServerUrl, &err)) return fail(err.c_str());
        plan.args.push_back("-w");
        plan.args.push_back(cfg.configServerUrl);
        // Every other parameter (name/secret, peers, IPv4, mtu, ACL) comes from the
        // config server, so nothing else is passed (core.rs:90-95, web_client/mod.rs:243).
        return plan;
    }
    if (!isValidNetworkName(cfg.networkName)) return fail("Enter an EasyTier network name (letters, digits, '-', '_', '.').");
    if (!cfg.peers.empty()) {
        for (const auto& peer : cfg.peers) {
            if (!isNormalizedPeerEndpoint(peer)) return fail("Invalid EasyTier node address: " + peer);
        }
        plan.args.push_back("-p");
        plan.args.push_back(joinPeerEndpoints(cfg.peers));
    }
    if (!cfg.networkSecret.empty()) {
        plan.args.push_back("--network-secret");
        plan.args.push_back(cfg.networkSecret);
    }
    plan.args.push_back("--network-name");
    plan.args.push_back(cfg.networkName);
    const std::string ipv4 = assignedVirtualIPv4(cfg, machineId, takenHostOrder);
    if (ipv4.empty()) return fail("Could not pick a free EasyTier address in this network range.");
    plan.args.push_back("-i");
    plan.args.push_back(ipv4);
    plan.virtualIpv4 = ipv4;
    const std::string hostname = cfg.hostname.empty() ? deviceName() : cfg.hostname;
    if (!hostname.empty()) {
        plan.args.push_back("--hostname");
        plan.args.push_back(hostname);
    }
    if (cfg.mtu != 0 && cfg.mtu != kDefaultMtu) {
        if (!isValidMtu(cfg.mtu)) return fail("EasyTier MTU must be between 576 and 1500.");
        plan.args.push_back("--mtu");
        plan.args.push_back(std::to_string(cfg.mtu));
    }
    return plan;
}

Config load() {
    Config cfg;
    auto doc = settings::read();
    auto sub = doc["easytier"];
    if (sub.isObject()) {
        cfg.enabled = sub.boolean("enabled", false);
        if (auto mode = parseMode(sub.str("mode"))) cfg.mode = *mode;
        cfg.configServerUrl = sub.str("configServerUrl");
        sub["peers"].forEachArray([&](JsonVal item) {
            if (!item.isString()) return;
            if (auto norm = normalizePeerEndpoint(item.str())) cfg.peers.push_back(*norm);
        });
        cfg.networkName = sub.str("networkName");
        cfg.subnet = sub.str("subnet", kDefaultSubnet);
        if (!isValidSubnet(cfg.subnet)) cfg.subnet = kDefaultSubnet;
        cfg.virtualIpv4 = sub.str("virtualIpv4");
        cfg.hostname = sub.str("hostname");
        cfg.mtu = sub.i32("mtu", kDefaultMtu);
        cfg.shareToken = sub.str("shareToken");
    }
    const Secrets secrets = readSecrets();
    if (!secrets.networkSecret.empty()) cfg.networkSecret = secrets.networkSecret;
    if (!secrets.configServerUrl.empty()) cfg.configServerUrl = secrets.configServerUrl;
    return cfg;
}

bool validate(const Config& cfg, std::string* err) {
    if (cfg.mode == ConfigMode::ConfigServer) {
        return isValidConfigServerUrl(cfg.configServerUrl, err);
    }
    if (!isValidNetworkName(cfg.networkName)) {
        if (err) *err = "Enter an EasyTier network name (letters, digits, '-', '_', '.').";
        return false;
    }
    if (!isValidSubnet(cfg.subnet)) {
        if (err) *err = "EasyTier network range must be an IPv4 CIDR such as 10.126.126.0/24.";
        return false;
    }
    if (!cfg.virtualIpv4.empty() && !isValidVirtualIpv4(cfg.virtualIpv4, cfg.subnet)) {
        if (err) *err = "EasyTier address must be a free host address inside the network range.";
        return false;
    }
    if (!cfg.hostname.empty() && !isValidHostname(cfg.hostname)) {
        if (err) *err = "EasyTier hostname may contain letters, digits, '-', '_', '.' and spaces.";
        return false;
    }
    /*
     * quoteArg() (EasyTier.cpp) rejects '"' and control characters when the node is spawned.
     * Accepting them here would save a configuration that silently never starts, so reject
     * them at the same boundary that validates everything else.
     */
    auto unspawnable = [](std::string_view s) {
        for (unsigned char c : s) {
            if (c == '"' || c < 0x20) return true;
        }
        return false;
    };
    if (unspawnable(cfg.networkSecret)) {
        if (err) *err = "EasyTier network secret cannot contain quote or control characters.";
        return false;
    }
    if (unspawnable(cfg.configServerUrl)) {
        if (err) *err = "EasyTier config server address cannot contain quote or control characters.";
        return false;
    }
    if (unspawnable(cfg.hostname)) {
        if (err) *err = "EasyTier hostname cannot contain quote or control characters.";
        return false;
    }
    if (!isValidMtu(cfg.mtu)) {
        if (err) *err = "EasyTier MTU must be between 576 and 1500 (0 keeps the default).";
        return false;
    }
    for (const auto& peer : cfg.peers) {
        if (!isNormalizedPeerEndpoint(peer)) {
            if (err) *err = "Invalid EasyTier node address: " + peer;
            return false;
        }
    }
    if (err) err->clear();
    return true;
}

bool save(const Config& cfg, std::string* err) {
    std::string valueErr;
    // A disabled overlay may hold an incomplete draft (the user is still filling the form).
    if (cfg.enabled && !validate(cfg, &valueErr)) {
        if (err) *err = valueErr;
        return false;
    }
    const Secrets previous = readSecrets();
    Secrets next;
    next.networkSecret = cfg.networkSecret;
    // The full URL (token included) lives only in the DPAPI sidecar; settings.json
    // keeps the redacted form so it can be shown without leaking the token.
    next.configServerUrl = cfg.configServerUrl;
    if (!writeSecrets(next, err)) return false;

    auto redacted = redactConfigServerUrl(cfg.configServerUrl);
    return settings::update([&](MutJsonVal root) {
        auto sub = root.addObj("easytier");
        sub.set("enabled", cfg.enabled).set("mode", modeName(cfg.mode));
        sub.set("configServerUrl", redacted);
        auto peers = sub.addArr("peers");
        for (const auto& peer : cfg.peers) peers.push(peer);
        sub.set("networkName", cfg.networkName);
        sub.set("subnet", cfg.subnet);
        sub.set("virtualIpv4", cfg.virtualIpv4);
        sub.set("hostname", cfg.hostname);
        sub.set("mtu", cfg.mtu);
        sub.set("shareToken", cfg.shareToken);
    }, err);
}

bool parseUpdate(JsonVal body, Update& out, std::string* err) {
    auto fail = [&](const char* msg) {
        if (err) *err = msg;
        return false;
    };
    if (!body.isObject()) return fail("Expected a JSON object");
    if (auto v = body["enabled"]; !v.isNull()) {
        if (!v.isBool()) return fail("EasyTier enabled must be true or false.");
        out.enabled = v.boolean();
    }
    if (auto v = body["mode"]; !v.isNull()) {
        if (!v.isString()) return fail("EasyTier mode must be configServer or manual.");
        auto mode = parseMode(v.str());
        if (!mode) return fail("EasyTier mode must be configServer or manual.");
        out.mode = *mode;
    }
    if (auto v = body["configServerUrl"]; !v.isNull()) {
        if (!v.isString()) return fail("EasyTier config server must be a string.");
        out.configServerUrl = trimAscii(v.str());
    }
    if (auto v = body["peers"]; !v.isNull()) {
        std::vector<std::string> peers;
        std::string invalid;
        if (v.isArray()) {
            v.forEachArray([&](JsonVal item) {
                const std::string raw = item.isString() ? item.str() : std::string();
                if (auto norm = normalizePeerEndpoint(raw)) peers.push_back(*norm);
                else if (!trimAscii(raw).empty() && invalid.empty()) invalid = trimAscii(raw);
            });
            if (!invalid.empty()) return fail(("Invalid EasyTier node address: " + invalid).c_str());
        } else if (v.isString()) {
            peers = parsePeerEndpoints(v.str(), &invalid);
            if (!invalid.empty()) return fail(("Invalid EasyTier node address: " + invalid).c_str());
        } else {
            return fail("EasyTier nodes must be a list of addresses or a single text block.");
        }
        out.peers = std::move(peers);
    }
    if (auto v = body["networkName"]; !v.isNull()) {
        if (!v.isString()) return fail("EasyTier network name must be a string.");
        out.networkName = trimAscii(v.str());
    }
    if (auto v = body["networkSecret"]; !v.isNull()) {
        if (!v.isString()) return fail("EasyTier network secret must be a string.");
        out.networkSecret = v.str();
    }
    if (auto v = body["subnet"]; !v.isNull()) {
        if (!v.isString()) return fail("EasyTier network range must be a CIDR string.");
        out.subnet = trimAscii(v.str());
    }
    if (auto v = body["virtualIpv4"]; !v.isNull()) {
        if (!v.isString()) return fail("EasyTier address must be a string.");
        out.virtualIpv4 = trimAscii(v.str());
    }
    if (auto v = body["hostname"]; !v.isNull()) {
        if (!v.isString()) return fail("EasyTier hostname must be a string.");
        out.hostname = trimAscii(v.str());
    }
    if (auto v = body["mtu"]; !v.isNull()) {
        if (!v.isInt()) return fail("EasyTier MTU must be an integer between 576 and 1500.");
        out.mtu = v.i32();
    }
    if (err) err->clear();
    return true;
}

void applyUpdate(Config& cfg, const Update& update) {
    if (update.enabled) cfg.enabled = *update.enabled;
    if (update.mode) cfg.mode = *update.mode;
    if (update.configServerUrl) cfg.configServerUrl = *update.configServerUrl;
    if (update.peers) cfg.peers = *update.peers;
    if (update.networkName) cfg.networkName = *update.networkName;
    if (update.networkSecret) cfg.networkSecret = *update.networkSecret;
    if (update.subnet) cfg.subnet = update.subnet->empty() ? std::string(kDefaultSubnet) : *update.subnet;
    if (update.virtualIpv4) cfg.virtualIpv4 = *update.virtualIpv4;
    if (update.hostname) cfg.hostname = *update.hostname;
    if (update.mtu) cfg.mtu = *update.mtu;
}

std::string machineIdentity() {
    wchar_t buf[128]{};
    DWORD size = sizeof(buf);
    if (RegGetValueW(HKEY_LOCAL_MACHINE, L"SOFTWARE\\Microsoft\\Cryptography", L"MachineGuid",
                     RRF_RT_REG_SZ, nullptr, buf, &size) == ERROR_SUCCESS && buf[0]) {
        std::wstring guid(buf, size / sizeof(wchar_t));
        while (!guid.empty() && guid.back() == L'\0') guid.pop_back();
        if (!guid.empty()) return i18n::toUtf8(guid);
    }
    // Fallback: the first active adapter GUID (AdapterName), stable per machine.
    ULONG bytes = 16384;
    std::vector<uint8_t> addrBuf(bytes);
    ULONG flags = GAA_FLAG_SKIP_ANYCAST | GAA_FLAG_SKIP_MULTICAST | GAA_FLAG_SKIP_DNS_SERVER;
    auto* adapters = reinterpret_cast<PIP_ADAPTER_ADDRESSES>(addrBuf.data());
    ULONG rc = GetAdaptersAddresses(AF_UNSPEC, flags, nullptr, adapters, &bytes);
    if (rc == ERROR_BUFFER_OVERFLOW) {
        addrBuf.resize(bytes);
        adapters = reinterpret_cast<PIP_ADAPTER_ADDRESSES>(addrBuf.data());
        rc = GetAdaptersAddresses(AF_UNSPEC, flags, nullptr, adapters, &bytes);
    }
    if (rc == NO_ERROR) {
        for (auto* a = adapters; a; a = a->Next) {
            if (a->IfType == IF_TYPE_SOFTWARE_LOOPBACK) continue;
            if (!a->AdapterName) continue;
            std::string guid(a->AdapterName);
            if (!guid.empty()) return guid;
        }
    }
    return {};
}

} // namespace tv::easytier
