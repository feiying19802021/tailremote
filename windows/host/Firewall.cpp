#include "Firewall.h"
#include "DirectNetwork.h"
#include "EasyTierConfig.h"
#include "WinFs.h"
#include <windows.h>
#include <objbase.h>
#include <oleauto.h>
#include <netfw.h>
#include <shellapi.h>
#include <wrl/client.h>
#include <cwchar>
#include <string>
#include <vector>

namespace tv {
namespace {

using Microsoft::WRL::ComPtr;

constexpr wchar_t kLegacyRuleName[] = L"TailRemote";
constexpr wchar_t kUdpRuleName[] = L"TailRemote (UDP)";
constexpr wchar_t kTcpRuleName[] = L"TailRemote (TCP)";
// The EasyTier overlay listener: viewers reach the host's web UI + signaling on the
// virtual adapter, and the bundled easytier-core needs its own listener ports open so
// peers can hole-punch instead of relaying. Both rules are scoped by program path.
constexpr wchar_t kOverlayTcpRuleName[] = L"TailRemote (Overlay TCP)";
constexpr wchar_t kEasyTierTcpRuleName[] = L"EasyTier (TCP)";
constexpr wchar_t kEasyTierUdpRuleName[] = L"EasyTier (UDP)";
constexpr wchar_t kEasyTierCoreName[] = L"easytier-core.exe";

// One reconcile target for ensureFirewallRules. An empty localPorts means "this rule
// must not exist" and any copy of it is removed.
struct RuleSpec {
    const wchar_t* name;
    std::wstring program;
    long protocol;
    std::wstring localPorts;
};
constexpr long kAllProfiles =
    NET_FW_PROFILE2_DOMAIN | NET_FW_PROFILE2_PRIVATE | NET_FW_PROFILE2_PUBLIC;

struct ComScope {
    bool uninit = false;
    bool ok = false;
    ComScope() {
        HRESULT hr = CoInitializeEx(nullptr, COINIT_MULTITHREADED);
        if (hr == S_OK || hr == S_FALSE) {
            uninit = true;
            ok = true;
        } else if (hr == RPC_E_CHANGED_MODE) {
            ok = true;
        }
    }
    ~ComScope() {
        if (uninit) CoUninitialize();
    }
    ComScope(const ComScope&) = delete;
    ComScope& operator=(const ComScope&) = delete;
};

struct Bstr {
    BSTR ptr = nullptr;
    Bstr() = default;
    explicit Bstr(const wchar_t* s) : ptr(s ? SysAllocString(s) : nullptr) {}
    explicit Bstr(const std::wstring& s)
        : ptr(SysAllocStringLen(s.c_str(), static_cast<UINT>(s.size()))) {}
    ~Bstr() {
        if (ptr) SysFreeString(ptr);
    }
    Bstr(const Bstr&) = delete;
    Bstr& operator=(const Bstr&) = delete;
    BSTR* put() {
        if (ptr) {
            SysFreeString(ptr);
            ptr = nullptr;
        }
        return &ptr;
    }
    operator BSTR() const { return ptr; }
    explicit operator bool() const { return ptr != nullptr; }
};

bool isProcessElevated() {
    HANDLE token = nullptr;
    if (!OpenProcessToken(GetCurrentProcess(), TOKEN_QUERY, &token)) return false;
    TOKEN_ELEVATION elev{};
    DWORD size = sizeof(elev);
    bool ok = GetTokenInformation(token, TokenElevation, &elev, sizeof(elev), &size) &&
              elev.TokenIsElevated != 0;
    CloseHandle(token);
    return ok;
}

std::wstring currentExePath() {
    std::wstring buf(MAX_PATH, L'\0');
    for (;;) {
        DWORD n = GetModuleFileNameW(nullptr, buf.data(), static_cast<DWORD>(buf.size()));
        if (n == 0) return {};
        if (n < buf.size() - 1) {
            buf.resize(n);
            return buf;
        }
        if (buf.size() >= 32768) return {};
        buf.resize(buf.size() * 2);
    }
}

std::wstring expandPath(const wchar_t* raw) {
    if (!raw || !*raw) return {};
    std::wstring s(raw);
    if (s.find(L'%') != std::wstring::npos) {
        DWORD need = ExpandEnvironmentStringsW(s.c_str(), nullptr, 0);
        if (need > 0 && need <= 32768) {
            std::wstring expanded(need, L'\0');
            DWORD written = ExpandEnvironmentStringsW(s.c_str(), expanded.data(), need);
            if (written > 0 && written <= need) {
                expanded.resize(written - 1);
                s = std::move(expanded);
            }
        }
    }
    return fs::normalize(s);
}

bool pathsEqual(const wchar_t* rulePath, const std::wstring& targetPath) {
    std::wstring expanded = expandPath(rulePath);
    if (expanded.empty() || targetPath.empty()) return false;
    return _wcsicmp(expanded.c_str(), targetPath.c_str()) == 0;
}

ComPtr<INetFwRules> openFirewallRules() {
    ComPtr<INetFwPolicy2> policy;
    if (FAILED(CoCreateInstance(__uuidof(NetFwPolicy2), nullptr, CLSCTX_INPROC_SERVER,
                                IID_PPV_ARGS(&policy))) || !policy) {
        return {};
    }
    ComPtr<INetFwRules> rules;
    if (FAILED(policy->get_Rules(&rules)) || !rules) return {};
    return rules;
}

void removeRulesByName(INetFwRules* rules, const wchar_t* name) {
    Bstr bName(name);
    if (!bName) return;
    for (int i = 0; i < 16; ++i) {
        ComPtr<INetFwRule> existing;
        if (FAILED(rules->Item(bName, &existing)) || !existing) break;
        existing.Reset();
        if (FAILED(rules->Remove(bName))) break;
    }
}

bool isUnrestrictedString(Bstr& val, const wchar_t* wildcard = L"*") {
    return !val || !*val || _wcsicmp(val, wildcard) == 0;
}

bool ruleMatches(INetFwRule* rule,
                 const std::wstring& programPath,
                 long protocol,
                 std::wstring_view expectedLocalPorts) {
    if (!rule) return false;
    VARIANT_BOOL enabled = VARIANT_FALSE;
    NET_FW_RULE_DIRECTION dir = NET_FW_RULE_DIR_OUT;
    NET_FW_ACTION action = NET_FW_ACTION_BLOCK;
    long proto = 0;
    long profiles = 0;
    Bstr app;
    Bstr localPorts;
    Bstr remotePorts;
    Bstr localAddrs;
    Bstr remoteAddrs;
    Bstr serviceName;
    Bstr ifaceTypes;
    if (FAILED(rule->get_Enabled(&enabled)) || enabled != VARIANT_TRUE) return false;
    if (FAILED(rule->get_Direction(&dir)) || dir != NET_FW_RULE_DIR_IN) return false;
    if (FAILED(rule->get_Action(&action)) || action != NET_FW_ACTION_ALLOW) return false;
    if (FAILED(rule->get_Protocol(&proto)) || proto != protocol) return false;
    if (FAILED(rule->get_Profiles(&profiles)) || (profiles & kAllProfiles) != kAllProfiles) return false;
    if (FAILED(rule->get_ApplicationName(app.put())) || !pathsEqual(app, programPath)) return false;
    if (FAILED(rule->get_LocalPorts(localPorts.put())) ||
        !firewallLocalPortsMatch(localPorts ? std::wstring_view(localPorts) : std::wstring_view{}, expectedLocalPorts)) {
        return false;
    }
    if (FAILED(rule->get_RemotePorts(remotePorts.put())) || !isUnrestrictedString(remotePorts)) return false;
    if (FAILED(rule->get_LocalAddresses(localAddrs.put())) || !isUnrestrictedString(localAddrs)) return false;
    if (FAILED(rule->get_RemoteAddresses(remoteAddrs.put())) || !isUnrestrictedString(remoteAddrs)) return false;
    if (FAILED(rule->get_ServiceName(serviceName.put())) || !isUnrestrictedString(serviceName)) return false;
    if (FAILED(rule->get_InterfaceTypes(ifaceTypes.put())) || !isUnrestrictedString(ifaceTypes, L"All")) return false;
    VARIANT ifaces;
    VariantInit(&ifaces);
    const HRESULT ifHr = rule->get_Interfaces(&ifaces);
    const bool unrestrictedIfaces = SUCCEEDED(ifHr) && (ifaces.vt == VT_EMPTY || ifaces.vt == VT_NULL);
    VariantClear(&ifaces);
    if (!unrestrictedIfaces) return false;
    return true;
}

bool addAllowRule(INetFwRules* rules,
                  const wchar_t* name,
                  const std::wstring& programPath,
                  long protocol,
                  const std::wstring& localPorts) {
    ComPtr<INetFwRule> rule;
    if (FAILED(CoCreateInstance(__uuidof(NetFwRule), nullptr, CLSCTX_INPROC_SERVER,
                                IID_PPV_ARGS(&rule))) || !rule) {
        return false;
    }
    Bstr bName(name);
    Bstr bApp(programPath);
    if (!bName || !bApp) return false;
    if (FAILED(rule->put_Name(bName))) return false;
    if (FAILED(rule->put_ApplicationName(bApp))) return false;
    if (FAILED(rule->put_Protocol(protocol))) return false;
    if (!localPorts.empty() && localPorts != L"*") {
        Bstr bPorts(localPorts);
        if (!bPorts || FAILED(rule->put_LocalPorts(bPorts))) return false;
    }
    if (FAILED(rule->put_Direction(NET_FW_RULE_DIR_IN))) return false;
    if (FAILED(rule->put_Action(NET_FW_ACTION_ALLOW))) return false;
    if (FAILED(rule->put_Profiles(NET_FW_PROFILE2_ALL))) return false;
    if (FAILED(rule->put_Enabled(VARIANT_TRUE))) return false;
    return SUCCEEDED(rules->Add(rule.Get()));
}

} // namespace

bool isOwnedFirewallRuleName(std::wstring_view name) {
    if (name.empty()) return false;
    const std::wstring s(name);
    return _wcsicmp(s.c_str(), kLegacyRuleName) == 0 ||
           _wcsicmp(s.c_str(), kUdpRuleName) == 0 ||
           _wcsicmp(s.c_str(), kTcpRuleName) == 0 ||
           _wcsicmp(s.c_str(), kOverlayTcpRuleName) == 0 ||
           _wcsicmp(s.c_str(), kEasyTierTcpRuleName) == 0 ||
           _wcsicmp(s.c_str(), kEasyTierUdpRuleName) == 0;
}

std::wstring formatDirectTcpLocalPorts(uint16_t port) {
    if (!isValidDirectPort(port)) return {};
    return std::to_wstring(port);
}

bool firewallLocalPortsMatch(std::wstring_view actual, std::wstring_view expected) {
    const std::wstring act(actual);
    const std::wstring exp(expected);
    if (exp.empty() || exp == L"*") {
        return act.empty() || _wcsicmp(act.c_str(), L"*") == 0;
    }
    return _wcsicmp(act.c_str(), exp.c_str()) == 0;
}

bool ensureFirewallRules(const std::wstring& programPath, std::optional<uint16_t> directTcpPort) {
    if (!isProcessElevated()) return false;
    std::wstring target = fs::normalize(programPath.empty() ? currentExePath() : programPath);
    if (target.empty()) return false;

    uint16_t tcpPort = 0;
    if (directTcpPort.has_value()) {
        tcpPort = isValidDirectPort(*directTcpPort) ? *directTcpPort : 0;
    } else {
        const auto cfg = loadDirectConfig();
        if (cfg.enabled && isValidDirectPort(cfg.port)) tcpPort = cfg.port;
    }
    const std::wstring tcpPortStr = formatDirectTcpLocalPorts(tcpPort);

    /*
     * The bundled easytier-core sits next to TailRemote.exe (build.ps1 stages it from
     * shared/easytier/version.json). Its listener ports are user-configurable, so the
     * pair of rules it needs is wildcarded on ports but pinned to that binary path.
     */
    std::wstring easytierCore;
    if (const std::wstring dir = fs::parentPath(target); !dir.empty()) {
        // resolveBinaries() accepts either layout, so the rules must follow both.
        for (const std::wstring& candidate : {fs::join(dir, kEasyTierCoreName),
                                              fs::join(fs::join(dir, L"easytier"), kEasyTierCoreName)}) {
            if (fs::isRegularFile(candidate)) {
                easytierCore = fs::normalize(candidate);
                break;
            }
        }
    }

    std::vector<RuleSpec> specs;
    specs.push_back({kUdpRuleName, target, NET_FW_IP_PROTOCOL_UDP, L"*"});
    specs.push_back({kTcpRuleName, target, NET_FW_IP_PROTOCOL_TCP, tcpPortStr});
    specs.push_back({kOverlayTcpRuleName, target, NET_FW_IP_PROTOCOL_TCP,
                     std::to_wstring(easytier::kOverlayPort)});
    /*
     * When the bundled node is gone (uninstalled EasyTier support, portable layout without
     * it) the specs are still registered with an empty port list, so the reconcile loop below
     * removes any EasyTier rules a previous install left behind instead of leaving them open.
     */
    specs.push_back({kEasyTierTcpRuleName, easytierCore, NET_FW_IP_PROTOCOL_TCP, easytierCore.empty() ? L"" : L"*"});
    specs.push_back({kEasyTierUdpRuleName, easytierCore, NET_FW_IP_PROTOCOL_UDP, easytierCore.empty() ? L"" : L"*"});

    ComScope com;
    if (!com.ok) return false;
    auto rules = openFirewallRules();
    if (!rules) return false;

    std::vector<int> totals(specs.size(), 0);
    std::vector<int> matches(specs.size(), 0);
    bool hasLegacy = false;

    ComPtr<IUnknown> unk;
    if (SUCCEEDED(rules->get__NewEnum(&unk)) && unk) {
        ComPtr<IEnumVARIANT> enumerator;
        if (SUCCEEDED(unk.As(&enumerator)) && enumerator) {
            VARIANT var;
            VariantInit(&var);
            ULONG fetched = 0;
            while (enumerator->Next(1, &var, &fetched) == S_OK && fetched == 1) {
                if (var.vt == VT_DISPATCH && var.pdispVal) {
                    ComPtr<INetFwRule> rule;
                    if (SUCCEEDED(var.pdispVal->QueryInterface(IID_PPV_ARGS(&rule))) && rule) {
                        Bstr name;
                        if (SUCCEEDED(rule->get_Name(name.put())) && name && *name) {
                            if (_wcsicmp(name, kLegacyRuleName) == 0) {
                                hasLegacy = true;
                            } else {
                                for (size_t i = 0; i < specs.size(); ++i) {
                                    if (_wcsicmp(name, specs[i].name) != 0) continue;
                                    ++totals[i];
                                    if (!specs[i].localPorts.empty() &&
                                        ruleMatches(rule.Get(), specs[i].program, specs[i].protocol,
                                                    specs[i].localPorts)) {
                                        ++matches[i];
                                    }
                                }
                            }
                        }
                    }
                }
                VariantClear(&var);
            }
            VariantClear(&var);
        }
    }

    if (hasLegacy) removeRulesByName(rules.Get(), kLegacyRuleName);

    bool ok = true;
    for (size_t i = 0; i < specs.size(); ++i) {
        const RuleSpec& spec = specs[i];
        if (spec.localPorts.empty()) {
            if (totals[i] > 0) removeRulesByName(rules.Get(), spec.name);
            continue;
        }
        if (totals[i] != 1 || matches[i] != 1) {
            removeRulesByName(rules.Get(), spec.name);
            ok = addAllowRule(rules.Get(), spec.name, spec.program, spec.protocol, spec.localPorts) && ok;
        }
    }
    return ok;
}

bool requestElevatedFirewallSync() {
    if (isProcessElevated()) return ensureFirewallRules();
    const std::wstring exe = currentExePath();
    if (exe.empty()) return false;
    SHELLEXECUTEINFOW sei{sizeof(sei)};
    sei.fMask = SEE_MASK_NOCLOSEPROCESS;
    sei.lpVerb = L"runas";
    sei.lpFile = exe.c_str();
    sei.lpParameters = L"--sync-firewall";
    sei.nShow = SW_HIDE;
    if (!ShellExecuteExW(&sei)) return false;
    if (!sei.hProcess) return true;
    const DWORD wait = WaitForSingleObject(sei.hProcess, 15000);
    DWORD code = 1;
    GetExitCodeProcess(sei.hProcess, &code);
    CloseHandle(sei.hProcess);
    return wait == WAIT_OBJECT_0 && code == 0;
}

bool removeFirewallRules() {
    if (!isProcessElevated()) return false;
    ComScope com;
    if (!com.ok) return false;
    auto rules = openFirewallRules();
    if (!rules) return false;
    removeRulesByName(rules.Get(), kLegacyRuleName);
    removeRulesByName(rules.Get(), kUdpRuleName);
    removeRulesByName(rules.Get(), kTcpRuleName);
    removeRulesByName(rules.Get(), kOverlayTcpRuleName);
    removeRulesByName(rules.Get(), kEasyTierTcpRuleName);
    removeRulesByName(rules.Get(), kEasyTierUdpRuleName);
    return true;
}

} // namespace tv
