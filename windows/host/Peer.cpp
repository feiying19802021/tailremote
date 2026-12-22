#include "EasyTier.h"
#include "HttpClient.h"
#include "I18n.h"
#include "SmallContainers.h"
#include "WakeOnLAN.h"
#include <windows.h>
#include <algorithm>
#include <cctype>
#include <chrono>
#include <cmath>
#include <functional>
#include <mutex>
#include <optional>
#include <string>
#include <thread>
namespace tv {
namespace {
const tv::http::Session& sharedSession() {
    static const tv::http::Session session(true, 1500, 1500, 2000, 2000);
    return session;
}
// Peers are addressed by their EasyTier virtual IPv4 only; no DNS names, no TLS.
bool validIPv4(const std::string& ip) {
    uint32_t addr = 0;
    return wol::parseIPv4(ip, addr);
}
std::string peerAuthority(const std::string& ipv4) {
    return ipv4 + ":" + std::to_string(easytier::kOverlayPort);
}
JsonDoc requestOnConnection(const tv::http::Connection& connect, const std::string& ipv4,
                            const wchar_t* path, bool post) {
    // RequestOptions carries wide header text (WinHTTP style), so build the Origin header as UTF-16.
    const std::wstring origin = L"Origin: http://" + tv::i18n::toWide(peerAuthority(ipv4)) + L"\r\n";
    tv::http::RequestOptions opts;
    opts.method = post ? L"POST" : L"GET";
    opts.path = path;
    opts.headers = post ? origin.c_str() : nullptr;
    opts.secure = false;
    opts.maxBytes = 32768;
    auto resp = connect.send(opts);
    if (!resp.transportOk || resp.truncated || resp.status != 200) return {};
    return JsonDoc::parse(resp.body);
}
JsonDoc request(const std::string& ipv4, const wchar_t* path, bool post) {
    if (!validIPv4(ipv4)) return {};
    const auto& session = sharedSession();
    if (!session) return {};
    const auto host = std::wstring(ipv4.begin(), ipv4.end());
    auto connect = session.connect(host.c_str(), easytier::kOverlayPort);
    if (!connect) return {};
    return requestOnConnection(connect, ipv4, path, post);
}
void sortPeersByName(std::vector<OverlayPeer>& list) {
    auto lessIgnoreCase = [](const std::string& a, const std::string& b) {
        const size_t n = std::min(a.size(), b.size());
        for (size_t i = 0; i < n; ++i) {
            unsigned char ca = static_cast<unsigned char>(std::tolower(static_cast<unsigned char>(a[i])));
            unsigned char cb = static_cast<unsigned char>(std::tolower(static_cast<unsigned char>(b[i])));
            if (ca != cb) return ca < cb;
        }
        return a.size() < b.size();
    };
    insertionSort(list.begin(), list.end(), [&](const OverlayPeer& a, const OverlayPeer& b) {
        if (a.available != b.available) return a.available;
        if (lessIgnoreCase(a.name, b.name)) return true;
        if (lessIgnoreCase(b.name, a.name)) return false;
        return a.ipv4 < b.ipv4;
    });
}
}
// EasyTier does not report a peer operating system, so neighbours are validated by
// the TailRemote device probe instead of the old OS filter: a peer counts only when
// `GET http://<ipv4>:7443/api/device` answers with "service":"tailremote".
std::vector<OverlayPeer> availableOverlayPeers(
    const std::vector<OverlayPeer>& peers,
    easytier::Access* access,
    std::function<void(const std::vector<OverlayPeer>&)> onPartial) {
    std::vector<OverlayPeer> candidates;
    candidates.reserve(peers.size());
    for (const auto& p : peers) {
        if (p.online && validIPv4(p.ipv4)) candidates.push_back(p);
    }

    const bool streaming = static_cast<bool>(onPartial);
    auto probePeer = [streaming](const OverlayPeer& peer) -> std::optional<OverlayPeer> {
        const auto& session = sharedSession();
        if (!session) return std::nullopt;
        const auto host = std::wstring(peer.ipv4.begin(), peer.ipv4.end());
        auto connect = session.connect(host.c_str(), easytier::kOverlayPort);
        if (!connect) return std::nullopt;
        const auto started = std::chrono::steady_clock::now();
        auto response = requestOnConnection(connect, peer.ipv4, L"/api/device", false);
        if (response.isObject() && response.root().str("service") == "tailremote") {
            double elapsedMs = std::chrono::duration<double, std::milli>(
                std::chrono::steady_clock::now() - started).count();
            bool viewing = response.root().boolean("viewing", false);
            // On background refreshes, take a warm 1-RTT sample if the first probe paid cold TCP cost.
            if (elapsedMs > 100.0 && !streaming) {
                const auto warmStarted = std::chrono::steady_clock::now();
                auto warm = requestOnConnection(connect, peer.ipv4, L"/api/device", false);
                if (warm.isObject() && warm.root().str("service") == "tailremote") {
                    elapsedMs = std::chrono::duration<double, std::milli>(
                        std::chrono::steady_clock::now() - warmStarted).count();
                    viewing = warm.root().boolean("viewing", viewing);
                }
            }
            OverlayPeer out;
            out.id = peer.id.empty() ? peer.ipv4 : peer.id;
            out.name = response.root().str("name", peer.name);
            out.ipv4 = peer.ipv4;
            out.cost = peer.cost;
            out.lossRate = peer.lossRate;
            out.tunnelProto = peer.tunnelProto;
            out.natType = peer.natType;
            out.url = easytier::overlayBaseURL(peer.ipv4);
            out.deviceType = response.root().str("deviceType", "laptop") == "desktop" ? "desktop" : "laptop";
            out.available = true;
            out.viewing = viewing;
            out.latencyMs = std::max(1, static_cast<int>(std::lround(elapsedMs)));
            out.networkPath = peer.networkPath;
            response.root()["lan"].forEachArray([&](JsonVal item) {
                if (!item.isObject()) return;
                auto mac = wol::normalizeMac(item.str("mac"));
                std::string ip = item.str("ip");
                std::string bcast = item.str("broadcast");
                std::string sub = item.str("subnet");
                uint32_t dummy = 0;
                if (!mac || !wol::parseIPv4(ip, dummy) || !wol::isValidBroadcastIPv4(bcast)) return;
                out.lan.push_back(LanInterface{"", *mac, std::move(ip), std::move(bcast), std::move(sub)});
            });
            return out;
        }
        return std::nullopt;
    };

    std::vector<OverlayPeer> found;
    std::mutex foundMutex;
    constexpr size_t kBatch = 16;
    for (size_t base = 0; base < candidates.size(); base += kBatch) {
        const size_t count = std::min(kBatch, candidates.size() - base);
        std::vector<std::thread> workers;
        workers.reserve(count);
        struct JoinGuard {
            std::vector<std::thread>& threads;
            ~JoinGuard() {
                for (auto& w : threads) {
                    if (w.joinable()) w.join();
                }
            }
        } joinGuard{workers};
        for (size_t i = 0; i < count; ++i) {
            const OverlayPeer& peer = candidates[base + i];
            workers.emplace_back([&probePeer, &found, &foundMutex, &onPartial, peer]() {
                if (auto item = probePeer(peer)) {
                    std::vector<OverlayPeer> snapshot;
                    {
                        std::lock_guard lock(foundMutex);
                        found.push_back(std::move(*item));
                        sortPeersByName(found);
                        if (onPartial) snapshot = found;
                    }
                    if (onPartial && !snapshot.empty()) {
                        onPartial(snapshot);
                    }
                }
            });
        }
        for (auto& w : workers) {
            if (w.joinable()) w.join();
        }
    }
    // Re-read the EasyTier peer table once after probing so cost/latency reflect the fresh traffic.
    if (access) {
        const auto cli = access->query(true);
        FlatMap<std::string, std::string> pathById, pathByIp;
        FlatMap<std::string, std::optional<int>> latencyById;
        for (const auto& node : cli.peers) {
            auto path = easytier::networkPathForCost(node.cost, node.hostname);
            if (!node.id.empty()) {
                if (!path.empty()) pathById[node.id] = path;
                latencyById[node.id] = easytier::parseLatencyMs(node.latMs);
            }
            if (!node.ipv4.empty() && !path.empty()) pathByIp[node.ipv4] = path;
        }
        for (auto& p : found) {
            if (auto it = pathById.find(p.id); it != pathById.end()) p.networkPath = it->second;
            else if (auto it2 = pathByIp.find(p.ipv4); it2 != pathByIp.end()) p.networkPath = it2->second;
            if (auto lit = latencyById.find(p.id); lit != latencyById.end() && lit->second) p.latencyMs = lit->second;
        }
        wol::cacheOnlinePeers(found);
    } else {
        wol::cacheOnlinePeers(found);
    }

    // Merge offline peers that have a cached WoL MAC so the UI can wake them.
    auto cached = wol::loadCachedPeers();
    if (!cached.empty()) {
        std::vector<std::string> onlineKeys;
        onlineKeys.reserve(found.size() * 2);
        for (const auto& p : found) {
            if (!p.id.empty()) onlineKeys.push_back(p.id);
            if (!p.ipv4.empty()) onlineKeys.push_back(p.ipv4);
        }
        for (const auto& c : cached) {
            if (c.lan.empty()) continue;
            if ((!c.id.empty() && containsValue(onlineKeys, c.id)) ||
                (!c.ipv4.empty() && containsValue(onlineKeys, c.ipv4))) {
                continue;
            }
            OverlayPeer offline;
            offline.id = c.id.empty() ? c.ipv4 : c.id;
            offline.name = c.name.empty() ? c.ipv4 : c.name;
            offline.ipv4 = c.ipv4;
            offline.deviceType = c.deviceType.empty() ? "laptop" : c.deviceType;
            offline.online = false;
            offline.available = false;
            offline.lan = c.lan;
            for (const auto& p : peers) {
                if ((!c.id.empty() && p.id == c.id) || (!c.ipv4.empty() && p.ipv4 == c.ipv4)) {
                    offline.lastSeen = p.lastSeen;
                    break;
                }
            }
            found.push_back(std::move(offline));
        }
    }
    sortPeersByName(found);
    return found;
}
bool reverseActive(const std::string& ipv4, bool switchDirection) {
    auto result = request(ipv4, L"/api/control-state", switchDirection);
    return result.isObject() && result.root().boolean("viewing", false);
}
}
