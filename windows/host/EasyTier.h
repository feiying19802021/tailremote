#pragma once
// Bundled EasyTier overlay: process supervision + status adapter.
//
// This replaces the removed Tailscale adapter (Tailnet.cpp / Tailnet.h). TailRemote
// ships easytier-core.exe / easytier-cli.exe and, when the overlay is enabled, the
// already-privileged TailRemote service (LocalSystem, see Service.cpp) spawns and
// supervises the child. Because the child runs under the service it is up before
// anyone signs in, which is what Tailscale "Unattended Mode" used to provide.
//
// Verified against easytier v2.6.4:
//   * `-w/--config-server`            core.rs:90-95
//   * `--network-name`                core.rs:145-150
//   * `--network-secret`              core.rs:152-157
//   * `-i/--ipv4`                     core.rs:159-164
//   * `-p/--peers` (comma delimited)  core.rs:209-217
//   * `--hostname`                    core.rs:263-267
//   * `--mtu`                         core.rs:342-349
//   * `-r/--rpc-portal`               core.rs:762-770 (default first free port 15888..15899,
//                                     rpc_service/api.rs:202; loopback-only clients)
//   * easytier-cli `-p <addr>` default 127.0.0.1:15888 and `-o json`
//                                     easytier-cli.rs:87-104
//   * `peer -o json` row fields       easytier-cli.rs:1307-1345
//   * `node -o json` NodeInfo fields  proto/api_instance.proto:93-107
//   * `route -o json` is NOT structured (fetch_route_dump returns a String,
//     easytier-cli.rs:975-990), so subnet proxy CIDRs are read from `node` instead.
#include "EasyTierConfig.h"
#include "Json.h"
#include "WakeOnLAN.h"
#include <chrono>
#include <cstdint>
#include <functional>
#include <memory>
#include <mutex>
#include <optional>
#include <string>
#include <string_view>
#include <vector>

namespace tv {

// Internal peer/overlay model used by Peer.cpp, Host.cpp, HostRoutes.cpp,
// HostSessionRoutes.cpp, WakeOnLAN.cpp, panel/* and cli/CliStatus.cpp.
struct OverlayPeer {
    std::string id;             // easytier peer id (uint32 as string) - stable across restarts
    std::string name;           // easytier hostname, replaced by the TailRemote name once probed
    std::string ipv4;           // peer.virtual_ipv4
    std::string url;            // http://<ipv4>:7443
    std::string deviceType;     // from the /api/device probe
    std::string networkPath;    // "direct" or "relay:<hostname>"
    std::string cost;           // raw easytier cost string: "p2p", "relay(<n>)", "Local"
    std::string lossRate;       // "1.5%" as reported by easytier-cli
    std::string tunnelProto;    // "udp", "kcp", ...
    std::string natType;        // peer NAT type from easytier-cli
    std::string lastSeen;       // RFC3339 from the WoL cache (offline rows only)
    bool online = true;         // present in the easytier peer table
    bool available = false;     // answered /api/device with service == "tailremote"
    bool viewing = false;
    std::optional<int> latencyMs;
    std::vector<LanInterface> lan;
};

struct Overlay {
    bool enabled = false;
    bool running = false;       // supervised child alive and answering the local RPC portal
    std::string code;           // stable health code, see i18n mapping in the panel
    std::string error;          // English detail (logs / CLI); never contains secrets
    std::string authority;      // "<virtual ipv4>:7443" when healthy
    std::string ip;             // our own EasyTier virtual IPv4
    std::string hostname;
    std::string version;        // easytier-core version from `node`
    std::string instanceId;     // easytier instance id
    std::string mode;           // "configServer" | "manual"
    std::string configServerUrl;   // redacted (token never leaves the ACL-protected sidecar)
    std::string networkName;
    std::string subnet;
    std::string shareToken;     // overlay listener passcode (local-only exposure)
    std::string autoIpv4;       // stable address this machine is assigned inside `subnet`
    std::vector<std::string> proxyCidrs;   // subnet proxy routes advertised by `node`
    std::vector<OverlayPeer> peers;       // easytier peers (not yet validated as TailRemote)
    std::vector<std::string> peerIpv4s;   // source-address allowlist snapshot
};

namespace easytier {

// ---- status adapter -------------------------------------------------------
struct PeerRow {
    std::string id, hostname, ipv4, cidr, cost, latMs, lossRate, tunnelProto, natType, version;
};
struct NodeRow {
    std::string hostname, ipv4, version, instanceId;
    uint32_t peerId = 0;
    std::vector<std::string> proxyCidrs;
};
struct CliStatus {
    bool nodeOk = false;
    bool peerOk = false;
    NodeRow node;
    std::vector<PeerRow> peers;
    std::string error;
};

// Defensive parsing of the canned `easytier-cli -o json` payloads.
bool parsePeerJson(std::string_view json, std::vector<PeerRow>& out, std::string* err);
bool parseNodeJson(std::string_view json, NodeRow& out, std::string* err);
// "p2p" -> "direct", "relay(2)" -> "relay:<hostname>" (bare "relay" when the hostname is
// unknown), "Local" -> "" (the self row is not a peer).
std::string networkPathForCost(std::string_view cost, std::string_view hostname);
// "12.34" -> 12 (rounds), nullopt when unparsable.
std::optional<int> parseLatencyMs(std::string_view text);

// Cached `easytier-cli -p 127.0.0.1:<rpc portal> -o json node|peer` queries (5 s per call).
class Access {
public:
    // `force` bypasses the cache; results are kept on failure so the UI stays stable.
    CliStatus query(bool force = false);
    void invalidate();
    std::string lastError() const;

private:
    static constexpr auto kTtl = std::chrono::seconds(5);
    CliStatus cached_;
    std::optional<std::chrono::steady_clock::time_point> fetchedAt_;
    mutable std::mutex mutex_;
};

// ---- supervision ----------------------------------------------------------
struct Binaries {
    std::wstring core;
    std::wstring cli;
    std::string version;    // cached `--version` output
    std::string error;
    bool ok() const { return !core.empty() && !cli.empty() && error.empty(); }
};

// Locates easytier-core.exe / easytier-cli.exe next to TailRemote.exe (or in an
// install-managed subdirectory), rejects user-writable locations, and caches the
// `--version` probe. Re-resolves when the cached probe is stale or the child fails.
// Returned by value: the cache may be invalidated by another thread.
Binaries resolveBinaries();
void invalidateBinaries();

class Supervisor {
public:
    Supervisor();
    ~Supervisor();
    Supervisor(const Supervisor&) = delete;
    Supervisor& operator=(const Supervisor&) = delete;

