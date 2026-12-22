#pragma once
#include <atomic>
#include <functional>
#include <string>
#include <vector>
namespace tv {
// Explicit fixture options are honored only by serve(test=true).
struct HostTestOptions {
    int port = 0;
    std::wstring webDirOverride;
    std::wstring transferDirectory;
    std::wstring localKeyPath;
    // Overlay fixture: the virtual IPv4 this node pretends to own and the source
    // addresses the overlay listener accepts (loopback fixtures connect from 127.0.0.1).
    std::string overlayIpv4 = "10.126.126.5";
    std::vector<std::string> overlayPeers = {"127.0.0.1"};
    std::function<void(int)> listening;
    std::function<void(int)> overlayListening;
};
bool serve(bool test, std::atomic_bool& quitting, void* fixtureWindow = nullptr, const char* testOutput = nullptr,
           const HostTestOptions* options = nullptr, std::string* errOut = nullptr);
}
