#include <winsock2.h>
#include "HostInternal.h"
#include "WinFs.h"
#include <algorithm>
#include <cctype>
#include <vector>

namespace tv::host_detail {
using Clock = std::chrono::steady_clock;

// Pairing bookkeeping for the overlay listener (see HostState::overlayPaired). Callers hold
// state.mutex.
constexpr auto kOverlayPairingLifetime = std::chrono::hours(24 * 30);
constexpr size_t kOverlayPairingLimit = 64;

void pairOverlayLocked(HostState& state, const std::string& peer) {
    if (peer.empty()) return;
    state.overlayPaired[peer] = Clock::now();
    if (state.overlayPaired.size() > kOverlayPairingLimit) {
        // Evict the oldest entry instead of letting the table grow with every mesh address.
        auto oldest = state.overlayPaired.begin();
        for (auto it = state.overlayPaired.begin(); it != state.overlayPaired.end(); ++it) {
            if (it->second < oldest->second) oldest = it;
        }
        state.overlayPaired.erase(oldest);
    }
}

bool overlayPairedLocked(HostState& state, const std::string& peer) {
    auto it = state.overlayPaired.find(peer);
    if (it == state.overlayPaired.end()) return false;
    if (Clock::now() - it->second > kOverlayPairingLifetime) {
        state.overlayPaired.erase(it);
        return false;
    }
    return true;
}

static std::string trim(std::string s) {
    auto start = s.find_first_not_of(" \t\r\n");
    if (start == std::string::npos) return {};
    return s.substr(start, s.find_last_not_of(" \t\r\n") - start + 1);
}
static std::string toLowerCopy(std::string s) {
    for (auto& c : s) c = static_cast<char>(std::tolower(static_cast<unsigned char>(c)));
    return s;
}
// The address the TCP connection actually came from. `X-Forwarded-For` (and any
// other forwarding header) is never consulted: with the Tailscale serve proxy gone
// there is no trusted local proxy whose chain could be believed.
std::string socketPeerIP(const Req& req) {
    return req.remote_addr.empty() ? "unknown" : req.remote_addr;
}
std::string directPeerIP(const Req& req) {
    return socketPeerIP(req);
}
static bool extractDirectCookie(const Req& req, std::string& out) {
    if (!req.has_header("Cookie")) return false;
    std::string header = req.get_header_value("Cookie");
    size_t pos = 0;
    while (pos <= header.size()) {
        size_t semi = header.find(';', pos);
        std::string part = trim(header.substr(pos, semi == std::string::npos ? std::string::npos : semi - pos));
        auto eq = part.find('=');
        if (eq != std::string::npos && part.substr(0, eq) == "tr_direct") {
            out = part.substr(eq + 1);
            return true;
        }
        if (semi == std::string::npos) break;
        pos = semi + 1;
    }
    return false;
}
bool isDirectCookieValid(const Req& req, const std::string& token) {
    if (token.empty()) return false;
    std::string val;
    return extractDirectCookie(req, val) && constantTimeEqual(val, token);
}

namespace {
void replyAuthError(Res& res, std::string_view msg, int status, int retryAfter = 0) {
    if (retryAfter > 0) res.set_header("Retry-After", std::to_string(retryAfter));
    auto doc = MutJsonDoc::object();
    doc.root().set("error", msg).set("authRequired", true);
    reply(res, doc, status);
}
constexpr size_t kMaxTrackedAuthPeers = 256;

int rateLimitRetryAfterLocked(AuthFailures& authFailures, const std::string& peer, Clock::time_point now) {
    constexpr auto kWindow = std::chrono::seconds(60);
    auto it = authFailures.byPeer.find(peer);
    if (it == authFailures.byPeer.end()) return 0;
    std::erase_if(it->second, [&](const auto& t) { return now - t >= kWindow; });
    if (it->second.empty()) {
        authFailures.byPeer.erase(it);
        return 0;
    }
    if (it->second.size() < 5) return 0;

    const auto oldest = it->second.front();
    auto elapsedMs = std::chrono::duration_cast<std::chrono::milliseconds>(now - oldest).count();
    long long remSec = (60000 - elapsedMs + 999) / 1000;
    if (remSec < 1) remSec = 1;
    if (remSec > 60) remSec = 60;
    return static_cast<int>(remSec);
}
void recordAuthFailureLocked(AuthFailures& authFailures, const std::string& peer, Clock::time_point now) {
    constexpr auto kWindow = std::chrono::seconds(60);
    auto it = authFailures.byPeer.find(peer);
    if (it == authFailures.byPeer.end() && authFailures.byPeer.size() >= kMaxTrackedAuthPeers) {
        for (auto cur = authFailures.byPeer.begin(); cur != authFailures.byPeer.end();) {
            std::erase_if(cur->second, [&](const auto& t) { return now - t >= kWindow; });
            if (cur->second.empty()) cur = authFailures.byPeer.erase(cur);
            else ++cur;
        }
        if (authFailures.byPeer.size() >= kMaxTrackedAuthPeers) {
            auto oldestIt = authFailures.byPeer.begin();
            for (auto cur = authFailures.byPeer.begin(); cur != authFailures.byPeer.end(); ++cur) {
                if (cur->second.back() < oldestIt->second.back()) {
                    oldestIt = cur;
                }
            }
            authFailures.byPeer.erase(oldestIt);
        }
    }
    auto& list = authFailures.byPeer[peer];
    std::erase_if(list, [&](const auto& t) { return now - t >= kWindow; });
    list.push_back(now);
}
void clearAuthFailuresLocked(AuthFailures& authFailures, const std::string& peer) {
    authFailures.byPeer.erase(peer);
}
bool originMatches(const std::string& actual, const std::string& expected) {
    return !actual.empty() && toLowerCopy(actual) == toLowerCopy(expected);
}
std::string makeDirectCookie(const std::string& token, bool secure) {
    std::string c = "tr_direct=" + token + "; HttpOnly; SameSite=Lax; Path=/";
    if (secure) c += "; Secure";
    return c;
}
std::string makeClearDirectCookie(bool secure) {
    std::string c = "tr_direct=; HttpOnly; SameSite=Lax; Path=/; Max-Age=0";
    if (secure) c += "; Secure";
    return c;
}

bool checkBodyLimit(const Req& r, Res& res) {
    if (r.method == "GET" || r.method == "HEAD" || r.path == "/api/files/upload") return true;
    if (r.has_header("Transfer-Encoding") && !trim(r.get_header_value("Transfer-Encoding")).empty()) {
        replyError(res, "Chunked transfer encoding is not supported on this endpoint", 411);
        return false;
    }
    const size_t limit = r.path == "/api/clipboard" ? (4 * 1024 * 1024) : (512 * 1024);
    if (r.contentLength > limit) {
        replyError(res, "Request body too large", 413);
        return false;
    }
    return true;
}

enum class DirectAuthResult { Wrong, Ok, RateLimited };

DirectAuthResult attemptTokenAuth(std::mutex& mutex, const std::string& expectedToken,
                                  AuthFailures& authFailures, const std::string& peer,
                                  const std::string& candidate, int& retryAfterOut,
                                  std::string& matchedTokenOut) {
    const auto now = Clock::now();
    std::lock_guard lock(mutex);
    retryAfterOut = rateLimitRetryAfterLocked(authFailures, peer, now);
    if (retryAfterOut > 0) return DirectAuthResult::RateLimited;
    if (!expectedToken.empty() && directTokenMatches(candidate, expectedToken)) {
        clearAuthFailuresLocked(authFailures, peer);
        matchedTokenOut = expectedToken;
        return DirectAuthResult::Ok;
    }
    recordAuthFailureLocked(authFailures, peer, now);
    return DirectAuthResult::Wrong;
}

// Shared passcode flow for the two token-protected listeners (LAN Direct and the
// EasyTier overlay): /t/<token>, ?token=, the tr_direct cookie, POST /api/auth and
// the per-address failure rate limit. The overlay additionally allows the two
// unauthenticated probes it needs (peer discovery and reverse-control checks).
http::Server::HandlerResponse tokenGate(HostState& state, bool overlayListener, const std::string& token,
                                        const std::string& peer, const std::string& host, const Req& r, Res& res) {
    using HR = http::Server::HandlerResponse;
    auto& mutex = state.mutex;
    auto& authFailures = state.authFailures;
    const bool isHTTPS = false;  // both listeners are plain HTTP by design
    const std::string origin = "http://" + host;
    // Management routes are answered only on the loopback listener behind the per-boot
    // local key. Match the whole subtree (`/api/easytier/config` lives under it) so a
    // relocated sub-route can never fall through to the token-only gate here.
    constexpr const char* kLocalOnlyRoutes[] = {"/api/direct", "/api/settings", "/api/peers", "/api/easytier"};

    if (r.method == "GET" && (r.path.starts_with("/T/") || r.path.starts_with("/t/"))) {
        const std::string pathToken = r.path.substr(3);
        if (!pathToken.empty() && pathToken.find('/') == std::string::npos) {
            int retryAfter = 0;
            std::string matchedToken;
            const auto outcome = attemptTokenAuth(mutex, token, authFailures, peer, pathToken, retryAfter, matchedToken);
            if (outcome == DirectAuthResult::RateLimited) {
                replyAuthError(res, "Too many failed attempts. Try again in a minute.", 429, retryAfter);
                return HR::Handled;
            }
            res.status = 302;
            res.set_header("Location", "/");
            res.set_header("Cache-Control", "no-store");
            res.set_header("X-Frame-Options", "DENY");
            res.set_header("X-Content-Type-Options", "nosniff");
            if (outcome == DirectAuthResult::Ok) {
                res.set_header("Referrer-Policy", "no-referrer");
                res.set_header("Set-Cookie", makeDirectCookie(matchedToken, isHTTPS));
                if (overlayListener) { std::lock_guard lock(mutex); pairOverlayLocked(state, peer); }
            }
            res.set_content("", "text/plain");
            return HR::Handled;
        }
    }

    if (r.method == "GET" && !r.path.starts_with("/api/") && r.has_param("token")) {
        int retryAfter = 0;
        std::string matchedToken;
        const auto outcome = attemptTokenAuth(mutex, token, authFailures, peer, r.get_param_value("token"),
                                              retryAfter, matchedToken);
        if (outcome == DirectAuthResult::RateLimited) {
            replyAuthError(res, "Too many failed attempts. Try again in a minute.", 429, retryAfter);
            return HR::Handled;
        }
        if (outcome == DirectAuthResult::Ok) {
            if (r.path == "/" || r.path == "/index.html" || r.path.starts_with("/display/")) {
                res.set_header("Cache-Control", "no-store");
                res.set_header("Set-Cookie", makeDirectCookie(matchedToken, isHTTPS));
                res.set_header("Referrer-Policy", "no-referrer");
                if (overlayListener) { std::lock_guard lock(mutex); pairOverlayLocked(state, peer); }
                return HR::Unhandled;
            }
            std::string safeLoc = "/";
            if (r.path.size() > 1 && r.path.starts_with("/") && !r.path.starts_with("//") &&
                r.path.find('\\') == std::string::npos) {
                safeLoc = r.path;
            }
            res.status = 302;
            res.set_header("Location", safeLoc);
            res.set_header("Cache-Control", "no-store");
            res.set_header("Set-Cookie", makeDirectCookie(matchedToken, isHTTPS));
            res.set_header("X-Frame-Options", "DENY");
            if (overlayListener) { std::lock_guard lock(mutex); pairOverlayLocked(state, peer); }
            res.set_content("", "text/plain");
            return HR::Handled;
        }
    }

    if (r.path == "/api/auth" && r.method == "POST") {
        if (!originMatches(r.get_header_value("Origin"), origin)) {
            replyError(res, "Open this action from TailRemote.", 403);
            return HR::Handled;
        }
        if (!checkBodyLimit(r, res)) {
            return HR::Handled;
        }
        return HR::Unhandled;
    }

    for (const char* route : kLocalOnlyRoutes) {
        if (r.path == route || r.path.starts_with(std::string(route) + "/")) {
            replyError(res, "Local access required.", 403);
            return HR::Handled;
        }
    }

    bool cookieAuth = false;
    std::string cookieVal;
    if (extractDirectCookie(r, cookieVal)) {
        const auto now = Clock::now();
        int retryAfter = 0;
        bool invalidCookie = false;
        {
            std::lock_guard lock(mutex);
            retryAfter = rateLimitRetryAfterLocked(authFailures, peer, now);
            if (retryAfter == 0) {
                if (!token.empty() && constantTimeEqual(cookieVal, token)) {
                    cookieAuth = true;
                    if (overlayListener) pairOverlayLocked(state, peer);
                } else {
                    invalidCookie = true;
                    recordAuthFailureLocked(authFailures, peer, now);
                    retryAfter = rateLimitRetryAfterLocked(authFailures, peer, now);
                }
            }
        }
        if (invalidCookie) {
            res.set_header("Set-Cookie", makeClearDirectCookie(isHTTPS));
        }
        if (retryAfter > 0) {
            replyAuthError(res, "Too many failed attempts. Try again in a minute.", 429, retryAfter);
            return HR::Handled;
        }
    }

    // The overlay listener answers two probes without the passcode: /api/device is how
    // another TailRemote host discovers that this peer runs TailRemote at all, and
    // /api/control-state is scoped to the requesting address (it can only touch that
    // peer's own sessions). Everything below /api/ still needs the passcode.
    const bool overlayProbe = overlayListener &&
                              (r.path == "/api/device" || r.path == "/api/control-state");

    if (r.path.starts_with("/api/")) {
        if (!cookieAuth && !overlayProbe) {
            replyAuthError(res, "Authentication required.", 401);
            return HR::Handled;
        }
        if (r.method != "GET" && r.method != "HEAD") {
            if (!originMatches(r.get_header_value("Origin"), origin)) {
                replyError(res, "Open this action from TailRemote.", 403);
                return HR::Handled;
            }
            if (!checkBodyLimit(r, res)) {
                return HR::Handled;
            }
        }
    }
    return HR::Unhandled;
}

void registerAuthRoute(http::Server& srv, HostState& state, bool overlayListener) {
    srv.Post("/api/auth", [&state, overlayListener](const Req& r, Res& res) {
        const std::string peer = directPeerIP(r);
        std::string token;
        {
            std::lock_guard lock(state.mutex);
            token = overlayListener ? state.easyCfg.shareToken : state.directCfg.token;
        }
        auto bodyDoc = JsonDoc::parse(r.body);
        auto body = bodyDoc.root();
        const bool validBody = body.isObject() && body["token"].isString();
        if (!validBody) {
            int retryAfter = 0;
            {
                std::lock_guard lock(state.mutex);
                retryAfter = rateLimitRetryAfterLocked(state.authFailures, peer, Clock::now());
            }
            if (retryAfter > 0) {
                replyAuthError(res, "Too many failed attempts. Try again in a minute.", 429, retryAfter);
                return;
            }
            replyAuthError(res, "Enter the passcode to connect.", 400);
            return;
        }
        int retryAfter = 0;
        std::string matchedToken;
        const auto outcome = attemptTokenAuth(state.mutex, token, state.authFailures, peer, trim(body.str("token")),
                                              retryAfter, matchedToken);
        if (outcome == DirectAuthResult::RateLimited) {
            replyAuthError(res, "Too many failed attempts. Try again in a minute.", 429, retryAfter);
            return;
        }
        if (outcome == DirectAuthResult::Wrong) {
            replyAuthError(res, "Incorrect passcode.", 401);
            return;
        }
        res.set_header("Set-Cookie", makeDirectCookie(matchedToken, false));
        if (overlayListener) {
            std::lock_guard lock(state.mutex);
            pairOverlayLocked(state, peer);
        }
        auto okDoc = MutJsonDoc::object();
        okDoc.root().set("ok", true);
        reply(res, okDoc, 200);
    });
}
} // namespace

void registerLocalAuth(http::Server& server, HostState& state) {
    // The loopback listener is the management API only: the per-boot local key must
    // match, and a request that is not local is refused outright (the EasyTier
    // browser path is a separate listener bound to the overlay address).
    server.set_pre_routing_handler([&state](const Req& r, Res& res) {
        if (!state.local(r)) {
            replyError(res, "Local management access required.", 403);
            return http::Server::HandlerResponse::Handled;
        }
        const auto host = r.get_header_value("Host");
        if (r.method != "GET" && r.method != "HEAD" &&
            r.get_header_value("Origin") != "http://" + host) {
            replyError(res, "Private same-origin connection required", 403);
            return http::Server::HandlerResponse::Handled;
        }
        if (!checkBodyLimit(r, res)) {
            return http::Server::HandlerResponse::Handled;
        }
        return http::Server::HandlerResponse::Unhandled;
    });
}

void registerOverlayAuth(http::Server& srv, HostState& state) {
    srv.set_pre_routing_handler([&state](const Req& r, Res& res) {
        using HR = http::Server::HandlerResponse;
        std::string authority, token, selfIp;
        std::vector<std::string> peerIps;
        bool enabled = false;
        {
            std::lock_guard lock(state.mutex);
            authority = state.overlay.authority;
            token = state.easyCfg.shareToken;
            selfIp = state.overlay.ip;
            peerIps = state.overlay.peerIpv4s;
            enabled = state.easyCfg.enabled;
        }
        auto refuse = [&](std::string_view msg, int status) {
            replyError(res, msg, status);
            return HR::Handled;
        };
        if (!enabled || authority.empty()) return refuse("The EasyTier overlay is not available on this PC.", 403);
        const auto host = r.get_header_value("Host");
        if (host.empty() || host != authority) return refuse("Open this PC through its EasyTier address.", 403);
        const std::string peer = directPeerIP(r);
        // Same-device access has no meaning on the overlay: the browser must be a
        // different machine that joined the same EasyTier network.
        if (peer == selfIp) return refuse("Open TailRemote from another device.", 409);
        if (std::find(peerIps.begin(), peerIps.end(), peer) == peerIps.end())
            return refuse("This device is not a peer of this EasyTier network.", 403);
        // Wake-on-LAN is issued by this machine's own panel/CLI on the loopback listener. The
        // cross-host relay rode on the removed tailscale-HTTPS peer hop and is deferred for
        // EasyTier, so a mesh viewer gets an explicit refusal. Enforced here (not only in the
        // route) so no registration order can hand out a magic packet by accident.
        if (r.path == "/api/wake") {
            auto out = MutJsonDoc::object();
            out.root().set("error", "Wake-on-LAN relay is not available in EasyTier mode.")
                   .set("code", "wake-relay-unavailable");
            reply(res, out, 403);
            return HR::Handled;
        }
        return tokenGate(state, true, token, peer, host, r, res);
    });
    registerAuthRoute(srv, state, true);
}

void registerDirectAuth(http::Server& srv, HostState& state) {
    srv.set_pre_routing_handler([&state](const Req& r, Res& res) {
        using HR = http::Server::HandlerResponse;
        std::string token;
        bool enabled = false;
        {
            std::lock_guard lock(state.mutex);
            enabled = state.directCfg.enabled;
            token = state.directCfg.token;
        }
        if (!enabled || token.empty()) {
            replyError(res, "Direct Network is disabled.", 403);
            return HR::Handled;
        }
        const auto host = r.get_header_value("Host");
        if (host.empty()) {
            replyError(res, "Direct connection required.", 403);
            return HR::Handled;
        }
        return tokenGate(state, false, token, directPeerIP(r), host, r, res);
    });
    registerAuthRoute(srv, state, false);
}

void expireAuthFailures(HostState& state) {
    const auto now = Clock::now();
    std::lock_guard lock(state.mutex);
    for (auto it = state.authFailures.byPeer.begin(); it != state.authFailures.byPeer.end();) {
        std::erase_if(it->second, [&](const auto& t) { return now - t >= std::chrono::seconds(60); });
        if (it->second.empty()) it = state.authFailures.byPeer.erase(it);
        else ++it;
    }
}
} // namespace tv::host_detail