    // Applies a configuration: restarts the child when the launch plan changed.
    void configure(const Config& cfg, std::string_view machineId);
    void stop();
    // Called from the host maintenance loop: relaunches a dead child with
    // exponential backoff capped at 30 s.
    void tick();
    bool running() const;
    // Number of consecutive failed launches (0 once a child has stayed up).
    int failedAttempts() const;
    std::string lastError() const;
    const LaunchPlan& plan() const;

private:
    struct Impl;
    std::unique_ptr<Impl> impl_;
};

// ---- host glue -----------------------------------------------------------
// Builds the status snapshot: supervisor liveness + cached CLI rows + health code.
// `supervisor` may be null (CLI/diagnostic callers): liveness is then judged purely
// from whether the local easytier-cli RPC query answers.
Overlay readOverlay(const Config& cfg, Supervisor* supervisor, Access& access,
                    std::string_view machineId);

// http://<ipv4>:7443 and the token-carrying share / QR URLs (Direct-mode shape, port 7443).
std::string overlayBaseURL(std::string_view ipv4);
std::string overlayShareURL(std::string_view ipv4, std::string_view token);
std::string overlayQRURL(std::string_view ipv4, std::string_view token);
// `GET http://<ipv4>:7443/api/device` probe URL for a peer.
std::string peerDeviceProbeURL(std::string_view ipv4);

// tailrtc overlay allowlist for a session: the assigned EasyTier subnet CIDR plus a
// /32 for every current peer (and this node's own address). Capped at
// TAILRTC_OVERLAY_MAX_CIDRS entries; install it before enabling overlay_only.
std::vector<std::string> allowlistCidrs(const Config& cfg, const Overlay& overlay, std::string_view ownIpv4);

// /api/status "easytier" section (same key as the macOS host). `includeToken` gates the share token/URLs
// (local-key requests only). Secrets are never written here.
// `listenerError` is the host's own overlay-listener failure (bind/rebind), which the
// core-side Overlay state cannot know about; it surfaces in the status next to the
// core's own error so a healthy node with a dead listener is not shown as working.
void writeOverlayStatus(MutJsonVal out, const Config& cfg, const Overlay& overlay, bool includeToken,
                        const std::string& listenerError = {});
// The same fields for POST /api/easytier/config responses.
MutJsonDoc overlayConfigDoc(const Config& cfg, const Overlay& overlay, bool includeToken);

} // namespace easytier

// Peer.cpp: validates EasyTier neighbours with the TailRemote device probe
// (GET http://<ipv4>:7443/api/device -> "service":"tailremote") instead of the
// removed operating-system filter. `access` re-reads the peer table after probing so
// cost/latency reflect the fresh traffic; it may be null for one-shot CLI queries.
std::vector<OverlayPeer> availableOverlayPeers(
    const std::vector<OverlayPeer>& peers,
    easytier::Access* access = nullptr,
    std::function<void(const std::vector<OverlayPeer>&)> onPartial = nullptr);
// Reverse-control check against another TailRemote peer on the overlay.
bool reverseActive(const std::string& ipv4, bool switchDirection);
} // namespace tv
