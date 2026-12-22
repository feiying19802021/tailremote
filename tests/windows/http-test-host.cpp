#include "Host.h"
#include <windows.h>
#include <roapi.h>
#include <iostream>
#include <sstream>
#include <string>
#include <thread>
#include <vector>

namespace {
std::vector<std::string> splitCsv(const std::wstring& text) {
    std::vector<std::string> out;
    std::wstring item;
    for (wchar_t c : text) {
        if (c == L',' || c == L';' || c == L' ') {
            if (!item.empty()) {
                out.emplace_back(item.begin(), item.end());
                item.clear();
            }
        } else {
            item.push_back(c);
        }
    }
    if (!item.empty()) out.emplace_back(item.begin(), item.end());
    return out;
}
}

int wmain(int argc, wchar_t** argv) {
    if (argc < 3 || argc > 6) return 2;
    SetProcessDpiAwarenessContext(DPI_AWARENESS_CONTEXT_PER_MONITOR_AWARE_V2);
    RoInitialize(RO_INIT_MULTITHREADED);
    std::atomic_bool quitting = false;
    tv::HostTestOptions options;
    options.webDirOverride = argv[1];
    options.transferDirectory = argv[2];
    if (argc >= 4) options.localKeyPath = argv[3];
    // Optional overlay fixture overrides: the source addresses the EasyTier listener
    // accepts, and the virtual IPv4 this node pretends to own.
    if (argc >= 5) options.overlayPeers = splitCsv(argv[4]);
    if (argc >= 6) {
        std::wstring ip(argv[5]);
        options.overlayIpv4 = std::string(ip.begin(), ip.end());
    }
    options.listening = [](int port) { std::cout << port << std::endl; };
    options.overlayListening = [](int port) { std::cout << "OVERLAY " << port << std::endl; };
    std::thread input([&] { std::string line; std::getline(std::cin, line); quitting = true; });
    std::string err;
    if (!tv::serve(true, quitting, nullptr, nullptr, &options, &err)) {
        std::cerr << err << std::endl;
        std::exit(1);
    }
    input.join();
    RoUninitialize();
}
