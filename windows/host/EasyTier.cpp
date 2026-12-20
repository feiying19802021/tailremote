#include "EasyTier.h"

#include "Json.h"
#include "Tailnet.h"
#include "WinFs.h"
#include "EasyTierToken.h"

#include <windows.h>
#include <shlobj.h>

#include <algorithm>

namespace tv {
namespace {

struct Handle {
    HANDLE h = nullptr;
    ~Handle() { if (h && h != INVALID_HANDLE_VALUE) CloseHandle(h); }
};

std::wstring resolveEasyTierCliExe() {
    // 1. PATH (SearchPathW also checks the application directory).
    wchar_t buf[MAX_PATH * 2] = {0};
    if (SearchPathW(nullptr, L"easytier-cli.exe", nullptr, ARRAYSIZE(buf), buf, nullptr)) {
        return buf;
    }
    // 2. Program Files\EasyTier (default Windows install layout).
    PWSTR programFiles = nullptr;
    if (SUCCEEDED(SHGetKnownFolderPath(FOLDERID_ProgramFiles, 0, nullptr, &programFiles)) && programFiles) {
        auto exe = fs::join(fs::join(programFiles, L"EasyTier"), L"easytier-cli.exe");
        CoTaskMemFree(programFiles);
        if (fs::isRegularFile(exe)) return exe;
    } else if (programFiles) {
        CoTaskMemFree(programFiles);
    }
    // 3. Shipped next to TailRemote itself (optional bundling).
    auto selfDir = executableDirectory();
    if (!selfDir.empty()) {
        auto exe = fs::join(selfDir, L"easytier-cli.exe");
        if (fs::isRegularFile(exe)) return exe;
    }
    return {};
}

bool runCli(const std::wstring& exe, const std::wstring& args, std::string& output) {
    SECURITY_ATTRIBUTES sa{sizeof(sa), nullptr, TRUE};
    Handle reader, writer;
    if (!CreatePipe(&reader.h, &writer.h, &sa, 0)) return false;
    SetHandleInformation(reader.h, HANDLE_FLAG_INHERIT, 0);
    STARTUPINFOW si{sizeof(si)};
    si.dwFlags = STARTF_USESTDHANDLES;
    Handle discard{CreateFileW(L"NUL", GENERIC_WRITE, FILE_SHARE_READ | FILE_SHARE_WRITE,
                               &sa, OPEN_EXISTING, FILE_ATTRIBUTE_NORMAL, nullptr)};
    if (!discard.h) return false;
    si.hStdError = discard.h;
    si.hStdOutput = writer.h;
    PROCESS_INFORMATION pi{};
    auto cmd = L"\"" + exe + L"\" " + args;
    if (!CreateProcessW(exe.c_str(), cmd.data(), nullptr, nullptr, TRUE, CREATE_NO_WINDOW,
                        nullptr, nullptr, &si, &pi)) {
        return false;
    }
    Handle proc{pi.hProcess}, thread{pi.hThread};
    CloseHandle(writer.h);
    writer.h = nullptr;
    auto end = GetTickCount64() + 4000;
    for (;;) {
        DWORD available = 0, read = 0;
        if (!PeekNamedPipe(reader.h, nullptr, 0, nullptr, &available, nullptr)) break;
        if (available) {
            char buf[8192];
            if (!ReadFile(reader.h, buf, (DWORD)std::min<size_t>(available, sizeof(buf)), &read, nullptr)) break;
            output.append(buf, read);
        } else if (WaitForSingleObject(proc.h, 20) == WAIT_OBJECT_0) {
            if (!PeekNamedPipe(reader.h, nullptr, 0, nullptr, &available, nullptr) || !available) break;
        }
        if (GetTickCount64() > end || output.size() > 256 * 1024) {
            TerminateProcess(proc.h, 1);
            return false;
        }
    }
    WaitForSingleObject(proc.h, 1000);
    DWORD status = 1;
    GetExitCodeProcess(proc.h, &status);
    return status == 0;
}

bool applyNodeInfo(const std::string& json, EasyTierState& next) {
    auto doc = JsonDoc::parse(json);
    auto root = doc.root();
    if (!root.isObject()) return false;

    std::string ipv4 = root.str("ipv4_addr");
    if (auto slash = ipv4.find('/'); slash != std::string::npos) {
        ipv4.resize(slash);  // "172.21.0.1/24" -> bare address
    }
    if (!ipv4.empty()) {
        next.self = ipv4;
        next.present = true;
    }
    next.hostname = root.str("hostname");

    char name[128] = {0}, secret[128] = {0};
    std::string config = root.str("config");
    if (!config.empty() &&
        et_parse_network_identity(config.c_str(), name, sizeof(name), secret, sizeof(secret))) {
        char token[8] = {0};
        if (et_derive_share_token(name, secret, token)) {
            next.shareToken = token;
            next.authEnabled = true;
        }
    }
    return next.present || next.authEnabled;
}

} // namespace

bool refreshEasyTier(EasyTierState& out) {
    auto exe = resolveEasyTierCliExe();
    if (exe.empty()) return false;
    std::string raw;
    if (!runCli(exe, L"-o json node info", raw) || raw.empty()) return false;
    EasyTierState next;
    if (!applyNodeInfo(raw, next)) return false;
    out = std::move(next);
    return true;
}
} // namespace tv
