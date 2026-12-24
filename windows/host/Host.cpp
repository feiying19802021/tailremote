#include <winsock2.h>
#include "Host.h"
#include "HostInternal.h"
#include "DisplayModes.h"
#include "Firewall.h"
#include "Preferences.h"
#include "Service.h"
#include "SettingsStore.h"
#include "VirtualDisplay.h"
#include "WinFs.h"
#include <algorithm>
#include <charconv>
#include <objbase.h>
#include <roapi.h>
#include <thread>
#include <vector>

namespace tv {
namespace host_detail {
void reply(Res& res, const MutJsonDoc& body, int status) {
    res.status = status;
    res.set_content(body.dump(), "application/json");
}
void replyError(Res& res, std::string_view msg, int status) {
    auto doc = MutJsonDoc::object();
    doc.root().set("error", msg);
    reply(res, doc, status);
}
JsonDoc parseBody(const std::string& text) {
    return JsonDoc::parse(text);
}
} // namespace host_detail
using namespace host_detail;

bool serve(bool test, std::atomic_bool& quitting, void* fixtureWindow, const char* testOutput,
           const HostTestOptions* options, std::string* errOut) {
    if (!test) options = nullptr;
    auto web = options && !options->webDirOverride.empty() ? options->webDirOverride : fs::join(executableDirectory(), L"Web");
    if (!fs::exists(fs::join(web, L"index.html"))) {
        if (errOut) *errOut = "Missing Web assets";
        return false;
    }
    HostState state(options ? options->transferDirectory : std::wstring{});
    state.test = test;
    state.physicalModes = !test || testOutput;
    state.port = options ? options->port : (test ? 17582 : 17581);
    state.localHost = "127.0.0.1:" + std::to_string(state.port);
    state.localKey = settings::generateLocalKey();
    if (state.localKey.empty()) {
        if (errOut) *errOut = "Could not generate local management key";
        return false;
    }
    const std::wstring localKeyOverride = options ? options->localKeyPath : std::wstring{};
    const bool persistLocalKey = !test || !localKeyOverride.empty();
    if (persistLocalKey && !settings::writeLocalKey(state.localKey, localKeyOverride, errOut)) {
        return false;
    }
    struct LocalKeyCleanup {
        bool active = false;
        std::string key;
        std::wstring pathOverride;
        ~LocalKeyCleanup() {
            if (active) settings::removeLocalKey(key, pathOverride);
        }
    } localKeyCleanup{persistLocalKey, state.localKey, localKeyOverride};
    state.web = std::move(web);
    state.directCfg = test ? DirectConfig{} : loadDirectConfig();
    if (!test && state.directCfg.enabled && state.directCfg.token.empty()) {
        state.directCfg.token = generateDirectToken();
        if (!state.directCfg.token.empty()) saveDirectConfig(state.directCfg);
    }
    // EasyTier settings: the host owns them, and the panel/CLI change them through the
    // loopback management API (POST /api/easytier/config) with the per-boot local key.
    state.easyCfg = test ? easytier::Config{} : easytier::load();
    if (test) {
        // The fixture has no easytier-core child: it pretends the overlay is up so the
        // overlay listener and its rules can be exercised over loopback.
        state.easyCfg.enabled = true;
        state.easyCfg.subnet = easytier::kDefaultSubnet;
    }
    if (state.easyCfg.enabled && state.easyCfg.shareToken.empty()) {
        std::string tokenErr;
        state.easyCfg.shareToken = generateDirectToken(&tokenErr);
        if (state.easyCfg.shareToken.empty() && errOut) {
            *errOut = tokenErr.empty() ? "Failed to generate overlay passcode" : tokenErr;
            return false;
        }
        if (!state.easyCfg.shareToken.empty() && !test) easytier::save(state.easyCfg);
    }
    // Stable address derivation and EasyTier instance identity. MachineGuid-based, so
    // the address survives restarts while the peer set is allowed to change.
    const std::string machineId = test ? std::string("tailremote-http-fixture") : easytier::machineIdentity();
    state.restorePending = state.physicalModes;

    http::Server server;
    if (!server.wsaOk()) {
        if (errOut) *errOut = "Winsock initialization failed";
        return false;
    }
    std::mutex directServerMutex;
    uint16_t boundDirectPort = 0;
    std::atomic_bool directBindPending{false};
    std::unique_ptr<http::Server> directServer;
    std::thread directThread;

    std::mutex overlayServerMutex;
    std::string boundOverlayIp;
    int boundOverlayPort = 0;
    std::unique_ptr<http::Server> overlayServer;
    std::thread overlayThread;

    auto& mutex = state.mutex;
    auto& overlay = state.overlay;
    auto& easyCfg = state.easyCfg;
    auto& easySupervisor = state.easySupervisor;
    auto& easyAccess = state.easyAccess;
    auto& overlayError = state.overlayError;
    auto& directCfg = state.directCfg;
    auto& directError = state.directError;
    auto& lastSessionError = state.lastSessionError;
    auto& lastSessionErrorAtMs = state.lastSessionErrorAtMs;
    auto& authFailures = state.authFailures;
    auto& rtc = state.rtc;
    auto& transfer = state.transfer;
    auto& updaterMgr = state.updaterMgr;
    auto& sessions = state.sessions;
    auto& restorePending = state.restorePending;
    auto& idleSince = state.idleSince;

    // Status adapter: supervisor liveness + cached `easytier-cli -o json` rows. The
    // fixture fills the same shape from its options instead of running any child.
    auto refresh = [&] {
        Overlay next;
        if (test) {
            next.enabled = true;
            next.running = true;
            next.mode = easytier::modeName(easyCfg.mode);
            next.networkName = easyCfg.networkName;
            next.subnet = easyCfg.subnet;
            next.shareToken = easyCfg.shareToken;
            next.ip = !easyCfg.virtualIpv4.empty() ? easyCfg.virtualIpv4
                                                   : (options ? options->overlayIpv4 : std::string("10.126.126.5"));
            next.hostname = deviceName();
            if (!next.ip.empty()) {
                next.authority = next.ip + ":" + std::to_string(easytier::kOverlayPort);
                for (const auto& ip : (options ? options->overlayPeers : std::vector<std::string>{})) {
                    next.peerIpv4s.push_back(ip);
                    OverlayPeer p;
                    p.id = ip;
                    p.name = ip;
                    p.ipv4 = ip;
                    p.cost = "p2p";
                    p.networkPath = "direct";
                    p.online = true;
                    next.peers.push_back(std::move(p));
                }
            }
        } else {
            next = easytier::readOverlay(easyCfg, &easySupervisor, easyAccess, machineId);
        }
        std::lock_guard lock(mutex);
        overlay = std::move(next);
    };
    state.available = [test, fixtureWindow, testOutput] {
        auto outputs = displays();
        if (test && testOutput)
            std::erase_if(outputs,[&](const auto& d){return d.primary || d.id!=testOutput;});
        if (test && fixtureWindow) {
            auto window = static_cast<HWND>(fixtureWindow);
            auto monitor = MonitorFromWindow(window,MONITOR_DEFAULTTONEAREST);
            std::erase_if(outputs,[&](auto& d) {
                HMONITOR m = d.monitor;
                if (!m && d.output) { DXGI_OUTPUT_DESC info{}; d.output->GetDesc(&info); m = info.Monitor; }
                return m != monitor;
            });
            if (!outputs.empty()) {
                auto& d=outputs.front();
                d.id="fixture"; d.primary=true; d.window=window;
                GetClientRect(window,&d.bounds);
            }
        }
        return outputs;
    };
    auto restoreModes = [&] {
        bool complete=true;
        for (auto& d : state.available()) if (!modes::restore(d)) complete=false;
        return complete;
    };
    using Clock = std::chrono::steady_clock;
    state.local = [&state](const Req& r){
        return r.get_header_value("Host") == state.localHost &&
               !r.has_header("X-Forwarded-For") &&
               !state.localKey.empty() &&
               constantTimeEqual(r.get_header_value(settings::kLocalKeyHeader), state.localKey);
    };
    registerLocalAuth(server, state);
    updaterMgr.setOnStateChanged([&](const updater::RemoteSnapshot& snap) {
        if (quitting) return;
        auto msgDoc = MutJsonDoc::object();
        msgDoc.root().set("type", "host-update-state");
        host_detail::writeUpdateStatus(msgDoc.root().addObj("update"), snap);
        const std::string msg = msgDoc.dump();
        std::vector<std::shared_ptr<Session>> targets;
        {
            std::lock_guard lock(mutex);
            targets.reserve(sessions.size());
            for (const auto& [k, active] : sessions) targets.push_back(active.session);
        }
        for (const auto& s : targets) s->sendMessage(msg);
    });

    auto stopDirectServer = [&] {
        std::lock_guard dlock(directServerMutex);
        if (directServer) {
            directServer->stop();
        }
        if (directThread.joinable()) directThread.join();
        directServer.reset();
        boundDirectPort = 0;
    };

    // Dedicated overlay listener: bound to this node's EasyTier virtual IPv4 on 7443
    // (the LAN Direct listener stays on 0.0.0.0:7444). Rebound whenever the virtual
    // address changes, on the same throttled path that refreshes the status.
    auto stopOverlayServerLocked = [&] {
        if (overlayServer) overlayServer->stop();
        if (overlayThread.joinable()) overlayThread.join();
        overlayServer.reset();
        boundOverlayIp.clear();
        boundOverlayPort = 0;
    };
    auto applyOverlayListener = [&]() -> bool {
        std::string wantIp;
        std::string token;
        bool enabled = false;
        {
            std::lock_guard lock(mutex);
            wantIp = overlay.running ? overlay.ip : std::string();
            token = easyCfg.shareToken;
            enabled = easyCfg.enabled;
        }
        std::lock_guard olock(overlayServerMutex);
        if (!enabled || wantIp.empty() || token.empty()) {
            if (overlayServer || !boundOverlayIp.empty()) {
                stopOverlayServerLocked();
                authFailures.clear();
            }
            return true;
        }
        if (overlayServer && boundOverlayIp == wantIp) return true;
        auto srv = std::make_unique<http::Server>();
        if (!srv->wsaOk()) {
            overlayError = "Winsock initialization failed for the EasyTier listener";
            return false;
        }
        registerOverlayAuth(*srv, state);
        registerCommonRoutes(*srv, ListenerMode::Overlay, state);
        const int bindPort = test ? 0 : int(easytier::kOverlayPort);
        const char* bindHost = test ? "127.0.0.1" : wantIp.c_str();
        int actualPort = 0;
        if (test) {
            actualPort = srv->bind_to_any_port(bindHost);
        } else if (srv->bind_to_port(bindHost, bindPort)) {
            actualPort = bindPort;
        }
        if (actualPort <= 0) {
            overlayError = "Could not bind the EasyTier listener on " + wantIp + ":7443";
            return false;
        }
        stopOverlayServerLocked();
        http::Server* raw = srv.get();
        std::thread nextThread([raw] { raw->listen_after_bind(); });
        // Park the accept loop in the tracked member (as the Direct listener does): a local
        // std::thread that goes out of scope joinable calls std::terminate, which killed the
        // process seconds after the overlay listener started. `stopOverlayServerLocked()` above
        // already joined the previous one, so this assignment is safe.
        overlayThread = std::move(nextThread);
        overlayServer = std::move(srv);
        boundOverlayIp = wantIp;
        boundOverlayPort = actualPort;
        authFailures.clear();
        overlayError.clear();
        return true;
    };

    bool directFirewallSynced = true;
    auto applyDirectConfigLocked = [&](const DirectConfig& next, bool persist, std::string* applyErr = nullptr, bool* appliedOut = nullptr) -> bool {
        if (appliedOut) *appliedOut = false;
        auto syncDirectFirewall = [&](uint16_t port) -> bool {
            if (test || options) return true;
            if (ensureFirewallRules({}, port)) return true;
            if (!persist) return false;
            return requestElevatedFirewallSync();
        };
        if (!next.enabled) {
            if (persist && !saveDirectConfig(next, applyErr)) return false;
            if (directServer) directServer->stop();
            if (directThread.joinable()) directThread.join();
            directServer.reset();
            boundDirectPort = 0;
            directBindPending.store(false, std::memory_order_release);
            directFirewallSynced = syncDirectFirewall(0);
            std::lock_guard lock(mutex);
            directCfg = next;
            if (appliedOut) *appliedOut = true;
            authFailures.clear();
            if (!directFirewallSynced && persist) {
                directError = "Could not update Windows Firewall rule";
                if (applyErr) *applyErr = directError;
                return false;
            }
            directError.clear();
            return true;
        }
        if (directServer && boundDirectPort == next.port) {
            if (persist && !saveDirectConfig(next, applyErr)) return false;
            directBindPending.store(false, std::memory_order_release);
            if (persist && !directFirewallSynced) {
                directFirewallSynced = syncDirectFirewall(next.port);
            }
            std::lock_guard lock(mutex);
            directCfg = next;
            if (appliedOut) *appliedOut = true;
            authFailures.clear();
            if (!directFirewallSynced && persist) {
                directError = "Could not update Windows Firewall rule for port " + std::to_string(next.port);
                if (applyErr) *applyErr = directError;
                return false;
            }
            directError.clear();
            return true;
        }

        auto srv = std::make_unique<http::Server>();
        if (!srv->wsaOk()) {
            std::string err = "Winsock initialization failed";
            if (applyErr) *applyErr = err;
            std::lock_guard lock(mutex);
            directError = err;
            return false;
        }
        registerDirectAuth(*srv, state);
        registerCommonRoutes(*srv, ListenerMode::Direct, state);

        if (!srv->bind_to_port(options ? "127.0.0.1" : "0.0.0.0", next.port)) {
            std::string err = "Could not bind Direct Network port " + std::to_string(next.port);
            if (applyErr) *applyErr = err;
            std::lock_guard lock(mutex);
            directError = err;
            return false;
        }
        // Persist configuration before stopping the previous listener.
        if (persist && !saveDirectConfig(next, applyErr)) {
            srv->stop();
            return false;
        }
        if (directServer) directServer->stop();
        if (directThread.joinable()) directThread.join();
        directServer.reset();
        boundDirectPort = 0;
        http::Server* raw = srv.get();
        std::thread nextThread([raw] { raw->listen_after_bind(); });
        {
            std::lock_guard lock(mutex);
            directCfg = next;
            if (appliedOut) *appliedOut = true;
            directError.clear();
            authFailures.clear();
        }
        directServer = std::move(srv);
        boundDirectPort = next.port;
        directBindPending.store(false, std::memory_order_release);
        directThread = std::move(nextThread);
        directFirewallSynced = syncDirectFirewall(next.port);
        if (!directFirewallSynced && persist) {
            std::string err = "Could not update Windows Firewall rule for port " + std::to_string(next.port);
            if (applyErr) *applyErr = err;
            std::lock_guard lock(mutex);
            directError = err;
            return false;
        }
        return true;
    };

    struct ProgressiveDiscovery {
        std::mutex mu;
        std::condition_variable cv;
        bool running = false;
        bool finished = false;
        std::vector<OverlayPeer> partial;
        std::thread worker;
    } progDisc;
    auto joinProgDisc = [&] {
        std::thread toJoin;
        {
            std::lock_guard lock(progDisc.mu);
            progDisc.cv.notify_all();
            if (progDisc.worker.joinable()) toJoin = std::move(progDisc.worker);
        }
        if (toJoin.joinable()) toJoin.join();
    };

    registerCommonRoutes(server, ListenerMode::Local, state);
    server.Get("/api/peers", [&](const Req& r, Res& res){
        if (!state.local(r)) return replyError(res, "Local settings required", 403);
        if (!test) updaterMgr.checkIfStale(resolvedLanguage(), skippedUpdateVersion());
        std::vector<OverlayPeer> peers;
        bool online = false;
        {std::lock_guard lock(mutex); online = overlay.running; peers = overlay.peers;}
        auto writePeers = [&](const std::vector<OverlayPeer>& list, bool complete) {
            auto outDoc = MutJsonDoc::array();
            for (const auto& p : list) {
                auto row = outDoc.root().pushObj();
                row.set("id", p.id)
                   .set("name", p.name)
                   .set("ipv4", p.ipv4)
                   .set("url", p.url.empty() ? (p.ipv4.empty() ? std::string() : easytier::overlayBaseURL(p.ipv4))
                                             : p.url)
                   .set("deviceType", p.deviceType.empty() ? "laptop" : p.deviceType)
                   .set("available", p.available)
                   .set("canWake", !p.lan.empty())
                   .set("viewing", p.viewing);
                if (!p.lan.empty()) {
                    row.set("mac", p.lan.front().mac)
                       .set("broadcast", p.lan.front().broadcast)
                       .set("subnet", p.lan.front().subnet);
                }
                if (p.latencyMs) row.set("latencyMs", *p.latencyMs);
                if (!p.networkPath.empty()) row.set("networkPath", p.networkPath);
                if (!p.cost.empty()) row.set("cost", p.cost);
                if (!p.lossRate.empty()) row.set("loss", p.lossRate);
                if (!p.tunnelProto.empty()) row.set("tunnel", p.tunnelProto);
                if (!p.lastSeen.empty()) row.set("lastSeen", p.lastSeen);
            }
            res.set_header("X-Discovery-Complete", complete ? "1" : "0");
            reply(res, outDoc);
        };
        if (!online) return writePeers({}, true);

        const bool progressive = r.has_param("progressive") && r.get_param_value("progressive") == "1";
        if (!progressive) {
            auto found = availableOverlayPeers(peers, &easyAccess);
            return writePeers(found, true);
        }

        size_t seen = 0;
        if (r.has_param("seen")) {
            auto val = r.get_param_value("seen");
            uint64_t parsed = 0;
            auto [end, ec] = std::from_chars(val.data(), val.data() + val.size(), parsed);
            if (ec == std::errc{} && end == val.data() + val.size()) seen = static_cast<size_t>(parsed);
        }
        std::thread prevWorker;
        std::vector<OverlayPeer> snapshot;
        bool complete = true;
        {
            std::unique_lock lock(progDisc.mu);
            if (!progDisc.running && (!progDisc.finished || seen == 0)) {
                if (progDisc.worker.joinable()) prevWorker = std::move(progDisc.worker);
                progDisc.running = true;
                progDisc.finished = false;
                progDisc.partial.clear();
                progDisc.worker = std::thread([&progDisc, peers = std::move(peers), &easyAccess]() {
                    auto finalList = availableOverlayPeers(peers, &easyAccess, [&](const std::vector<OverlayPeer>& partial) {
                        std::lock_guard lk(progDisc.mu);
                        progDisc.partial = partial;
                        progDisc.cv.notify_all();
                    });
                    std::lock_guard lk(progDisc.mu);
                    progDisc.partial = std::move(finalList);
                    progDisc.running = false;
                    progDisc.finished = true;
                    progDisc.cv.notify_all();
                });
            }
            if (prevWorker.joinable()) {
                lock.unlock();
                prevWorker.join();
                lock.lock();
            }
            progDisc.cv.wait_for(lock, std::chrono::seconds(15), [&] {
                return quitting.load() || !progDisc.running || progDisc.partial.size() > seen;
            });
            snapshot = progDisc.partial;
            complete = !progDisc.running || quitting.load();
        }
        writePeers(snapshot, complete);
    });
    server.Post("/api/settings", [&](const Req& r,Res& res){
        if (!state.local(r) || test) return replyError(res, "Local settings required", 403);
        auto bodyDoc = parseBody(r.body);
        if (!bodyDoc) return replyError(res, "Invalid JSON body", 400);
        auto body = bodyDoc.root();
        std::string saveErr;
        if (!saveSettings(body, &saveErr)) {
            return replyError(res, saveErr.empty() ? "Could not save settings" : saveErr, 400);
        }
        auto outDoc = MutJsonDoc::object();
        outDoc.root().set("ok", true);
        reply(res, outDoc);
    });
    // EasyTier configuration from the panel or `tailremote easytier ...`. Secrets are
    // accepted here (over the loopback management channel only) and stored in the ACL sidecar.
    server.Post("/api/easytier/config", [&](const Req& r, Res& res){
        if (!state.local(r) || (test && !options)) return replyError(res, "Local access required.", 403);
        auto bodyDoc = parseBody(r.body);
        if (!bodyDoc) return replyError(res, "Invalid JSON body", 400);
        easytier::Update update;
        std::string parseErr;
        if (!easytier::parseUpdate(bodyDoc.root(), update, &parseErr)) {
            return replyError(res, parseErr.empty() ? "Invalid EasyTier settings" : parseErr, 400);
        }
        easytier::Config next;
        {
            std::lock_guard lock(mutex);
            next = easyCfg;
        }
        easytier::applyUpdate(next, update);
        if (next.enabled && next.shareToken.empty()) {
            std::string tokenErr;
            next.shareToken = generateDirectToken(&tokenErr);
            if (next.shareToken.empty()) {
                return replyError(res, tokenErr.empty() ? "Failed to generate overlay passcode" : tokenErr, 500);
            }
        }
        std::vector<std::shared_ptr<Session>> revoked;
        std::string saveErr;
        // Validate before anything is stored or applied (also in fixture mode). A
        // disabled overlay may hold an incomplete draft configuration.
        if (next.enabled && !easytier::validate(next, &saveErr)) {
            return replyError(res, saveErr.empty() ? "Invalid EasyTier settings" : saveErr, 400);
        }
        if (!test && !easytier::save(next, &saveErr)) {
            return replyError(res, saveErr.empty() ? "Could not save EasyTier settings" : saveErr, 500);
        }
        {
            std::lock_guard lock(mutex);
            const bool tokenChanged = easyCfg.shareToken != next.shareToken;
            const bool disabled = easyCfg.enabled && !next.enabled;
            easyCfg = next;
            if (disabled || tokenChanged) {
                for (auto it = sessions.begin(); it != sessions.end(); ) {
                    if (!it->second.direct) {
                        revoked.push_back(std::move(it->second.session));
                        it = sessions.erase(it);
                    } else {
                        ++it;
                    }
                }
            }
        }
        // Restart (or stop) the supervised child immediately. The virtual address and
        // the peer allowlist follow on the next maintenance pass (<= 5 s), which keeps
        // this request off the easytier-cli timeout.
        easySupervisor.configure(next, machineId);
        easySupervisor.tick();
        easyAccess.invalidate();
        if (test) refresh();
        applyOverlayListener();
        auto outDoc = MutJsonDoc::object();
        {
            std::lock_guard lock(mutex);
            outDoc = easytier::overlayConfigDoc(easyCfg, overlay, true);
        }
        reply(res, outDoc);
        // Release revoked overlay sessions after both locks.
    });
    server.Post("/api/direct", [&](const Req& r, Res& res){
        if (!state.local(r) || (test && !options)) return replyError(res, "Local access required.", 403);
        auto bodyDoc = parseBody(r.body);
        if (!bodyDoc) return replyError(res, "Invalid JSON body", 400);
        auto body = bodyDoc.root();
        if (!body.isObject()) return replyError(res, "Expected a JSON object", 400);
        std::vector<std::shared_ptr<Session>> revoked;
        {
            std::lock_guard dlock(directServerMutex);
            DirectConfig prev;
            {
                std::lock_guard lock(mutex);
                prev = directCfg;
            }
            DirectConfig next = prev;
            if (body["enabled"].isBool())
                next.enabled = body.boolean("enabled");
            if (auto pv = body["port"]; !pv.isNull()) {
                if (!pv.isInt())
                    return replyError(res, "Direct port must be between 1024 and 65535 (excluding 7443 and 17581).", 400);
                int p = pv.i32();
                if (!isValidDirectPort(p))
                    return replyError(res, "Direct port must be between 1024 and 65535 (excluding 7443 and 17581).", 400);
                next.port = static_cast<uint16_t>(p);
            }
            if (body.boolean("rotateToken", false) || (next.enabled && next.token.empty())) {
                std::string tokErr;
                next.token = generateDirectToken(&tokErr);
                if (next.token.empty()) return replyError(res, tokErr.empty() ? "Failed to generate random token" : tokErr, 500);
            }
            const bool revokeDirect = (!next.enabled && prev.enabled) || (next.token != prev.token);
            std::string applyErr;
            bool applied = false;
            const bool ok = applyDirectConfigLocked(next, !test, &applyErr, &applied);
            if (applied && revokeDirect) {
                std::lock_guard lock(mutex);
                for (auto it = sessions.begin(); it != sessions.end(); ) {
                    if (it->second.direct) {
                        revoked.push_back(std::move(it->second.session));
                        it = sessions.erase(it);
                    } else {
                        ++it;
                    }
                }
            }
            if (!ok) {
                return replyError(res, applyErr.empty() ? "Could not apply Direct Network settings" : applyErr, 500);
            }
            std::lock_guard lock(mutex);
            reply(res, directStatusDoc(directCfg, directError, true));
        }
        // Release revoked Direct sessions after both locks.
    });
    if (state.port == 0) state.port = server.bind_to_any_port("127.0.0.1");
    else if (!server.bind_to_port("127.0.0.1", state.port)) state.port = -1;
    if (state.port <= 0) {
        if (errOut) *errOut = "TailRemote port is already in use";
        return false;
    }
    state.localHost = "127.0.0.1:" + std::to_string(state.port);
    if (!test && directCfg.enabled) {
        std::lock_guard dlock(directServerMutex);
        if (!applyDirectConfigLocked(directCfg, false)) {
            directBindPending.store(true, std::memory_order_release);
        }
    }
    rtc.startHevcProbe();
    // EasyTier runs as a child of this process, which is the LocalSystem TailRemote
    // service when the service is installed: the overlay is therefore already up on
    // the lock screen before anyone signs in (that is what Tailscale Unattended Mode
    // used to provide). Start it before the first status read.
    if (!test) {
        easySupervisor.configure(easyCfg, machineId);
        easySupervisor.tick();
    }
    if (options && options->listening) options->listening(state.port);
    refresh();
    applyOverlayListener();
    std::jthread maintenance([&](std::stop_token stop){
        unsigned ticks = 0;
        bool powerActive = false;
        while (!stop.stop_requested() && !quitting) {
            Sleep(200);
            bool hasSessions = false;
            if (++ticks % 5 == 0) {
                std::vector<std::shared_ptr<Session>> expired;
                {
                    std::lock_guard lock(mutex);
                    for (const auto& [k, active] : sessions) {
                        recordSessionDiagLocked(state, active.session->diagnostics());
                    }
                    for (auto it = sessions.begin(); it != sessions.end(); ) {
                        if (it->second.session->expired()) {
                            expired.push_back(std::move(it->second.session));
                            it = sessions.erase(it);
                        } else {
                            ++it;
                        }
                    }
                    hasSessions = !sessions.empty();
                    if (restorePending && sessions.empty()) {
                        auto now=Clock::now();
                        if (!idleSince) idleSince=now;
                        if (now-*idleSince >= std::chrono::seconds(3)) {
                            restorePending=!restoreModes();
                            idleSince=now;
                        }
                    }
                }
                // Release expired sessions outside `mutex`.
            } else {
                std::lock_guard lock(mutex);
                hasSessions = !sessions.empty();
            }
            if (hasSessions != powerActive) {
                powerActive = hasSessions;
                if (powerActive) {
                    transfer.syncSequence();
                    if (!test) updaterMgr.checkIfStale(resolvedLanguage(), skippedUpdateVersion());
                }
                SetThreadExecutionState(powerActive
                    ? (ES_CONTINUOUS | ES_DISPLAY_REQUIRED | ES_SYSTEM_REQUIRED)
                    : ES_CONTINUOUS);
            }
            if (!test && directBindPending.load(std::memory_order_acquire) && ticks % 10 == 0) {
                std::lock_guard dlock(directServerMutex);
                DirectConfig retryCfg;
                {
                    std::lock_guard lock(mutex);
                    retryCfg = directCfg;
                }
                if (!retryCfg.enabled) {
                    directBindPending.store(false, std::memory_order_release);
                } else if (!directServer || boundDirectPort != retryCfg.port) {
                    applyDirectConfigLocked(retryCfg, false);
                } else {
                    directBindPending.store(false, std::memory_order_release);
                }
            }
            if (!test && ticks % 2 == 0) {
                // Supervise the child: relaunch with exponential backoff (30 s cap).
                easySupervisor.tick();
            }
            if (ticks % 25 == 0) {
                // Keep the overlay listener on the current virtual IPv4 and the
                // status snapshot fresh (easytier-cli results are cached for 5 s).
                if (!test) refresh();
                applyOverlayListener();
            }
            if (!test && ticks % 10 == 0) {
                settings::refreshLocalKeyAcl({}, true);
            }
            if (!test && ticks == 75 && !rtc.hevcSupported()) {
                HRESULT hrCom = CoInitializeEx(nullptr, COINIT_MULTITHREADED);
                rtc.ensureHevcSupported();
                if (SUCCEEDED(hrCom)) CoUninitialize();
            }
            if (!test && (ticks == 50 || ticks % 108000 == 0)) {
                updaterMgr.checkAsync(resolvedLanguage(), skippedUpdateVersion());
            }
            if (hasSessions && ticks % 2 == 0) {
                if (auto event = transfer.pollClipboard()) {
                    std::vector<std::shared_ptr<Session>> targets;
                    {
                        std::lock_guard lock(mutex);
                        targets.reserve(sessions.size());
                        for (const auto& [k, active] : sessions) targets.push_back(active.session);
                    }
                    for (const auto& s : targets) s->sendMessage(*event);
                }
            }
            if (ticks % 100 == 0) expireAuthFailures(state);
            bool online = false;
            {
                std::lock_guard lock(mutex);
                online = overlay.running;
            }
            if ((online && ticks % 100 == 0) || (!online && ticks % 40 == 0)) refresh();
        }
        if (powerActive) SetThreadExecutionState(ES_CONTINUOUS);
        server.stop();
    });
    if (options && options->overlayListening && test) {
        std::lock_guard olock(overlayServerMutex);
        if (boundOverlayPort > 0) options->overlayListening(boundOverlayPort);
    }
    server.listen_after_bind();
    stopDirectServer();
    {
        std::lock_guard olock(overlayServerMutex);
        stopOverlayServerLocked();
    }
    easySupervisor.stop();
    maintenance.request_stop();
    maintenance.join();
    joinProgDisc();
    sessions.clear();
    if (state.physicalModes) restoreModes();
    return true;
}
}
