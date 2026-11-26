#include "settings_window.h"
#include "desktop_host.h"
#include "localization.h"
#include "resource.h"
#include <commctrl.h>
#include <commdlg.h>
#include <dwmapi.h>
#include <shellapi.h>
#include <algorithm>
#include <cstring>
#include <memory>
#include <cwchar>
#include <sstream>

namespace fs = std::filesystem;

namespace leapaper {

enum ControlIds : int {
    ID_BTN_IMPORT = 1001,
    ID_BTN_PAUSE,
    ID_BTN_OPENDIR,
    ID_LIST_LIB,
    ID_CHK_MUTE,
    ID_TRK_VOL,
    ID_CHK_TB_ENABLE,
    ID_CMB_TB_DESKTOP,
    ID_CHK_TB_DYN_MAX,
    ID_CMB_TB_MAX,
    ID_CHK_TB_DYN_START,
    ID_CMB_TB_START,
    ID_CHK_TB_HIDE_LINE,
    ID_CMB_TB_ICON_STYLE,
    ID_CHK_FULL,
    ID_CHK_MAX,
    ID_CHK_BAT,
    ID_BTN_CHECK_CODEC,
    ID_BTN_INSTALL_CODEC,
    ID_CHK_AUTOSTART,
    ID_CMB_LANG
};

static const wchar_t* kSettingsClass = L"LeapaperSettingsWindowClass";

static void PopulateStyleCombo(HWND combo, const std::wstring& lang, int selected) {
    SendMessageW(combo, CB_RESETCONTENT, 0, 0);
    SendMessageW(combo, CB_ADDSTRING, 0, (LPARAM)Tr("TbStyleNormal", lang));
    SendMessageW(combo, CB_ADDSTRING, 0, (LPARAM)Tr("TbStyleClear", lang));
    SendMessageW(combo, CB_ADDSTRING, 0, (LPARAM)Tr("TbStyleBlur", lang));
    SendMessageW(combo, CB_ADDSTRING, 0, (LPARAM)Tr("TbStyleAcrylic", lang));
    SendMessageW(combo, CB_SETCURSEL, std::clamp(selected, 0, 3), 0);
}

static void PopulateIconStyleCombo(HWND combo, const std::wstring& lang, int selected) {
    SendMessageW(combo, CB_RESETCONTENT, 0, 0);
    SendMessageW(combo, CB_ADDSTRING, 0, (LPARAM)Tr("TbIconAuto", lang));
    SendMessageW(combo, CB_ADDSTRING, 0, (LPARAM)Tr("TbIconLight", lang));
    SendMessageW(combo, CB_ADDSTRING, 0, (LPARAM)Tr("TbIconDark", lang));
    SendMessageW(combo, CB_SETCURSEL, std::clamp(selected, 0, 2), 0);
}

SettingsWindow::SettingsWindow(HINSTANCE hInst, IAppController* app)
    : _hInst(hInst), _app(app) {}

SettingsWindow::~SettingsWindow() {
    if (_hwnd && IsWindow(_hwnd)) {
        SetWindowLongPtrW(_hwnd, GWLP_USERDATA, 0);
        DestroyWindow(_hwnd);
        _hwnd = nullptr;
        ResetChildHandles();
    }
    ReleaseGdiObjects();
}

void SettingsWindow::ReleaseGdiObjects() {
    if (_fontRegular)   { DeleteObject(_fontRegular);   _fontRegular = nullptr; }
    if (_fontBold)      { DeleteObject(_fontBold);      _fontBold = nullptr; }
    if (_fontSmall)     { DeleteObject(_fontSmall);     _fontSmall = nullptr; }
    if (_bgBrush)       { DeleteObject(_bgBrush);       _bgBrush = nullptr; }
    if (_cardBgBrush)   { DeleteObject(_cardBgBrush);   _cardBgBrush = nullptr; }
    if (_listBgBrush)   { DeleteObject(_listBgBrush);   _listBgBrush = nullptr; }
    if (_cardBorderPen) { DeleteObject(_cardBorderPen); _cardBorderPen = nullptr; }
}

void SettingsWindow::RebuildThemeBrushes() {
    if (_bgBrush)       { DeleteObject(_bgBrush);       _bgBrush = nullptr; }
    if (_cardBgBrush)   { DeleteObject(_cardBgBrush);   _cardBgBrush = nullptr; }
    if (_listBgBrush)   { DeleteObject(_listBgBrush);   _listBgBrush = nullptr; }
    if (_cardBorderPen) { DeleteObject(_cardBorderPen); _cardBorderPen = nullptr; }
    _bgBrush       = CreateSolidBrush(_isDark ? RGB(22, 25, 32) : RGB(242, 244, 248));
    _cardBgBrush   = CreateSolidBrush(_isDark ? RGB(32, 36, 45) : RGB(255, 255, 255));
    _listBgBrush   = CreateSolidBrush(_isDark ? RGB(26, 30, 38) : RGB(250, 251, 253));
    _cardBorderPen = CreatePen(PS_SOLID, 1, _isDark ? RGB(50, 56, 68) : RGB(222, 227, 236));
}

void SettingsWindow::RecreateFonts() {
    HFONT newReg   = CreateFontW(-S(14), 0, 0, 0, FW_NORMAL,   FALSE, FALSE, FALSE, DEFAULT_CHARSET, 0, 0, CLEARTYPE_QUALITY, 0, L"Microsoft YaHei UI");
    HFONT newBold  = CreateFontW(-S(14), 0, 0, 0, FW_SEMIBOLD, FALSE, FALSE, FALSE, DEFAULT_CHARSET, 0, 0, CLEARTYPE_QUALITY, 0, L"Microsoft YaHei UI");
    HFONT newSmall = CreateFontW(-S(13), 0, 0, 0, FW_NORMAL,   FALSE, FALSE, FALSE, DEFAULT_CHARSET, 0, 0, CLEARTYPE_QUALITY, 0, L"Microsoft YaHei UI");

    auto setFont = [](HWND h, HFONT f) { if (h) SendMessageW(h, WM_SETFONT, (WPARAM)f, TRUE); };
    setFont(_lblStatus, newSmall);
    setFont(_lblLang, newSmall);
    setFont(_cmbLang, newSmall);
    setFont(_lblSecWp, newBold);
    setFont(_lblCurWp, newSmall);
    setFont(_btnImport, newBold);
    setFont(_btnPause, newReg);
    setFont(_btnOpenDir, newReg);
    setFont(_lblLib, newSmall);
    setFont(_listLib, newReg);
    setFont(_lblSecTaskbar, newBold);
    setFont(_chkTbEnable, newReg);
    setFont(_chkTbHideLine, newReg);
    setFont(_lblTbDesktop, newReg);
    setFont(_cmbTbDesktop, newReg);
    setFont(_chkTbDynMax, newReg);
    setFont(_cmbTbMax, newReg);
    setFont(_chkTbDynStart, newReg);
    setFont(_cmbTbStart, newReg);
    setFont(_lblTbIconStyle, newReg);
    setFont(_cmbTbIconStyle, newReg);
    setFont(_lblSecAudioPerf, newBold);
    setFont(_chkMute, newReg);
    setFont(_lblVol, newReg);
    setFont(_lblVolVal, newReg);
    setFont(_chkFull, newReg);
    setFont(_chkMax, newReg);
    setFont(_chkBat, newReg);
    setFont(_lblSecCodec, newBold);
    setFont(_btnCheckCodec, newReg);
    setFont(_btnInstallCodec, newBold);
    setFont(_lblCodecStatus, newSmall);
    setFont(_lblSecGeneral, newBold);
    setFont(_chkAutoStart, newReg);

    if (_cmbLang) {
        SendMessageW(_cmbLang, CB_SETITEMHEIGHT, static_cast<WPARAM>(-1), S(20));
        SendMessageW(_cmbLang, CB_SETITEMHEIGHT, 0, S(22));
    }
    for (HWND c : { _cmbTbDesktop, _cmbTbMax, _cmbTbStart, _cmbTbIconStyle }) {
        if (c) {
            SendMessageW(c, CB_SETITEMHEIGHT, static_cast<WPARAM>(-1), S(20));
            SendMessageW(c, CB_SETITEMHEIGHT, 0, S(24));
        }
    }

    if (_fontRegular) DeleteObject(_fontRegular);
    if (_fontBold)    DeleteObject(_fontBold);
    if (_fontSmall)   DeleteObject(_fontSmall);
    _fontRegular = newReg;
    _fontBold    = newBold;
    _fontSmall   = newSmall;
}

void SettingsWindow::LayoutAllControls() {
    if (!_hwnd || !_cmbTbDesktop || !_cmbTbMax || !_cmbTbStart || !_cmbTbIconStyle) return;
    const auto& lang = _app->Settings().language;

    HDC measureDc = GetDC(_hwnd);
    auto measureTextWidth = [&](HFONT font, const wchar_t* text) -> int {
        if (!measureDc || !text || !*text) return 0;
        HGDIOBJ oldFont = font ? SelectObject(measureDc, font) : nullptr;
        SIZE sz{};
        GetTextExtentPoint32W(measureDc, text, static_cast<int>(wcslen(text)), &sz);
        if (oldFont) SelectObject(measureDc, oldFont);
        return sz.cx;
    };
    auto measureLabelTight = [&](HFONT font, const wchar_t* text) -> int {
        if (!text || !*text) return 0;
        int w = measureTextWidth(font, text);
        const size_t len = wcslen(text);
        // Trim built-in right half-em blank space of full-width Chinese colon L'：'
        if (len > 0 && text[len - 1] == L'：') {
            w = std::max(0, w - S(5));
        }
        return w;
    };
    auto fitComboWidth = [&](HWND combo, HFONT font, std::initializer_list<const char*> keys) -> int {
        int maxTxt = 0;
        for (const char* k : keys) {
            maxTxt = std::max(maxTxt, measureTextWidth(font, Tr(k, lang)));
        }
        if (combo) {
            SendMessageW(combo, CB_SETDROPPEDWIDTH, maxTxt + S(22), 0);
        }
        int curTxt = 0;
        if (combo) {
            LRESULT sel = SendMessageW(combo, CB_GETCURSEL, 0, 0);
            if (sel != CB_ERR) {
                LRESULT len = SendMessageW(combo, CB_GETLBTEXTLEN, static_cast<WPARAM>(sel), 0);
                if (len > 0 && len < 128) {
                    std::wstring buf(static_cast<size_t>(len) + 1, L'\0');
                    if (SendMessageW(combo, CB_GETLBTEXT, static_cast<WPARAM>(sel), reinterpret_cast<LPARAM>(buf.data())) != CB_ERR) {
                        curTxt = measureTextWidth(font, buf.c_str());
                    }
                }
            }
        }
        if (curTxt <= 0) curTxt = maxTxt;
        return std::max(S(42), curTxt + S(20));
    };

    const int margin  = S(10);
    const int padX    = S(12);
    const int x       = margin + padX;
    const int gap     = S(2);
    const int btnPad  = S(24);
    const int btnGap  = S(8);
    const int chkBoxW = S(17);

    // Pre-measure Card 1 (Taskbar & Transparency) & other rows so card width fits tightly without trailing whitespace
    const auto styleKeys = { "TbStyleNormal", "TbStyleClear", "TbStyleBlur", "TbStyleAcrylic" };
    const auto iconKeys  = { "TbIconAuto", "TbIconLight", "TbIconDark" };
    const auto langKeys  = { "LangSystem", "LangZh", "LangEn" };

    const int wCmbDesk  = fitComboWidth(_cmbTbDesktop,   _fontRegular, styleKeys);
    const int wCmbMax   = fitComboWidth(_cmbTbMax,       _fontRegular, styleKeys);
    const int wCmbStart = fitComboWidth(_cmbTbStart,     _fontRegular, styleKeys);
    const int wCmbIcon  = fitComboWidth(_cmbTbIconStyle, _fontRegular, iconKeys);
    const int langComboW = fitComboWidth(_cmbLang,       _fontSmall,   langKeys);

    const int wEnable   = chkBoxW + measureTextWidth(_fontRegular, Tr("OptTbEnable",   lang)) + S(2);
    const int wHideLine = chkBoxW + measureTextWidth(_fontRegular, Tr("OptTbHideLine", lang)) + S(2);
    const int wIconLbl  = measureLabelTight(_fontRegular, Tr("TbIconStyleLabel", lang));
    const int wDesk     = measureLabelTight(_fontRegular, Tr("TbDesktopLabel",   lang));
    const int wMax      = chkBoxW + measureLabelTight(_fontRegular, Tr("TbMaxLabel", lang));
    const int wStart    = chkBoxW + measureLabelTight(_fontRegular, Tr("OptTbStart", lang));

    const int tbCol1W = std::max(wEnable,   wDesk    + gap + wCmbDesk);
    const int tbCol2W = std::max(wHideLine, wMax     + gap + wCmbMax);
    const int tbCol3W = std::max(wIconLbl + gap + wCmbIcon, wStart + gap + wCmbStart);
    const int tbMinGap = S(12);
    const int tbNaturalW = tbCol1W + tbCol2W + tbCol3W + tbMinGap * 2;

    const int wImport  = std::max(S(144), measureTextWidth(_fontBold,    Tr("BtnImport",  lang)) + btnPad);
    const int wPause   = std::max(S(96),  measureTextWidth(_fontRegular, Tr("BtnPause",   lang)) + btnPad);
    const int wOpenDir = std::max(S(88),  measureTextWidth(_fontRegular, Tr("BtnOpenDir", lang)) + btnPad);
    const int wBtnRow0 = wImport + wPause + wOpenDir + btnGap * 2;

    const int wFullRow2   = chkBoxW + measureTextWidth(_fontRegular, Tr("OptFullscreen", lang)) + S(4);
    const int wMaxBatRow2 = (chkBoxW + measureTextWidth(_fontRegular, Tr("OptMaximized", lang)) + S(4)) + S(12) +
                            (chkBoxW + measureTextWidth(_fontRegular, Tr("OptBattery",   lang)) + S(4));

    const int cw    = std::max({ tbNaturalW, wBtnRow0, wFullRow2, wMaxBatRow2 });
    const int cardW = cw + padX * 2;

    HDWP hdwp = BeginDeferWindowPos(38);
    auto place = [&](HWND ctrl, int cx, int cy, int w, int h) {
        if (!ctrl) return;
        if (hdwp) {
            hdwp = DeferWindowPos(hdwp, ctrl, nullptr, cx, cy, w, h, SWP_NOZORDER | SWP_NOACTIVATE | SWP_NOREDRAW);
        } else {
            MoveWindow(ctrl, cx, cy, w, h, FALSE);
        }
    };

    // Top bar
    int y = S(10);
    const int langGap    = S(2);
    const int langLblW   = measureLabelTight(_fontSmall, Tr("LangLabel", lang));
    const int langComboX = margin + cardW - langComboW;
    const int langLblX   = langComboX - langGap - langLblW;
    const int statusX    = margin + S(2);
    const int statusW    = std::max(S(120), langLblX - statusX - S(8));
    place(_lblStatus, statusX,    y + S(4), statusW,    S(18));
    place(_lblLang,   langLblX,   y + S(4), langLblW,   S(18));
    place(_cmbLang,   langComboX, y,        langComboW, S(120));

    // Card 0: Wallpaper & Local Library
    int c0Top = S(40);
    y = c0Top + S(11);
    place(_lblSecWp, x, y, cw, S(20));
    y += S(23);
    place(_lblCurWp, x, y, cw, S(18));
    y += S(21);
    place(_btnImport,  x,                                 y, wImport,  S(28));
    place(_btnPause,   x + wImport + btnGap,              y, wPause,   S(28));
    place(_btnOpenDir, x + wImport + wPause + btnGap * 2, y, wOpenDir, S(28));
    y += S(33);
    place(_lblLib, x, y, cw, S(18));
    y += S(19);
    place(_listLib, x, y, cw, S(72));
    int c0Bot = y + S(82);
    _cardRects[0] = { margin, c0Top, margin + cardW, c0Bot };

    // Card 1: Taskbar & Transparency (snug per-selection combo boxes + tight 3-column grid, zero trailing gap)
    int c1Top = c0Bot + S(9);
    y = c1Top + S(11);
    place(_lblSecTaskbar, x, y, cw, S(20));
    y += S(24);

    const int tbColGap = std::max(tbMinGap, (cw - tbCol1W - tbCol2W - tbCol3W) / 2);
    const int col1X = x;
    const int col2X = col1X + tbCol1W + tbColGap;
    const int rightEdge = x + cw;
    const int iconCmbX  = rightEdge - wCmbIcon;
    const int iconLblX  = iconCmbX - gap - wIconLbl;
    const int startCmbX = rightEdge - wCmbStart;
    const int startChkX = startCmbX - gap - wStart;

    // Row 1: [x] Enable transparency | [x] Hide border line | Taskbar Icons: [Combo]
    place(_chkTbEnable,    col1X,    y + S(2), wEnable,   S(22));
    place(_chkTbHideLine,  col2X,    y + S(2), wHideLine, S(22));
    place(_lblTbIconStyle, iconLblX, y + S(4), wIconLbl,  S(20));
    place(_cmbTbIconStyle, iconCmbX, y,        wCmbIcon,  S(120));
    y += S(28);

    // Row 2: Desktop: [Combo] | [x] Maximized: [Combo] | [x] Start menu: [Combo]
    place(_lblTbDesktop,  col1X,               y + S(4), wDesk,     S(20));
    place(_cmbTbDesktop,  col1X + wDesk + gap, y,        wCmbDesk,  S(140));
    place(_chkTbDynMax,   col2X,               y + S(2), wMax,      S(22));
    place(_cmbTbMax,      col2X + wMax + gap,  y,        wCmbMax,   S(140));
    place(_chkTbDynStart, startChkX,           y + S(2), wStart,    S(22));
    place(_cmbTbStart,    startCmbX,           y,        wCmbStart, S(140));

    int c1Bot = y + S(29);
    _cardRects[1] = { margin, c1Top, margin + cardW, c1Bot };

    // Card 2: Audio & Power Guard
    int c2Top = c1Bot + S(9);
    y = c2Top + S(11);
    place(_lblSecAudioPerf, x, y, cw, S(20));
    y += S(23);
    const int wMute   = chkBoxW + measureTextWidth(_fontRegular, Tr("OptMute",  lang)) + S(6);
    const int wVolLbl = measureLabelTight(_fontRegular, Tr("VolLabel", lang)) + S(2);
    const int wVolVal = S(40);
    const int volLblX = x + wMute + S(12);
    const int trkX    = volLblX + wVolLbl + S(4);
    const int volValX = x + cw - wVolVal;
    const int trkW    = std::max(S(110), volValX - trkX - S(4));
    place(_chkMute,   x,       y + S(2), wMute,   S(22));
    place(_lblVol,    volLblX, y + S(4), wVolLbl, S(20));
    place(_trkVol,    trkX,    y,        trkW,    S(26));
    place(_lblVolVal, volValX, y + S(4), wVolVal, S(20));
    y += S(27);
    place(_chkFull, x, y, cw, S(22));
    y += S(23);
    const int wMaxChk = chkBoxW + measureTextWidth(_fontRegular, Tr("OptMaximized", lang)) + S(6);
    const int wBatChk = chkBoxW + measureTextWidth(_fontRegular, Tr("OptBattery",   lang)) + S(6);
    place(_chkMax, x,                    y, wMaxChk, S(22));
    place(_chkBat, x + wMaxChk + S(16),  y, wBatChk, S(22));
    int c2Bot = y + S(29);
    _cardRects[2] = { margin, c2Top, margin + cardW, c2Bot };

    // Card 3: Video Codecs
    int c3Top = c2Bot + S(9);
    y = c3Top + S(11);
    place(_lblSecCodec, x, y, cw, S(20));
    y += S(23);
    const int wCheck   = std::max(S(140), measureTextWidth(_fontRegular, Tr("BtnCheckCodec",   lang)) + btnPad);
    const int wInstall = std::max(S(148), measureTextWidth(_fontBold,    Tr("BtnInstallCodec", lang)) + btnPad);
    place(_btnCheckCodec,   x,                  y, wCheck,   S(28));
    place(_btnInstallCodec, x + wCheck + S(10), y, wInstall, S(28));
    y += S(31);
    place(_lblCodecStatus, x, y, cw, S(20));
    int c3Bot = y + S(26);
    _cardRects[3] = { margin, c3Top, margin + cardW, c3Bot };

    // Card 4: General (AutoStart)
    int c4Top = c3Bot + S(9);
    y = c4Top + S(11);
    place(_lblSecGeneral, x, y, cw, S(20));
    y += S(23);
    const int wAutoStart = chkBoxW + measureTextWidth(_fontRegular, Tr("OptAutoStart", lang)) + S(6);
    place(_chkAutoStart, x, y, wAutoStart, S(22));
    int c4Bot = y + S(29);
    _cardRects[4] = { margin, c4Top, margin + cardW, c4Bot };

    if (measureDc) ReleaseDC(_hwnd, measureDc);
    if (hdwp) EndDeferWindowPos(hdwp);

    // Fit window size cleanly to cards while clamping to active monitor workArea for small/high-DPI screens (P1-5)
    DWORD winStyle = static_cast<DWORD>(GetWindowLongPtrW(_hwnd, GWL_STYLE));
    RECT fitRc{ 0, 0, margin * 2 + cardW, c4Bot + S(10) };
    AdjustWindowRectExForDpi(&fitRc, winStyle, FALSE, 0, _dpi);
    int fitW = fitRc.right - fitRc.left;
    int fitH = fitRc.bottom - fitRc.top;
    if (HMONITOR mon = MonitorFromWindow(_hwnd, MONITOR_DEFAULTTONEAREST)) {
        MONITORINFO mi{ sizeof(mi) };
        if (GetMonitorInfoW(mon, &mi)) {
            fitW = std::min<int>(fitW, mi.rcWork.right - mi.rcWork.left - 24);
            fitH = std::min<int>(fitH, mi.rcWork.bottom - mi.rcWork.top - 24);
        }
    }
    SetWindowPos(_hwnd, nullptr, 0, 0, fitW, fitH, SWP_NOMOVE | SWP_NOZORDER | SWP_NOACTIVATE);

    if (IsWindowVisible(_hwnd)) {
        RedrawWindow(_hwnd, nullptr, nullptr, RDW_INVALIDATE | RDW_UPDATENOW | RDW_ALLCHILDREN);
    }
}

void SettingsWindow::ShowOrActivate() {
    if (_hwnd && IsWindow(_hwnd)) {
        ShowWindow(_hwnd, SW_RESTORE);
        HWND fgTarget = GetLastActivePopup(_hwnd);
        SetForegroundWindow((fgTarget && IsWindow(fgTarget)) ? fgTarget : _hwnd);
        if (!_inModalDialog) {
            SyncFromController(true);
        }
        return;
    }

    POINT curPt{};
    GetCursorPos(&curPt);
    HMONITOR targetMon = MonitorFromPoint(curPt, MONITOR_DEFAULTTOPRIMARY);
    RECT workArea{};
    MONITORINFO mi{ sizeof(mi) };
    if (targetMon && GetMonitorInfoW(targetMon, &mi)) {
        workArea = mi.rcWork;
    } else {
        SystemParametersInfoW(SPI_GETWORKAREA, 0, &workArea, 0);
    }

    _dpi = GetDpiForSystem();
    if (targetMon) {
        using PFN_GetDpiForMonitor = HRESULT(WINAPI*)(HMONITOR, int, UINT*, UINT*);
        static const PFN_GetDpiForMonitor s_getDpiForMonitor = []() -> PFN_GetDpiForMonitor {
            HMODULE shcore = LoadLibraryExW(L"Shcore.dll", nullptr, LOAD_LIBRARY_SEARCH_SYSTEM32);
            return shcore ? reinterpret_cast<PFN_GetDpiForMonitor>(GetProcAddress(shcore, "GetDpiForMonitor")) : nullptr;
        }();
        if (s_getDpiForMonitor) {
            UINT dpiX = 0, dpiY = 0;
            if (SUCCEEDED(s_getDpiForMonitor(targetMon, 0 /* MDT_EFFECTIVE_DPI */, &dpiX, &dpiY)) && dpiX >= 96) {
                _dpi = dpiX;
            }
        }
    }
    if (_dpi < 96) _dpi = 96;
    _isDark = IsWindowsDarkTheme();
    ReleaseGdiObjects();
    RebuildThemeBrushes();

    static bool classRegistered = false;
    if (!classRegistered) {
        WNDCLASSEXW wc{};
        wc.cbSize = sizeof(wc);
        wc.lpfnWndProc = WndProc;
        wc.hInstance = _hInst;
        wc.hIcon = LoadIconW(_hInst, MAKEINTRESOURCEW(IDI_APP_ICON));
        wc.hCursor = LoadCursorW(nullptr, IDC_ARROW);
        wc.lpszClassName = kSettingsClass;
        if (RegisterClassExW(&wc)) classRegistered = true;
    }

    DWORD style = WS_OVERLAPPED | WS_CAPTION | WS_SYSMENU | WS_MINIMIZEBOX;
    RECT rc{ 0, 0, S(500), S(644) };
    AdjustWindowRectExForDpi(&rc, style, FALSE, 0, _dpi);

    int w = std::min<int>(rc.right - rc.left, workArea.right - workArea.left - 24);
    int h = std::min<int>(rc.bottom - rc.top, workArea.bottom - workArea.top - 24);
    int sx = workArea.left + ((workArea.right - workArea.left) - w) / 2;
    int sy = workArea.top + ((workArea.bottom - workArea.top) - h) / 2;

    _hwnd = CreateWindowExW(
        0, kSettingsClass, Tr("SettingsTitle", _app->Settings().language),
        style, sx, sy, w, h, nullptr, nullptr, _hInst, this);
    if (!_hwnd) {
        ReleaseGdiObjects();
        return;
    }

    int dark = _isDark ? 1 : 0;
    DwmSetWindowAttribute(_hwnd, 20, &dark, sizeof(dark));
    int corner = 2;
    DwmSetWindowAttribute(_hwnd, 33, &corner, sizeof(corner));

    ShowWindow(_hwnd, SW_SHOW);
    UpdateWindow(_hwnd);
}

void SettingsWindow::CreateControls() {
    _dpi = GetDpiForWindow(_hwnd);
    if (_dpi < 96) _dpi = 96;
    _appliedLang.clear();

    constexpr DWORD kComboStyle = WS_CHILD | WS_VISIBLE | CBS_DROPDOWNLIST | CBS_OWNERDRAWFIXED | CBS_HASSTRINGS;

    _lblStatus = CreateWindowW(L"STATIC",   L"", WS_CHILD | WS_VISIBLE, 0, 0, 10, 10, _hwnd, nullptr, _hInst, nullptr);
    _lblLang   = CreateWindowW(L"STATIC",   L"", WS_CHILD | WS_VISIBLE | SS_RIGHT, 0, 0, 10, 10, _hwnd, nullptr, _hInst, nullptr);
    _cmbLang   = CreateWindowW(L"COMBOBOX", L"", kComboStyle, 0, 0, 10, 10, _hwnd, (HMENU)ID_CMB_LANG, _hInst, nullptr);

    _lblSecWp   = CreateWindowW(L"STATIC", L"", WS_CHILD | WS_VISIBLE, 0, 0, 10, 10, _hwnd, nullptr, _hInst, nullptr);
    _lblCurWp   = CreateWindowW(L"STATIC", L"", WS_CHILD | WS_VISIBLE | SS_PATHELLIPSIS, 0, 0, 10, 10, _hwnd, nullptr, _hInst, nullptr);
    _btnImport  = CreateWindowW(L"BUTTON", L"", WS_CHILD | WS_VISIBLE | BS_DEFPUSHBUTTON, 0, 0, 10, 10, _hwnd, (HMENU)ID_BTN_IMPORT, _hInst, nullptr);
    _btnPause   = CreateWindowW(L"BUTTON", L"", WS_CHILD | WS_VISIBLE | BS_PUSHBUTTON, 0, 0, 10, 10, _hwnd, (HMENU)ID_BTN_PAUSE, _hInst, nullptr);
    _btnOpenDir = CreateWindowW(L"BUTTON", L"", WS_CHILD | WS_VISIBLE | BS_PUSHBUTTON, 0, 0, 10, 10, _hwnd, (HMENU)ID_BTN_OPENDIR, _hInst, nullptr);
    _lblLib     = CreateWindowW(L"STATIC", L"", WS_CHILD | WS_VISIBLE, 0, 0, 10, 10, _hwnd, nullptr, _hInst, nullptr);
    _listLib    = CreateWindowExW(WS_EX_CLIENTEDGE, L"LISTBOX", L"", WS_CHILD | WS_VISIBLE | WS_VSCROLL | LBS_NOTIFY, 0, 0, 10, 10, _hwnd, (HMENU)ID_LIST_LIB, _hInst, nullptr);

    _lblSecTaskbar = CreateWindowW(L"STATIC",   L"", WS_CHILD | WS_VISIBLE, 0, 0, 10, 10, _hwnd, nullptr, _hInst, nullptr);
    _chkTbEnable   = CreateWindowW(L"BUTTON",   L"", WS_CHILD | WS_VISIBLE | BS_AUTOCHECKBOX, 0, 0, 10, 10, _hwnd, (HMENU)ID_CHK_TB_ENABLE, _hInst, nullptr);
    _chkTbHideLine = CreateWindowW(L"BUTTON",   L"", WS_CHILD | WS_VISIBLE | BS_AUTOCHECKBOX, 0, 0, 10, 10, _hwnd, (HMENU)ID_CHK_TB_HIDE_LINE, _hInst, nullptr);
    _chkTbDynMax   = CreateWindowW(L"BUTTON",   L"", WS_CHILD | WS_VISIBLE | BS_AUTOCHECKBOX, 0, 0, 10, 10, _hwnd, (HMENU)ID_CHK_TB_DYN_MAX, _hInst, nullptr);
    _cmbTbMax      = CreateWindowW(L"COMBOBOX", L"", kComboStyle, 0, 0, 10, 10, _hwnd, (HMENU)ID_CMB_TB_MAX, _hInst, nullptr);
    _lblTbDesktop  = CreateWindowW(L"STATIC",   L"", WS_CHILD | WS_VISIBLE, 0, 0, 10, 10, _hwnd, nullptr, _hInst, nullptr);
    _cmbTbDesktop  = CreateWindowW(L"COMBOBOX", L"", kComboStyle, 0, 0, 10, 10, _hwnd, (HMENU)ID_CMB_TB_DESKTOP, _hInst, nullptr);
    _chkTbDynStart  = CreateWindowW(L"BUTTON",   L"", WS_CHILD | WS_VISIBLE | BS_AUTOCHECKBOX, 0, 0, 10, 10, _hwnd, (HMENU)ID_CHK_TB_DYN_START, _hInst, nullptr);
    _cmbTbStart     = CreateWindowW(L"COMBOBOX", L"", kComboStyle, 0, 0, 10, 10, _hwnd, (HMENU)ID_CMB_TB_START, _hInst, nullptr);
    _lblTbIconStyle = CreateWindowW(L"STATIC",   L"", WS_CHILD | WS_VISIBLE, 0, 0, 10, 10, _hwnd, nullptr, _hInst, nullptr);
    _cmbTbIconStyle = CreateWindowW(L"COMBOBOX", L"", kComboStyle, 0, 0, 10, 10, _hwnd, (HMENU)ID_CMB_TB_ICON_STYLE, _hInst, nullptr);

    _lblSecAudioPerf = CreateWindowW(L"STATIC", L"", WS_CHILD | WS_VISIBLE, 0, 0, 10, 10, _hwnd, nullptr, _hInst, nullptr);
    _chkMute   = CreateWindowW(L"BUTTON", L"", WS_CHILD | WS_VISIBLE | BS_AUTOCHECKBOX, 0, 0, 10, 10, _hwnd, (HMENU)ID_CHK_MUTE, _hInst, nullptr);
    _lblVol    = CreateWindowW(L"STATIC", L"", WS_CHILD | WS_VISIBLE, 0, 0, 10, 10, _hwnd, nullptr, _hInst, nullptr);
    _trkVol    = CreateWindowW(TRACKBAR_CLASSW, L"", WS_CHILD | WS_VISIBLE | TBS_HORZ | TBS_NOTICKS, 0, 0, 10, 10, _hwnd, (HMENU)ID_TRK_VOL, _hInst, nullptr);
    SendMessageW(_trkVol, TBM_SETRANGE, TRUE, MAKELPARAM(0, 100));
    _lblVolVal = CreateWindowW(L"STATIC", L"35%", WS_CHILD | WS_VISIBLE | SS_RIGHT, 0, 0, 10, 10, _hwnd, nullptr, _hInst, nullptr);
    _chkFull   = CreateWindowW(L"BUTTON", L"", WS_CHILD | WS_VISIBLE | BS_AUTOCHECKBOX, 0, 0, 10, 10, _hwnd, (HMENU)ID_CHK_FULL, _hInst, nullptr);
    _chkMax    = CreateWindowW(L"BUTTON", L"", WS_CHILD | WS_VISIBLE | BS_AUTOCHECKBOX, 0, 0, 10, 10, _hwnd, (HMENU)ID_CHK_MAX, _hInst, nullptr);
    _chkBat    = CreateWindowW(L"BUTTON", L"", WS_CHILD | WS_VISIBLE | BS_AUTOCHECKBOX, 0, 0, 10, 10, _hwnd, (HMENU)ID_CHK_BAT, _hInst, nullptr);

    _lblSecCodec     = CreateWindowW(L"STATIC", L"", WS_CHILD | WS_VISIBLE, 0, 0, 10, 10, _hwnd, nullptr, _hInst, nullptr);
    _btnCheckCodec   = CreateWindowW(L"BUTTON", L"", WS_CHILD | WS_VISIBLE | BS_PUSHBUTTON, 0, 0, 10, 10, _hwnd, (HMENU)ID_BTN_CHECK_CODEC, _hInst, nullptr);
    _btnInstallCodec = CreateWindowW(L"BUTTON", L"", WS_CHILD | WS_VISIBLE | BS_PUSHBUTTON, 0, 0, 10, 10, _hwnd, (HMENU)ID_BTN_INSTALL_CODEC, _hInst, nullptr);
    EnableWindow(_btnInstallCodec, FALSE);
    _lblCodecStatus  = CreateWindowW(L"STATIC", L"", WS_CHILD | WS_VISIBLE, 0, 0, 10, 10, _hwnd, nullptr, _hInst, nullptr);

    _lblSecGeneral = CreateWindowW(L"STATIC", L"", WS_CHILD | WS_VISIBLE, 0, 0, 10, 10, _hwnd, nullptr, _hInst, nullptr);
    _chkAutoStart  = CreateWindowW(L"BUTTON", L"", WS_CHILD | WS_VISIBLE | BS_AUTOCHECKBOX, 0, 0, 10, 10, _hwnd, (HMENU)ID_CHK_AUTOSTART, _hInst, nullptr);

    RecreateFonts();
    SyncFromController(true);
}

void SettingsWindow::PaintCards(HDC hdc) {
    RECT client{};
    GetClientRect(_hwnd, &client);
    FillRect(hdc, &client, _bgBrush);

    HGDIOBJ oldPen = SelectObject(hdc, _cardBorderPen);
    HGDIOBJ oldBrush = SelectObject(hdc, _cardBgBrush);
    const int rad = S(10);
    for (const RECT& r : _cardRects) {
        RoundRect(hdc, r.left, r.top, r.right, r.bottom, rad, rad);
    }
    SelectObject(hdc, oldBrush);
    SelectObject(hdc, oldPen);
}

void SettingsWindow::UpdateTaskbarControlStates() {
    const auto& s = _app->Settings();
    BOOL en = s.taskbarEnabled ? TRUE : FALSE;
    EnableWindow(_cmbTbDesktop, en);
    EnableWindow(_chkTbDynMax, en);
    EnableWindow(_cmbTbMax, (en && s.taskbarDynamicMaximized) ? TRUE : FALSE);
    EnableWindow(_chkTbDynStart, en);
    EnableWindow(_cmbTbStart, (en && s.taskbarDynamicStart) ? TRUE : FALSE);
    EnableWindow(_chkTbHideLine, en);
    EnableWindow(_cmbTbIconStyle, en);
}

void SettingsWindow::SyncStatusOnly() {
    if (!_hwnd || !IsWindow(_hwnd)) return;
    const auto& lang = _app->Settings().language;
    if (!_app->HasActiveWallpaper()) SetWindowTextW(_lblStatus, Tr("StatusIdle", lang));
    else if (_app->IsEffectivelyPaused()) SetWindowTextW(_lblStatus, Tr("StatusPaused", lang));
    else SetWindowTextW(_lblStatus, Tr("StatusRunning", lang));
}

void SettingsWindow::SyncFromController(bool refreshLibrary) {
    if (!_hwnd || !IsWindow(_hwnd)) return;
    _syncing = true;
    const auto& s = _app->Settings();
    SendMessageW(_chkMute, BM_SETCHECK, s.mute ? BST_CHECKED : BST_UNCHECKED, 0);
    SendMessageW(_trkVol, TBM_SETPOS, TRUE, s.volume);
    EnableWindow(_trkVol, !s.mute);
    SetWindowTextW(_lblVolVal, (std::to_wstring(s.volume) + L"%").c_str());

    SendMessageW(_chkTbEnable, BM_SETCHECK, s.taskbarEnabled ? BST_CHECKED : BST_UNCHECKED, 0);
    SendMessageW(_chkTbDynMax, BM_SETCHECK, s.taskbarDynamicMaximized ? BST_CHECKED : BST_UNCHECKED, 0);
    SendMessageW(_chkTbDynStart, BM_SETCHECK, s.taskbarDynamicStart ? BST_CHECKED : BST_UNCHECKED, 0);
    SendMessageW(_chkTbHideLine, BM_SETCHECK, s.taskbarHideLine ? BST_CHECKED : BST_UNCHECKED, 0);

    SendMessageW(_chkFull, BM_SETCHECK, s.pauseOnFullscreen ? BST_CHECKED : BST_UNCHECKED, 0);
    SendMessageW(_chkMax, BM_SETCHECK, s.pauseOnMaximized ? BST_CHECKED : BST_UNCHECKED, 0);
    SendMessageW(_chkBat, BM_SETCHECK, s.pauseOnBattery ? BST_CHECKED : BST_UNCHECKED, 0);
    SendMessageW(_chkAutoStart, BM_SETCHECK, s.autoStart ? BST_CHECKED : BST_UNCHECKED, 0);

    ApplyLocalization();
    UpdateTaskbarControlStates();
    if (refreshLibrary) RefreshLibrary();
    _syncing = false;
}

void SettingsWindow::UpdateCodecStatusLabel() {
    const auto& lang = _app->Settings().language;
    if (_lastCodecResult.codecs.empty()) {
        SetWindowTextW(_lblCodecStatus, Tr("CodecHint", lang));
        EnableWindow(_btnInstallCodec, FALSE);
        return;
    }
    if (_lastCodecResult.allInstalled()) {
        SetWindowTextW(_lblCodecStatus, Tr("CodecAllOk", lang));
        EnableWindow(_btnInstallCodec, FALSE);
        return;
    }
    std::wstringstream ss;
    ss << Tr("CodecMissingPrefix", lang);
    bool first = true;
    for (const auto& c : _lastCodecResult.codecs) {
        if (!c.installed) {
            if (!first) ss << L", ";
            ss << c.name;
            first = false;
        }
    }
    SetWindowTextW(_lblCodecStatus, ss.str().c_str());
    EnableWindow(_btnInstallCodec, TRUE);
}

void SettingsWindow::ApplyLocalization() {
    const auto& s = _app->Settings();
    const auto& lang = s.language;
    const bool langChanged = (_appliedLang != lang);

    SyncStatusOnly();
    SetWindowTextW(_lblCurWp, s.activeWallpaper.empty() ? Tr("NoWallpaper", lang) : s.activeWallpaper.c_str());

    if (!langChanged) {
        SendMessageW(_cmbTbDesktop,   CB_SETCURSEL, std::clamp(s.taskbarDesktopStyle, 0, 3), 0);
        SendMessageW(_cmbTbMax,       CB_SETCURSEL, std::clamp(s.taskbarMaximizedStyle, 0, 3), 0);
        SendMessageW(_cmbTbStart,     CB_SETCURSEL, std::clamp(s.taskbarStartStyle, 0, 3), 0);
        SendMessageW(_cmbTbIconStyle, CB_SETCURSEL, std::clamp(s.taskbarIconStyle, 0, 2), 0);
        LayoutAllControls();
        return;
    }
    _appliedLang = lang;

    SetWindowTextW(_hwnd, Tr("SettingsTitle", lang));
    SetWindowTextW(_lblLang, Tr("LangLabel", lang));

    SetWindowTextW(_lblSecWp, Tr("SecWallpaper", lang));
    SetWindowTextW(_btnImport, Tr("BtnImport", lang));
    SetWindowTextW(_btnPause, Tr("BtnPause", lang));
    SetWindowTextW(_btnOpenDir, Tr("BtnOpenDir", lang));
    SetWindowTextW(_lblLib, Tr("LibraryLabel", lang));

    SetWindowTextW(_lblSecTaskbar, Tr("SecTaskbar", lang));
    SetWindowTextW(_chkTbEnable, Tr("OptTbEnable", lang));
    SetWindowTextW(_lblTbDesktop, Tr("TbDesktopLabel", lang));
    SetWindowTextW(_chkTbDynMax, Tr("TbMaxLabel", lang));
    SetWindowTextW(_chkTbDynStart, Tr("OptTbStart", lang));
    SetWindowTextW(_chkTbHideLine, Tr("OptTbHideLine", lang));
    SetWindowTextW(_lblTbIconStyle, Tr("TbIconStyleLabel", lang));
    PopulateStyleCombo(_cmbTbDesktop, lang, s.taskbarDesktopStyle);
    PopulateStyleCombo(_cmbTbMax, lang, s.taskbarMaximizedStyle);
    PopulateStyleCombo(_cmbTbStart, lang, s.taskbarStartStyle);
    PopulateIconStyleCombo(_cmbTbIconStyle, lang, s.taskbarIconStyle);

    SetWindowTextW(_lblSecAudioPerf, Tr("SecAudioPerf", lang));
    SetWindowTextW(_chkMute, Tr("OptMute", lang));
    SetWindowTextW(_lblVol, Tr("VolLabel", lang));
    SetWindowTextW(_chkFull, Tr("OptFullscreen", lang));
    SetWindowTextW(_chkMax, Tr("OptMaximized", lang));
    SetWindowTextW(_chkBat, Tr("OptBattery", lang));

    SetWindowTextW(_lblSecCodec, Tr("SecCodec", lang));
    SetWindowTextW(_btnCheckCodec, Tr("BtnCheckCodec", lang));
    SetWindowTextW(_btnInstallCodec, Tr("BtnInstallCodec", lang));
    UpdateCodecStatusLabel();

    SetWindowTextW(_lblSecGeneral, Tr("SecGeneral", lang));
    SetWindowTextW(_chkAutoStart, Tr("OptAutoStart", lang));

    SendMessageW(_cmbLang, CB_RESETCONTENT, 0, 0);
    SendMessageW(_cmbLang, CB_ADDSTRING, 0, (LPARAM)Tr("LangSystem", lang));
    SendMessageW(_cmbLang, CB_ADDSTRING, 0, (LPARAM)Tr("LangZh", lang));
    SendMessageW(_cmbLang, CB_ADDSTRING, 0, (LPARAM)Tr("LangEn", lang));
    int sel = (lang == L"zh-CN") ? 1 : (lang == L"en-US" ? 2 : 0);
    SendMessageW(_cmbLang, CB_SETCURSEL, sel, 0);

    LayoutAllControls();
}

void SettingsWindow::RefreshLibrary() {
    _libraryFiles = ListLocalWallpapers();
    SendMessageW(_listLib, LB_RESETCONTENT, 0, 0);
    int activeIdx = -1;
    for (size_t i = 0; i < _libraryFiles.size(); ++i) {
        auto rel = ToPortablePath(_libraryFiles[i]);
        bool active = (_wcsicmp(rel.c_str(), _app->Settings().activeWallpaper.c_str()) == 0);
        if (active) activeIdx = (int)i;
        std::wstring label = (active ? L"✓ " : L"   ") + _libraryFiles[i].filename().wstring();
        SendMessageW(_listLib, LB_ADDSTRING, 0, (LPARAM)label.c_str());
    }
    if (activeIdx >= 0) SendMessageW(_listLib, LB_SETCURSEL, activeIdx, 0);
}

struct AsyncCopyArgs {
    fs::path src;
    fs::path dest;
    HWND notifyHwnd = nullptr;
    std::shared_ptr<BOOL> cancelFlag;
};

static DWORD WINAPI AsyncImportCopyThreadProc(LPVOID param) {
    std::unique_ptr<AsyncCopyArgs> args(reinterpret_cast<AsyncCopyArgs*>(param));
    if (!args) return 0;

    // Ensure WM_IMPORT_COPY_DONE is always posted on every exit path so _pendingImportDests never leaks (BUG-10)
    struct NotifyGuard {
        HWND hwnd;
        fs::path src;
        fs::path dest;
        bool succeeded = false;
        bool posted = false;
        void PostNow() {
            if (posted) return;
            posted = true;
            if (hwnd && IsWindow(hwnd)) {
                auto* payload = new ImportCopyDonePayload{ src, dest, succeeded };
                if (!PostMessageW(hwnd, WM_IMPORT_COPY_DONE, 0, reinterpret_cast<LPARAM>(payload))) {
                    delete payload;
                }
            }
        }
        ~NotifyGuard() { PostNow(); }
    } guard{ args->notifyHwnd, args->src, args->dest, false, false };

    auto isCanceled = [&args]() {
        return args->cancelFlag && InterlockedCompareExchange(reinterpret_cast<volatile LONG*>(args->cancelFlag.get()), 0, 0) != FALSE;
    };
    // Let Media Foundation decode and present Frame 0 with uncontended disk I/O first, while staying rapidly cancelable.
    for (int i = 0; i < 50; ++i) {
        if (isCanceled()) return 0;
        Sleep(30);
    }
    if (isCanceled()) return 0;

    std::error_code ec;
    fs::path tmp = args->dest;
    tmp += L"." + std::to_wstring(GetCurrentThreadId()) + L".tmp";
    BOOL copied = CopyFileExW(
        args->src.c_str(), tmp.c_str(), nullptr, nullptr,
        args->cancelFlag ? args->cancelFlag.get() : nullptr, 0);
    if (copied && !isCanceled()) {
        if (MoveFileExW(tmp.c_str(), args->dest.c_str(), MOVEFILE_REPLACE_EXISTING)) {
            guard.succeeded = true;
            guard.PostNow();
            return 0;
        }
    }
    fs::remove(tmp, ec);
    guard.PostNow();
    return 0;
}

void SettingsWindow::OnChooseVideo() {
    wchar_t fileBuf[4096]{};
    OPENFILENAMEW ofn{};
    ofn.lStructSize = sizeof(ofn);
    ofn.hwndOwner = _hwnd;
    ofn.lpstrFilter = L"Video Files (*.mp4;*.mov;*.mkv;*.webm;*.wmv)\0*.mp4;*.mov;*.mkv;*.webm;*.wmv\0All Files (*.*)\0*.*\0";
    ofn.lpstrFile = fileBuf;
    ofn.nMaxFile = 4096;
    ofn.lpstrTitle = Tr("OpenDialogTitle", _app->Settings().language);
    ofn.Flags = OFN_FILEMUSTEXIST | OFN_PATHMUSTEXIST | OFN_NOCHANGEDIR;

    _inModalDialog = true;
    const BOOL dialogOk = GetOpenFileNameW(&ofn);
    _inModalDialog = false;
    if (!dialogOk || !_hwnd || !IsWindow(_hwnd) || !_app) return;

    fs::path src(fileBuf);
    fs::path dest = GetWallpapersDir() / src.filename();
    std::error_code ec;
    if (fs::equivalent(src, dest, ec)) {
        _app->ApplyWallpaper(dest);
        return;
    }

    // Cancel and reap any previous in-flight import first so its abandoned destination name is freed before conflict check
    std::shared_ptr<BOOL> cancelFlag = _app->BeginNewImportCancelFlag();

    auto filesHaveSameSampledContent = [](const fs::path& a, const fs::path& b, uintmax_t size) -> bool {
        HANDLE ha = CreateFileW(a.c_str(), GENERIC_READ, FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE, nullptr, OPEN_EXISTING, FILE_ATTRIBUTE_NORMAL, nullptr);
        HANDLE hb = CreateFileW(b.c_str(), GENERIC_READ, FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE, nullptr, OPEN_EXISTING, FILE_ATTRIBUTE_NORMAL, nullptr);
        if (ha == INVALID_HANDLE_VALUE || hb == INVALID_HANDLE_VALUE) {
            if (ha != INVALID_HANDLE_VALUE) CloseHandle(ha);
            if (hb != INVALID_HANDLE_VALUE) CloseHandle(hb);
            return false;
        }
        constexpr DWORD kChunk = 4096;
        uint8_t bufA[kChunk]{};
        uint8_t bufB[kChunk]{};
        uint64_t offsets[3] = {
            0,
            (size > kChunk) ? (size / 2) : 0,
            (size > kChunk) ? (size - kChunk) : 0
        };
        const int numChecks = (size <= kChunk) ? 1 : 3;
        bool same = true;
        for (int i = 0; i < numChecks && same; ++i) {
            LARGE_INTEGER li{};
            li.QuadPart = static_cast<LONGLONG>(offsets[i]);
            DWORD ra = 0, rb = 0;
            if (!SetFilePointerEx(ha, li, nullptr, FILE_BEGIN) ||
                !SetFilePointerEx(hb, li, nullptr, FILE_BEGIN) ||
                !ReadFile(ha, bufA, kChunk, &ra, nullptr) ||
                !ReadFile(hb, bufB, kChunk, &rb, nullptr) ||
                ra != rb || (ra > 0 && std::memcmp(bufA, bufB, ra) != 0)) {
                same = false;
            }
        }
        CloseHandle(ha);
        CloseHandle(hb);
        return same;
    };

    std::error_code ecDst, ecSrcSz, ecDstSz;
    const bool destExists = fs::exists(dest, ecDst) && !ecDst;
    const bool destPending = _app->IsImportDestPending(dest);
    if (destExists || destPending) {
        if (destExists && !destPending) {
            const auto srcSz = fs::file_size(src, ecSrcSz);
            const auto dstSz = fs::file_size(dest, ecDstSz);
            if (!ecSrcSz && !ecDstSz && srcSz == dstSz && filesHaveSameSampledContent(src, dest, srcSz)) {
                _app->ApplyWallpaper(dest);
                return;
            }
        }
        // Generate unique filename (stem_2.ext, ...) checking both disk and in-flight imports (P1-1)
        const std::wstring stem = src.stem().wstring();
        const std::wstring ext  = src.extension().wstring();
        bool foundUnique = false;
        for (int idx = 2; idx < 1000; ++idx) {
            fs::path candidate = GetWallpapersDir() / (stem + L"_" + std::to_wstring(idx) + ext);
            std::error_code ecCand;
            if (!fs::exists(candidate, ecCand) && !ecCand && !_app->IsImportDestPending(candidate)) {
                dest = std::move(candidate);
                foundUnique = true;
                break;
            }
        }
        if (!foundUnique) {
            dest = GetWallpapersDir() / (stem + L"_" + std::to_wstring(GetTickCount64()) + ext);
        }
    }

    // Start playback immediately from source (zero UI freeze), then copy to portable library in background.
    if (!_app->ApplyWallpaper(src)) {
        return;
    }
    _app->ReserveImportDest(dest);
    auto* args = new AsyncCopyArgs{ src, dest, _app->TrayHandle(), std::move(cancelFlag) };
    HANDLE hThread = CreateThread(nullptr, 0, AsyncImportCopyThreadProc, args, 0, nullptr);
    if (hThread) {
        SetThreadPriority(hThread, THREAD_PRIORITY_BELOW_NORMAL);
        _app->TrackImportThread(hThread);
    } else {
        _app->ReleaseImportDest(dest);
        delete args;
    }
}

void SettingsWindow::OnCheckCodecs() {
    _lastCodecResult = CheckVideoCodecs();
    UpdateCodecStatusLabel();
}

void SettingsWindow::OnInstallCodecs() {
    if (_lastCodecResult.codecs.empty()) _lastCodecResult = CheckVideoCodecs();
    if (_lastCodecResult.allInstalled()) return;
    SetWindowTextW(_lblCodecStatus, Tr("CodecInstalling", _app->Settings().language));
    InstallMissingCodecs(_lastCodecResult);
}

void SettingsWindow::ResetChildHandles() {
    _lblStatus = _lblLang = _cmbLang = nullptr;
    _lblSecWp = _lblCurWp = _btnImport = _btnPause = _btnOpenDir = nullptr;
    _lblLib = _listLib = nullptr;
    _lblSecTaskbar = _chkTbEnable = _lblTbDesktop = _cmbTbDesktop = nullptr;
    _chkTbDynMax = _cmbTbMax = _chkTbDynStart = _cmbTbStart = nullptr;
    _chkTbHideLine = _lblTbIconStyle = _cmbTbIconStyle = nullptr;
    _lblSecAudioPerf = _chkMute = _lblVol = _trkVol = _lblVolVal = nullptr;
    _chkFull = _chkMax = _chkBat = nullptr;
    _lblSecCodec = _btnCheckCodec = _btnInstallCodec = _lblCodecStatus = nullptr;
    _lblSecGeneral = _chkAutoStart = nullptr;
}

LRESULT CALLBACK SettingsWindow::WndProc(HWND hwnd, UINT msg, WPARAM wParam, LPARAM lParam) {
    SettingsWindow* self = nullptr;
    if (msg == WM_NCCREATE) {
        auto* cs = reinterpret_cast<CREATESTRUCTW*>(lParam);
        self = reinterpret_cast<SettingsWindow*>(cs->lpCreateParams);
        SetWindowLongPtrW(hwnd, GWLP_USERDATA, reinterpret_cast<LONG_PTR>(self));
        self->_hwnd = hwnd;
    } else {
        self = reinterpret_cast<SettingsWindow*>(GetWindowLongPtrW(hwnd, GWLP_USERDATA));
    }
    if (msg == WM_NCDESTROY) {
        SetWindowLongPtrW(hwnd, GWLP_USERDATA, 0);
        if (self) {
            self->_hwnd = nullptr;
            self->ResetChildHandles();
            self->ReleaseGdiObjects();
            if (self->_app && self->_app->HasActiveWallpaper() && !self->_app->IsEffectivelyPaused()) {
                TrimWorkingSetIfAboveMb(48);
            } else {
                TrimWorkingSet();
            }
        }
        return DefWindowProcW(hwnd, msg, wParam, lParam);
    }
    return self ? self->HandleMessage(hwnd, msg, wParam, lParam) : DefWindowProcW(hwnd, msg, wParam, lParam);
}

LRESULT SettingsWindow::HandleMessage(HWND hwnd, UINT msg, WPARAM wParam, LPARAM lParam) {
    switch (msg) {
    case WM_CREATE:
        CreateControls();
        return 0;

    case WM_ERASEBKGND:
        return 1;

    case WM_DPICHANGED: {
        UINT nextDpi = HIWORD(wParam);
        if (nextDpi >= 96 && nextDpi != _dpi) {
            _dpi = nextDpi;
            RecreateFonts();
            if (auto* suggested = reinterpret_cast<const RECT*>(lParam)) {
                SetWindowPos(hwnd, nullptr, suggested->left, suggested->top,
                             suggested->right - suggested->left, suggested->bottom - suggested->top,
                             SWP_NOZORDER | SWP_NOACTIVATE);
            }
            LayoutAllControls();
        }
        return 0;
    }

    case WM_SETTINGCHANGE: {
        if (lParam != 0 && _wcsicmp(reinterpret_cast<const wchar_t*>(lParam), L"ImmersiveColorSet") == 0) {
            const bool nextDark = IsWindowsDarkTheme();
            if (nextDark != _isDark) {
                _isDark = nextDark;
                int dark = _isDark ? 1 : 0;
                DwmSetWindowAttribute(hwnd, 20, &dark, sizeof(dark));
                RebuildThemeBrushes();
                RedrawWindow(hwnd, nullptr, nullptr, RDW_INVALIDATE | RDW_ERASE | RDW_ALLCHILDREN);
            }
        }
        return 0;
    }

    case WM_PAINT: {
        PAINTSTRUCT ps{};
        HDC hdc = BeginPaint(hwnd, &ps);
        PaintCards(hdc);
        EndPaint(hwnd, &ps);
        return 0;
    }

    case WM_MEASUREITEM: {
        auto* mis = reinterpret_cast<MEASUREITEMSTRUCT*>(lParam);
        if (mis && (mis->CtlID == ID_CMB_LANG || mis->CtlID == ID_CMB_TB_DESKTOP ||
                    mis->CtlID == ID_CMB_TB_MAX || mis->CtlID == ID_CMB_TB_START ||
                    mis->CtlID == ID_CMB_TB_ICON_STYLE)) {
            mis->itemHeight = static_cast<UINT>(mis->CtlID == ID_CMB_LANG ? S(22) : S(24));
            return TRUE;
        }
        break;
    }

    case WM_DRAWITEM: {
        auto* dis = reinterpret_cast<DRAWITEMSTRUCT*>(lParam);
        if (dis && (dis->CtlID == ID_CMB_LANG || dis->CtlID == ID_CMB_TB_DESKTOP ||
                    dis->CtlID == ID_CMB_TB_MAX || dis->CtlID == ID_CMB_TB_START ||
                    dis->CtlID == ID_CMB_TB_ICON_STYLE)) {
            HDC hdc = dis->hDC;
            const bool selected = (dis->itemState & ODS_SELECTED) != 0;
            const bool disabled = (dis->itemState & ODS_DISABLED) != 0;
            const bool inEdit   = (dis->itemState & ODS_COMBOBOXEDIT) != 0;

            COLORREF bg = (selected && !inEdit && !disabled)
                ? (_isDark ? RGB(52, 92, 150) : RGB(224, 238, 255))
                : (_isDark ? RGB(36, 41, 52) : RGB(255, 255, 255));
            COLORREF fg = disabled
                ? (_isDark ? RGB(106, 114, 128) : RGB(150, 158, 170))
                : (_isDark ? RGB(238, 241, 246) : RGB(24, 28, 36));

            SetDCBrushColor(hdc, bg);
            FillRect(hdc, &dis->rcItem, static_cast<HBRUSH>(GetStockObject(DC_BRUSH)));

            if (dis->itemID != static_cast<UINT>(-1)) {
                LRESULT len = SendMessageW(dis->hwndItem, CB_GETLBTEXTLEN, dis->itemID, 0);
                if (len > 0 && len < 512) {
                    std::wstring text(static_cast<size_t>(len) + 1, L'\0');
                    if (SendMessageW(dis->hwndItem, CB_GETLBTEXT, dis->itemID, reinterpret_cast<LPARAM>(text.data())) != CB_ERR) {
                        RECT textRc = dis->rcItem;
                        textRc.left  += inEdit ? S(3) : S(5);
                        textRc.right -= S(2);
                        SetBkMode(hdc, TRANSPARENT);
                        SetTextColor(hdc, fg);
                        HGDIOBJ oldFont = SelectObject(hdc, dis->CtlID == ID_CMB_LANG ? _fontSmall : _fontRegular);
                        DrawTextW(hdc, text.c_str(), static_cast<int>(len), &textRc,
                                  (inEdit ? DT_CENTER : DT_LEFT) | DT_VCENTER | DT_SINGLELINE | DT_END_ELLIPSIS);
                        SelectObject(hdc, oldFont);
                    }
                }
            }
            return TRUE;
        }
        break;
    }

    case WM_CTLCOLORSTATIC:
    case WM_CTLCOLORBTN: {
        HDC hdc = (HDC)wParam;
        HWND ctrl = (HWND)lParam;
        const bool isHeader  = (ctrl == _lblStatus || ctrl == _lblLang);
        const bool isSection = (ctrl == _lblSecWp || ctrl == _lblSecTaskbar || ctrl == _lblSecAudioPerf ||
                                ctrl == _lblSecCodec || ctrl == _lblSecGeneral);
        const bool isMuted   = (ctrl == _lblStatus || ctrl == _lblLang || ctrl == _lblCurWp ||
                                ctrl == _lblLib || ctrl == _lblCodecStatus);

        COLORREF textCol = _isDark ? RGB(238, 241, 246) : RGB(24, 28, 36);
        if (isSection) {
            textCol = _isDark ? RGB(98, 178, 255) : RGB(0, 103, 192);
        } else if (isMuted) {
            textCol = _isDark ? RGB(154, 165, 184) : RGB(96, 108, 128);
        }
        SetTextColor(hdc, textCol);

        if (isHeader) {
            SetBkColor(hdc, _isDark ? RGB(22, 25, 32) : RGB(242, 244, 248));
            return (LRESULT)_bgBrush;
        }
        SetBkColor(hdc, _isDark ? RGB(32, 36, 45) : RGB(255, 255, 255));
        return (LRESULT)_cardBgBrush;
    }

    case WM_CTLCOLORLISTBOX: {
        HDC hdc = (HDC)wParam;
        SetTextColor(hdc, _isDark ? RGB(238, 241, 246) : RGB(24, 28, 36));
        SetBkColor(hdc, _isDark ? RGB(26, 30, 38) : RGB(250, 251, 253));
        return (LRESULT)_listBgBrush;
    }

    case WM_HSCROLL:
        if (!_syncing && (HWND)lParam == _trkVol) {
            int vol = (int)SendMessageW(_trkVol, TBM_GETPOS, 0, 0);
            SetWindowTextW(_lblVolVal, (std::to_wstring(vol) + L"%").c_str());
            bool persist = (LOWORD(wParam) == TB_ENDTRACK || LOWORD(wParam) == SB_ENDSCROLL);
            _app->SetVolumeLive(vol, persist);
        }
        return 0;

    case WM_COMMAND: {
        if (_syncing) return 0;
        int id = LOWORD(wParam);
        int code = HIWORD(wParam);
        switch (id) {
        case ID_BTN_IMPORT: OnChooseVideo(); break;
        case ID_BTN_PAUSE: _app->ToggleManualPause(); break;
        case ID_BTN_OPENDIR:
            ShellExecuteW(_hwnd, L"open", GetWallpapersDir().c_str(), nullptr, nullptr, SW_SHOWNORMAL);
            break;
        case ID_LIST_LIB:
            if (code == LBN_SELCHANGE) {
                int idx = (int)SendMessageW(_listLib, LB_GETCURSEL, 0, 0);
                if (idx >= 0 && idx < (int)_libraryFiles.size()) {
                    const fs::path curActive = ResolvePortablePath(_app->Settings().activeWallpaper);
                    std::error_code eqEc;
                    if (curActive.empty() || !fs::equivalent(curActive, _libraryFiles[idx], eqEc)) {
                        _app->ApplyWallpaper(_libraryFiles[idx]);
                    }
                }
            }
            break;
        case ID_CHK_MUTE:
            if (code != BN_CLICKED) break;
            _app->Settings().mute = (SendMessageW(_chkMute, BM_GETCHECK, 0, 0) == BST_CHECKED);
            EnableWindow(_trkVol, !_app->Settings().mute);
            _app->ApplySettingsChanged();
            break;
        case ID_CHK_TB_ENABLE:
            if (code != BN_CLICKED) break;
            _app->Settings().taskbarEnabled = (SendMessageW(_chkTbEnable, BM_GETCHECK, 0, 0) == BST_CHECKED);
            UpdateTaskbarControlStates();
            _app->ApplySettingsChanged();
            break;
        case ID_CMB_TB_DESKTOP:
            if (code == CBN_SELCHANGE) {
                int sel = (int)SendMessageW(_cmbTbDesktop, CB_GETCURSEL, 0, 0);
                _app->Settings().taskbarDesktopStyle = std::clamp(sel, 0, 3);
                LayoutAllControls();
                _app->ApplySettingsChanged();
            }
            break;
        case ID_CHK_TB_DYN_MAX:
            if (code != BN_CLICKED) break;
            _app->Settings().taskbarDynamicMaximized = (SendMessageW(_chkTbDynMax, BM_GETCHECK, 0, 0) == BST_CHECKED);
            UpdateTaskbarControlStates();
            _app->ApplySettingsChanged();
            break;
        case ID_CMB_TB_MAX:
            if (code == CBN_SELCHANGE) {
                int sel = (int)SendMessageW(_cmbTbMax, CB_GETCURSEL, 0, 0);
                _app->Settings().taskbarMaximizedStyle = std::clamp(sel, 0, 3);
                LayoutAllControls();
                _app->ApplySettingsChanged();
            }
            break;
        case ID_CHK_TB_DYN_START:
            if (code != BN_CLICKED) break;
            _app->Settings().taskbarDynamicStart = (SendMessageW(_chkTbDynStart, BM_GETCHECK, 0, 0) == BST_CHECKED);
            UpdateTaskbarControlStates();
            _app->ApplySettingsChanged();
            break;
        case ID_CMB_TB_START:
            if (code == CBN_SELCHANGE) {
                int sel = (int)SendMessageW(_cmbTbStart, CB_GETCURSEL, 0, 0);
                _app->Settings().taskbarStartStyle = std::clamp(sel, 0, 3);
                LayoutAllControls();
                _app->ApplySettingsChanged();
            }
            break;
        case ID_CHK_TB_HIDE_LINE:
            if (code != BN_CLICKED) break;
            _app->Settings().taskbarHideLine = (SendMessageW(_chkTbHideLine, BM_GETCHECK, 0, 0) == BST_CHECKED);
            _app->ApplySettingsChanged();
            break;
        case ID_CMB_TB_ICON_STYLE:
            if (code == CBN_SELCHANGE) {
                int sel = (int)SendMessageW(_cmbTbIconStyle, CB_GETCURSEL, 0, 0);
                _app->Settings().taskbarIconStyle = std::clamp(sel, 0, 2);
                LayoutAllControls();
                _app->ApplySettingsChanged();
            }
            break;
        case ID_CHK_FULL:
            if (code != BN_CLICKED) break;
            _app->Settings().pauseOnFullscreen = (SendMessageW(_chkFull, BM_GETCHECK, 0, 0) == BST_CHECKED);
            _app->ApplySettingsChanged();
            break;
        case ID_CHK_MAX:
            if (code != BN_CLICKED) break;
            _app->Settings().pauseOnMaximized = (SendMessageW(_chkMax, BM_GETCHECK, 0, 0) == BST_CHECKED);
            _app->ApplySettingsChanged();
            break;
        case ID_CHK_BAT:
            if (code != BN_CLICKED) break;
            _app->Settings().pauseOnBattery = (SendMessageW(_chkBat, BM_GETCHECK, 0, 0) == BST_CHECKED);
            _app->ApplySettingsChanged();
            break;
        case ID_BTN_CHECK_CODEC: OnCheckCodecs(); break;
        case ID_BTN_INSTALL_CODEC: OnInstallCodecs(); break;
        case ID_CHK_AUTOSTART:
            if (code != BN_CLICKED) break;
            _app->SetAutoStart(SendMessageW(_chkAutoStart, BM_GETCHECK, 0, 0) == BST_CHECKED);
            break;
        case ID_CMB_LANG:
            if (code == CBN_SELCHANGE) {
                int sel = (int)SendMessageW(_cmbLang, CB_GETCURSEL, 0, 0);
                _app->Settings().language = (sel == 1) ? L"zh-CN" : (sel == 2 ? L"en-US" : L"system");
                _app->ApplySettingsChanged(true);
            }
            break;
        }
        return 0;
    }

    case WM_DESTROY:
        _libraryFiles.clear();
        _libraryFiles.shrink_to_fit();
        _lastCodecResult.codecs.clear();
        _lastCodecResult.codecs.shrink_to_fit();
        _appliedLang.clear();
        return 0;
    }
    return DefWindowProcW(hwnd, msg, wParam, lParam);
}

} // namespace leapaper
