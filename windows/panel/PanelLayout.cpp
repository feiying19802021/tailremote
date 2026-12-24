#include "PanelState.h"

namespace panel_ui {

void invalidateControl(int id) {
    if (!window || id < 0 || id >= int(controls.size()))
        return;
    InvalidateRect(window, &controls[id].rect, FALSE);
}

static void showIfChanged(int id, bool show) {
    if (controls[id].visible != show) {
        controls[id].visible = show;
        invalidateControl(id);
    }
}

static void enableIfChanged(int id, bool enable) {
    if (controls[id].enabled != enable) {
        controls[id].enabled = enable;
        invalidateControl(id);
    }
}

RECT controlScreenRect(int id) {
    RECT r = controls[id].rect;
    MapWindowPoints(window, nullptr, reinterpret_cast<POINT *>(&r), 2);
    return r;
}

std::string utf8(const std::wstring &w) { return tv::i18n::toUtf8(w); }
std::wstring T(tv::i18n::Key k) { return tv::i18n::tr(model.language, k); }
void colors() { initThemeColors(); }
void readScale() { readTextScale(); }
RECT box(int x, int y, int w, int h) { return {px(x), px(y), px(x + w), px(y + h)}; }

void put(int id, int x, int y, int w, int h) {
    controls[id].rect = box(x, y, w, h);
}
void putScrollable(int id, int x, int y, int w, int h) {
    put(id, x, y, w, h);
    controls[id].scrollable = true;
    OffsetRect(&controls[id].rect, 0, -scrollY);
}
void set(int id, const std::wstring &s) {
    if (controls[id].text != s) {
        controls[id].text = s;
        invalidateControl(id);
    }
}

std::wstring getText(HWND h) {
    int len = GetWindowTextLengthW(h);
    if (len <= 0)
        return {};
    std::wstring s(len + 1, L'\0');
    GetWindowTextW(h, s.data(), len + 1);
    s.resize(wcslen(s.c_str()));
    return s;
}

ShareTab loadShareTab() {
    if (panel::isIsolated())
        return ShareTab::EasyTier;
    wchar_t buf[32]{};
    DWORD sz = sizeof buf;
    if (RegGetValueW(HKEY_CURRENT_USER, L"Software\\TailRemote", L"ShareTab", RRF_RT_REG_SZ, nullptr, buf, &sz) ==
            ERROR_SUCCESS &&
        _wcsicmp(buf, L"direct") == 0)
        return ShareTab::Direct;
    // "tailscale" was the stored value before the EasyTier transport replaced it;
    // anything that is not "direct" lands on the overlay tab.
    return ShareTab::EasyTier;
}

void saveShareTab(ShareTab tab) {
    if (panel::isIsolated())
        return;
    const wchar_t *val = tab == ShareTab::Direct ? L"direct" : L"easytier";
    RegSetKeyValueW(HKEY_CURRENT_USER, L"Software\\TailRemote", L"ShareTab", REG_SZ, val,
                    DWORD((wcslen(val) + 1) * sizeof(wchar_t)));
}

// Health codes come from the host (see easytier::readOverlay); they map to localized
// hints instead of the old brittle English error-string comparisons.
bool isEasyTierNeedsSetup() {
    return model.url.empty() &&
           (model.easyTierCode == L"disabled" || model.easyTierCode == L"missingBinaries");
}

bool isEasyTierUnexpectedError() {
    if (!model.url.empty() || model.easyTierCode.empty() || isEasyTierNeedsSetup())
        return false;
    static const std::wstring known[] = {L"notRunning", L"startFailed", L"needsAdmin", L"noIpv4",
                                         L"noPeers", L"noRpc"};
    for (const auto &code : known)
        if (model.easyTierCode == code)
            return false;
    return true;
}

std::wstring easyTierHealthText() {
    using tv::i18n::Key;
    if (model.easyTierCode == L"disabled") return T(Key::EasyTierOff);
    if (model.easyTierCode == L"missingBinaries") return T(Key::EasyTierMissingComponents);
    if (model.easyTierCode == L"needsAdmin") return T(Key::EasyTierNeedsAdmin);
    if (model.easyTierCode == L"noIpv4") return T(Key::EasyTierNoIpv4);
    if (model.easyTierCode == L"noPeers") return T(Key::EasyTierNoPeers);
    if (model.easyTierCode == L"notRunning") return T(Key::EasyTierNotRunning);
    if (model.easyTierCode == L"startFailed") return T(Key::EasyTierStartFailed);
    if (model.easyTierCode == L"noRpc") return T(Key::EasyTierNoRpc);
    return model.easyTierError;
}

float desiredCardHeight() {
    if (shareTab == ShareTab::EasyTier) {
        if (!model.url.empty())
            return 168.0f;
        return (isEasyTierNeedsSetup() || isEasyTierUnexpectedError()) ? 132.0f : 128.0f;
    }
    if (model.directEnabled)
        return model.directError.empty() ? 182.0f : 224.0f;
    return model.directError.empty() ? 72.0f : 114.0f;
}

void fitWindowHeight() {
    if (!window || IsIconic(window))
        return;
    RECT outer{}, client{};
    GetWindowRect(window, &outer);
    GetClientRect(window, &client);
    int curOuterH = outer.bottom - outer.top;
    int curOuterW = outer.right - outer.left;
    int curClientH = client.bottom - client.top;
    int frameY = GetSystemMetricsForDpi(SM_CYFRAME, dpi) + GetSystemMetricsForDpi(SM_CXPADDEDBORDER, dpi);

    MONITORINFO mi{sizeof mi};
    RECT work{0, 0, 1920, 1080};
    if (GetMonitorInfoW(MonitorFromWindow(window, MONITOR_DEFAULTTONEAREST), &mi))
        work = mi.rcWork;
    int workH = std::max(1, int(work.bottom - work.top));
    int minClientPx = px(kMinH);
    int maxAutoPx = std::min(px(kMaxAutoH), std::max(minClientPx, workH - frameY - px(48)));

    int desiredClientDip = 82 + int(std::round(desiredCardHeight())) + 44 + devicesCardHeight() + 18 + kFooterH;
    int targetClientPx = std::clamp(px(desiredClientDip), minClientPx, maxAutoPx);
    if (userResized && targetClientPx < curClientH)
        return;

    int targetOuterPx = targetClientPx + frameY;
    int newTop = outer.top;
    if (newTop + targetOuterPx > work.bottom)
        newTop = std::max<int>(work.top, work.bottom - targetOuterPx);
    if (std::abs(targetOuterPx - curOuterH) < 2 && newTop == outer.top)
        return;
    UINT flags = SWP_NOZORDER | SWP_NOACTIVATE | (newTop == outer.top ? SWP_NOMOVE : 0);
    SetWindowPos(window, nullptr, outer.left, newTop, curOuterW, targetOuterPx, flags);
}

void startCardAnimation() {
    if (targetCardH != desiredCardHeight()) {
        targetCardH = desiredCardHeight();
        fitWindowHeight();
        layout();
    }
    float targetT = model.directEnabled ? 1.0f : 0.0f;
    const float targetEt = model.easyTierEnabled ? 1.0f : 0.0f;
    bool needAnim = std::fabs(tabAnim - (shareTab == ShareTab::Direct ? 1.f : 0.f)) >= 0.01f || std::fabs(targetCardH - currentCardH) >= 0.5f || std::fabs(targetT - toggleAnim) >= 0.01f || std::fabs(targetEt - easyTierToggleAnim) >= 0.01f;
    if (window && needAnim) {
        if (animQpcFreq.QuadPart == 0)
            QueryPerformanceFrequency(&animQpcFreq);
        QueryPerformanceCounter(&animLastQpc);
        SetTimer(window, 7, 8, nullptr);
    } else {
        currentCardH = targetCardH;
        toggleAnim = targetT;
        easyTierToggleAnim = targetEt;
        if (window)
            KillTimer(window, 7);
    }
}

bool compact() { return width < 448; }
int deviceTop() { return 82 + int(std::round(currentCardH)) + 44; }
int devicesCardHeight() {
    if (peers.empty())
        return 56;
    return int(peers.size()) * kRowH + 2;
}
int totalContentHeight() {
    // Content spans from y = kHeaderH to bottom of My Devices card + 16dip bottom padding.
    return (deviceTop() + devicesCardHeight() + 16) - kHeaderH;
}
int maxContentScroll() {
    int viewH = std::max(1, height - kHeaderH - kFooterH);
    return std::max(0, px(totalContentHeight()) - px(viewH));
}

void layoutDevices() {
    putScrollable(PeersTitle, 22, deviceTop() - 26, width - 44, 20);
    for (size_t i = 0; i < peers.size(); ++i)
        putScrollable(FirstPeer + int(i), 21, deviceTop() + 1 + int(i) * kRowH, width - 42, kRowH);
    putScrollable(EmptyLabel, 36, deviceTop() + 12, width - 72, 32);
}

void layout() {
    RECT r{};
    GetClientRect(window, &r);
    width = std::max(360, MulDiv(r.right, 9600, dpi * textScale));
    height = std::max(380, MulDiv(r.bottom, 9600, dpi * textScale));
    scrollY = std::clamp(scrollY, 0, maxContentScroll());

    // Fixed header: Left status | Center segmented EasyTier/LAN tabs | Right minimize & close
    constexpr int kSegW = 178, kSegH = 26;
    constexpr int statusX = 16;
    int segX = (width - kSegW) / 2;
    float stateTw = measureTextWidth(controls[StatusLabel].text, fmtSemiBold.Get()) / (float(dpi * textScale) / 9600.0f);
    int maxStateW = std::max(68, segX - statusX - 10);
    int statePillW = std::clamp(int(std::ceil(stateTw)) + 34, 68, std::min(compact() ? 104 : 124, maxStateW));
    put(StatusLabel, statusX, 12, statePillW, 25);
    put(TabEasyTier, segX + 2, 13, 86, kSegH - 4);
    put(TabDirect, segX + 90, 13, 86, kSegH - 4);
    put(WinMinBtn, width - 82, 8, 36, 32);
    put(WinCloseBtn, width - 44, 8, 36, 32);

    // Scrollable middle content (Share This PC + My Devices)
    putScrollable(SectionLabel, 22, 54, width - 44, 20);

    // EasyTier card controls (card x = 20..width-20; QR = 88x88 with exact 16dip top/right).
    // With a share URL the row under the address carries Copy + settings; without one the
    // settings button moves up under the address pill.
    int cardTop = 82;
    const bool etHasUrl = !model.url.empty();
    int textWidth = width - ((!etHasUrl && !compact()) ? 226 : 124);
    putScrollable(HostLabel, 88, cardTop + 14, textWidth, 21);
    putScrollable(HintLabel, 88, cardTop + 36, textWidth, 18);
    putScrollable(EtIpv4Pill, 88, cardTop + 58, std::min(220, width - 170), 20);
    putScrollable(EtToggle, width - 36 - 38, cardTop + 22, 38, 22);
    putScrollable(Copy, 36, cardTop + 92, 116, 34);
    putScrollable(QR, width - 36 - 88, cardTop + 16, 88, 88);
    {
        float scaleF = float(dpi * textScale) / 9600.0f;
        int settingsW = std::clamp(
            int(std::ceil(measureTextWidth(controls[EtSettingsBtn].text, fmtSemiBold.Get()) / scaleF)) + 36, 116,
            std::max(116, width - 200));
        putScrollable(EtSettingsBtn, etHasUrl ? 160 : 36, etHasUrl ? cardTop + 94 : cardTop + 86, settingsW, 32);
        int etAiW = std::clamp(
            int(std::ceil(measureTextWidth(controls[EtCopyAiBtn].text, fmtSemiBold.Get()) / scaleF)) + 36, 116,
            std::max(116, width - 72));
        putScrollable(EtCopyAiBtn, 36, cardTop + 86, etAiW, 32);
    }

    // Direct Network inline card controls (top-right toggle pinned at cardTop + 22)
    float dirTitleW = std::min(float(width - 190), measureTextWidth(controls[DirectTitle].text, fmtHost.Get()) /
                                                       (float(dpi * textScale) / 9600.0f) + 6.0f);
    int dirTitleDip = std::max(40, int(std::ceil(dirTitleW)));
    const int dirErrShift = model.directError.empty() ? 0 : 42;
    putScrollable(DirectTitle, 36, cardTop + 14, dirTitleDip, 21);
    putScrollable(DirPortPill, 36 + dirTitleDip + 6, cardTop + 14, 58, 20);
    putScrollable(DirToggle, width - 36 - 38, cardTop + 22, 38, 22);
    putScrollable(DirectSubtitle, 36, cardTop + 37, width - 122, 18);
    {
        float scaleF = float(dpi * textScale) / 9600.0f;
        int dirAiW = std::clamp(
            int(std::ceil(measureTextWidth(controls[DirCopyAiBtn].text, fmtSemiBold.Get()) / scaleF)) + 36, 116,
            std::max(116, width - 72));
        putScrollable(DirCopyAiBtn, 36, cardTop + 68, dirAiW, 30);
    }
    putScrollable(DirAddrCombo, 36, cardTop + 88 + dirErrShift, std::min(220, width - 170), 28);
    putScrollable(NoInterface, 36, cardTop + 92 + dirErrShift, std::min(260, width - 160), 20);
    putScrollable(DirCopyBtn, 36, cardTop + 127 + dirErrShift, 116, 30);
    putScrollable(DirResetBtn, 160, cardTop + 127 + dirErrShift, 34, 30);
    putScrollable(DirQrBtn, width - 36 - 88, cardTop + 78 + dirErrShift, 88, 88);

    layoutDevices();

    // Fixed footer: measure checkbox widths dynamically for right alignment.
    float scaleF = float(dpi * textScale) / 9600.0f;
    int loginW = std::clamp(int(std::ceil(measureTextWidth(controls[Login].text, fmtRegular.Get()) / scaleF)) + 23, 68, 150);
    int unlockW =
        std::clamp(int(std::ceil(measureTextWidth(controls[RemoteUnlock].text, fmtRegular.Get()) / scaleF)) + 23, 68, 150);
    int gap = 16;
    int loginX = width - 20 - loginW;
    int unlockX = loginX - gap - unlockW;
    const bool footerIconMode = dialogs.updateApplyBusy || model.updateState != "idle";
    int verW = footerIconMode
        ? 26
        : std::clamp(int(std::ceil(measureTextWidth(controls[FooterVersion].text, fmtMono ? fmtMono.Get() : fmtSmall.Get()) / scaleF)) + 16,
                     48, std::max(48, unlockX - 32));
    put(FooterVersion, 20, height - 35, verW, 24);
    put(RemoteUnlock, unlockX, height - 35, unlockW, 24);
    put(Login, loginX, height - 35, loginW, 24);

    for (int id : {RemoteUnlock, DirPortPill, DirResetBtn, FooterVersion}) {
        TOOLINFOW tool{sizeof tool};
        tool.hwnd = window;
        tool.uId = id;
        if (controls[id].visible) {
            tool.rect = controls[id].rect;
            if (controls[id].scrollable) {
                RECT middle{0, px(kHeaderH), r.right, px(height - kFooterH)};
                IntersectRect(&tool.rect, &controls[id].rect, &middle);
            }
        }
        SendMessageW(tooltipHwnd, TTM_NEWTOOLRECTW, 0, LPARAM(&tool));
    }
    InvalidateRect(window, nullptr, FALSE);
}

void fonts() {
    initThemeFonts();
}

namespace {
struct RenderCache {
    bool initialized = false;
    std::string language;
    std::wstring shareQrUrl;
    ShareTab shareTab = ShareTab::EasyTier;
    bool etActive = false;
    bool dirActive = false;
    bool directError = false;
    bool directEnabled = false;
    bool etEnabled = false;
    bool errHint = false;
    bool needsSetup = false;
    bool etUnexpected = false;
    bool footerIcon = false;
    std::string updateState;
    double updateProgress = 0.0;
    std::wstring footerTooltip;
    bool login = false;
    bool remoteUnlock = false;
    bool fastPoll = false;
    size_t peerCount = 0;
    bool etAiCopied = false;
    bool dirAiCopied = false;
};
RenderCache renderCache{};
} // namespace

void resetRenderCache() {
    renderCache = {};
}

void updateTooltipText(int target, const std::wstring &tipText) {
    if (!tooltipHwnd || !window || !target)
        return;
    std::wstring copy = tipText;
    TOOLINFOW ti{sizeof ti};
    ti.hwnd = window;
    ti.uId = (UINT_PTR)target;
    ti.lpszText = copy.data();
    SendMessageW(tooltipHwnd, TTM_UPDATETIPTEXTW, 0, (LPARAM)&ti);
}

void render(bool forceLayout) {
    if (!window || !IsWindow(window))
        return;

    auto &c = renderCache;
    bool needLayout = forceLayout || !c.initialized;
    bool needHeaderRedraw = false;

    if (!c.initialized || c.language != model.language) {
        c.language = model.language;
        appliedLanguage = model.language;
        fonts();
        set(SectionLabel, T(tv::i18n::Key::SectionShareThisPc));
        set(EtSettingsBtn, T(tv::i18n::Key::EasyTierSettingsBtn));
        set(PeersTitle, T(tv::i18n::Key::SectionMyDevices));
        set(RemoteUnlock, T(tv::i18n::Key::RemoteUnlockLabel));
        set(Login, T(tv::i18n::Key::LaunchAtLoginLabel));
        set(NoInterface, T(tv::i18n::Key::DirectStatusNoInterface));
        updateTooltipText(RemoteUnlock, T(tv::i18n::Key::RemoteUnlockTooltip));
        updateTooltipText(DirPortPill, T(tv::i18n::Key::DirectPortTooltip));
        updateTooltipText(DirResetBtn, T(tv::i18n::Key::DirectRotateTooltip));
        updateTooltipText(EtToggle, T(tv::i18n::Key::EasyTierStartBtn));
        needLayout = true;
    }

    const bool urlChanged = !c.initialized || c.shareQrUrl != model.url;
    if (urlChanged) {
        if (c.initialized && etCopied) {
            etCopied = false;
            KillTimer(window, 2);
        }
        c.shareQrUrl = model.url;
        qr.reset();
        if (!model.url.empty())
            qr = QrCode::encodeText(utf8(model.url).c_str());
        invalidateControl(QR);
        needLayout = true;
    }

    set(HostLabel, model.name.empty() ? T(tv::i18n::Key::ThisPc) : model.name);
    std::wstring hintText;
    if (!hasFetched)
        hintText = T(tv::i18n::Key::HintStartingHost);
    else if (!model.reachable)
        hintText = T(tv::i18n::Key::HintWaitingHost);
    else if (!model.url.empty() && !model.displays)
        hintText = T(tv::i18n::Key::HintConnectDisplay);
    else if (!model.url.empty())
        hintText = model.easyTierPeerCount > 0 ? T(tv::i18n::Key::HintScanOrCopy)
                                               : T(tv::i18n::Key::EasyTierStatusHint);
    else if (isEasyTierNeedsSetup())
        hintText = T(tv::i18n::Key::EasyTierConfigureHint);
    else if (isEasyTierUnexpectedError())
        hintText = T(tv::i18n::Key::AiEasyTierFailed);
    else if (!model.easyTierCode.empty())
        hintText = easyTierHealthText();
    else if (model.easyTierEnabled)
        hintText = T(tv::i18n::Key::EasyTierConnecting);
    else
        hintText = T(tv::i18n::Key::HintConnectingOverlay);
    set(HintLabel, hintText);

    // The virtual IPv4 pill is the address a browser on another peer dials.
    const std::wstring etIpv4 = model.easyTierIpv4.empty() ? model.easyTierAutoIpv4 : model.easyTierIpv4;
    set(EtIpv4Pill, etIpv4);

    const bool nextErrHint = model.url.empty() && (!model.easyTierCode.empty() || isEasyTierUnexpectedError());
    if (nextErrHint != c.errHint) {
        c.errHint = nextErrHint;
        invalidateControl(HintLabel);
    }

    set(Copy, T(etCopied ? tv::i18n::Key::BtnCopied : tv::i18n::Key::BtnCopyLink));
    set(EtCopyAiBtn, T(etAiCopied ? tv::i18n::Key::AiCopiedBtn : tv::i18n::Key::AiCopyBtn));
    if (etAiCopied != c.etAiCopied) {
        c.etAiCopied = etAiCopied;
        needLayout = true;
    }

    const bool showEt = (shareTab == ShareTab::EasyTier);
    const bool needsSetup = isEasyTierNeedsSetup();
    const bool etUnexpected = isEasyTierUnexpectedError();
    if (needsSetup != c.needsSetup || etUnexpected != c.etUnexpected) {
        c.needsSetup = needsSetup;
        c.etUnexpected = etUnexpected;
        needLayout = true;
    }
    showIfChanged(HostLabel, showEt);
    showIfChanged(HintLabel, showEt);
    showIfChanged(EtIpv4Pill, showEt && !etIpv4.empty());
    showIfChanged(EtToggle, showEt && model.reachable);
    enableIfChanged(EtToggle, showEt && model.reachable && !etToggleInFlight);
    showIfChanged(Copy, showEt && !model.url.empty());
    showIfChanged(QR, showEt && !model.url.empty() && !compact() && qr.has_value());
    enableIfChanged(Copy, !model.url.empty());
    enableIfChanged(QR, !model.url.empty());
    showIfChanged(EtSettingsBtn, showEt && !(etUnexpected && !model.easyTierError.empty()));
    enableIfChanged(EtSettingsBtn, showEt && model.reachable);
    showIfChanged(EtCopyAiBtn, showEt && etUnexpected && !model.easyTierError.empty());
    enableIfChanged(EtCopyAiBtn, showEt && etUnexpected);

    const bool showDirect = (shareTab == ShareTab::Direct);
    const bool showExpanded = showDirect && model.directEnabled;
    const bool hasDirectErr = !model.directError.empty();
    set(DirectTitle, T(tv::i18n::Key::DirectCardTitle));
    set(DirPortPill, L":" + std::to_wstring(model.directPort));
    std::wstring sub = hasDirectErr        ? T(tv::i18n::Key::AiDirectFailed)
                     : model.directEnabled ? T(tv::i18n::Key::DirectSubtitleActive)
                                           : T(tv::i18n::Key::DirectSubtitleInactive);
    set(DirectSubtitle, sub);
    set(DirCopyAiBtn, T(dirAiCopied ? tv::i18n::Key::AiCopiedBtn : tv::i18n::Key::AiCopyBtn));
    set(DirCopyBtn, T(directCopied ? tv::i18n::Key::BtnCopied : tv::i18n::Key::BtnCopyLink));
    if (dirAiCopied != c.dirAiCopied) {
        c.dirAiCopied = dirAiCopied;
        needLayout = true;
    }
    if (hasDirectErr != c.directError) {
        c.directError = hasDirectErr;
        invalidateControl(DirectSubtitle);
        needLayout = true;
    }

    if (!model.directAddresses.empty()) {
        directAddrIndex = std::clamp(directAddrIndex, 0, int(model.directAddresses.size()) - 1);
        set(DirAddrCombo, model.directAddresses[directAddrIndex].label);
    } else {
        set(DirAddrCombo, L"");
    }

    auto share = model.directEnabled ? currentDirectShareUrl() : L"";
    auto qrUrl = model.directEnabled ? currentDirectQrUrl() : L"";
    if (directQrText != qrUrl) {
        directQrText = qrUrl;
        directQr.reset();
        if (!qrUrl.empty())
            directQr = QrCode::encodeText(utf8(qrUrl).c_str());
        invalidateControl(DirQrBtn);
    }

    showIfChanged(DirectTitle, showDirect);
    showIfChanged(DirectSubtitle, showDirect);
    showIfChanged(DirToggle, showDirect);
    showIfChanged(DirCopyAiBtn, showDirect && hasDirectErr);
    showIfChanged(DirPortPill, showDirect);
    showIfChanged(DirAddrCombo, showExpanded && !model.directAddresses.empty());
    showIfChanged(NoInterface, showExpanded && model.directAddresses.empty());
    showIfChanged(DirCopyBtn, showExpanded);
    showIfChanged(DirResetBtn, showExpanded);
    showIfChanged(DirQrBtn, showExpanded && directQr.has_value());

    enableIfChanged(DirToggle, model.reachable);
    enableIfChanged(DirCopyAiBtn, showDirect && hasDirectErr);
    enableIfChanged(DirPortPill, model.reachable);
    enableIfChanged(DirCopyBtn, showExpanded && !share.empty());
    enableIfChanged(DirResetBtn, showExpanded && model.reachable);
    enableIfChanged(DirQrBtn, showExpanded && directQr.has_value());

    if (model.directEnabled != c.directEnabled) {
        c.directEnabled = model.directEnabled;
        invalidateControl(DirToggle);
    }

    const bool etActive = model.easyTierRunning && !model.easyTierIpv4.empty();
    const bool dirActive = model.directEnabled && model.directError.empty();
    if (model.easyTierEnabled != c.etEnabled) {
        c.etEnabled = model.easyTierEnabled;
        invalidateControl(EtToggle);
    }
    if (!c.initialized || shareTab != c.shareTab || etActive != c.etActive)
        invalidateControl(TabEasyTier);
    if (!c.initialized || shareTab != c.shareTab || dirActive != c.dirActive)
        invalidateControl(TabDirect);
    if (shareTab != c.shareTab)
        needLayout = true;
    c.shareTab = shareTab;
    c.etActive = etActive;
    c.dirActive = dirActive;

    const bool online = etActive || dirActive;
    const std::wstring nextState = !hasFetched         ? T(tv::i18n::Key::StatusStarting)
                                   : !online           ? T(tv::i18n::Key::StatusOffline)
                                   : !model.displays   ? T(tv::i18n::Key::StatusNoDisplay)
                                   : model.connections ? tv::i18n::format(T(tv::i18n::Key::StatusConnectedFmt), L"{n}",
                                                                          std::to_wstring(model.connections))
                                                       : T(tv::i18n::Key::StatusReady);
    if (controls[StatusLabel].text != nextState) {
        set(StatusLabel, nextState);
        needLayout = true;
        needHeaderRedraw = true;
    }

    if (controls.size() != FirstPeer + peers.size())
        controls.resize(FirstPeer + peers.size());
    const bool emptyVisible = peers.empty();
    const std::wstring emptyText = (!hasFetched && discovering)
        ? T(tv::i18n::Key::DevicesLooking)
        : T(stalePeers ? tv::i18n::Key::DevicesLoadFailed : tv::i18n::Key::DevicesEmpty);
    if (controls[EmptyLabel].visible != emptyVisible) {
        controls[EmptyLabel].visible = emptyVisible;
        needLayout = true;
    }
    set(EmptyLabel, emptyText);
    if (c.peerCount != peers.size()) {
        c.peerCount = peers.size();
        fitWindowHeight();
        needLayout = true;
    }

    set(FooterVersion, L"v" + tv::i18n::toWide(tv::updater::currentVersion()));
    if (getenv("TAILREMOTE_UI_DEBUG")) {
        wchar_t dbg[256];
        swprintf(dbg, 256, L"DBG inflight=%d desired=%d etOn=%d reach=%d urlEmpty=%d tab=%d err=%ls pump=%d send=%d done=%d",
                 etToggleInFlight ? 1 : 0, desiredEtEnabled.has_value() ? 1 : 0,
                 model.easyTierEnabled ? 1 : 0, model.reachable ? 1 : 0,
                 model.url.empty() ? 1 : 0, int(shareTab),
                 model.easyTierError.empty() ? L"-" : model.easyTierError.c_str(), gDbgPumpRuns, gDbgSendAttempts, gDbgStepDone);
        set(FooterVersion, dbg);
    }
    const bool nextFooterIcon = dialogs.updateApplyBusy || model.updateState != "idle";
    if (!c.initialized || nextFooterIcon != c.footerIcon) {
        c.footerIcon = nextFooterIcon;
        c.updateState = model.updateState;
        c.updateProgress = model.updateProgress;
        needLayout = true;
    } else if (model.updateState != c.updateState || std::fabs(model.updateProgress - c.updateProgress) >= 0.005) {
        c.updateState = model.updateState;
        c.updateProgress = model.updateProgress;
        invalidateControl(FooterVersion);
    }

    if (model.updateState == "verifying" || model.updateState == "installing") {
        SetTimer(window, 8, 30, nullptr);
    } else {
        KillTimer(window, 8);
    }

    std::wstring footerTip;
    if (model.updateState == "available" || model.updateState == "error") {
        std::wstring ver = tv::i18n::toWide(model.updateAvailable.empty() && dialogs.activeUpdateInfo
                                                ? dialogs.activeUpdateInfo->version
                                                : model.updateAvailable);
        footerTip = T(tv::i18n::Key::UpdateAvailableTitle);
        if (!ver.empty()) footerTip += L" (v" + ver + L")";
    } else if (model.updateState == "downloading") {
        footerTip = T(tv::i18n::Key::UpdateDownloading);
    } else if (model.updateState == "verifying") {
        footerTip = T(tv::i18n::Key::UpdateVerifying);
    } else if (model.updateState == "installing") {
        footerTip = T(tv::i18n::Key::UpdateInstalling);
    } else {
        footerTip = T(tv::i18n::Key::UpdateCheckMenu);
    }
    if (!c.initialized || footerTip != c.footerTooltip) {
        c.footerTooltip = footerTip;
        updateTooltipText(FooterVersion, footerTip);
    }

    enableIfChanged(Login, model.reachable && !settingsBusy);
    enableIfChanged(RemoteUnlock, !serviceBusy);
    if (!c.initialized || model.login != c.login) {
        c.login = model.login;
        invalidateControl(Login);
    }
    if (!c.initialized || model.remoteUnlock != c.remoteUnlock) {
        c.remoteUnlock = model.remoteUnlock;
        invalidateControl(RemoteUnlock);
    }

    const bool wantFastPoll = model.reachable && model.url.empty() && !model.easyTierRunning;
    if (wantFastPoll != c.fastPoll) {
        c.fastPoll = wantFastPoll;
        SetTimer(window, 1, c.fastPoll ? 300 : 2000, nullptr);
    }

    c.initialized = true;
    startCardAnimation();
    if (needLayout)
        layout();
    if (needHeaderRedraw) {
        RECT hdr{0, 0, px(width), px(kHeaderH)};
        RedrawWindow(window, &hdr, nullptr, RDW_INVALIDATE);
    }
}

void apply(Snapshot next) {
    if (directToggleInFlight || desiredDirectEnabled.has_value()) {
        next.directEnabled = desiredDirectEnabled.value_or(model.directEnabled);
    }
    if (etToggleInFlight || desiredEtEnabled.has_value()) {
        next.easyTierEnabled = desiredEtEnabled.value_or(model.easyTierEnabled);
    }
    const bool etWentOffline = !model.url.empty() && next.url.empty();
    const bool etCameOnline = model.url.empty() && !next.url.empty();
    if (next.reachable) {
        if (next.updateState == "idle" && !dialogs.updateApplyBusy) {
            dialogs.activeUpdateInfo.reset();
        }
        if (dialogs.updateApplyBusy && next.updateState == "idle") {
            next.updateState = model.updateState;
            next.updateProgress = model.updateProgress;
            next.updateAvailable = model.updateAvailable;
            next.updateNotes = model.updateNotes;
            next.updateCurrent = model.updateCurrent;
        }
        if (!next.updateAvailable.empty()) {
            dialogs.activeUpdateCurrentVer = next.updateCurrent.empty() ? tv::updater::currentVersion() : next.updateCurrent;
        }
    } else if (dialogs.activeUpdateInfo && next.updateState == "idle" && !dialogs.updateApplyBusy) {
        next.updateState = "available";
        next.updateAvailable = dialogs.activeUpdateInfo->version;
        next.updateNotes = dialogs.activeUpdateInfo->notes;
        next.updateCurrent = dialogs.activeUpdateCurrentVer;
    }
    hasFetched = true;
    model = std::move(next);
    render();
    if (etWentOffline || etCameOnline)
        beginDiscovery();
    if (model.writeFailed)
        MessageBoxW(window, T(tv::i18n::Key::ErrUpdateLogin).c_str(), T(tv::i18n::Key::AppTitle).c_str(),
                    MB_ICONWARNING);
}

} // namespace panel_ui
