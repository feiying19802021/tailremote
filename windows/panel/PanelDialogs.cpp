#include "PanelState.h"
#include <cwchar>
#include <thread>

namespace panel_ui {

DialogState dialogs{};

// --- Direct Port Popover ---

void applyPortFromPopover() {
    if (!dialogs.portWindow || dialogs.portApplying)
        return;
    auto txt = getText(dialogs.portEdit);
    wchar_t *end = nullptr;
    auto portVal = std::wcstoul(txt.c_str(), &end, 10);
    if (txt.empty() || *end != L'\0' || portVal < 1024 || portVal > 65535 || portVal == 7443 || portVal == 17581) {
        dialogs.portHintText = T(tv::i18n::Key::DirectInvalidPort);
        dialogs.portHintError = true;
        InvalidateRect(dialogs.portWindow, nullptr, FALSE);
        return;
    }
    if (portVal == model.directPort) {
        DestroyWindow(dialogs.portWindow);
        return;
    }
    dialogs.portApplying = true;
    model.directPort = portVal;
    render();
    DestroyWindow(dialogs.portWindow);
    auto doc = tv::MutJsonDoc::object();
    doc.root().set("port", int(portVal));
    sendDirectAction(doc.dump());
}

namespace {

void drawPrimaryPopoverButton(const DRAWITEMSTRUCT &d) {
    ensureD2D();
    if (!theme.d2dRT) return;
    RECT r = d.rcItem;
    int bw = std::max(1L, r.right - r.left), bh = std::max(1L, r.bottom - r.top);
    HDC mem = CreateCompatibleDC(d.hDC);
    HBITMAP bmp = CreateCompatibleBitmap(d.hDC, bw, bh);
    auto oldBmp = SelectObject(mem, bmp);
    RECT lr{0, 0, bw, bh};

    theme.d2dRT->BindDC(mem, &lr);
    theme.d2dRT->BeginDraw();
    theme.d2dRT->SetTransform(D2D1::Matrix3x2F::Identity());
    theme.d2dRT->Clear(d2dColor(theme.card));

    bool hot = (d.hwndItem == hotButton);
    bool pressed = (d.itemState & ODS_SELECTED) != 0;
    COLORREF topC = pressed ? RGB(32, 96, 212) : hot ? RGB(48, 120, 242) : RGB(45, 117, 240);
    COLORREF botC = pressed ? RGB(40, 106, 224) : hot ? RGB(66, 138, 252) : RGB(58, 130, 246);
    fillGradientButton(0.0f, 0.0f, float(bw), float(bh), pxf(8.0f), topC, botC, pressed ? 0.08f : 0.16f);
    drawText(getText(d.hwndItem), theme.fmtSemiBold.Get(), 0.0f, 0.0f, float(bw), float(bh), theme.accentText,
             DWRITE_TEXT_ALIGNMENT_CENTER);
    theme.d2dRT->EndDraw();

    BitBlt(d.hDC, r.left, r.top, bw, bh, mem, 0, 0, SRCCOPY);
    if ((d.itemState & ODS_FOCUS) && !(d.itemState & ODS_NOFOCUSRECT)) {
        RECT focus = r;
        InflateRect(&focus, -px(4), -px(4));
        DrawFocusRect(d.hDC, &focus);
    }
    SelectObject(mem, oldBmp);
    DeleteObject(bmp);
    DeleteDC(mem);
}

void applyPopoverDwmStyle(HWND w) {
    BOOL dark = theme.darkMode ? TRUE : FALSE;
    DwmSetWindowAttribute(w, 20, &dark, sizeof dark);
    DWORD corner = 2; // DWMWCP_ROUND
    DwmSetWindowAttribute(w, 33, &corner, sizeof corner);
    COLORREF border = theme.line;
    DwmSetWindowAttribute(w, 34, &border, sizeof border);
}

void paintPortPopover(HWND w) {
    ensureD2D();
    PAINTSTRUCT ps{};
    HDC dc = BeginPaint(w, &ps);
    RECT cr{};
    GetClientRect(w, &cr);
    int cw = std::max(1L, cr.right), ch = std::max(1L, cr.bottom);
    HDC mem = CreateCompatibleDC(dc);
    HBITMAP bmp = CreateCompatibleBitmap(dc, cw, ch);
    auto oldBmp = SelectObject(mem, bmp);

    if (theme.d2dRT) {
        RECT lr{0, 0, cw, ch};
        theme.d2dRT->BindDC(mem, &lr);
        theme.d2dRT->BeginDraw();
        theme.d2dRT->SetTransform(D2D1::Matrix3x2F::Identity());
        theme.d2dRT->Clear(d2dColor(theme.card));

        float pad = pxf(14.0f);
        drawText(T(tv::i18n::Key::DirectPortPopoverTitle), theme.fmtSemiBold.Get(), pad, pxf(12.0f),
                 float(cw) - pad * 2.0f, pxf(18.0f), theme.ink);

        // Rounded frame behind portEdit
        fillRoundRect(pad, pxf(36.0f), pxf(122.0f), pxf(28.0f), pxf(7.0f), theme.bg, theme.line, 1.0f, 1.0f);

        std::wstring hint = dialogs.portHintText.empty() ? T(tv::i18n::Key::DirectPortHint) : dialogs.portHintText;
        if (theme.dwFactory && theme.fmtSmall) {
            ComPtr<IDWriteTextLayout> layout;
            if (SUCCEEDED(theme.dwFactory->CreateTextLayout(hint.c_str(), UINT32(hint.size()), theme.fmtSmall.Get(),
                                                            float(cw) - pad * 2.0f, pxf(34.0f), &layout))) {
                layout->SetWordWrapping(DWRITE_WORD_WRAPPING_WRAP);
                auto br = makeBrush(dialogs.portHintError ? RGB(224, 68, 62) : theme.muted);
                theme.d2dRT->DrawTextLayout(D2D1::Point2F(pad, pxf(72.0f)), layout.Get(), br.Get(),
                                            D2D1_DRAW_TEXT_OPTIONS_CLIP);
            }
        }
        theme.d2dRT->EndDraw();
    }

    BitBlt(dc, 0, 0, cw, ch, mem, 0, 0, SRCCOPY);
    SelectObject(mem, oldBmp);
    DeleteObject(bmp);
    DeleteDC(mem);
    EndPaint(w, &ps);
}

void layoutPortControls(HWND w, int s) {
    auto dpx = [s](int n) { return MulDiv(n, s * theme.textScale, 9600); };
    HFONT nextMono = CreateFontW(-dpx(13), 0, 0, 0, FW_NORMAL, FALSE, FALSE, FALSE, DEFAULT_CHARSET,
                                 OUT_DEFAULT_PRECIS, CLIP_DEFAULT_PRECIS, CLEARTYPE_NATURAL_QUALITY, DEFAULT_PITCH,
                                 L"Consolas");
    if (nextMono) {
        if (dialogs.portEdit) SendMessageW(dialogs.portEdit, WM_SETFONT, (WPARAM)nextMono, TRUE);
        if (dialogs.portMonoFont) DeleteObject(dialogs.portMonoFont);
        dialogs.portMonoFont = nextMono;
    }
    auto mv = [&](HWND h, int x, int y, int cw, int ch) {
        if (h) MoveWindow(h, dpx(x), dpx(y), dpx(cw), dpx(ch), TRUE);
    };
    mv(dialogs.portEdit, 21, 41, 108, 18);
    mv(dialogs.portApplyBtn, 144, 36, 90, 28);
    InvalidateRect(w, nullptr, TRUE);
}
} // namespace

LRESULT CALLBACK portProc(HWND w, UINT msg, WPARAM a, LPARAM b) {
    switch (msg) {
    case WM_CREATE: {
        applyPopoverDwmStyle(w);
        auto curPort = std::to_wstring(model.directPort);
        dialogs.portEdit = CreateWindowExW(0, L"EDIT", curPort.c_str(),
                                           WS_CHILD | WS_VISIBLE | WS_TABSTOP | ES_NUMBER | ES_AUTOHSCROLL,
                                           0, 0, 1, 1, w, (HMENU)(INT_PTR)PortEdit, GetModuleHandleW(nullptr), nullptr);
        dialogs.portApplyBtn = CreateWindowExW(0, L"BUTTON", T(tv::i18n::Key::DirectApplyBtn).c_str(),
                                               WS_CHILD | WS_VISIBLE | WS_TABSTOP | BS_OWNERDRAW, 0, 0, 1, 1, w,
                                               (HMENU)(INT_PTR)PortApply, GetModuleHandleW(nullptr), nullptr);
        SetWindowSubclass(dialogs.portApplyBtn, hoverProc, 1, 0);
        layoutPortControls(w, GetDpiForWindow(w));
        SendMessageW(dialogs.portEdit, EM_SETSEL, 0, -1);
        SetFocus(dialogs.portEdit);
        return 0;
    }
    case WM_DPICHANGED: {
        auto r = reinterpret_cast<const RECT *>(b);
        SetWindowPos(w, nullptr, r->left, r->top, r->right - r->left, r->bottom - r->top, SWP_NOZORDER);
        layoutPortControls(w, HIWORD(a));
        return 0;
    }
    case WM_CTLCOLOREDIT: {
        SetBkColor((HDC)a, theme.bg);
        SetTextColor((HDC)a, theme.ink);
        return (LRESULT)theme.surfaceBrush;
    }
    case WM_ERASEBKGND:
        return 1;
    case WM_PAINT:
        paintPortPopover(w);
        return 0;
    case WM_DRAWITEM:
        drawPrimaryPopoverButton(*(DRAWITEMSTRUCT *)b);
        return TRUE;
    case WM_ACTIVATE:
        if (LOWORD(a) == WA_INACTIVE) {
            DestroyWindow(w);
            return 0;
        }
        break;
    case WM_COMMAND:
        if (LOWORD(a) == PortApply && HIWORD(a) == BN_CLICKED) {
            applyPortFromPopover();
            return 0;
        }
        break;
    case WM_DESTROY:
        if (dialogs.portMonoFont) { DeleteObject(dialogs.portMonoFont); dialogs.portMonoFont = nullptr; }
        dialogs.portEdit = nullptr;
        dialogs.portApplyBtn = nullptr;
        dialogs.portWindow = nullptr;
        return 0;
    }
    return DefWindowProcW(w, msg, a, b);
}

void openPortPopover() {
    if (dialogs.portWindow) {
        DestroyWindow(dialogs.portWindow);
        return;
    }
    dialogs.portApplying = false;
    dialogs.portHintText.clear();
    dialogs.portHintError = false;
    RECT pr = controlScreenRect(DirPortPill);
    MONITORINFO mi{sizeof mi};
    GetMonitorInfoW(MonitorFromWindow(mainWindow, MONITOR_DEFAULTTONEAREST), &mi);
    int w = px(248), h = px(110);
    int x = std::clamp<int>(pr.left, mi.rcWork.left + 6, mi.rcWork.right - w - 6);
    int y = pr.bottom + px(6);
    if (y + h > mi.rcWork.bottom - 6)
        y = std::max<int>(mi.rcWork.top + 6, pr.top - h - px(6));
    dialogs.portWindow = CreateWindowExW(WS_EX_TOOLWINDOW | WS_EX_TOPMOST, portClass, L"", WS_POPUP | WS_VISIBLE | WS_CLIPCHILDREN,
                                         x, y, w, h, mainWindow, nullptr, GetModuleHandleW(nullptr), nullptr);
}

// --- Virtual Display Driver Install Dialog ---

namespace {
void paintVddDialog(HWND w) {
    ensureD2D();
    PAINTSTRUCT ps{};
    HDC dc = BeginPaint(w, &ps);
    RECT cr{};
    GetClientRect(w, &cr);
    int cw = std::max(1L, cr.right), ch = std::max(1L, cr.bottom);
    HDC mem = CreateCompatibleDC(dc);
    HBITMAP bmp = CreateCompatibleBitmap(dc, cw, ch);
    auto oldBmp = SelectObject(mem, bmp);

    if (theme.d2dRT) {
        RECT lr{0, 0, cw, ch};
        theme.d2dRT->BindDC(mem, &lr);
        theme.d2dRT->BeginDraw();
        theme.d2dRT->SetTransform(D2D1::Matrix3x2F::Identity());
        theme.d2dRT->Clear(d2dColor(theme.card));

        auto edgeBr = makeBrush(theme.line, theme.highContrast ? 1.0f : theme.darkMode ? 0.85f : 1.0f);
        theme.d2dRT->DrawRectangle(D2D1::RectF(0.5f, 0.5f, float(cw) - 0.5f, float(ch) - 0.5f), edgeBr.Get(), 1.0f);

        float iconSz = pxf(38.0f);
        drawBrandIcon(pxf(20.0f), pxf(20.0f), iconSz, iconSz);

        float textX = pxf(72.0f);
        float textW = float(cw) - textX - pxf(20.0f);
        drawText(T(tv::i18n::Key::VddDialogTitle), theme.fmtHost.Get(), textX, pxf(18.0f), textW, pxf(22.0f), theme.ink);

        ComPtr<IDWriteTextLayout> bodyLayout;
        auto bodyStr = T(tv::i18n::Key::VddDialogBody);
        if (theme.fmtRegular &&
            SUCCEEDED(theme.dwFactory->CreateTextLayout(bodyStr.c_str(), UINT32(bodyStr.size()),
                                                        theme.fmtRegular.Get(), textW, pxf(48.0f), &bodyLayout))) {
            bodyLayout->SetWordWrapping(DWRITE_WORD_WRAPPING_WRAP);
            bodyLayout->SetLineSpacing(DWRITE_LINE_SPACING_METHOD_UNIFORM, pxf(18.5f), pxf(14.5f));
            auto br = makeBrush(theme.muted);
            theme.d2dRT->DrawTextLayout(D2D1::Point2F(textX, pxf(44.0f)), bodyLayout.Get(), br.Get(),
                                        D2D1_DRAW_TEXT_OPTIONS_CLIP);
        }

        auto statusStr = dialogs.vddStatusLbl ? getText(dialogs.vddStatusLbl) : L"";
        if (!statusStr.empty()) {
            float statusW = dialogs.vddBusy ? (float(cw) - pxf(40.0f)) : (float(cw) - pxf(230.0f));
            drawText(statusStr, theme.fmtSmall.Get(), pxf(20.0f), pxf(102.0f), statusW, pxf(24.0f), theme.accent);
        }

        theme.d2dRT->EndDraw();
    }

    BitBlt(dc, 0, 0, cw, ch, mem, 0, 0, SRCCOPY);
    SelectObject(mem, oldBmp);
    DeleteObject(bmp);
    DeleteDC(mem);
    EndPaint(w, &ps);
}

void drawVddButton(const DRAWITEMSTRUCT &d) {
    ensureD2D();
    if (!theme.d2dRT) return;
    RECT r = d.rcItem;
    int bw = std::max(1L, r.right - r.left), bh = std::max(1L, r.bottom - r.top);
    HDC mem = CreateCompatibleDC(d.hDC);
    HBITMAP bmp = CreateCompatibleBitmap(d.hDC, bw, bh);
    auto oldBmp = SelectObject(mem, bmp);
    RECT lr{0, 0, bw, bh};

    theme.d2dRT->BindDC(mem, &lr);
    theme.d2dRT->BeginDraw();
    theme.d2dRT->SetTransform(D2D1::Matrix3x2F::Identity());
    theme.d2dRT->Clear(d2dColor(theme.card));

    bool primary = (d.CtlID == VddInstall);
    bool hot = (d.hwndItem == hotButton);
    bool pressed = (d.itemState & ODS_SELECTED) != 0;
    bool enabled = !(d.itemState & ODS_DISABLED);
    COLORREF fg = !enabled ? theme.muted : primary ? theme.accentText : theme.ink;

    if (primary && enabled) {
        COLORREF topC = pressed ? RGB(32, 96, 212) : hot ? RGB(48, 120, 242) : RGB(45, 117, 240);
        COLORREF botC = pressed ? RGB(40, 106, 224) : hot ? RGB(66, 138, 252) : RGB(58, 130, 246);
        fillGradientButton(0.0f, 0.0f, float(bw), float(bh), pxf(8.0f), topC, botC, pressed ? 0.08f : 0.16f);
    } else {
        COLORREF fill = !enabled ? theme.bg : pressed ? theme.tint : hot ? theme.btnHover : theme.bg;
        COLORREF edge = !enabled ? theme.line : hot ? theme.muted : theme.line;
        fillRoundRect(0.0f, 0.0f, float(bw), float(bh), pxf(8.0f), fill, edge, 1.0f, 1.0f);
    }
    drawText(getText(d.hwndItem), theme.fmtSemiBold.Get(), 0.0f, 0.0f, float(bw), float(bh), fg,
             DWRITE_TEXT_ALIGNMENT_CENTER);
    theme.d2dRT->EndDraw();

    BitBlt(d.hDC, r.left, r.top, bw, bh, mem, 0, 0, SRCCOPY);
    SelectObject(mem, oldBmp);
    DeleteObject(bmp);
    DeleteDC(mem);
}

void layoutVddControls(HWND w, int s) {
    auto dpx = [s](int n) { return MulDiv(n, s * theme.textScale, 9600); };
    RECT cr{};
    GetClientRect(w, &cr);
    int cw = cr.right, ch = cr.bottom;
    int btnH = dpx(32), pad = dpx(20), gap = dpx(8);
    int installW = dpx(104), cancelW = dpx(78);
    int btnY = ch - pad - btnH;
    if (dialogs.vddInstallBtn) MoveWindow(dialogs.vddInstallBtn, cw - pad - installW, btnY, installW, btnH, TRUE);
    if (dialogs.vddCancelBtn) MoveWindow(dialogs.vddCancelBtn, cw - pad - installW - gap - cancelW, btnY, cancelW, btnH, TRUE);
    InvalidateRect(w, nullptr, TRUE);
}
} // namespace

LRESULT CALLBACK vddProc(HWND w, UINT msg, WPARAM a, LPARAM b) {
    switch (msg) {
    case WM_CREATE: {
        BOOL dark = theme.darkMode ? TRUE : FALSE;
        DwmSetWindowAttribute(w, 20, &dark, sizeof dark);
        DWORD corner = 2; // DWMWCP_ROUND
        DwmSetWindowAttribute(w, 33, &corner, sizeof corner);

        dialogs.vddStatusLbl = CreateWindowExW(0, L"STATIC", L"", WS_CHILD, 0, 0, 1, 1, w, nullptr,
                                               GetModuleHandleW(nullptr), nullptr);
        dialogs.vddCancelBtn = CreateWindowExW(0, L"BUTTON", T(tv::i18n::Key::VddCancelBtn).c_str(),
                                               WS_CHILD | WS_VISIBLE | WS_TABSTOP | BS_OWNERDRAW, 0, 0, 1, 1, w,
                                               (HMENU)(INT_PTR)VddCancel, GetModuleHandleW(nullptr), nullptr);
        dialogs.vddInstallBtn = CreateWindowExW(0, L"BUTTON", T(tv::i18n::Key::VddInstallBtn).c_str(),
                                                WS_CHILD | WS_VISIBLE | WS_TABSTOP | BS_OWNERDRAW, 0, 0, 1, 1, w,
                                                (HMENU)(INT_PTR)VddInstall, GetModuleHandleW(nullptr), nullptr);
        SetWindowSubclass(dialogs.vddCancelBtn, hoverProc, 1, 0);
        SetWindowSubclass(dialogs.vddInstallBtn, hoverProc, 1, 0);
        layoutVddControls(w, GetDpiForWindow(w));
        return 0;
    }
    case WM_NCHITTEST: {
        LRESULT hit = DefWindowProcW(w, msg, a, b);
        return hit == HTCLIENT ? HTCAPTION : hit;
    }
    case WM_SIZE:
        layoutVddControls(w, GetDpiForWindow(w));
        return 0;
    case WM_DPICHANGED: {
        auto r = reinterpret_cast<const RECT *>(b);
        SetWindowPos(w, nullptr, r->left, r->top, r->right - r->left, r->bottom - r->top, SWP_NOZORDER);
        layoutVddControls(w, HIWORD(a));
        return 0;
    }
    case WM_ERASEBKGND:
        return 1;
    case WM_PAINT:
        paintVddDialog(w);
        return 0;
    case WM_DRAWITEM:
        drawVddButton(*(DRAWITEMSTRUCT *)b);
        return TRUE;
    case WM_COMMAND: {
        int id = LOWORD(a), code = HIWORD(a);
        if (code != BN_CLICKED)
            break;
        if (id == VddCancel && !dialogs.vddBusy) {
            DestroyWindow(w);
            return 0;
        }
        if (id == VddInstall && !dialogs.vddBusy) {
            dialogs.vddBusy = true;
            EnableWindow(dialogs.vddInstallBtn, FALSE);
            EnableWindow(dialogs.vddCancelBtn, FALSE);
            ShowWindow(dialogs.vddInstallBtn, SW_HIDE);
            ShowWindow(dialogs.vddCancelBtn, SW_HIDE);
            SetWindowTextW(dialogs.vddStatusLbl, T(tv::i18n::Key::VddDownloading).c_str());
            InvalidateRect(w, nullptr, FALSE);
            UpdateWindow(w);
            HWND owner = mainWindow;
            HWND dlg = w;
            std::thread([owner, dlg] {
                auto res = std::make_unique<tv::vdd::InstallResult>(
                    tv::vdd::downloadAndInstallDriver(dlg, 1920, 1080, true, [owner](const std::string &stage) {
                        WPARAM code = (stage == "downloading") ? 0 : (stage == "verifying") ? 1 : 2;
                        PostMessageW(owner, vddStageMsg, code, 0);
                    }));
                if (PostMessageW(owner, vddInstallDone, 0, (LPARAM)res.get()))
                    res.release();
            }).detach();
            return 0;
        }
        break;
    }
    case WM_CLOSE:
        if (dialogs.vddBusy)
            return 0;
        DestroyWindow(w);
        return 0;
    case WM_DESTROY:
        dialogs.vddStatusLbl = nullptr;
        dialogs.vddInstallBtn = nullptr;
        dialogs.vddCancelBtn = nullptr;
        dialogs.vddWindow = nullptr;
        return 0;
    }
    return DefWindowProcW(w, msg, a, b);
}

void openVddDialog() {
    if (dialogs.vddWindow) {
        SetForegroundWindow(dialogs.vddWindow);
        return;
    }
    RECT r{};
    GetWindowRect(mainWindow, &r);
    MONITORINFO mi{sizeof mi};
    GetMonitorInfoW(MonitorFromWindow(mainWindow, MONITOR_DEFAULTTONEAREST), &mi);
    int w = std::min<int>(px(372), mi.rcWork.right - mi.rcWork.left);
    int h = std::min<int>(px(148), mi.rcWork.bottom - mi.rcWork.top);
    int x = std::clamp<int>((r.left + r.right - w) / 2, mi.rcWork.left, mi.rcWork.right - w);
    int y = std::clamp<int>((r.top + r.bottom - h) / 2, mi.rcWork.top, mi.rcWork.bottom - h);
    dialogs.vddWindow = CreateWindowExW(WS_EX_TOOLWINDOW, vddClass, L"",
                                        WS_POPUP | WS_VISIBLE | WS_CLIPCHILDREN, x, y, w, h, mainWindow, nullptr,
                                        GetModuleHandleW(nullptr), nullptr);
}

// --- Software Update ---

void startUpdateCheck(bool manual) {
    if (dialogs.updateCheckBusy || dialogs.updateApplyBusy ||
        model.updateState == "downloading" || model.updateState == "verifying" || model.updateState == "installing")
        return;
    dialogs.updateCheckBusy = true;
    HWND owner = mainWindow;
    std::string lang = model.language;
    std::string skipped = model.skippedUpdateVersion;
    std::thread([owner, lang, manual, skipped] {
        bool hostReachable = false;
        auto result = std::make_unique<tv::updater::CheckResult>();
        if (auto hostDoc = requestHostUpdateCheck(manual, hostReachable)) {
            auto root = hostDoc->root();
            result->ok = root.boolean("ok", false);
            result->updateAvailable = root.boolean("updateAvailable", false);
            result->currentVersion = root.str("currentVersion", tv::updater::currentVersion());
            result->error = root.str("error");
            if (auto u = root["update"]; u.isObject()) {
                result->info.version = u.str("available");
                result->info.notes = u.str("notes");
            }
        } else if (!hostReachable) {
            *result = tv::updater::checkForUpdates(lang, manual, skipped);
        } else {
            result->currentVersion = tv::updater::currentVersion();
            result->error = "Host update check failed.";
        }
        if (PostMessageW(owner, updateChecked, manual ? 1 : 0, (LPARAM)result.get()))
            result.release();
    }).detach();
}

void promptAvailableUpdate() {
    if (dialogs.updatePromptOpen || dialogs.updateApplyBusy || model.updateState != "available")
        return;
    dialogs.updatePromptOpen = true;
    const std::string verStr = model.updateAvailable.empty() && dialogs.activeUpdateInfo
                                   ? dialogs.activeUpdateInfo->version
                                   : model.updateAvailable;
    const std::string notesStr = model.updateNotes.empty() && dialogs.activeUpdateInfo
                                     ? dialogs.activeUpdateInfo->notes
                                     : model.updateNotes;
    const std::wstring appTitle = T(tv::i18n::Key::AppTitle);
    std::wstring instruction = T(tv::i18n::Key::UpdateAvailableTitle);
    if (!verStr.empty())
        instruction += L" (v" + tv::i18n::toWide(verStr) + L")";
    const std::wstring content = tv::i18n::toWide(notesStr);
    const std::wstring updateNowLabel = T(tv::i18n::Key::UpdateNowBtn);
    const std::wstring updateLaterLabel = T(tv::i18n::Key::UpdateLaterBtn);

    constexpr int kBtnUpdateNow = 1001;
    constexpr int kBtnUpdateLater = 1002;
    TASKDIALOG_BUTTON buttons[2] = {
        {kBtnUpdateNow, updateNowLabel.c_str()},
        {kBtnUpdateLater, updateLaterLabel.c_str()},
    };
    TASKDIALOGCONFIG cfg{};
    cfg.cbSize = sizeof(cfg);
    cfg.hwndParent = mainWindow;
    cfg.hInstance = GetModuleHandleW(nullptr);
    cfg.dwFlags = TDF_ALLOW_DIALOG_CANCELLATION | TDF_POSITION_RELATIVE_TO_WINDOW;
    cfg.pszWindowTitle = appTitle.c_str();
    cfg.pszMainIcon = MAKEINTRESOURCEW(101);
    cfg.pszMainInstruction = instruction.c_str();
    cfg.pszContent = content.empty() ? nullptr : content.c_str();
    cfg.cButtons = 2;
    cfg.pButtons = buttons;
    cfg.nDefaultButton = kBtnUpdateNow;

    int pressed = 0;
    const HRESULT hr = TaskDialogIndirect(&cfg, &pressed, nullptr, nullptr);
    dialogs.updatePromptOpen = false;
    const std::string currentVer = model.updateAvailable.empty() && dialogs.activeUpdateInfo
                                       ? dialogs.activeUpdateInfo->version
                                       : model.updateAvailable;
    if (SUCCEEDED(hr) && pressed == kBtnUpdateNow && mainWindow && IsWindow(mainWindow) &&
        model.updateState == "available" && currentVer == verStr) {
        startUpdateInstall();
    }
}

void startUpdateInstall() {
    if (dialogs.updateApplyBusy) return;
    dialogs.updateApplyBusy = true;
    model.updateState = "downloading";
    model.updateProgress = 0.0;
    render();

    HWND owner = mainWindow;
    auto fallbackInfo = dialogs.activeUpdateInfo;
    std::string lang = model.language;
    DWORD pid = GetCurrentProcessId();
    std::thread([owner, fallbackInfo, lang, pid] {
        bool hostReachable = false;
        auto started = startHostUpdateInstall(true, pid, hostReachable);
        auto result = std::make_unique<tv::updater::ApplyResult>();
        if (started) {
            bool sawInstalling = false;
            tv::updater::ApplyStage lastStage = tv::updater::ApplyStage::Downloading;
            int lastPermille = -1;
            const ULONGLONG deadline = GetTickCount64() + 10ULL * 60ULL * 1000ULL;
            while (GetTickCount64() < deadline) {
                Sleep(250);
                auto stDoc = fetchHostUpdateState();
                if (!stDoc) {
                    if (sawInstalling) {
                        result->ok = true;
                    } else {
                        result->error = "Lost connection to TailRemote host during update.";
                    }
                    break;
                }
                auto upd = stDoc->root()["update"];
                std::string phase = upd.str("state", "idle");
                if (phase == "downloading") {
                    int permille = std::clamp(int(upd.num("progress", 0.0) * 1000.0), 0, 1000);
                    if (lastStage != tv::updater::ApplyStage::Downloading || permille != lastPermille) {
                        lastStage = tv::updater::ApplyStage::Downloading;
                        lastPermille = permille;
                        PostMessageW(owner, updateStageMsg, static_cast<WPARAM>(lastStage), LPARAM(permille));
                    }
                } else if (phase == "verifying" && lastStage != tv::updater::ApplyStage::Verifying) {
                    lastStage = tv::updater::ApplyStage::Verifying;
                    PostMessageW(owner, updateStageMsg, static_cast<WPARAM>(lastStage), 1000);
                } else if (phase == "installing") {
                    sawInstalling = true;
                    if (lastStage != tv::updater::ApplyStage::Installing) {
                        lastStage = tv::updater::ApplyStage::Installing;
                        PostMessageW(owner, updateStageMsg, static_cast<WPARAM>(lastStage), 1000);
                    }
                } else if (phase == "error") {
                    result->error = upd.str("error", "Update failed.");
                    break;
                } else if (phase == "idle" || phase == "available") {
                    if (sawInstalling) {
                        result->ok = true;
                    } else {
                        result->error = "Update did not complete.";
                    }
                    break;
                }
            }
            if (!result->ok && result->error.empty()) {
                result->error = "Update timed out.";
            }
        } else if (!hostReachable) {
            std::optional<tv::updater::UpdateInfo> offlineInfo = fallbackInfo;
            if (!offlineInfo || offlineInfo->urls.empty() || offlineInfo->sha256.empty()) {
                auto refreshed = tv::updater::checkForUpdates(lang, true, "");
                if (refreshed.ok && refreshed.updateAvailable) {
                    offlineInfo = std::move(refreshed.info);
                } else {
                    result->error = refreshed.error.empty() ? "No update available." : refreshed.error;
                }
            }
            if (offlineInfo && !offlineInfo->urls.empty() && !offlineInfo->sha256.empty()) {
                *result = tv::updater::downloadAndApplyUpdate(
                    *offlineInfo, true, pid,
                    [owner](tv::updater::ApplyStage st) {
                        PostMessageW(owner, updateStageMsg, static_cast<WPARAM>(st), 0);
                    },
                    [owner](double p) {
                        int permille = std::clamp(int(p * 1000.0), 0, 1000);
                        PostMessageW(owner, updateStageMsg, static_cast<WPARAM>(tv::updater::ApplyStage::Downloading),
                                     LPARAM(permille));
                    });
            }
        } else {
            result->error = "No update available.";
        }
        if (PostMessageW(owner, updateApplied, 0, (LPARAM)result.get()))
            result.release();
    }).detach();
}

// --- EasyTier Network Settings Dialog ---
//
// Two modes (see EasyTierConfig.h): a config-server URL, or a manual network with
// node endpoints, name and secret. The secret is write-only here: an empty field keeps
// whatever the host already stored in the ACL sidecar, and it is never read back from /api/status.

namespace {
HBRUSH etColorBrush(COLORREF c) {
    static HBRUSH cached = nullptr;
    static COLORREF cachedColor = 0;
    if (!cached || cachedColor != c) {
        if (cached) DeleteObject(cached);
        cached = CreateSolidBrush(c);
        cachedColor = c;
    }
    return cached;
}

COLORREF etFieldColor() { return theme.darkMode ? RGB(32, 35, 42) : RGB(255, 255, 255); }

std::wstring etComboText(HWND combo) {
    if (!combo) return {};
    int idx = int(SendMessageW(combo, CB_GETCURSEL, 0, 0));
    if (idx < 0) return {};
    wchar_t buf[96]{};
    if (SendMessageW(combo, CB_GETLBTEXT, idx, LPARAM(buf)) <= 0) return {};
    return buf;
}

void paintEasyTierDialog(HWND w) {
    ensureD2D();
    PAINTSTRUCT ps{};
    HDC dc = BeginPaint(w, &ps);
    RECT cr{};
    GetClientRect(w, &cr);
    int cw = std::max(1L, cr.right), ch = std::max(1L, cr.bottom);
    HDC mem = CreateCompatibleDC(dc);
    HBITMAP bmp = CreateCompatibleBitmap(dc, cw, ch);
    auto oldBmp = SelectObject(mem, bmp);
    if (theme.d2dRT) {
        RECT lr{0, 0, cw, ch};
        theme.d2dRT->BindDC(mem, &lr);
        theme.d2dRT->BeginDraw();
        theme.d2dRT->SetTransform(D2D1::Matrix3x2F::Identity());
        theme.d2dRT->Clear(d2dColor(theme.card));
        auto edgeBr = makeBrush(theme.line, theme.highContrast ? 1.0f : theme.darkMode ? 0.85f : 1.0f);
        theme.d2dRT->DrawRectangle(D2D1::RectF(0.5f, 0.5f, float(cw) - 0.5f, float(ch) - 0.5f), edgeBr.Get(), 1.0f);
        float iconSz = pxf(26.0f);
        drawBrandIcon(pxf(18.0f), pxf(16.0f), iconSz, iconSz);
        drawText(T(tv::i18n::Key::EasyTierSettingsTitle), theme.fmtHost.Get(), pxf(54.0f), pxf(18.0f),
                 float(cw) - pxf(74.0f), pxf(24.0f), theme.ink);
        std::wstring status = model.easyTierIpv4.empty()
            ? (model.easyTierEnabled ? T(tv::i18n::Key::EasyTierStatusOffline) : T(tv::i18n::Key::EasyTierNeedsSetup))
            : (L"EasyTier \u00B7 " + model.easyTierIpv4);
        if (!model.easyTierError.empty() && model.easyTierCode != L"noPeers")
            status += L" \u00B7 " + easyTierHealthText();
        drawText(status, theme.fmtSmall.Get(), pxf(18.0f), pxf(46.0f), float(cw) - pxf(36.0f), pxf(18.0f),
                 dialogs.etHintError ? theme.warnOrange : theme.muted);
        theme.d2dRT->EndDraw();
    }
    BitBlt(dc, 0, 0, cw, ch, mem, 0, 0, SRCCOPY);
    SelectObject(mem, oldBmp);
    DeleteObject(bmp);
    DeleteDC(mem);
    EndPaint(w, &ps);
}

void drawEtButton(const DRAWITEMSTRUCT &d) {
    ensureD2D();
    if (!theme.d2dRT) return;
    RECT r = d.rcItem;
    int bw = std::max(1L, r.right - r.left), bh = std::max(1L, r.bottom - r.top);
    HDC mem = CreateCompatibleDC(d.hDC);
    HBITMAP bmp = CreateCompatibleBitmap(d.hDC, bw, bh);
    auto oldBmp = SelectObject(mem, bmp);
    RECT lr{0, 0, bw, bh};
    theme.d2dRT->BindDC(mem, &lr);
    theme.d2dRT->BeginDraw();
    theme.d2dRT->SetTransform(D2D1::Matrix3x2F::Identity());
    theme.d2dRT->Clear(d2dColor(theme.card));
    bool primary = (d.CtlID == EtApplyBtn);
    bool hot = (d.hwndItem == hotButton);
    bool pressed = (d.itemState & ODS_SELECTED) != 0;
    bool enabled = !(d.itemState & ODS_DISABLED);
    COLORREF fg = !enabled ? theme.muted : primary ? theme.accentText : theme.ink;
    if (primary && enabled) {
        COLORREF topC = pressed ? RGB(32, 96, 212) : hot ? RGB(48, 120, 242) : RGB(45, 117, 240);
        COLORREF botC = pressed ? RGB(40, 106, 224) : hot ? RGB(66, 138, 252) : RGB(58, 130, 246);
        fillGradientButton(0.0f, 0.0f, float(bw), float(bh), pxf(8.0f), topC, botC, pressed ? 0.08f : 0.16f);
    } else {
        COLORREF fill = !enabled ? theme.bg : pressed ? theme.tint : hot ? theme.btnHover : theme.bg;
        COLORREF edge = !enabled ? theme.line : hot ? theme.muted : theme.line;
        fillRoundRect(0.0f, 0.0f, float(bw), float(bh), pxf(8.0f), fill, edge, 1.0f, 1.0f);
    }
    drawText(getText(d.hwndItem), theme.fmtSemiBold.Get(), 0.0f, 0.0f, float(bw), float(bh), fg,
             DWRITE_TEXT_ALIGNMENT_CENTER);
    theme.d2dRT->EndDraw();
    BitBlt(d.hDC, r.left, r.top, bw, bh, mem, 0, 0, SRCCOPY);
    SelectObject(mem, oldBmp);
    DeleteObject(bmp);
    DeleteDC(mem);
}

HWND mkEtLabel(HWND w, int id, const std::wstring &text, HINSTANCE inst) {
    return CreateWindowExW(0, L"STATIC", text.c_str(), WS_CHILD | WS_VISIBLE, 0, 0, 1, 1, w,
                           (HMENU)(INT_PTR)id, inst, nullptr);
}

HWND mkEtEdit(HWND w, int id, const std::wstring &value, HINSTANCE inst, bool multiline = false,
              bool password = false) {
    DWORD style = WS_CHILD | WS_VISIBLE | WS_TABSTOP | WS_BORDER;
    if (multiline) style |= ES_MULTILINE | ES_AUTOVSCROLL;
    if (password) style |= ES_PASSWORD;
    return CreateWindowExW(WS_EX_CLIENTEDGE, L"EDIT", value.c_str(), style, 0, 0, 1, 1, w,
                           (HMENU)(INT_PTR)id, inst, nullptr);
}

bool etServerModeSelected() {
    if (!dialogs.etModeCombo) return false;
    return int(SendMessageW(dialogs.etModeCombo, CB_GETCURSEL, 0, 0)) == 0;
}

void etUpdateFieldEnabled() {
    const bool server = etServerModeSelected();
    auto enable = [&](HWND h, bool on) {
        if (h && IsWindow(h)) EnableWindow(h, on ? TRUE : FALSE);
    };
    enable(dialogs.etServerUrlEdit, server);
    enable(dialogs.etNodesEdit, !server);
    enable(dialogs.etNameEdit, !server);
    enable(dialogs.etSecretEdit, !server);
    enable(dialogs.etIpv4Edit, !server);
    enable(dialogs.etSubnetEdit, !server);
    enable(dialogs.etMtuEdit, !server);
    enable(dialogs.etHostnameEdit, true);
}

void layoutEtDialogControls(HWND w, int s) {
    auto dpx = [s](int n) { return MulDiv(n, s * theme.textScale, 9600); };
    RECT cr{};
    GetClientRect(w, &cr);
    const int cw = cr.right, ch = cr.bottom;
    const int pad = dpx(18), labelH = dpx(15), fieldH = dpx(24), gap = dpx(6);
    const int fullW = cw - pad * 2;
    const int halfW = (fullW - dpx(12)) / 2;
    int y = dpx(70);
    auto place = [&](HWND h, int x, int row, int width, int height) {
        if (h && IsWindow(h)) MoveWindow(h, x, y + row, width, height, TRUE);
    };
    // Row layout is explicit so the dialog stays readable at every text scale.
    place(dialogs.etModeLabel, pad, 0, fullW, labelH);
    place(dialogs.etModeCombo, pad, labelH + gap, dpx(200), fieldH);
    y += dpx(42);
    place(dialogs.etStatusLabel, pad, 0, fullW, dpx(16));
    y += dpx(20);
    place(dialogs.etServerUrlLabel, pad, 0, fullW, labelH);
    place(dialogs.etServerUrlEdit, pad, labelH + gap, fullW, fieldH);
    y += dpx(46);
    place(dialogs.etNodesLabel, pad, 0, fullW, labelH);
    place(dialogs.etNodesEdit, pad, labelH + gap, fullW, dpx(58));
    y += dpx(90);
    place(dialogs.etNameLabel, pad, 0, halfW, labelH);
    place(dialogs.etNameEdit, pad, labelH + gap, halfW, fieldH);
    place(dialogs.etSecretLabel, pad + halfW + dpx(12), 0, halfW, labelH);
    place(dialogs.etSecretEdit, pad + halfW + dpx(12), labelH + gap, halfW, fieldH);
    y += dpx(46);
    place(dialogs.etIpv4Label, pad, 0, halfW, labelH);
    place(dialogs.etIpv4Edit, pad, labelH + gap, halfW, fieldH);
    place(dialogs.etSubnetLabel, pad + halfW + dpx(12), 0, halfW, labelH);
    place(dialogs.etSubnetEdit, pad + halfW + dpx(12), labelH + gap, halfW, fieldH);
    y += dpx(46);
    place(dialogs.etHostnameLabel, pad, 0, halfW, labelH);
    place(dialogs.etHostnameEdit, pad, labelH + gap, halfW, fieldH);
    place(dialogs.etMtuLabel, pad + halfW + dpx(12), 0, halfW, labelH);
    place(dialogs.etMtuEdit, pad + halfW + dpx(12), labelH + gap, dpx(80), fieldH);
    y += dpx(46);
    const int btnH = dpx(32), applyW = dpx(110), cancelW = dpx(86);
    const int btnY = std::max(pad, ch - pad - btnH);
    if (dialogs.etApplyBtn && IsWindow(dialogs.etApplyBtn))
        MoveWindow(dialogs.etApplyBtn, cw - pad - applyW, btnY, applyW, btnH, TRUE);
    if (dialogs.etCancelBtn && IsWindow(dialogs.etCancelBtn))
        MoveWindow(dialogs.etCancelBtn, cw - pad - applyW - dpx(8) - cancelW, btnY, cancelW, btnH, TRUE);
    InvalidateRect(w, nullptr, TRUE);
}
} // namespace

void applyEasyTierFromDialog() {
    if (!dialogs.etWindow || dialogs.etApplying)
        return;
    auto doc = tv::MutJsonDoc::object();
    auto root = doc.root();
    const bool serverMode = etServerModeSelected();
    root.set("mode", serverMode ? "configServer" : "manual");
    const std::wstring serverUrl = getText(dialogs.etServerUrlEdit);
    if (!serverUrl.empty())
        root.set("configServerUrl", utf8(serverUrl));  // empty keeps the stored URL (token hidden)
    // The node list travels as one text block; the host normalizes `h:p` to `tcp://h:p`.
    root.set("peers", utf8(getText(dialogs.etNodesEdit)));
    root.set("networkName", utf8(getText(dialogs.etNameEdit)));
    const std::wstring secret = getText(dialogs.etSecretEdit);
    if (!secret.empty())
        root.set("networkSecret", utf8(secret));  // empty keeps the stored sidecar secret
    root.set("virtualIpv4", utf8(getText(dialogs.etIpv4Edit)));
    root.set("subnet", utf8(getText(dialogs.etSubnetEdit)));
    root.set("hostname", utf8(getText(dialogs.etHostnameEdit)));
    const std::wstring mtu = getText(dialogs.etMtuEdit);
    if (!mtu.empty())
        root.set("mtu", int(_wtoi(mtu.c_str())));
    dialogs.etHintError = false;
    dialogs.etHintText.clear();
    if (dialogs.etStatusLabel) SetWindowTextW(dialogs.etStatusLabel, L"");
    if (dialogs.etApplyBtn) EnableWindow(dialogs.etApplyBtn, FALSE);
    sendEasyTierAction(doc.dump());
}

LRESULT CALLBACK etProc(HWND w, UINT msg, WPARAM a, LPARAM b) {
    switch (msg) {
    case WM_CREATE: {
        BOOL dark = theme.darkMode ? TRUE : FALSE;
        DwmSetWindowAttribute(w, 20, &dark, sizeof dark);
        DWORD corner = 2; // DWMWCP_ROUND
        DwmSetWindowAttribute(w, 33, &corner, sizeof corner);
        HINSTANCE inst = GetModuleHandleW(nullptr);
        auto &d = dialogs;
        d.etModeLabel = mkEtLabel(w, EtModeLabel, T(tv::i18n::Key::EasyTierModeLabel), inst);
        d.etModeCombo = CreateWindowExW(WS_EX_CLIENTEDGE, L"COMBOBOX", L"", WS_CHILD | WS_VISIBLE | WS_TABSTOP |
                                                             CBS_DROPDOWNLIST | CBS_HASSTRINGS,
                                        0, 0, 1, 1, w, (HMENU)(INT_PTR)EtModeCombo, inst, nullptr);
        SendMessageW(d.etModeCombo, CB_ADDSTRING, 0, LPARAM(T(tv::i18n::Key::EasyTierModeServer).c_str()));
        SendMessageW(d.etModeCombo, CB_ADDSTRING, 0, LPARAM(T(tv::i18n::Key::EasyTierModeManual).c_str()));
        SendMessageW(d.etModeCombo, CB_SETCURSEL, model.easyTierMode == L"configServer" ? 0 : 1, 0);
        d.etStatusLabel = CreateWindowExW(0, L"STATIC", L"", WS_CHILD | WS_VISIBLE, 0, 0, 1, 1, w, nullptr, inst, nullptr);
        d.etServerUrlLabel = mkEtLabel(w, EtServerUrlLabel, T(tv::i18n::Key::EasyTierServerUrlLabel), inst);
        // The status copy is redacted (the token lives only in the DPAPI sidecar), so an
        // already-stored URL is not echoed back: an empty field keeps what is stored.
        const bool storedUrl = model.easyTierServerUrl.find(L"***") != std::wstring::npos;
        d.etServerUrlEdit = mkEtEdit(w, EtServerUrlEdit, storedUrl ? L"" : model.easyTierServerUrl, inst);
        SendMessageW(d.etServerUrlEdit, EM_SETCUEBANNER, TRUE,
                     LPARAM(storedUrl ? model.easyTierServerUrl.c_str()
                                      : T(tv::i18n::Key::EasyTierServerUrlHint).c_str()));
        d.etNodesLabel = mkEtLabel(w, EtNodesLabel, T(tv::i18n::Key::EasyTierNodesLabel), inst);
        d.etNodesEdit = mkEtEdit(w, EtNodesEdit, model.easyTierNodes, inst, true);
        SendMessageW(d.etNodesEdit, EM_SETCUEBANNER, TRUE, LPARAM(T(tv::i18n::Key::EasyTierNodesHint).c_str()));
        d.etNameLabel = mkEtLabel(w, EtNameLabel, T(tv::i18n::Key::EasyTierNetworkNameLabel), inst);
        d.etNameEdit = mkEtEdit(w, EtNameEdit, model.easyTierNetworkName, inst);
        d.etSecretLabel = mkEtLabel(w, EtSecretLabel, T(tv::i18n::Key::EasyTierNetworkSecretLabel), inst);
        d.etSecretEdit = mkEtEdit(w, EtSecretEdit, L"", inst, false, true);
        SendMessageW(d.etSecretEdit, EM_SETCUEBANNER, TRUE,
                     LPARAM(T(tv::i18n::Key::EasyTierSecretHint).c_str()));
        d.etIpv4Label = mkEtLabel(w, EtIpv4Label, T(tv::i18n::Key::EasyTierAddressLabel), inst);
        // Prefill only a real user override. The effective/auto address is shown as the
        // placeholder, so Apply with an empty field keeps the stable auto assignment.
        d.etIpv4Edit = mkEtEdit(w, EtIpv4Edit,
                                 model.easyTierMode == L"configServer" ? L"" : model.easyTierIpv4Override, inst);
        SendMessageW(d.etIpv4Edit, EM_SETCUEBANNER, TRUE,
                     LPARAM(model.easyTierAutoIpv4.empty()
                                ? T(tv::i18n::Key::EasyTierAddressHint).c_str()
                                : (model.easyTierAutoIpv4 + L" - " + T(tv::i18n::Key::EasyTierAddressHint)).c_str()));
        d.etSubnetLabel = mkEtLabel(w, EtSubnetLabel, T(tv::i18n::Key::EasyTierSubnetLabel), inst);
        d.etSubnetEdit = mkEtEdit(w, EtSubnetEdit, model.easyTierSubnet, inst);
        d.etHostnameLabel = mkEtLabel(w, EtHostnameLabel, T(tv::i18n::Key::EasyTierHostnameLabel), inst);
        d.etHostnameEdit = mkEtEdit(w, EtHostnameEdit, model.easyTierHostname, inst);
        d.etMtuLabel = mkEtLabel(w, EtMtuLabel, T(tv::i18n::Key::EasyTierMtuLabel), inst);
        d.etMtuEdit = mkEtEdit(w, EtMtuEdit, L"", inst);
        d.etCancelBtn = CreateWindowExW(0, L"BUTTON", T(tv::i18n::Key::EasyTierCancelBtn).c_str(),
                                        WS_CHILD | WS_VISIBLE | WS_TABSTOP | BS_OWNERDRAW, 0, 0, 1, 1, w,
                                        (HMENU)(INT_PTR)EtCancelBtn, inst, nullptr);
        d.etApplyBtn = CreateWindowExW(0, L"BUTTON", T(tv::i18n::Key::EasyTierApplyBtn).c_str(),
                                       WS_CHILD | WS_VISIBLE | WS_TABSTOP | BS_OWNERDRAW, 0, 0, 1, 1, w,
                                       (HMENU)(INT_PTR)EtApplyBtn, inst, nullptr);
        SetWindowSubclass(d.etCancelBtn, hoverProc, 1, 0);
        SetWindowSubclass(d.etApplyBtn, hoverProc, 1, 0);
        // A monospace font makes the address / node fields readable at a glance.
        for (HWND h : {d.etServerUrlEdit, d.etNodesEdit, d.etIpv4Edit, d.etSubnetEdit, d.etMtuEdit}) {
            static HFONT mono = CreateFontW(0, 0, 0, 0, FW_NORMAL, FALSE, FALSE, FALSE, DEFAULT_CHARSET,
                                            OUT_DEFAULT_PRECIS, CLIP_DEFAULT_PRECIS, CLEARTYPE_QUALITY,
                                            FIXED_PITCH | FF_MODERN, L"Consolas");
            SendMessageW(h, WM_SETFONT, WPARAM(mono), TRUE);
        }
        etUpdateFieldEnabled();
        layoutEtDialogControls(w, GetDpiForWindow(w));
        return 0;
    }
    case WM_NCHITTEST: {
        LRESULT hit = DefWindowProcW(w, msg, a, b);
        return hit == HTCLIENT ? HTCAPTION : hit;
    }
    case WM_SIZE:
        layoutEtDialogControls(w, GetDpiForWindow(w));
        return 0;
    case WM_DPICHANGED: {
        auto r = reinterpret_cast<const RECT *>(b);
        SetWindowPos(w, nullptr, r->left, r->top, r->right - r->left, r->bottom - r->top, SWP_NOZORDER);
        layoutEtDialogControls(w, HIWORD(a));
        return 0;
    }
    case WM_ERASEBKGND:
        return 1;
    case WM_PAINT:
        paintEasyTierDialog(w);
        return 0;
    case WM_DRAWITEM:
        drawEtButton(*(DRAWITEMSTRUCT *)b);
        return TRUE;
    case WM_CTLCOLORSTATIC: {
        HDC dc = (HDC)a;
        SetTextColor(dc, dialogs.etHintError ? theme.warnOrange : theme.muted);
        SetBkColor(dc, theme.card);
        return (LRESULT)etColorBrush(theme.card);
    }
    case WM_CTLCOLOREDIT: {
        HDC dc = (HDC)a;
        SetTextColor(dc, theme.ink);
        SetBkColor(dc, etFieldColor());
        return (LRESULT)etColorBrush(etFieldColor());
    }
    case WM_CTLCOLORLISTBOX: {
        HDC dc = (HDC)a;
        SetTextColor(dc, theme.ink);
        SetBkColor(dc, etFieldColor());
        return (LRESULT)etColorBrush(etFieldColor());
    }
    case WM_COMMAND: {
        const int id = LOWORD(a), code = HIWORD(a);
        if (id == EtModeCombo && code == CBN_SELCHANGE) {
            etUpdateFieldEnabled();
            return 0;
        }
        if (code == BN_CLICKED && id == EtCancelBtn && !dialogs.etApplying) {
            DestroyWindow(w);
            return 0;
        }
        if (code == BN_CLICKED && id == EtApplyBtn && !dialogs.etApplying) {
            applyEasyTierFromDialog();
            return 0;
        }
        break;
    }
    case WM_CLOSE:
        if (dialogs.etApplying)
            return 0;
        DestroyWindow(w);
        return 0;
    case WM_DESTROY:
        dialogs.etWindow = nullptr;
        dialogs.etModeCombo = dialogs.etServerUrlEdit = dialogs.etNodesEdit = nullptr;
        dialogs.etNameEdit = dialogs.etSecretEdit = dialogs.etIpv4Edit = dialogs.etSubnetEdit = nullptr;
        dialogs.etHostnameEdit = dialogs.etMtuEdit = dialogs.etApplyBtn = dialogs.etCancelBtn = nullptr;
        dialogs.etStatusLabel = dialogs.etModeLabel = dialogs.etServerUrlLabel = dialogs.etNodesLabel = nullptr;
        dialogs.etNameLabel = dialogs.etSecretLabel = dialogs.etIpv4Label = dialogs.etSubnetLabel = nullptr;
        dialogs.etHostnameLabel = dialogs.etMtuLabel = nullptr;
        dialogs.etApplying = false;
        dialogs.etHintText.clear();
        dialogs.etHintError = false;
        return 0;
    }
    return DefWindowProcW(w, msg, a, b);
}

void openEasyTierSettings() {
    if (dialogs.etWindow) {
        SetForegroundWindow(dialogs.etWindow);
        return;
    }
    RECT r{};
    GetWindowRect(mainWindow, &r);
    MONITORINFO mi{sizeof mi};
    GetMonitorInfoW(MonitorFromWindow(mainWindow, MONITOR_DEFAULTTONEAREST), &mi);
    const int w = std::min<int>(px(440), mi.rcWork.right - mi.rcWork.left);
    const int h = std::min<int>(px(490), mi.rcWork.bottom - mi.rcWork.top);
    const int x = std::clamp<int>((r.left + r.right - w) / 2, mi.rcWork.left, mi.rcWork.right - w);
    const int y = std::clamp<int>((r.top + r.bottom - h) / 2, mi.rcWork.top, mi.rcWork.bottom - h);
    dialogs.etApplying = false;
    dialogs.etWindow = CreateWindowExW(WS_EX_TOOLWINDOW, etClass, L"", WS_POPUP | WS_VISIBLE | WS_CLIPCHILDREN,
                                       x, y, w, h, mainWindow, nullptr, GetModuleHandleW(nullptr), nullptr);
}

} // namespace panel_ui
