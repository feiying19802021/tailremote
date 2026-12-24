#include "EasyTier.h"
#include "DirectNetwork.h"
#include "ProtectedFs.h"
#include "WinFs.h"
#include <tailrtc.h>
#include <windows.h>
#include <algorithm>
#include <cctype>
#include <cstdio>
#include <cstdlib>
#include <vector>

namespace tv {
namespace easytier {
namespace {

using Clock = std::chrono::steady_clock;

// Repeated instant exits mean the configuration (or a port conflict) is fatal, so the
// supervisor stops retrying until the user re-arms it via configure()/enable.
constexpr int kGiveUpAfterFailures = 8;

bool isPlainIpv4(std::string_view text) {
    int groups = 0;
    int digits = 0;
    int value = 0;
    for (size_t i = 0; i <= text.size(); ++i) {
        if (i == text.size() || text[i] == '.') {
            if (digits == 0 || digits > 3 || value > 255) return false;
            ++groups;
            digits = 0;
            value = 0;
            if (i == text.size()) break;
            continue;
        }
        if (text[i] < '0' || text[i] > '9') return false;
        value = value * 10 + (text[i] - '0');
        ++digits;
    }
    return groups == 4;
}

std::string trimAscii(std::string_view s) {
    size_t a = s.find_first_not_of(" \t\r\n");
    if (a == std::string_view::npos) return {};
    const size_t b = s.find_last_not_of(" \t\r\n");
    return std::string(s.substr(a, b - a + 1));
}

std::string toLowerAscii(std::string_view s) {
    std::string out;
    out.reserve(s.size());
    for (unsigned char c : s) out.push_back(static_cast<char>(std::tolower(c)));
    return out;
}

struct Handle {
    HANDLE h = nullptr;
    Handle() = default;
    explicit Handle(HANDLE handle) : h(handle) {}
    ~Handle() { reset(); }
    void reset() {
        if (h && h != INVALID_HANDLE_VALUE) CloseHandle(h);
        h = nullptr;
    }
    /// Replaces the owned handle, closing the previous one (used when a freshly spawned
    /// process/thread handle is adopted).
    void reset(HANDLE handle) {
        if (h && h != INVALID_HANDLE_VALUE) CloseHandle(h);
        h = handle;
    }
    explicit operator bool() const { return h && h != INVALID_HANDLE_VALUE; }
};

std::wstring quoteArg(std::string_view arg) {
    // CommandLineToArgvW-compatible quoting: wrap in quotes, double trailing
    // backslashes, reject embedded quotes/control characters.
    std::wstring out = L"\"";
    size_t backslashes = 0;
    for (unsigned char c : arg) {
        if (c == '"') return {};
        if (c < 0x20) return {};
        if (c == '\\') {
            ++backslashes;
            continue;
        }
        out.append(backslashes, L'\\');
        backslashes = 0;
        out.push_back(static_cast<wchar_t>(c));
    }
    out.append(backslashes * 2, L'\\');
    out.push_back(L'"');
    return out;
}

// Runs `exe <args>` with a NUL stderr pipe and captures stdout. `timeoutMs` bounds
// the whole call; the child is terminated when it expires.
bool runCaptured(const std::wstring& exe, const std::vector<std::string>& args, std::string& output,
                 std::string& err, DWORD timeoutMs) {
    output.clear();
    std::wstring cmd = L"\"" + exe + L"\"";
    for (const auto& arg : args) {
        auto quoted = quoteArg(arg);
        if (quoted.empty()) {
            err = "EasyTier command line contains an invalid argument";
            return false;
        }
        cmd += L" ";
        cmd += quoted;
    }
    SECURITY_ATTRIBUTES sa{sizeof(sa), nullptr, TRUE};
    Handle reader, writer;
    if (!CreatePipe(&reader.h, &writer.h, &sa, 0)) {
        err = "Could not create EasyTier pipe";
        return false;
    }
    SetHandleInformation(reader.h, HANDLE_FLAG_INHERIT, 0);
    Handle discard{CreateFileW(L"NUL", GENERIC_WRITE, FILE_SHARE_READ | FILE_SHARE_WRITE, &sa, OPEN_EXISTING,
                               FILE_ATTRIBUTE_NORMAL, nullptr)};
    STARTUPINFOW si{sizeof(si)};
    si.dwFlags = STARTF_USESTDHANDLES;
    si.hStdOutput = writer.h;
    si.hStdError = discard.h;
    PROCESS_INFORMATION pi{};
    std::wstring mutableCmd = cmd;
    if (!CreateProcessW(exe.c_str(), mutableCmd.data(), nullptr, nullptr, TRUE, CREATE_NO_WINDOW, nullptr, nullptr,
                        &si, &pi)) {
        err = "Could not start easytier-cli.exe";
        return false;
    }
    Handle proc{pi.hProcess}, thread{pi.hThread};
    CloseHandle(writer.h);
    writer.h = nullptr;
    const ULONGLONG end = GetTickCount64() + timeoutMs;
    for (;;) {
        DWORD available = 0, read = 0;
        if (!PeekNamedPipe(reader.h, nullptr, 0, nullptr, &available, nullptr)) break;
        if (available) {
            char buf[8192];
            if (!ReadFile(reader.h, buf, static_cast<DWORD>(std::min<size_t>(available, sizeof(buf))), &read, nullptr))
                break;
            output.append(buf, read);
        } else if (WaitForSingleObject(proc.h, 20) == WAIT_OBJECT_0) {
            // Output can still arrive between PeekNamedPipe and process exit.
            if (!PeekNamedPipe(reader.h, nullptr, 0, nullptr, &available, nullptr) || !available) break;
        }
        if (GetTickCount64() > end || output.size() > 4 * 1024 * 1024) {
            TerminateProcess(proc.h, 1);
            err = "EasyTier command timed out";
            return false;
        }
    }
    WaitForSingleObject(proc.h, 1000);
    DWORD status = 1;
    GetExitCodeProcess(proc.h, &status);
    if (status != 0) {
        err = "easytier-cli command failed";
        return false;
    }
    return true;
}

std::string rpcPortalAddress() {
    return "127.0.0.1:" + std::to_string(kRpcPortalPort);
}

std::optional<double> toDouble(std::string_view text) {
    const std::string s = trimAscii(text);
    if (s.empty() || s == "-") return std::nullopt;
    char* end = nullptr;
    const double v = std::strtod(s.c_str(), &end);
    if (!end || end == s.c_str() || *end != '\0') return std::nullopt;
    return v;
}

// Percent-free hostname from "relay(2)"-style cost strings.
std::string costWord(std::string_view cost) {
    const size_t paren = cost.find('(');
    return paren == std::string_view::npos ? toLowerAscii(cost) : toLowerAscii(cost.substr(0, paren));
}

} // namespace

bool parsePeerJson(std::string_view json, std::vector<PeerRow>& out, std::string* err) {
    auto fail = [&](const char* msg) {
        if (err) *err = msg;
        return false;
    };
    auto doc = JsonDoc::parse(json);
    auto root = doc.root();
    if (!root.isArray()) return fail("easytier-cli peer output is not a JSON array");
    std::vector<PeerRow> rows;
    root.forEachArray([&](JsonVal item) {
        if (!item.isObject()) return;
        PeerRow row;
        // Field names verified in easytier-cli.rs:1307-1345 (PeerTableItem).
        row.cidr = item.str("cidr");
        row.ipv4 = item.str("ipv4");
        row.hostname = item.str("hostname");
        row.cost = item.str("cost");
        row.latMs = item.str("lat_ms");
        row.lossRate = item.str("loss_rate");
        row.tunnelProto = item.str("tunnel_proto");
        row.natType = item.str("nat_type");
        // `id` is emitted as a string (route.peer_id.to_string()) but accept numbers too.
        if (auto idVal = item["id"]; idVal.isString()) row.id = idVal.str();
        else if (idVal.isInt()) row.id = std::to_string(idVal.i64());
        row.version = item.str("version");
        if (row.ipv4.empty() && row.hostname.empty()) return;
        rows.push_back(std::move(row));
    });
    out = std::move(rows);
    if (err) err->clear();
    return true;
}

bool parseNodeJson(std::string_view json, NodeRow& out, std::string* err) {
    auto fail = [&](const char* msg) {
        if (err) *err = msg;
        return false;
    };
    auto doc = JsonDoc::parse(json);
    auto root = doc.root();
    if (!root.isObject()) return fail("easytier-cli node output is not a JSON object");
    // `node -o json` serializes the NodeInfo proto (proto/api_instance.proto:93-107), where
    // `ipv4_addr` is a CIDR string ("10.126.126.1/24" - easytier-cli.rs:2462 plus the capture in
    // .thinkrail/context/_work/et/evidence/v-node-info.json). Everything downstream (the listener
    // bind address, Host pinning, share URL, SDP host candidate) needs the bare address.
    out.hostname = root.str("hostname");
    const std::string ipv4Text = root.str("ipv4_addr");
    if (const size_t slash = ipv4Text.find('/'); slash != std::string::npos) {
        out.ipv4 = ipv4Text.substr(0, slash);
    } else {
        out.ipv4 = ipv4Text;
    }
    if (!out.ipv4.empty() && !isPlainIpv4(out.ipv4)) out.ipv4.clear();
    out.version = root.str("version");
    out.instanceId = root.str("inst_id");
    if (auto peerId = root["peer_id"]; peerId.isInt()) out.peerId = static_cast<uint32_t>(peerId.i64());
    root["proxy_cidrs"].forEachArray([&](JsonVal item) {
        if (item.isString() && !item.str().empty()) out.proxyCidrs.push_back(item.str());
    });
    if (err) err->clear();
    return true;
}

std::string networkPathForCost(std::string_view cost, std::string_view hostname) {
    const std::string word = costWord(cost);
    if (word == "local") return {};
    if (word == "p2p") return "direct";
    if (word == "relay") {
        const std::string name = trimAscii(hostname);
        return name.empty() ? "relay" : "relay:" + name;
    }
    // Unknown cost vocabulary from a newer easytier-cli: stay conservative.
    return word.empty() ? "relay" : word;
}

std::optional<int> parseLatencyMs(std::string_view text) {
    auto v = toDouble(text);
    if (!v || *v < 0.0) return std::nullopt;
    return static_cast<int>(std::max(1.0, *v + 0.5));
}

CliStatus Access::query(bool force) {
    std::lock_guard lock(mutex_);
    const auto now = Clock::now();
    if (!force && fetchedAt_ && now - *fetchedAt_ < kTtl) return cached_;
    const Binaries bins = resolveBinaries();
    CliStatus next;
    if (!bins.ok()) {
        next.error = bins.error.empty() ? "Install the EasyTier components with TailRemote." : bins.error;
        fetchedAt_ = now;
        return next;
    }
    std::vector<std::string> nodeArgs{"-p", rpcPortalAddress(), "-o", "json", "node"};
    std::vector<std::string> peerArgs{"-p", rpcPortalAddress(), "-o", "json", "peer"};
    std::string raw, err;
    if (runCaptured(bins.cli, nodeArgs, raw, err, 5000)) {
        std::string parseErr;
        if (parseNodeJson(raw, next.node, &parseErr)) next.nodeOk = true;
        else next.error = parseErr;
    } else {
        next.error = err;
    }
    if (runCaptured(bins.cli, peerArgs, raw, err, 5000)) {
        std::string parseErr;
        if (parsePeerJson(raw, next.peers, &parseErr)) next.peerOk = true;
        else if (next.error.empty()) next.error = parseErr;
    } else if (next.error.empty()) {
        next.error = err;
    }
    if (!next.nodeOk && !next.peerOk) {
        // Keep the last good rows so a single failed query does not blank the peer list.
        next.node = cached_.node;
        next.peers = cached_.peers;
    }
    cached_ = next;
    fetchedAt_ = now;
    return cached_;
}

void Access::invalidate() {
    std::lock_guard lock(mutex_);
    fetchedAt_.reset();
}

std::string Access::lastError() const {
    std::lock_guard lock(mutex_);
    return cached_.error;
}

namespace {

std::wstring firstExisting(const std::vector<std::wstring>& candidates) {
    for (const auto& path : candidates) {
        if (!path.empty() && fs::isRegularFile(path)) return path;
    }
    return {};
}

bool fileStamp(const std::wstring& path, std::wstring& stamp) {
    uint64_t size = 0;
    if (!fs::fileSize(path, size)) return false;
    HANDLE h = CreateFileW(path.c_str(), FILE_READ_ATTRIBUTES, FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE,
                           nullptr, OPEN_EXISTING, FILE_ATTRIBUTE_NORMAL | FILE_FLAG_OPEN_REPARSE_POINT, nullptr);
    if (h == INVALID_HANDLE_VALUE) return false;
    BY_HANDLE_FILE_INFORMATION info{};
    const bool ok = GetFileInformationByHandle(h, &info) != FALSE;
    CloseHandle(h);
    if (!ok) return false;
    wchar_t buf[80]{};
    swprintf_s(buf, L"%llu:%lu:%lu", static_cast<unsigned long long>(size), info.ftLastWriteTime.dwLowDateTime,
               info.ftLastWriteTime.dwHighDateTime);
    stamp = buf;
    return true;
}

// "size:lowwrite:highwrite" pair for both bundled binaries. The cache-hit test compares
// this string; probing must never write it (fileStamp() overwrites its out-param).
std::wstring binaryPairStamp(const std::wstring& core, const std::wstring& cli) {
    std::wstring coreStamp, cliStamp;
    if (!fileStamp(core, coreStamp) || !fileStamp(cli, cliStamp)) return {};
    return coreStamp + L"|" + cliStamp;
}

struct BinaryCache {
    std::mutex mutex;
    Binaries bins;
    std::wstring stamp;
    bool resolved = false;
};

BinaryCache& binaryCache() {
    static BinaryCache cache;
    return cache;
}

} // namespace

Binaries resolveBinaries() {
    auto& cache = binaryCache();
    std::lock_guard lock(cache.mutex);
    const auto dir = executableDirectory();
    if (dir.empty()) {
        cache.resolved = false;
        cache.bins = {};
        cache.bins.error = "Could not locate the TailRemote installation directory";
        return cache.bins;
    }
    // Cached probe stays valid while both binaries keep the same size + timestamp
    // (the updater replaces them, which changes the stamp).
    if (cache.resolved && !cache.stamp.empty() && binaryPairStamp(cache.bins.core, cache.bins.cli) == cache.stamp) {
        return cache.bins;
    }
    cache.resolved = true;
    cache.bins = {};
    // The bundled binaries ship beside TailRemote.exe or in an install-managed
    // subdirectory; anything else (a user-writable folder, PATH) is rejected.
    const std::vector<std::wstring> coreCandidates{
        fs::join(dir, L"easytier-core.exe"),
        fs::join(fs::join(dir, L"easytier"), L"easytier-core.exe"),
    };
    const std::vector<std::wstring> cliCandidates{
        fs::join(dir, L"easytier-cli.exe"),
        fs::join(fs::join(dir, L"easytier"), L"easytier-cli.exe"),
    };
    cache.bins.core = firstExisting(coreCandidates);
    cache.bins.cli = firstExisting(cliCandidates);
    if (cache.bins.core.empty() || cache.bins.cli.empty()) {
        cache.bins.error = "EasyTier components are missing from the TailRemote installation";
        cache.bins.core.clear();
        cache.bins.cli.clear();
        return cache.bins;
    }
    if (!fs::isTrustedServiceExecutable(cache.bins.core) || !fs::isTrustedServiceExecutable(cache.bins.cli)) {
        cache.bins.error = "EasyTier components are not installed in a trusted (non user-writable) directory";
        cache.bins.core.clear();
        cache.bins.cli.clear();
        return cache.bins;
    }
    std::string out, err;
    if (!runCaptured(cache.bins.core, {"--version"}, out, err, 3000)) {
        cache.bins.error = "EasyTier components failed the version probe";
        cache.bins.core.clear();
        cache.bins.cli.clear();
        return cache.bins;
    }
    cache.bins.version = trimAscii(out);
    cache.stamp = binaryPairStamp(cache.bins.core, cache.bins.cli);
    return cache.bins;
}

void invalidateBinaries() {
    auto& cache = binaryCache();
    std::lock_guard lock(cache.mutex);
    cache.resolved = false;
    cache.stamp.clear();
    cache.bins = {};
}

struct Supervisor::Impl {
    mutable std::mutex mutex;
    Handle job;
    Handle process;
    Handle thread;
    DWORD pid = 0;
    Config cfg;
    std::string machineId;
    LaunchPlan plan;
    bool havePlan = false;
    bool stopping = false;
    bool wasRunning = false;
    int failures = 0;
    std::string lastError;
    std::optional<Clock::time_point> nextRetry;
    std::optional<Clock::time_point> startedAt;

