#include "CliInternal.h"
#include "DirectNetwork.h"
#include "EasyTier.h"
#include "Preferences.h"
#include "media/VirtualDisplayPolicy.h"
#include <windows.h>
#include <algorithm>
#include <cmath>
#include <cstdio>

namespace tv::cli {
namespace {

struct PeerDiscovery {
    std::vector<std::string> lines;
    std::string error;
};

PeerDiscovery discoverPeerLines() {
    PeerDiscovery out;
    // The CLI never starts the child: it queries the RPC portal the TailRemote service
    // already owns, then validates neighbours with the TailRemote device probe.
    const auto cfg = easytier::load();
    if (!cfg.enabled) {
        out.error = "EasyTier is disabled. Run `tailremote easytier on`.";
        return out;
    }
    easytier::Access access;
    auto overlay = easytier::readOverlay(cfg, nullptr, access, easytier::machineIdentity());
    if (!overlay.running) out.error = overlay.error;
    if (overlay.ip.empty() && out.error.empty()) out.error = "EasyTier has no virtual IPv4 address.";
    for (const auto& peer : availableOverlayPeers(overlay.peers, nullptr)) {
        if (peer.ipv4.empty()) continue;
        std::string name = peer.name.empty() ? peer.ipv4 : peer.name;
        std::string meta = peer.available ? "online" : "offline";
        std::string route = peer.networkPath;
        if (peer.latencyMs) {
            if (!route.empty()) route += " ";
            route += std::to_string(*peer.latencyMs) + "ms";
        }
        if (!route.empty()) meta += ", " + route;
        out.lines.push_back(name + " (" + meta + "): " + easytier::overlayBaseURL(peer.ipv4));
    }
    return out;
}

std::string windowsVersionString() {
    using RtlGetVersionFn = LONG(WINAPI*)(OSVERSIONINFOW*);
    OSVERSIONINFOW vi{};
    vi.dwOSVersionInfoSize = sizeof(vi);
    if (HMODULE nt = GetModuleHandleW(L"ntdll.dll")) {
        auto fn = reinterpret_cast<RtlGetVersionFn>(GetProcAddress(nt, "RtlGetVersion"));
        if (fn && fn(&vi) == 0) {
            return std::to_string(vi.dwMajorVersion) + "." +
                   std::to_string(vi.dwMinorVersion) + "." +
                   std::to_string(vi.dwBuildNumber);
        }
    }
    return "unknown";
}

} // namespace

void printEasyTierSection(JsonVal status) {
    auto et = status["easytier"];
    if (!et.isObject()) {
        std::fputs("EasyTier: not reported by this host\n", stdout);
        return;
    }
    if (!et.boolean("enabled", false)) {
        std::fputs("EasyTier: disabled\n", stdout);
        return;
    }
    std::fprintf(stdout, "EasyTier: %s (mode=%s", et.boolean("running", false) ? "running" : "not running",
                 et.str("mode", "manual").c_str());
    if (et.str("mode") == "configServer") {
        std::fprintf(stdout, ", server=%s", et.str("configServerUrl").c_str());
    } else if (!et.str("networkName").empty()) {
        std::fprintf(stdout, ", network=%s", et.str("networkName").c_str());
    }
    if (!et.str("subnet").empty()) std::fprintf(stdout, ", subnet=%s", et.str("subnet").c_str());
    if (!et.str("version").empty()) std::fprintf(stdout, ", core=%s", et.str("version").c_str());
    std::fputs(")\n", stdout);
    std::fprintf(stdout, "  address: %s\n",
                 et.str("virtualIpv4").empty() ? "(none yet)" : et.str("virtualIpv4").c_str());
    if (!et.str("autoIpv4").empty()) std::fprintf(stdout, "  assigned: %s\n", et.str("autoIpv4").c_str());
    if (!et.str("url").empty()) std::fprintf(stdout, "  url: %s\n", et.str("url").c_str());
    const int peers = et.i32("peers", 0);
    if (peers <= 0) {
        std::fputs("  peers: none (join this EasyTier network from another device)\n", stdout);
    } else {
        std::fprintf(stdout, "  peers: %d\n", peers);
        et["peerList"].forEachArray([](JsonVal p) {
            if (!p.isObject()) return;
            std::vector<std::string> meta;
            if (!p.str("cost").empty()) meta.push_back("cost=" + p.str("cost"));
            if (p["latencyMs"].isNum()) meta.push_back(std::to_string(p.i32("latencyMs", 0)) + "ms");
            if (!p.str("loss").empty()) meta.push_back("loss=" + p.str("loss"));
            if (!p.str("tunnel").empty()) meta.push_back("tunnel=" + p.str("tunnel"));
            if (!p.str("nat").empty()) meta.push_back("nat=" + p.str("nat"));
            if (!p.str("networkPath").empty()) meta.push_back(p.str("networkPath"));
            std::string joined;
            for (size_t i = 0; i < meta.size(); ++i) {
                if (i) joined += ", ";
                joined += meta[i];
            }
            std::fprintf(stdout, "  - %s (%s)%s%s\n", p.str("hostname").c_str(), p.str("ipv4").c_str(),
                         joined.empty() ? "" : ", ", joined.c_str());
        });
    }
    if (!et.str("error").empty()) std::fprintf(stdout, "  note: %s\n", et.str("error").c_str());
}

int emitStatus(const JsonDoc& statusDoc, bool includePeers) {
    auto status = statusDoc.root();
    std::string url = status.str("url");
    std::string netErr = status.str("networkError");
    auto updateObj = status["update"];
    std::string version = updateObj.str("current");
    if (version.empty()) version = updateObj.str("currentVersion");
    std::string availableVersion = updateObj.str("available");
    auto displays = status["displays"];
    auto directObj = status["direct"];
    auto easyTierObj = status["easytier"];
    const bool easyTierRunning = easyTierObj.boolean("running", false);
    const bool easyTierEnabled = easyTierObj.boolean("enabled", false);
    const std::string easyTierErr = easyTierObj.str("error");
    const std::string overlayUrl = easyTierObj.str("url");
    const bool directEnabled = directObj.boolean("enabled", false);
    const std::string directErr = directObj.str("error");
    const bool directListening = directObj.boolean("listening", directEnabled && directErr.empty());
    const bool directReady = directEnabled && directListening && directErr.empty();

    std::vector<std::string> actions;
    if (url.empty() && !directReady) {
        if (directEnabled && !directErr.empty()) {
            actions.push_back(directErr);
        } else if (!easyTierEnabled) {
            actions.push_back("Enable EasyTier (`tailremote easytier on`) or Direct Network (`tailremote direct on`).");
        } else {
            actions.push_back(netErr.empty()
                                  ? "Join the same EasyTier network from the other device and wait for its peer address."
                                  : netErr);
        }
    }
    if (!displays.isArray() || displays.size() == 0) {
        actions.push_back("No active display detected. Connect or enable a display to share this PC.");
    }
    const bool ready = actions.empty();
    std::vector<std::string> hints;
    {
        std::vector<std::string> relayedRegions;
        bool anyRelayed = false;
        status["sessions"].forEachArray([&](JsonVal sess) {
            const std::string path = sess.str("networkPath");
            if (path.rfind("relay:", 0) == 0) {
                anyRelayed = true;
                std::string region = path.substr(6);
                if (!region.empty() &&
                    std::find(relayedRegions.begin(), relayedRegions.end(), region) == relayedRegions.end()) {
                    relayedRegions.push_back(std::move(region));
                }
            }
        });
        if (anyRelayed) {
            std::string relay = "EasyTier relay";
            if (!relayedRegions.empty()) {
                relay += " (";
                for (size_t i = 0; i < relayedRegions.size(); ++i) {
                    if (i > 0) relay += ", ";
                    relay += relayedRegions[i];
                }
                relay += ")";
            }
            hints.push_back("Active session is relayed via " + relay +
                            ". Check `easytier-cli peer` (cost/latency), `easytier-cli route` and `easytier-cli stun`; "
                            "a p2p tunnel usually needs UPnP/NAT-PMP or a public node in the network.");
        }
    }

    std::fprintf(stdout, "Device:   %s\n", status.str("name", "This PC").c_str());
    if (!version.empty()) {
        if (!availableVersion.empty() && availableVersion != version) {
            std::fprintf(stdout, "Version:  %s (%s available; run `tailremote update`)\n",
                         version.c_str(), availableVersion.c_str());
        } else {
            std::fprintf(stdout, "Version:  %s\n", version.c_str());
        }
    }
    {
        std::string codecs;
        status["codecs"].forEachArray([&](JsonVal c) {
            if (c.isString()) {
                if (!codecs.empty()) codecs += ",";
                codecs += c.str();
            }
        });
        if (codecs.empty()) codecs = "none";
        const char* service = status.boolean("remoteUnlock", false) ? "installed" : "none";
        const bool vddInstalled = status.boolean("virtualDisplayDriverInstalled", false);
        const bool vddDisabled = status.boolean("virtualDisplayDriverDisabled", false);
        const char* vdd = vdd::policy::cliVddStatusLabel(vddInstalled, vddDisabled);
        if (vddDisabled) {
            hints.push_back("Virtual Display Driver is disabled in Device Manager. Enable it under Display adapters to add a virtual display.");
        }
#if defined(_M_ARM64) || defined(__aarch64__)
        const char* arch = "arm64";
#elif defined(_M_X64) || defined(__x86_64__)
        const char* arch = "x64";
#else
        const char* arch = "x86";
#endif
        std::string hostLine = "Windows " + windowsVersionString() + " (" + arch +
                               "), service=" + service + ", codecs=" + codecs + ", vdd=" + vdd;
        if (status["lastServiceChildExitCode"].isNum()) {
            hostLine += ", lastChildExit=" + std::to_string(status.i64("lastServiceChildExitCode", 0));
            const std::string exitAt = status.str("lastServiceChildExitAt");
            if (!exitAt.empty()) hostLine += " @ " + exitAt;
        }
        std::fprintf(stdout, "Host:     %s\n", hostLine.c_str());
    }
    std::fprintf(stdout, "Status:   %s\n", ready ? "Ready" : "Action required");
    std::fprintf(stdout, "URL:      %s\n", url.empty() ? "(unavailable)" : url.c_str());
    printEasyTierSection(status);
    if (easyTierRunning && !easyTierErr.empty()) {
        std::fprintf(stdout, "EasyTierNote: %s\n", easyTierErr.c_str());
    }
    if (directEnabled) {
        auto d = status["direct"];
        std::fprintf(stdout, "Direct:   enabled (port %d)\n", d.i32("port", int(DirectConfig::kDefaultPort)));
        d["urls"].forEachArray([](JsonVal u) {
            if (u.isString()) std::fprintf(stdout, "  - %s\n", u.str().c_str());
        });
    } else {
        std::fputs("Direct:   disabled\n", stdout);
    }
    if (!displays.isArray() || displays.size() == 0) {
        std::fputs("Displays: none\n", stdout);
    } else {
        std::fputs("Displays:\n", stdout);
        displays.forEachArray([](JsonVal d) {
            std::string dispName = d.str("name");
            if (dispName.empty()) dispName = d.str("id");
            if (dispName.empty()) dispName = "Display";
            const int width = d.i32("width", 0);
            const int height = d.i32("height", 0);
            const int pixelWidth = d.i32("pixelWidth", 0);
            const int pixelHeight = d.i32("pixelHeight", 0);
            const int hz = static_cast<int>(std::lround(d.num("refreshRate", 0.0)));

            std::vector<std::string> meta;
            if (width > 0 && height > 0) {
                meta.push_back(std::to_string(width) + "x" + std::to_string(height));
            }
            if (pixelWidth > 0 && pixelHeight > 0 && (pixelWidth != width || pixelHeight != height)) {
                meta.push_back(std::to_string(pixelWidth) + "x" + std::to_string(pixelHeight) + " px");
            }
            if (hz > 0) {
                meta.push_back(std::to_string(hz) + "Hz");
            }
            if (d.boolean("primary", false)) meta.push_back("primary");
            if (d.boolean("isVirtual", false)) meta.push_back("virtual");
            if (d.boolean("hdr", false)) meta.push_back("HDR");
            const std::string gpu = d.str("gpu");
            if (!gpu.empty()) meta.push_back(gpu);

            if (meta.empty()) {
                std::fprintf(stdout, "  - %s\n", dispName.c_str());
            } else {
                std::string joined;
                for (size_t i = 0; i < meta.size(); ++i) {
                    if (i > 0) joined += ", ";
                    joined += meta[i];
                }
                std::fprintf(stdout, "  - %s (%s)\n", dispName.c_str(), joined.c_str());
            }
        });
    }
    auto sessions = status["sessions"];
    const int connections = status.i32("connections", 0);
    if (sessions.isArray() && sessions.size() > 0) {
        std::fputs("Sessions:\n", stdout);
        sessions.forEachArray([](JsonVal sess) {
            const int width = sess.i32("width", 0);
            const int height = sess.i32("height", 0);
            const int fps = static_cast<int>(std::lround(sess.num("fps", 0.0)));
            const std::string encoder = sess.str("encoder");
            const std::string codec = sess.str("codec");
            const std::string capture = sess.str("capture");
            const std::string colorConvert = sess.str("colorConvert");
            const std::string networkPath = sess.str("networkPath");
            const bool isDirect = sess.boolean("direct", false);
            const std::string connState = sess.str("connectionState");
            const std::string iceState = sess.str("iceState");
            const bool hasFrames = sess["framesEncoded"].isNum();
            const int64_t framesEncoded = sess.i64("framesEncoded", 0);

            std::vector<std::string> meta;
            if (width > 0 && height > 0) {
                meta.push_back(std::to_string(width) + "x" + std::to_string(height));
            }
            if (fps > 0) {
                meta.push_back(std::to_string(fps) + "fps");
            }
            if (!encoder.empty()) {
                meta.push_back(encoder);
            } else if (!codec.empty()) {
                meta.push_back(codec);
            }
            if (!capture.empty()) {
                meta.push_back(capture);
            }
            if (!colorConvert.empty()) {
                meta.push_back(colorConvert);
            }
            if (!networkPath.empty()) {
                meta.push_back(networkPath);
            } else if (isDirect) {
                meta.push_back("direct");
            }
            if (!connState.empty()) {
                meta.push_back(connState);
            }
            if (!iceState.empty() && iceState != "connected") {
                meta.push_back("ice=" + iceState);
            }
            if (hasFrames) {
                meta.push_back("frames=" + std::to_string(framesEncoded));
            }

            if (!meta.empty()) {
                std::string joined;
                for (size_t i = 0; i < meta.size(); ++i) {
                    if (i > 0) joined += ", ";
                    joined += meta[i];
                }
                std::fprintf(stdout, "  - %s\n", joined.c_str());
            } else {
                const std::string id = sess.str("id");
                std::fprintf(stdout, "  - %s\n", id.empty() ? "active" : id.c_str());
            }
        });
    } else if (connections > 0) {
        std::fprintf(stdout, "Sessions: %d\n", connections);
    } else {
        std::fputs("Sessions: none\n", stdout);
    }
    const std::string lastSessionErr = status.str("lastSessionError");
    if (!lastSessionErr.empty()) {
        std::fprintf(stdout, "LastError: %s\n", lastSessionErr.c_str());
    }
    if (includePeers) {
        auto peers = discoverPeerLines();
        if (!peers.error.empty()) {
            std::fprintf(stdout, "Peers:    unavailable (%s)\n", peers.error.c_str());
        } else if (peers.lines.empty()) {
            std::fputs("Peers:    none\n", stdout);
        } else {
            std::fputs("Peers:\n", stdout);
            for (const auto& line : peers.lines) {
                std::fprintf(stdout, "  - %s\n", line.c_str());
            }
        }
    }
    if (!actions.empty()) {
        std::fputs("\nAction required:\n", stdout);
        for (const auto& item : actions) {
            std::fprintf(stdout, "  - %s\n", item.c_str());
        }
    }
    if (!hints.empty()) {
        std::fputs("\nHints:\n", stdout);
        for (const auto& item : hints) {
            std::fprintf(stdout, "  - %s\n", item.c_str());
        }
    }
    if (!actions.empty() || !hints.empty()) {
        std::fputs("\nHelp:     https://tailremote.com/SKILL.md\n", stdout);
    }
    std::fflush(stdout);
    return 0;
}

int runStatus() {
    auto status = fetchStatus();
    if (!status) {
        std::fputs("Status:   Not running\n", stderr);
        auto peers = discoverPeerLines();
        if (!peers.error.empty()) {
            std::fprintf(stderr, "Peers:    unavailable (%s)\n", peers.error.c_str());
        } else if (peers.lines.empty()) {
            std::fputs("Peers:    none\n", stderr);
        } else {
            std::fputs("Peers:\n", stderr);
            for (const auto& line : peers.lines) {
                std::fprintf(stderr, "  - %s\n", line.c_str());
            }
        }
        std::fputs("\nAction required:\n  - TailRemote is not running. Run `tailremote start`.\n", stderr);
        std::fflush(stderr);
        return 1;
    }
    return emitStatus(*status, true);
}

} // namespace tv::cli
