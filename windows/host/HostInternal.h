#pragma once
#include "DirectNetwork.h"
#include "EasyTier.h"
#include "rtc/Session.h"
#include "transfer/Transfer.h"
#include "updater/Updater.h"
#include "TailHTTP.h"
#include "SmallContainers.h"
#include <chrono>
#include <cstdint>
#include <functional>
#include <mutex>
#include <optional>
#include <string>

namespace tv::host_detail {
using Req = http::Request;
using Res = http::Response;
struct Active { std::string owner, hostIP, clientId; bool direct = false; std::shared_ptr<Session> session; };
using SessionMap = tv::FlatMap<std::string, Active>;
// Which listener served the request: the loopback management API, the LAN Direct
// listener, or the EasyTier overlay listener bound to the virtual IPv4.
enum class ListenerMode { Local, Direct, Overlay };
inline bool isOverlayMode(ListenerMode mode) { return mode == ListenerMode::Overlay; }
struct AuthFailures {
    tv::FlatMap<std::string, std::vector<std::chrono::steady_clock::time_point>> byPeer;
    void clear() {
        byPeer.clear();
    }
};
struct HostState {
    bool test = false;
    bool physicalModes = false;
    int port = 0;
    std::string localHost;
    std::string localKey;
    std::wstring web;
    std::mutex mutex;
    Overlay overlay;
    easytier::Config easyCfg;
    easytier::Supervisor easySupervisor;
    easytier::Access easyAccess;
    std::string overlayError;
    DirectConfig directCfg;
    std::string directError;
    std::string lastSessionError;
    std::string lastSessionErrorCode;
    uint64_t lastSessionErrorAtMs = 0;
    std::string lastVddInstallError;
    AuthFailures authFailures;
    // Mesh addresses that have proven the share passcode, with the time they did. `GET /` and
    // `GET /api/control-state` answer on the EasyTier listener without a passcode so TailRemote hosts
    // can find each other, but the LAN/MAC list behind `/api/device` (it seeds Wake-on-LAN) is
    // pairing-only: any peer that guesses the virtual IP must not map this machine's LAN. Guarded by
    // `mutex`; an address stays paired for 30 days, and the table is capped.
    tv::FlatMap<std::string, std::chrono::steady_clock::time_point> overlayPaired;
    Rtc rtc;
    Transfer transfer;
    updater::RemoteManager updaterMgr;
    SessionMap sessions;
    bool restorePending = false;
    std::optional<std::chrono::steady_clock::time_point> idleSince;
    std::function<bool(const Req&)> local;
    std::function<std::vector<Display>()> available;

    explicit HostState(std::wstring transferDir = {}) : transfer(std::move(transferDir)) {}
};
inline void recordSessionDiagLocked(HostState& state, const SessionDiag& d) {
    if (!d.error.empty()) {
        state.lastSessionError = d.error;
        state.lastSessionErrorCode = d.errorCode;
        state.lastSessionErrorAtMs = GetTickCount64();
    } else if (d.connectedAtMs > state.lastSessionErrorAtMs) {
        state.lastSessionError.clear();
        state.lastSessionErrorCode.clear();
    }
}
void reply(Res& res, const MutJsonDoc& body, int status = 200);
void replyEmpty(Res& res, int status = 200);
void replyError(Res& res, std::string_view msg, int status = 400);
void writeUpdateStatus(MutJsonVal out, const updater::RemoteSnapshot& s);
JsonDoc parseBody(const std::string& text);
// The socket peer address. Forwarded headers are never trusted on any listener.
std::string socketPeerIP(const Req& req);
std::string directPeerIP(const Req& req);
bool isDirectCookieValid(const Req& req, const std::string& token);
void registerLocalAuth(http::Server& server, HostState& state);
void registerOverlayAuth(http::Server& srv, HostState& state);
void registerDirectAuth(http::Server& srv, HostState& state);
void expireAuthFailures(HostState& state);
// Overlay pairing gate: an address that has proven the share passcode may see the LAN/MAC payload
// behind `/api/device`. Both expect state.mutex to be held by the caller.
void pairOverlayLocked(HostState& state, const std::string& peer);
bool overlayPairedLocked(HostState& state, const std::string& peer);
void registerSessionRoutes(http::Server& srv, ListenerMode mode, HostState& state);
void registerCommonRoutes(http::Server& srv, ListenerMode mode, HostState& state);
} // namespace tv::host_detail