    Impl() {
        job.h = CreateJobObjectW(nullptr, nullptr);
        if (job.h) {
            JOBOBJECT_EXTENDED_LIMIT_INFORMATION limits{};
            limits.BasicLimitInformation.LimitFlags = JOB_OBJECT_LIMIT_KILL_ON_JOB_CLOSE;
            SetInformationJobObject(job.h, JobObjectExtendedLimitInformation, &limits, sizeof(limits));
        }
    }

    void killLocked() {
        if (process) {
            TerminateProcess(process.h, 0);
            WaitForSingleObject(process.h, 2000);
        }
        process.reset();
        thread.reset();
        pid = 0;
        startedAt.reset();
    }

    bool childAliveLocked() {
        if (!process) return false;
        if (WaitForSingleObject(process.h, 0) == WAIT_OBJECT_0) {
            DWORD code = 0;
            if (GetExitCodeProcess(process.h, &code) && code != 0 && code != STILL_ACTIVE) {
                lastError = "easytier-core.exe exited with code " + std::to_string(code);
            }
            killLocked();
            return false;
        }
        return true;
    }

    bool startLocked() {
        const Binaries bins = resolveBinaries();
        if (!bins.ok()) {
            lastError = bins.error;
            return false;
        }
        if (!fs::isTrustedServiceExecutable(bins.core)) {
            lastError = "EasyTier components are not installed in a trusted directory";
            invalidateBinaries();
            return false;
        }
        std::wstring cmd = L"\"" + bins.core + L"\"";
        for (const auto& arg : plan.args) {
            auto quoted = quoteArg(arg);
            if (quoted.empty()) {
                lastError = "EasyTier configuration contains an invalid argument";
                return false;
            }
            cmd += L" ";
            cmd += quoted;
        }
        // easytier-core logs to stdout; println! panics when the write fails, so the
        // child always gets a real (inheritable) NUL handle for its std handles.
        SECURITY_ATTRIBUTES sa{sizeof(sa), nullptr, TRUE};
        Handle nulle{CreateFileW(L"NUL", GENERIC_READ | GENERIC_WRITE, FILE_SHARE_READ | FILE_SHARE_WRITE, &sa,
                                 OPEN_EXISTING, FILE_ATTRIBUTE_NORMAL, nullptr)};
        STARTUPINFOW si{sizeof(si)};
        si.cb = sizeof(si);
        si.dwFlags = STARTF_USESTDHANDLES;
        si.hStdInput = nulle.h;
        si.hStdOutput = nulle.h;
        si.hStdError = nulle.h;
        PROCESS_INFORMATION pi{};
        std::wstring mutableCmd = cmd;
        const std::wstring workDir = fs::parentPath(bins.core);
        // CREATE_NEW_PROCESS_GROUP + the job object (KILL_ON_JOB_CLOSE) keep the
        // child tied to this host process: no orphaned easytier-core survives a stop,
        // a crash or an uninstall. No `--daemon`: this parent supervises it (core.rs:136).
        const DWORD flags = CREATE_NEW_PROCESS_GROUP | CREATE_NO_WINDOW | CREATE_SUSPENDED;
        if (!CreateProcessW(bins.core.c_str(), mutableCmd.data(), nullptr, nullptr, TRUE, flags, nullptr,
                            workDir.empty() ? nullptr : workDir.c_str(), &si, &pi)) {
            lastError = "Could not start easytier-core.exe";
            return false;
        }
        if (job && !AssignProcessToJobObject(job.h, pi.hProcess)) {
            // Without the job binding the child could outlive us; refuse to run it.
            TerminateProcess(pi.hProcess, 0);
            CloseHandle(pi.hProcess);
            CloseHandle(pi.hThread);
            lastError = "Could not bind easytier-core.exe to the TailRemote service job";
            return false;
        }
        ResumeThread(pi.hThread);
        process.reset(pi.hProcess);
        thread.reset(pi.hThread);
        pid = pi.dwProcessId;
        startedAt = Clock::now();
        lastError.clear();
        return true;
    }
};

Supervisor::Supervisor() : impl_(std::make_unique<Impl>()) {}

Supervisor::~Supervisor() {
    impl_->killLocked();
}

void Supervisor::configure(const Config& cfg, std::string_view machineId) {
    std::lock_guard lock(impl_->mutex);
    impl_->cfg = cfg;
    impl_->machineId = std::string(machineId);
    LaunchPlan next = buildLaunchPlan(cfg, impl_->machineId, peerAddressHostOrders(cfg.peers));
    if (impl_->havePlan && next.args == impl_->plan.args) return;
    impl_->plan = std::move(next);
    impl_->havePlan = true;
    impl_->killLocked();
    impl_->failures = 0;
    impl_->nextRetry.reset();
}

void Supervisor::stop() {
    std::lock_guard lock(impl_->mutex);
    impl_->killLocked();
    impl_->nextRetry.reset();
    impl_->failures = 0;
    impl_->lastError.clear();
}

void Supervisor::tick() {
    std::lock_guard lock(impl_->mutex);
    auto& s = *impl_;
    if (!s.cfg.enabled) {
        s.killLocked();
        return;
    }
    if (!s.havePlan) {
        s.plan = buildLaunchPlan(s.cfg, s.machineId, peerAddressHostOrders(s.cfg.peers));
        s.havePlan = true;
    }
    if (!s.plan.ok()) {
        s.lastError = s.plan.error;
        s.killLocked();
        return;
    }
    if (s.childAliveLocked()) {
        // Forget transient failures once the child has been stable.
        if (s.startedAt && Clock::now() - *s.startedAt > std::chrono::seconds(60)) s.failures = 0;
        s.wasRunning = true;
        return;
    }
    /*
     * A child that spawned but died within a few seconds is a failed attempt, not a success:
     * measured against the real binary, a listener port already taken ("Address already in use"
     * -> "some instances stopped with errors"), an occupied RPC portal, or a refused TUN all
     * look exactly like this. Counting it is what makes the backoff below engage at all; only
     * the 60 s-stable branch above clears the counter.
     */
    if (s.wasRunning && s.startedAt && Clock::now() - *s.startedAt < std::chrono::seconds(5)) ++s.failures;
    s.wasRunning = false;

    // Give up rather than churn: after repeated instant exits the cause is configuration (a
    // port owned by another EasyTier install, an invalid parameter), and configure()/stop()
    // is what re-arms the supervisor.
    if (s.failures >= kGiveUpAfterFailures) {
        s.lastError = "EasyTier keeps stopping as soon as it starts - another EasyTier node may already run on this PC, or its configuration is invalid. Fix the configuration and re-enable it.";
        s.killLocked();
        return;
    }
    if (s.nextRetry && Clock::now() < *s.nextRetry) return;
    if (s.startLocked()) {
        s.nextRetry.reset();
        return;
    }
    ++s.failures;
    // Exponential backoff capped at 30 s: 1, 2, 4, 8, 16, 30, 30 ...
    const int shift = std::min(s.failures - 1, 5);
    const int seconds = std::min(30, 1 << shift);
    s.nextRetry = Clock::now() + std::chrono::seconds(seconds);
}

bool Supervisor::running() const {
    std::lock_guard lock(impl_->mutex);
    return impl_->childAliveLocked();
}

int Supervisor::failedAttempts() const {
    std::lock_guard lock(impl_->mutex);
    return impl_->failures;
}

std::string Supervisor::lastError() const {
    std::lock_guard lock(impl_->mutex);
    return impl_->lastError;
}

const LaunchPlan& Supervisor::plan() const {
    std::lock_guard lock(impl_->mutex);
    return impl_->plan;
}

std::string overlayBaseURL(std::string_view ipv4) {
    return "http://" + std::string(ipv4) + ":" + std::to_string(kOverlayPort);
}

std::string overlayShareURL(std::string_view ipv4, std::string_view token) {
    if (ipv4.empty()) return {};
    if (token.empty()) return overlayBaseURL(ipv4);
    return overlayBaseURL(ipv4) + "/t/" + std::string(token);
}

std::string overlayQRURL(std::string_view ipv4, std::string_view token) {
    if (ipv4.empty()) return {};
    if (isShortDirectToken(token)) {
        return "HTTP://" + std::string(ipv4) + ":" + std::to_string(kOverlayPort) + "/T/" + std::string(token);
    }
    return overlayShareURL(ipv4, token);
}

std::string peerDeviceProbeURL(std::string_view ipv4) {
    return overlayBaseURL(ipv4) + "/api/device";
}

std::vector<std::string> allowlistCidrs(const Config& cfg, const Overlay& overlay, std::string_view ownIpv4) {
    // An overlay session may only be reached from EasyTier addresses: the subnet this
    // node is assigned in, plus a /32 per known peer. tailrtc no longer hard-codes any
    // vendor range - tailrtc_set_overlay_cidrs() takes CIDR strings.
    std::vector<std::string> cidrs;
    auto add = [&](const std::string& value) {
        if (value.empty() || cidrs.size() >= TAILRTC_OVERLAY_MAX_CIDRS) return;
        if (std::find(cidrs.begin(), cidrs.end(), value) == cidrs.end()) cidrs.push_back(value);
    };
    if (isValidSubnet(cfg.subnet)) add(cfg.subnet);
    for (const auto& ip : overlay.peerIpv4s) add(ip + "/32");
    for (const auto& peer : overlay.peers) add(peer.ipv4 + "/32");
    if (!ownIpv4.empty()) add(std::string(ownIpv4) + "/32");
    return cidrs;
}

void writeOverlayStatus(MutJsonVal out, const Config& cfg, const Overlay& overlay, bool includeToken,
                        const std::string& listenerError) {
    out.set("enabled", overlay.enabled)
       .set("running", overlay.running)
       .set("mode", modeName(cfg.mode))
       .set("code", overlay.code)
       .set("networkName", cfg.networkName)
       .set("subnet", cfg.subnet)
       .set("virtualIpv4", overlay.ip)
       // The user's own override as stored (empty = auto-assigned). The settings form must
       // prefill THIS, never the effective address, or opening the dialog and pressing Apply
       // would silently pin the auto address and defeat the collision-skip logic later.
       .set("ipv4Override", cfg.virtualIpv4)
       .set("hostname", cfg.hostname.empty() ? overlay.hostname : cfg.hostname)
       .set("version", overlay.version)
       .set("instanceId", overlay.instanceId)
       .set("peers", static_cast<int>(overlay.peers.size()));
    // Only ever the redacted form: the config-server token stays in the ACL-protected sidecar.
    out.set("configServerUrl", redactConfigServerUrl(cfg.configServerUrl));
    if (includeToken) {
        out.set("autoIpv4", overlay.autoIpv4);
        out.set("shareToken", cfg.shareToken);
        out.set("url", overlayShareURL(overlay.ip, cfg.shareToken));
        out.set("qrUrl", overlayQRURL(overlay.ip, cfg.shareToken));
    }
    // Configured (not discovered) node endpoints: the settings form needs them back.
    // They are never secrets - only host:port pairs the user typed in.
    {
        auto configured = out.addArr("configuredPeers");
        for (const auto& peer : cfg.peers) configured.push(peer);
    }
    if (!overlay.error.empty()) out.set("error", overlay.error);
    // A node can be perfectly healthy while our own listener failed to bind (the
    // virtual address changed mid-rebind, port taken): surface that separately.
    if (!listenerError.empty()) {
        out.set("listenerError", listenerError);
        if (overlay.error.empty()) out.set("error", listenerError);
    }
    auto arr = out.addArr("peerList");
    for (const auto& peer : overlay.peers) {
        auto row = arr.pushObj();
        row.set("id", peer.id)
           .set("hostname", peer.name)
           .set("ipv4", peer.ipv4)
           .set("cost", peer.cost)
           .set("networkPath", peer.networkPath);
        if (peer.latencyMs) row.set("latencyMs", *peer.latencyMs);
        if (!peer.lossRate.empty()) row.set("loss", peer.lossRate);
        if (!peer.tunnelProto.empty()) row.set("tunnel", peer.tunnelProto);
        if (!peer.natType.empty()) row.set("nat", peer.natType);
    }
    if (!overlay.proxyCidrs.empty()) {
        auto cidrs = out.addArr("proxyCidrs");
        for (const auto& cidr : overlay.proxyCidrs) cidrs.push(cidr);
    }
}

MutJsonDoc overlayConfigDoc(const Config& cfg, const Overlay& overlay, bool includeToken) {
    auto doc = MutJsonDoc::object();
    auto root = doc.root();
    root.set("ok", true);
    writeOverlayStatus(root, cfg, overlay, includeToken);
    return doc;
}

Overlay readOverlay(const Config& cfg, Supervisor* supervisor, Access& access, std::string_view machineId) {
    Overlay o;
    o.enabled = cfg.enabled;
    o.mode = modeName(cfg.mode);
    o.configServerUrl = redactConfigServerUrl(cfg.configServerUrl);
    o.networkName = cfg.networkName;
    o.subnet = cfg.subnet;
    o.shareToken = cfg.shareToken;
    o.autoIpv4 = assignedVirtualIPv4(cfg, machineId, peerAddressHostOrders(cfg.peers));

    if (!cfg.enabled) {
        o.code = "disabled";
        o.error = "EasyTier is disabled.";
        return o;
    }
    const Binaries bins = resolveBinaries();
    if (!bins.ok()) {
        o.code = "missingBinaries";
        o.error = bins.error.empty() ? "EasyTier components are missing." : bins.error;
        return o;
    }
    const bool running = supervisor ? supervisor->running() : true;
    if (!running) {
        o.code = supervisor->failedAttempts() > 0 ? "startFailed" : "notRunning";
        const std::string detail = supervisor->lastError();
        o.error = detail.empty() ? "EasyTier is not running." : detail;
        if (!fs::isCurrentProcessElevated()) {
            o.code = "needsAdmin";
            o.error = "EasyTier needs administrator rights: enable Remote unlock so the TailRemote service runs it.";
        }
        return o;
    }
    const CliStatus cli = access.query(supervisor == nullptr);
    if (!cli.nodeOk && !cli.peerOk) {
        o.code = "notRunning";
        o.error = cli.error.empty() ? "EasyTier is not answering on the local RPC portal." : cli.error;
        return o;
    }
    o.running = true;
    o.hostname = cli.node.hostname;
    o.version = cli.node.version;
    o.instanceId = cli.node.instanceId;
    o.proxyCidrs = cli.node.proxyCidrs;
    o.ip = cli.node.ipv4;
    if (!cli.nodeOk) {
        o.code = "noRpc";
        o.error = cli.error.empty() ? "easytier-cli did not answer on 127.0.0.1:15888." : cli.error;
        return o;
    }
    if (o.ip.empty()) {
        // No TUN address yet: without `-i` (and without a config-server push) core
        // creates no adapter, so the browser has nothing to dial.
        o.code = "noIpv4";
        o.error = "EasyTier has no virtual IPv4 address yet.";
        return o;
    }
    for (const auto& row : cli.peers) {
        // `peer` includes this node as the "Local" row (easytier-cli.rs:1381-1399);
        // it is not a neighbour and must never enter the source allowlist.
        if (costWord(row.cost) == "local") continue;
        if (!row.ipv4.empty()) o.peerIpv4s.push_back(row.ipv4);
        OverlayPeer p;
        p.id = row.id;
        p.name = row.hostname.empty() ? row.ipv4 : row.hostname;
        p.ipv4 = row.ipv4;
        p.cost = row.cost;
        p.lossRate = row.lossRate;
        p.tunnelProto = row.tunnelProto;
        p.natType = row.natType;
        p.networkPath = networkPathForCost(row.cost, row.hostname);
        p.latencyMs = parseLatencyMs(row.latMs);
        p.online = true;
        if (!p.ipv4.empty()) p.url = overlayBaseURL(p.ipv4);
        o.peers.push_back(std::move(p));
    }
    std::sort(o.peerIpv4s.begin(), o.peerIpv4s.end());
    o.peerIpv4s.erase(std::unique(o.peerIpv4s.begin(), o.peerIpv4s.end()), o.peerIpv4s.end());
    o.authority = o.ip + ":" + std::to_string(kOverlayPort);
    if (!cli.peerOk) {
        o.code = "noPeers";
        o.error = cli.error.empty() ? "EasyTier has not reported its peer list." : cli.error;
    } else if (o.peers.empty()) {
        o.code = "noPeers";
        o.error = "No EasyTier peers have joined this network yet.";
    }
    return o;
}

} // namespace easytier
} // namespace tv
