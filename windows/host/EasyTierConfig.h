#pragma once
// Settings model for the bundled EasyTier overlay (replaces the removed Tailscale path).
//
// Two configuration modes (see .thinkrail/context/TASK-easytier-transport.md):
//   * ConfigServer - a single full URL (`-w`); every network parameter (network
//     name/secret, peer list, virtual IPv4, mtu, ACL) is pushed by the user's own
//     `easytier-web` config server and is NOT repeated on the command line.
//   * Manual - network name + secret + peer endpoints (`--network-name`,
//     `--network-secret`, `-p`) plus the stable virtual IPv4 (`-i`).
//
// `networkSecret` and the config-server URL (which carries its token) never land
// in the plain settings JSON and are never echoed into /api/status or logs; they
// live in a sidecar file in the ACL-protected machine settings directory.
#include "Json.h"
#include <cstdint>
#include <optional>
#include <string>
#include <string_view>
#include <vector>

namespace tv::easytier {

enum class ConfigMode { ConfigServer, Manual };

// easytier-core v2.6.4 flag names below are verified against
// .thinkrail/context/_work/et/EasyTier-2.6.4/easytier/src/core.rs
inline constexpr const char* kDefaultSubnet = "10.126.126.0/24";
inline constexpr uint16_t kOverlayPort = 7443;      // dedicated overlay HTTP listener
inline constexpr uint16_t kRpcPortalPort = 15888;   // `-r 15888`, fixed so easytier-cli can query it
inline constexpr int kDefaultMtu = 1380;            // core default (1360 once encrypted)
inline constexpr int kMinMtu = 576;
inline constexpr int kMaxMtu = 1500;
inline constexpr const wchar_t* kSecretFileName = L"easytier.secret";
inline constexpr const char* kSecretsKey = "easytierSecrets";

struct Config {
    bool enabled = false;
    ConfigMode mode = ConfigMode::Manual;
    std::string configServerUrl;       // full URL, may carry the access token (secret)
    std::vector<std::string> peers;    // normalized endpoints, e.g. "tcp://1.2.3.4:11010"
    std::string networkName;
    std::string networkSecret;         // sidecar only, never settings.json
    std::string subnet = kDefaultSubnet;
    std::string virtualIpv4;           // empty = derive a stable address inside `subnet`
    std::string hostname;              // empty = device name
    int mtu = kDefaultMtu;
    std::string shareToken;            // 6-char Crockford token for the overlay listener
};

const char* modeName(ConfigMode mode);
std::optional<ConfigMode> parseMode(std::string_view value);

// --- validation & normalization (pure, unit-tested) ---

// Accepts only a full URL: `udp://|tcp://|ws://|wss://host:port[/<token>]`.
// Bare user names (the official `config-server.easytier.cn` shortcut) are rejected on purpose.
bool isValidConfigServerUrl(std::string_view url, std::string* err = nullptr);
// `udp://host:22020/<token>` -> `udp://host:22020/***` for status payloads and logs.
std::string redactConfigServerUrl(std::string_view url);

// Accepts `tcp://h:p`, `udp://h:p`, `ws://h:p`, `wss://h:p` or a bare `h:p`
// (normalized to `tcp://h:p`). Returns nullopt for anything else.
std::optional<std::string> normalizePeerEndpoint(std::string_view raw);
// Splits a user-typed blob (newline, comma, semicolon or space separated) into
// normalized endpoints, dropping blanks and reporting the first invalid entry.
std::vector<std::string> parsePeerEndpoints(std::string_view text, std::string* invalidOut = nullptr);
bool isNormalizedPeerEndpoint(std::string_view endpoint);

bool isValidNetworkName(std::string_view name);
bool isValidHostname(std::string_view hostname);
bool isValidSubnet(std::string_view subnet);
// An override must be a usable host address inside `subnet` (network/broadcast rejected).
bool isValidVirtualIpv4(std::string_view ip, std::string_view subnet);
bool isValidMtu(int mtu);

// --- stable virtual IPv4 derivation (pure) ---
uint64_t machineIdHash(std::string_view machineId);
// `base + (hash % (size - 2))` inside `subnet`, probing forward past `taken`.
bool deriveStableIPv4(std::string_view machineId, std::string_view subnet,
                      const std::vector<uint32_t>& takenHostOrder, uint32_t& outHostOrder);
// Configured override when valid, otherwise the derived stable address.
std::string assignedVirtualIPv4(const Config& cfg, std::string_view machineId,
                               const std::vector<uint32_t>& takenHostOrder);

// --- easytier-core.exe command line ---
struct LaunchPlan {
    std::vector<std::string> args;   // argv after the executable path
    std::string virtualIpv4;         // address passed with `-i` (empty in config-server mode)
    std::string error;               // non-empty when the config cannot launch a child
    bool ok() const { return error.empty() && !args.empty(); }
};
LaunchPlan buildLaunchPlan(const Config& cfg, std::string_view machineId,
                           const std::vector<uint32_t>& takenHostOrder);

// --- persistence ---
// Reads settings.json plus the ACL-protected sidecar (secrets merged in).
Config load();
// Writes non-secret fields to settings.json and secrets to the ACL-protected sidecar.
// A generated `shareToken` is kept when `cfg.shareToken` is empty and `enabled`.
bool save(const Config& cfg, std::string* err = nullptr);

// Partial admin-API update (POST /api/easytier/config). Missing fields keep their
// previous value; an empty string clears the field it addresses.
struct Update {
    std::optional<bool> enabled;
    std::optional<ConfigMode> mode;
    std::optional<std::string> configServerUrl;
    std::optional<std::vector<std::string>> peers;
    std::optional<std::string> networkName;
    std::optional<std::string> networkSecret;
    std::optional<std::string> subnet;
    std::optional<std::string> virtualIpv4;
    std::optional<std::string> hostname;
    std::optional<int> mtu;
};
bool parseUpdate(JsonVal body, Update& out, std::string* err);
void applyUpdate(Config& cfg, const Update& update);
// Validates a configuration the same way `save` does before writing it.
bool validate(const Config& cfg, std::string* err);

// Identity used for stable address derivation and as the EasyTier instance hint.
// Windows MachineGuid (HKLM\SOFTWARE\Microsoft\Cryptography), falling back to the
// first active adapter GUID.
std::string machineIdentity();

// Peer endpoints as the child receives them (comma-joined, `easytier-core.rs -p` uses a comma delimiter).
std::string joinPeerEndpoints(const std::vector<std::string>& peers);
// IPv4 addresses inside configured peer endpoints; the stable assignment skips them.
std::vector<uint32_t> peerAddressHostOrders(const std::vector<std::string>& endpoints);

} // namespace tv::easytier
