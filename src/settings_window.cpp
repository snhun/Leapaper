#include "settings_window.h"
#include "desktop_host.h"
#include "localization.h"
#include "resource.h"
#include <commctrl.h>
#include <commdlg.h>
#include <dwmapi.h>
#include <shellapi.h>
#include <algorithm>
#include <memory>
#include <cwchar>
#include <sstream>

namespace fs = std::filesystem;

namespace leapaper {

namespace {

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

constexpr wchar_t kSettingsClass[] = L"LeapaperSettingsWindowClass";

// Design metrics at 96 DPI; every value below goes through SettingsWindow::S() before use.
constexpr int kMargin         = 10;   // window edge -> card edge
constexpr int kCardPadX       = 16;   // card edge -> card content
constexpr int kCardPadTop     = 10;
constexpr int kCardPadBottom  = 8;
constexpr int kCardGap        = 8;    // card -> card
constexpr int kCheckH         = 22;   // checkbox row height
constexpr int kRowStep        = 28;   // checkbox row + trailing gap
constexpr int kComboDropH     = 120;  // combo window height: field + drop-down list
constexpr int kButtonH        = 28;
constexpr int kListH          = 56;
constexpr int kTitleBarH      = 42;   // status line strip above the first card
constexpr int kMinContentW    = 400;  // keeps the Chinese layout from collapsing into a narrow column

const wchar_t* UiFontFamily(const std::wstring& langPref) {
    // Chinese UI needs YaHei's CJK metrics; English reads better with the native Segoe UI.
    return IsChineseUi(langPref) ? L"Microsoft YaHei UI" : L"Segoe UI";
}

void PopulateStyleCombo(HWND combo, const std::wstring& lang, int selected) {
    if (!combo) return;
    SendMessageW(combo, CB_RESETCONTENT, 0, 0);
    SendMessageW(combo, CB_ADDSTRING, 0, (LPARAM)Tr("TbStyleNormal", lang));
    SendMessageW(combo, CB_ADDSTRING, 0, (LPARAM)Tr("TbStyleClear", lang));
    SendMessageW(combo, CB_ADDSTRING, 0, (LPARAM)Tr("TbStyleBlur", lang));
    SendMessageW(combo, CB_ADDSTRING, 0, (LPARAM)Tr("TbStyleAcrylic", lang));
    SendMessageW(combo, CB_SETCURSEL, std::clamp(selected, 0, 3), 0);
}

void PopulateIconStyleCombo(HWND combo, const std::wstring& lang, int selected) {
    if (!combo) return;
    SendMessageW(combo, CB_RESETCONTENT, 0, 0);
    SendMessageW(combo, CB_ADDSTRING, 0, (LPARAM)Tr("TbIconAuto", lang));
    SendMessageW(combo, CB_ADDSTRING, 0, (LPARAM)Tr("TbIconLight", lang));
    SendMessageW(combo, CB_ADDSTRING, 0, (LPARAM)Tr("TbIconDark", lang));
    SendMessageW(combo, CB_SETCURSEL, std::clamp(selected, 0, 2), 0);
}

bool IsClassName(HWND hwnd, const wchar_t* name) {
    wchar_t cls[64]{};
    if (!hwnd || !GetClassNameW(hwnd, cls, 64)) return false;
    return _wcsicmp(cls, name) == 0;
}

void FillRectColor(HDC hdc, const RECT& rc, COLORREF color) {
    SetDCBrushColor(hdc, color);
    FillRect(hdc, &rc, static_cast<HBRUSH>(GetStockObject(DC_BRUSH)));
}

bool IsOwnerDrawComboId(int id) {
    return id == ID_CMB_LANG || id == ID_CMB_TB_DESKTOP || id == ID_CMB_TB_MAX ||
           id == ID_CMB_TB_START || id == ID_CMB_TB_ICON_STYLE;
}

} // namespace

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
    if (_accentPen)     { DeleteObject(_accentPen);     _accentPen = nullptr; }
}

void SettingsWindow::RebuildThemeBrushes() {
    if (_bgBrush)       { DeleteObject(_bgBrush);       _bgBrush = nullptr; }
    if (_cardBgBrush)   { DeleteObject(_cardBgBrush);   _cardBgBrush = nullptr; }
    if (_listBgBrush)   { DeleteObject(_listBgBrush);   _listBgBrush = nullptr; }
    if (_cardBorderPen) { DeleteObject(_cardBorderPen); _cardBorderPen = nullptr; }
    if (_accentPen)     { DeleteObject(_accentPen);     _accentPen = nullptr; }
    _bgBrush       = CreateSolidBrush(_isDark ? RGB(22, 25, 32) : RGB(242, 244, 248));
    _cardBgBrush   = CreateSolidBrush(_isDark ? RGB(32, 36, 45) : RGB(255, 255, 255));
    _listBgBrush   = CreateSolidBrush(_isDark ? RGB(26, 30, 38) : RGB(250, 251, 253));
    _cardBorderPen = CreatePen(PS_SOLID, 1, _isDark ? RGB(50, 56, 68) : RGB(222, 227, 236));
    _accentPen     = CreatePen(PS_SOLID, std::max<int>(1, S(1)), _isDark ? RGB(58, 100, 160) : RGB(176, 203, 235));
}

void SettingsWindow::RecreateFonts() {
    const wchar_t* family = UiFontFamily(_app ? _app->Settings().language : std::wstring(L"zh-CN"));

    HFONT newReg   = CreateFontW(-S(14), 0, 0, 0, FW_NORMAL,   FALSE, FALSE, FALSE, DEFAULT_CHARSET,
                                 OUT_DEFAULT_PRECIS, CLIP_DEFAULT_PRECIS, CLEARTYPE_QUALITY,
                                 DEFAULT_PITCH | FF_DONTCARE, family);
    HFONT newBold  = CreateFontW(-S(14), 0, 0, 0, FW_SEMIBOLD, FALSE, FALSE, FALSE, DEFAULT_CHARSET,
                                 OUT_DEFAULT_PRECIS, CLIP_DEFAULT_PRECIS, CLEARTYPE_QUALITY,
                                 DEFAULT_PITCH | FF_DONTCARE, family);
    HFONT newSmall = CreateFontW(-S(13), 0, 0, 0, FW_NORMAL,   FALSE, FALSE, FALSE, DEFAULT_CHARSET,
                                 OUT_DEFAULT_PRECIS, CLIP_DEFAULT_PRECIS, CLEARTYPE_QUALITY,
                                 DEFAULT_PITCH | FF_DONTCARE, family);
    if (!newReg || !newBold || !newSmall) {
        // Keep the previous, still valid font set instead of leaving controls with a deleted font.
        if (newReg) DeleteObject(newReg);
        if (newBold) DeleteObject(newBold);
        if (newSmall) DeleteObject(newSmall);
        return;
    }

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
    setFont(_lblTbDesktop, newReg);
    setFont(_cmbTbDesktop, newReg);
    setFont(_chkTbHideLine, newReg);
    setFont(_lblTbIconStyle, newReg);
    setFont(_cmbTbIconStyle, newReg);
    setFont(_chkTbDynMax, newReg);
    setFont(_cmbTbMax, newReg);
    setFont(_chkTbDynStart, newReg);
    setFont(_cmbTbStart, newReg);
    setFont(_lblSecAudioPerf, newBold);
    setFont(_chkMute, newReg);
    setFont(_lblVol, newReg);
    setFont(_lblVolVal, newSmall);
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
        SendMessageW(_cmbLang, CB_SETITEMHEIGHT, static_cast<WPARAM>(-1), S(21));
        SendMessageW(_cmbLang, CB_SETITEMHEIGHT, 0, S(23));
    }
    for (HWND c : { _cmbTbDesktop, _cmbTbMax, _cmbTbStart, _cmbTbIconStyle }) {
        if (!c) continue;
        SendMessageW(c, CB_SETITEMHEIGHT, static_cast<WPARAM>(-1), S(22));
        SendMessageW(c, CB_SETITEMHEIGHT, 0, S(24));
    }

    if (_fontRegular) DeleteObject(_fontRegular);
    if (_fontBold)    DeleteObject(_fontBold);
    if (_fontSmall)   DeleteObject(_fontSmall);
    _fontRegular = newReg;
    _fontBold    = newBold;
    _fontSmall   = newSmall;
}

void SettingsWindow::CreateControls() {
    _dpi = GetDpiForWindow(_hwnd);
    if (_dpi < 96) _dpi = 96;
    _appliedLang.clear();

    constexpr DWORD kComboStyle = WS_CHILD | WS_VISIBLE | WS_TABSTOP | WS_VSCROLL |
                                  CBS_DROPDOWNLIST | CBS_OWNERDRAWFIXED | CBS_HASSTRINGS;
    constexpr DWORD kCheckStyle = WS_CHILD | WS_VISIBLE | WS_TABSTOP | BS_AUTOCHECKBOX;
    constexpr DWORD kButtonStyle = WS_CHILD | WS_VISIBLE | WS_TABSTOP | BS_PUSHBUTTON;

    _lblStatus = CreateWindowW(L"STATIC",   L"", WS_CHILD | WS_VISIBLE, 0, 0, 10, 10, _hwnd, nullptr, _hInst, nullptr);
    _lblLang   = CreateWindowW(L"STATIC",   L"", WS_CHILD | WS_VISIBLE | SS_RIGHT, 0, 0, 10, 10, _hwnd, nullptr, _hInst, nullptr);
    _cmbLang   = CreateWindowW(L"COMBOBOX", L"", kComboStyle, 0, 0, 10, 10, _hwnd, (HMENU)ID_CMB_LANG, _hInst, nullptr);

    _lblSecWp   = CreateWindowW(L"STATIC", L"", WS_CHILD | WS_VISIBLE, 0, 0, 10, 10, _hwnd, nullptr, _hInst, nullptr);
    _lblCurWp   = CreateWindowW(L"STATIC", L"", WS_CHILD | WS_VISIBLE | SS_PATHELLIPSIS, 0, 0, 10, 10, _hwnd, nullptr, _hInst, nullptr);
    _btnImport  = CreateWindowW(L"BUTTON", L"", WS_CHILD | WS_VISIBLE | WS_TABSTOP | BS_DEFPUSHBUTTON, 0, 0, 10, 10, _hwnd, (HMENU)ID_BTN_IMPORT, _hInst, nullptr);
    _btnPause   = CreateWindowW(L"BUTTON", L"", kButtonStyle, 0, 0, 10, 10, _hwnd, (HMENU)ID_BTN_PAUSE, _hInst, nullptr);
    _btnOpenDir = CreateWindowW(L"BUTTON", L"", kButtonStyle, 0, 0, 10, 10, _hwnd, (HMENU)ID_BTN_OPENDIR, _hInst, nullptr);
    _lblLib     = CreateWindowW(L"STATIC", L"", WS_CHILD | WS_VISIBLE, 0, 0, 10, 10, _hwnd, nullptr, _hInst, nullptr);
    _listLib    = CreateWindowExW(WS_EX_CLIENTEDGE, L"LISTBOX", L"", WS_CHILD | WS_VISIBLE | WS_TABSTOP | WS_VSCROLL | LBS_NOTIFY,
                                  0, 0, 10, 10, _hwnd, (HMENU)ID_LIST_LIB, _hInst, nullptr);

    _lblSecTaskbar = CreateWindowW(L"STATIC",   L"", WS_CHILD | WS_VISIBLE, 0, 0, 10, 10, _hwnd, nullptr, _hInst, nullptr);
    _chkTbEnable   = CreateWindowW(L"BUTTON",   L"", kCheckStyle, 0, 0, 10, 10, _hwnd, (HMENU)ID_CHK_TB_ENABLE, _hInst, nullptr);
    _lblTbDesktop  = CreateWindowW(L"STATIC",   L"", WS_CHILD | WS_VISIBLE, 0, 0, 10, 10, _hwnd, nullptr, _hInst, nullptr);
    _cmbTbDesktop  = CreateWindowW(L"COMBOBOX", L"", kComboStyle, 0, 0, 10, 10, _hwnd, (HMENU)ID_CMB_TB_DESKTOP, _hInst, nullptr);
    _chkTbHideLine = CreateWindowW(L"BUTTON",   L"", kCheckStyle, 0, 0, 10, 10, _hwnd, (HMENU)ID_CHK_TB_HIDE_LINE, _hInst, nullptr);
    _lblTbIconStyle = CreateWindowW(L"STATIC",  L"", WS_CHILD | WS_VISIBLE, 0, 0, 10, 10, _hwnd, nullptr, _hInst, nullptr);
    _cmbTbIconStyle = CreateWindowW(L"COMBOBOX", L"", kComboStyle, 0, 0, 10, 10, _hwnd, (HMENU)ID_CMB_TB_ICON_STYLE, _hInst, nullptr);
    _chkTbDynMax   = CreateWindowW(L"BUTTON",   L"", kCheckStyle, 0, 0, 10, 10, _hwnd, (HMENU)ID_CHK_TB_DYN_MAX, _hInst, nullptr);
    _cmbTbMax      = CreateWindowW(L"COMBOBOX", L"", kComboStyle, 0, 0, 10, 10, _hwnd, (HMENU)ID_CMB_TB_MAX, _hInst, nullptr);
    _chkTbDynStart = CreateWindowW(L"BUTTON",   L"", kCheckStyle, 0, 0, 10, 10, _hwnd, (HMENU)ID_CHK_TB_DYN_START, _hInst, nullptr);
    _cmbTbStart    = CreateWindowW(L"COMBOBOX", L"", kComboStyle, 0, 0, 10, 10, _hwnd, (HMENU)ID_CMB_TB_START, _hInst, nullptr);

    _lblSecAudioPerf = CreateWindowW(L"STATIC", L"", WS_CHILD | WS_VISIBLE, 0, 0, 10, 10, _hwnd, nullptr, _hInst, nullptr);
    _chkMute   = CreateWindowW(L"BUTTON", L"", kCheckStyle, 0, 0, 10, 10, _hwnd, (HMENU)ID_CHK_MUTE, _hInst, nullptr);
    _lblVol    = CreateWindowW(L"STATIC", L"", WS_CHILD | WS_VISIBLE, 0, 0, 10, 10, _hwnd, nullptr, _hInst, nullptr);
    _trkVol    = CreateWindowW(TRACKBAR_CLASSW, L"", WS_CHILD | WS_VISIBLE | WS_TABSTOP | TBS_HORZ | TBS_NOTICKS,
                               0, 0, 10, 10, _hwnd, (HMENU)ID_TRK_VOL, _hInst, nullptr);
    SendMessageW(_trkVol, TBM_SETRANGE, TRUE, MAKELPARAM(0, 100));
    _lblVolVal = CreateWindowW(L"STATIC", L"35%", WS_CHILD | WS_VISIBLE | SS_RIGHT, 0, 0, 10, 10, _hwnd, nullptr, _hInst, nullptr);
    _chkFull   = CreateWindowW(L"BUTTON", L"", kCheckStyle, 0, 0, 10, 10, _hwnd, (HMENU)ID_CHK_FULL, _hInst, nullptr);
    _chkMax    = CreateWindowW(L"BUTTON", L"", kCheckStyle, 0, 0, 10, 10, _hwnd, (HMENU)ID_CHK_MAX, _hInst, nullptr);
    _chkBat    = CreateWindowW(L"BUTTON", L"", kCheckStyle, 0, 0, 10, 10, _hwnd, (HMENU)ID_CHK_BAT, _hInst, nullptr);

    _lblSecCodec     = CreateWindowW(L"STATIC", L"", WS_CHILD | WS_VISIBLE, 0, 0, 10, 10, _hwnd, nullptr, _hInst, nullptr);
    _btnCheckCodec   = CreateWindowW(L"BUTTON", L"", kButtonStyle, 0, 0, 10, 10, _hwnd, (HMENU)ID_BTN_CHECK_CODEC, _hInst, nullptr);
    _btnInstallCodec = CreateWindowW(L"BUTTON", L"", kButtonStyle, 0, 0, 10, 10, _hwnd, (HMENU)ID_BTN_INSTALL_CODEC, _hInst, nullptr);
    EnableWindow(_btnInstallCodec, FALSE);
    // Missing codec lists are concatenated at runtime, so let the label ellipsize instead of clipping.
    _lblCodecStatus  = CreateWindowW(L"STATIC", L"", WS_CHILD | WS_VISIBLE | SS_LEFTNOWORDWRAP | SS_ENDELLIPSIS,
                                     0, 0, 10, 10, _hwnd, nullptr, _hInst, nullptr);

    _lblSecGeneral = CreateWindowW(L"STATIC", L"", WS_CHILD | WS_VISIBLE, 0, 0, 10, 10, _hwnd, nullptr, _hInst, nullptr);
    _chkAutoStart  = CreateWindowW(L"BUTTON", L"", kCheckStyle, 0, 0, 10, 10, _hwnd, (HMENU)ID_CHK_AUTOSTART, _hInst, nullptr);

    RecreateFonts();
    RegisterTabStops();
    SyncFromController(true);
}

void SettingsWindow::RegisterTabStops() {
    // Reading order. main.cpp's message loop does not call IsDialogMessage(), so the window owns
    // Tab/Shift+Tab navigation itself through ControlSubclassProc().
    _tabStops = { _cmbLang, _btnImport, _btnPause, _btnOpenDir, _listLib,
                  _chkTbEnable, _cmbTbDesktop, _chkTbHideLine, _cmbTbIconStyle,
                  _chkTbDynMax, _cmbTbMax, _chkTbDynStart, _cmbTbStart,
                  _chkMute, _trkVol, _chkFull, _chkMax, _chkBat,
                  _btnCheckCodec, _btnInstallCodec, _chkAutoStart };
    for (HWND h : _tabStops) {
        if (!h) continue;
        SetWindowSubclass(h, ControlSubclassProc, static_cast<UINT_PTR>(GetDlgCtrlID(h)),
                          reinterpret_cast<DWORD_PTR>(this));
    }
}

void SettingsWindow::FocusStep(bool backwards) {
    const int n = static_cast<int>(_tabStops.size());
    if (n == 0) return;
    const HWND cur = GetFocus();
    int idx = -1;
    for (int i = 0; i < n; ++i) {
        if (_tabStops[i] == cur) { idx = i; break; }
    }
    const int start = (idx < 0) ? (backwards ? 0 : n - 1) : idx;
    for (int step = 1; step <= n; ++step) {
        const int j = ((start + (backwards ? -step : step)) % n + n) % n;
        HWND h = _tabStops[j];
        if (h && IsWindow(h) && IsWindowVisible(h) && IsWindowEnabled(h)) {
            SetFocus(h);
            return;
        }
    }
}

void SettingsWindow::FocusFirstControl() {
    if (!_hwnd || _inModalDialog || _sessionEnding) return;
    HWND target = nullptr;
    if (_lastFocus && IsWindow(_lastFocus) && IsWindowVisible(_lastFocus) && IsWindowEnabled(_lastFocus)) {
        target = _lastFocus;
    } else {
        for (HWND h : _tabStops) {
            if (h && IsWindow(h) && IsWindowVisible(h) && IsWindowEnabled(h)) { target = h; break; }
        }
    }
    if (target) SetFocus(target);
}

void SettingsWindow::EnsureControlVisible(HWND ctrl) {
    if (!_hwnd || !ctrl || !_scrollEnabled) return;
    RECT rc{};
    if (!GetWindowRect(ctrl, &rc)) return;
    MapWindowPoints(HWND_DESKTOP, _hwnd, reinterpret_cast<POINT*>(&rc), 2);
    const int pad = S(8);
    if (rc.top < pad) {
        ScrollTo(_scrollY + rc.top - pad);
    } else if (rc.bottom > _viewH - pad) {
        ScrollTo(_scrollY + rc.bottom - _viewH + pad);
    }
}

void SettingsWindow::ScrollTo(int y) {
    if (!_hwnd || !IsWindow(_hwnd)) return;
    const int maxScroll = std::max(0, _contentH - _viewH);
    const int next = std::clamp(y, 0, maxScroll);
    if (next == _scrollY) return;
    _scrollY = next;
    LayoutAllControls();
    // LayoutAllControls() only invalidates when the window is visible; scrolling must repaint the
    // card background immediately so the moved controls do not leave trails behind.
    InvalidateRect(_hwnd, nullptr, FALSE);
    UpdateWindow(_hwnd);
}

void SettingsWindow::ApplyWindowSizeAndScroll(int contentW, int contentH) {
    if (!_hwnd || !IsWindow(_hwnd)) return;

    const DWORD style = static_cast<DWORD>(GetWindowLongPtrW(_hwnd, GWL_STYLE));
    auto calcWindow = [&](bool withScroll) -> SIZE {
        const DWORD st = withScroll ? (style | WS_VSCROLL) : (style & ~WS_VSCROLL);
        RECT r{ 0, 0, contentW, 0 };
        AdjustWindowRectExForDpi(&r, st, FALSE, 0, _dpi);
        return SIZE{ r.right - r.left, r.bottom - r.top };
    };
    const SIZE noSb = calcWindow(false);
    const SIZE withSb = calcWindow(true);
    const int frameH = std::max<int>(0, static_cast<int>(noSb.cy));
    const int sbW = std::max<int>(0, static_cast<int>(withSb.cx) - static_cast<int>(noSb.cx));

    // Never grow past the working area of the monitor the window currently lives on: at 125 %/150 %
    // DPI on small screens the card stack is taller than the screen, so the body scrolls instead.
    int workH = 0;
    if (HMONITOR mon = MonitorFromWindow(_hwnd, MONITOR_DEFAULTTONEAREST)) {
        MONITORINFO mi{ sizeof(mi) };
        if (GetMonitorInfoW(mon, &mi)) workH = mi.rcWork.bottom - mi.rcWork.top;
    }
    if (workH <= 0) {
        RECT wa{};
        if (SystemParametersInfoW(SPI_GETWORKAREA, 0, &wa, 0)) workH = wa.bottom - wa.top;
    }
    if (workH <= 0) workH = S(720);
    const int maxClientH = std::max<int>(S(240), workH - frameH - S(24));

    const bool needScroll = contentH > maxClientH;
    const int viewH = std::min(contentH, maxClientH);
    _contentH = contentH;
    _viewH = viewH;
    _scrollEnabled = needScroll;
    bool styleChanged = false;

    if (needScroll != ((style & WS_VSCROLL) != 0)) {
        const DWORD newStyle = needScroll ? (style | WS_VSCROLL) : (style & ~WS_VSCROLL);
        SetWindowLongPtrW(_hwnd, GWL_STYLE, static_cast<LONG_PTR>(newStyle));
        styleChanged = true;
    }

    const int maxScroll = std::max(0, contentH - viewH);
    _scrollY = std::clamp(_scrollY, 0, maxScroll);
    SCROLLINFO si{ sizeof(si) };
    si.fMask = SIF_RANGE | SIF_PAGE | SIF_POS;
    si.nMin = 0;
    si.nMax = std::max(0, contentH - 1);
    si.nPage = static_cast<UINT>(std::max(0, viewH));
    si.nPos = _scrollY;
    SetScrollInfo(_hwnd, SB_VERT, &si, TRUE);

    const int winW = static_cast<int>(noSb.cx) + (needScroll ? sbW : 0);
    const int winH = viewH + frameH;
    RECT cur{};
    GetWindowRect(_hwnd, &cur);
    // A style flip must go through SWP_FRAMECHANGED so the non-client area (scrollbar) is recalculated.
    if (styleChanged || (cur.right - cur.left) != winW || (cur.bottom - cur.top) != winH) {
        SetWindowPos(_hwnd, nullptr, 0, 0, winW, winH,
                     SWP_NOMOVE | SWP_NOZORDER | SWP_NOACTIVATE | SWP_FRAMECHANGED);
    }
}

void SettingsWindow::LayoutAllControls() {
    if (!_hwnd || !IsWindow(_hwnd) || !_app || _layingOut) return;
    _layingOut = true;

    const auto& lang = _app->Settings().language;

    HDC measureDc = GetDC(_hwnd);
    auto textW = [&](HFONT font, const wchar_t* text) -> int {
        if (!measureDc || !text || !*text) return 0;
        HGDIOBJ oldFont = font ? SelectObject(measureDc, font) : nullptr;
        SIZE sz{};
        GetTextExtentPoint32W(measureDc, text, static_cast<int>(wcslen(text)), &sz);
        if (oldFont) SelectObject(measureDc, oldFont);
        return sz.cx;
    };

    const int arrowW  = std::max<int>(S(17), GetSystemMetricsForDpi(SM_CXVSCROLL, _dpi));
    const int chkBoxW = std::max<int>(S(22), GetSystemMetricsForDpi(SM_CXMENUCHECK, _dpi) + S(8));

    auto fitCombo = [&](HWND combo, HFONT font, std::initializer_list<const char*> keys, int minW) -> int {
        int maxTxt = 0;
        for (const char* k : keys) maxTxt = std::max(maxTxt, textW(font, Tr(k, lang)));
        const int boxW = std::max(minW, maxTxt + arrowW + S(16));
        if (combo) SendMessageW(combo, CB_SETDROPPEDWIDTH, boxW + S(6), 0);
        return boxW;
    };

    const std::initializer_list<const char*> styleKeys = { "TbStyleNormal", "TbStyleClear", "TbStyleBlur", "TbStyleAcrylic" };
    const std::initializer_list<const char*> iconKeys  = { "TbIconAuto", "TbIconLight", "TbIconDark" };
    const std::initializer_list<const char*> langKeys  = { "LangSystem", "LangZh", "LangEn" };

    const int styleCmbW  = fitCombo(_cmbTbDesktop, _fontRegular, styleKeys, S(96));
    fitCombo(_cmbTbMax, _fontRegular, styleKeys, S(96));
    fitCombo(_cmbTbStart, _fontRegular, styleKeys, S(96));
    const int iconCmbW   = fitCombo(_cmbTbIconStyle, _fontRegular, iconKeys, S(96));
    const int langComboW = fitCombo(_cmbLang, _fontSmall, langKeys, S(88));

    const int gapChk = S(6);   // checkbox glyph+text -> following control
    const int gapLbl = S(6);   // label -> following control
    const int boxPadX = S(14);
    const int boxPadY = S(6);
    const int rowStep = S(kRowStep);
    const int btnGap  = S(8);

    const int wEnable   = chkBoxW + textW(_fontRegular, Tr("OptTbEnable", lang)) + gapChk;
    const int wEffect   = textW(_fontRegular, Tr("TbEffectLabel", lang)) + S(2);
    const int wHideLine = chkBoxW + textW(_fontRegular, Tr("OptTbHideLine", lang)) + gapChk;
    const int wIconLbl  = textW(_fontRegular, Tr("TbIconStyleLabel", lang)) + S(2);
    const int wMax      = chkBoxW + textW(_fontRegular, Tr("OptTbMaxEffect", lang)) + gapChk;
    const int wStart    = chkBoxW + textW(_fontRegular, Tr("OptTbStartEffect", lang)) + gapChk;

    // Master group: one switch followed by the effect it applies (the merged "desktop style").
    const int masterRowW = wEnable + S(26) + wEffect + gapLbl + styleCmbW;
    const int rowIconW   = wHideLine + S(28) + wIconLbl + gapLbl + iconCmbW;
    // The two "own effect" rows share one label column so both combo boxes line up.
    const int dynColW    = std::max(wMax, wStart);
    const int rowDynW    = dynColW + gapLbl + styleCmbW;

    const int wImport  = std::max<int>(S(148), textW(_fontBold, Tr("BtnImport", lang)) + S(26));
    const int wPause   = std::max<int>(S(104), textW(_fontRegular, Tr("BtnPause", lang)) + S(26));
    const int wOpenDir = std::max<int>(S(96), textW(_fontRegular, Tr("BtnOpenDir", lang)) + S(26));
    const int rowBtnsW = wImport + btnGap + wPause + btnGap + wOpenDir;
    const int wLibLbl  = textW(_fontSmall, Tr("LibraryLabel", lang));

    const int wMute   = chkBoxW + textW(_fontRegular, Tr("OptMute", lang)) + S(8);
    const int wVolLbl = textW(_fontRegular, Tr("VolLabel", lang)) + S(4);
    const int wVolVal = std::max<int>(S(44), textW(_fontSmall, L"100%") + S(8));
    const int rowVolW = wMute + S(16) + wVolLbl + S(6) + S(120) + S(8) + wVolVal;

    const int wFull    = chkBoxW + textW(_fontRegular, Tr("OptFullscreen", lang)) + S(6);
    const int wMaxChk  = chkBoxW + textW(_fontRegular, Tr("OptMaximized", lang)) + S(6);
    const int wBatChk  = chkBoxW + textW(_fontRegular, Tr("OptBattery", lang)) + S(6);
    const int rowGuardW = wMaxChk + S(20) + wBatChk;

    const int wCheck   = std::max<int>(S(148), textW(_fontRegular, Tr("BtnCheckCodec", lang)) + S(26));
    const int wInstall = std::max<int>(S(156), textW(_fontBold, Tr("BtnInstallCodec", lang)) + S(26));
    const int rowCodecW = std::max<int>(wCheck + S(12) + wInstall,
                                        textW(_fontSmall, Tr("CodecAllOk", lang)) + S(8));

    const int wAutoStart = chkBoxW + textW(_fontRegular, Tr("OptAutoStart", lang)) + S(8);

    const int wStatusTs = std::max({ textW(_fontSmall, Tr("StatusRunning", lang)),
                                     textW(_fontSmall, Tr("StatusLoading", lang)),
                                     textW(_fontSmall, Tr("StatusFailed", lang)),
                                     textW(_fontSmall, Tr("StatusPaused", lang)),
                                     textW(_fontSmall, Tr("StatusIdle", lang)) }) + S(8);
    const int wNoWp     = std::max<int>(wStatusTs, textW(_fontSmall, Tr("NoWallpaper", lang)) + S(8));

    const int langLblW = textW(_fontSmall, Tr("LangLabel", lang)) + S(4);
    const int topBarW  = std::max<int>(S(120), wStatusTs) + S(12) + langLblW + S(6) + langComboW;

    const int wSecWp    = textW(_fontBold, Tr("SecWallpaper", lang));
    const int wSecTb    = textW(_fontBold, Tr("SecTaskbar", lang));
    const int wSecAudio = textW(_fontBold, Tr("SecAudioPerf", lang));
    const int wSecCodec = textW(_fontBold, Tr("SecCodec", lang));
    const int wSecGen   = textW(_fontBold, Tr("SecGeneral", lang));

    const int cw = std::max<int>(S(kMinContentW),
                                 std::max({ masterRowW + boxPadX * 2, rowIconW, rowDynW, rowBtnsW, wLibLbl,
                                            rowVolW, wFull, rowGuardW, rowCodecW, wAutoStart, wNoWp,
                                            topBarW, wSecWp, wSecTb, wSecAudio, wSecCodec, wSecGen }));

    const int margin = S(kMargin);
    const int padX   = S(kCardPadX);
    const int cardW  = cw + padX * 2;
    const int x      = margin + padX;
    const int right  = x + cw;

    HDWP hdwp = BeginDeferWindowPos(40);
    auto place = [&](HWND ctrl, int cx, int cy, int w, int h) {
        if (!ctrl) return;
        const int py = cy - _scrollY;
        if (hdwp) {
            HDWP next = DeferWindowPos(hdwp, ctrl, nullptr, cx, py, w, h,
                                       SWP_NOZORDER | SWP_NOACTIVATE | SWP_NOREDRAW);
            if (next) { hdwp = next; return; }
            // Deferred batch failed: flush what it holds, then fall back to direct moves.
            EndDeferWindowPos(hdwp);
            hdwp = nullptr;
        }
        if (IsWindow(ctrl)) MoveWindow(ctrl, cx, py, w, h, FALSE);
    };

    // ---- top bar: status (left) + language (right, aligned with the card edge) ----
    const int topY      = S(10);
    const int langCmbX  = right - langComboW;
    const int langLblX  = langCmbX - S(6) - langLblW;
    const int statusW   = std::max<int>(S(120), langLblX - x - S(12));
    place(_lblStatus, x,       topY + S(4), statusW,  S(20));
    place(_lblLang,   langLblX, topY + S(4), langLblW, S(20));
    place(_cmbLang,   langCmbX, topY,        langComboW, S(kComboDropH));

    // ---- card 0: wallpaper & local library ----
    const int c0Top = S(kTitleBarH);
    int y = c0Top + S(kCardPadTop);
    place(_lblSecWp, x, y, cw, S(20));
    y += S(20);
    place(_lblCurWp, x, y, cw, S(20));
    y += S(20);
    place(_btnImport,  x,                                        y, wImport,  S(kButtonH));
    place(_btnPause,   x + wImport + btnGap,                     y, wPause,   S(kButtonH));
    place(_btnOpenDir, x + wImport + btnGap + wPause + btnGap,   y, wOpenDir, S(kButtonH));
    y += S(kButtonH) + S(8);
    place(_lblLib,  x, y, cw, S(20));
    y += S(22);
    place(_listLib, x, y, cw, S(kListH));
    y += S(kListH) + S(kCardPadBottom);
    const int c0Bot = y;
    _cardRects[0] = { margin, c0Top, margin + cardW, c0Bot };

    // ---- card 1: taskbar transparency (master switch + its effect framed as one group) ----
    const int c1Top = c0Bot + S(kCardGap);
    y = c1Top + S(kCardPadTop);
    place(_lblSecTaskbar, x, y, cw, S(20));
    y += S(20);

    const int boxTop   = y;
    const int boxRight = std::min(right, x + masterRowW + boxPadX * 2);
    const int rowY     = boxTop + boxPadY;
    const int innerX   = x + boxPadX;
    place(_chkTbEnable,  innerX, rowY + S(1), wEnable, S(kCheckH));
    place(_lblTbDesktop, innerX + wEnable + S(26), rowY + S(3), wEffect, S(20));
    place(_cmbTbDesktop, innerX + wEnable + S(26) + wEffect + gapLbl, rowY, styleCmbW, S(kComboDropH));
    const int boxBot = rowY + S(26) + boxPadY;
    _masterBox = { x, boxTop, boxRight, boxBot };
    y = boxBot + S(6);

    // Row: hide the top border line · taskbar icon style (combo aligned with the card edge)
    place(_chkTbHideLine, x, y + S(1), wHideLine, S(kCheckH));
    const int iconCmbX = right - iconCmbW;
    place(_lblTbIconStyle, iconCmbX - gapLbl - wIconLbl, y + S(3), wIconLbl, S(20));
    place(_cmbTbIconStyle, iconCmbX, y, iconCmbW, S(kComboDropH));
    y += rowStep;

    // Row: own effect while a window is maximized
    place(_chkTbDynMax, x, y + S(1), wMax, S(kCheckH));
    place(_cmbTbMax, x + dynColW + gapLbl, y, styleCmbW, S(kComboDropH));
    y += rowStep;

    // Row: own effect while the Start menu is open
    place(_chkTbDynStart, x, y + S(1), wStart, S(kCheckH));
    place(_cmbTbStart, x + dynColW + gapLbl, y, styleCmbW, S(kComboDropH));
    y += S(26) + S(kCardPadBottom);
    const int c1Bot = y;
    _cardRects[1] = { margin, c1Top, margin + cardW, c1Bot };

    // ---- card 2: audio & power saving ----
    const int c2Top = c1Bot + S(kCardGap);
    y = c2Top + S(kCardPadTop);
    place(_lblSecAudioPerf, x, y, cw, S(20));
    y += S(20);
    const int volLblX  = x + wMute + S(16);
    const int trkX     = volLblX + wVolLbl + S(6);
    const int volValX  = right - wVolVal;
    const int trkW     = std::max<int>(S(120), volValX - trkX - S(8));
    place(_chkMute,   x,        y + S(1), wMute,   S(kCheckH));
    place(_lblVol,    volLblX,  y + S(3), wVolLbl, S(20));
    place(_trkVol,    trkX,     y,        trkW,    S(26));
    place(_lblVolVal, volValX,  y + S(3), wVolVal, S(20));
    y += S(26);
    place(_chkFull, x, y, cw, S(kCheckH));
    y += S(22);
    place(_chkMax, x,                   y, wMaxChk, S(kCheckH));
    place(_chkBat, x + wMaxChk + S(20), y, wBatChk, S(kCheckH));
    y += S(kCheckH) + S(kCardPadBottom);
    const int c2Bot = y;
    _cardRects[2] = { margin, c2Top, margin + cardW, c2Bot };

    // ---- card 3: video codecs ----
    const int c3Top = c2Bot + S(kCardGap);
    y = c3Top + S(kCardPadTop);
    place(_lblSecCodec, x, y, cw, S(20));
    y += S(20);
    place(_btnCheckCodec,   x,               y, wCheck,   S(kButtonH));
    place(_btnInstallCodec, x + wCheck + S(12), y, wInstall, S(kButtonH));
    y += S(kButtonH) + S(6);
    place(_lblCodecStatus, x, y, cw, S(20));
    y += S(20) + S(kCardPadBottom);
    const int c3Bot = y;
    _cardRects[3] = { margin, c3Top, margin + cardW, c3Bot };

    // ---- card 4: general ----
    const int c4Top = c3Bot + S(kCardGap);
    y = c4Top + S(kCardPadTop);
    place(_lblSecGeneral, x, y, cw, S(20));
    y += S(20);
    place(_chkAutoStart, x, y, wAutoStart, S(kCheckH));
    y += S(kCheckH) + S(kCardPadBottom);
    _cardRects[4] = { margin, c4Top, margin + cardW, y };

    if (hdwp) EndDeferWindowPos(hdwp);
    if (measureDc) ReleaseDC(_hwnd, measureDc);

    _layingOut = false;

    ApplyWindowSizeAndScroll(cardW + margin * 2, y + S(kCardGap));

    if (IsWindowVisible(_hwnd)) {
        RedrawWindow(_hwnd, nullptr, nullptr, RDW_INVALIDATE | RDW_UPDATENOW | RDW_ALLCHILDREN);
    }
}

void SettingsWindow::ApplyTitleBarDarkMode() {
    if (!_hwnd || !IsWindow(_hwnd)) return;
    BOOL dark = _isDark ? TRUE : FALSE;
    // 20 = DWMWA_USE_IMMERSIVE_DARK_MODE (Win10 2004+); 19 is the same attribute on 1809-1909.
    if (FAILED(DwmSetWindowAttribute(_hwnd, 20, &dark, sizeof(dark)))) {
        DwmSetWindowAttribute(_hwnd, 19, &dark, sizeof(dark));
    }
}

void SettingsWindow::PrepareForAppExit() {
    _sessionEnding = true;
    if (_inModalDialog && _hwnd) {
        HWND popup = GetLastActivePopup(_hwnd);
        if (popup && popup != _hwnd) PostMessageW(popup, WM_CLOSE, 0, 0);
    }
}

void SettingsWindow::ShowOrActivate() {
    if (!_app || _sessionEnding) return;

    if (_hwnd && IsWindow(_hwnd)) {
        ShowWindow(_hwnd, SW_RESTORE);
        HWND fgTarget = GetLastActivePopup(_hwnd);
        SetForegroundWindow((fgTarget && IsWindow(fgTarget)) ? fgTarget : _hwnd);
        if (!_inModalDialog) {
            SyncFromController(true);
            FocusFirstControl();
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
    _scrollY = 0;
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
        // Without a small icon the title bar falls back to a default glyph at some DPIs.
        wc.hIconSm = static_cast<HICON>(LoadImageW(_hInst, MAKEINTRESOURCEW(IDI_APP_ICON), IMAGE_ICON,
                                                   GetSystemMetrics(SM_CXSMICON), GetSystemMetrics(SM_CYSMICON),
                                                   LR_SHARED));
        if (RegisterClassExW(&wc)) classRegistered = true;
    }

    // WS_CLIPCHILDREN keeps the card painting from flickering underneath the controls. The final
    // size is decided by LayoutAllControls() once the text has been measured, so this is only a seed.
    const DWORD style = WS_OVERLAPPED | WS_CAPTION | WS_SYSMENU | WS_MINIMIZEBOX | WS_CLIPCHILDREN;
    RECT rc{ 0, 0, S(520), S(560) };
    AdjustWindowRectExForDpi(&rc, style, FALSE, 0, _dpi);

    int w = std::min<int>(rc.right - rc.left, workArea.right - workArea.left - 24);
    int h = std::min<int>(rc.bottom - rc.top, workArea.bottom - workArea.top - 24);
    int sx = workArea.left + ((workArea.right - workArea.left) - w) / 2;
    int sy = workArea.top + ((workArea.bottom - workArea.top) - h) / 2;

    _hwnd = CreateWindowExW(0, kSettingsClass, Tr("SettingsTitle", _app->Settings().language),
                            style, sx, sy, w, h, nullptr, nullptr, _hInst, this);
    if (!_hwnd) {
        ReleaseGdiObjects();
        return;
    }

    ApplyTitleBarDarkMode();
    int corner = 2;  // DWMWCP_ROUND
    DwmSetWindowAttribute(_hwnd, 33, &corner, sizeof(corner));

    // WM_CREATE already ran the first layout, so the real size is known: re-center on the monitor
    // under the cursor instead of keeping the provisional top-left corner.
    RECT wr{};
    if (GetWindowRect(_hwnd, &wr)) {
        const int realW = wr.right - wr.left;
        const int realH = wr.bottom - wr.top;
        const int cx = workArea.left + ((workArea.right - workArea.left) - realW) / 2;
        const int cy = workArea.top + ((workArea.bottom - workArea.top) - realH) / 2;
        SetWindowPos(_hwnd, nullptr, cx, cy, 0, 0, SWP_NOSIZE | SWP_NOZORDER | SWP_NOACTIVATE);
    }

    ShowWindow(_hwnd, SW_SHOW);
    UpdateWindow(_hwnd);
    FocusFirstControl();
}

void SettingsWindow::PaintCards(HDC hdc) {
    RECT client{};
    GetClientRect(_hwnd, &client);
    FillRect(hdc, &client, _bgBrush);

    const int offset = _scrollY;
    HGDIOBJ oldPen = SelectObject(hdc, _cardBorderPen);
    HGDIOBJ oldBrush = SelectObject(hdc, _cardBgBrush);
    const int rad = S(10);
    for (const RECT& r : _cardRects) {
        RECT rr{ r.left, r.top - offset, r.right, r.bottom - offset };
        if (rr.bottom <= client.top || rr.top >= client.bottom) continue;
        RoundRect(hdc, rr.left, rr.top, rr.right, rr.bottom, rad, rad);
    }

    // Frame around the merged "enable + effect" group so it reads as one setting.
    if (_masterBox.right > _masterBox.left && _masterBox.bottom > _masterBox.top) {
        RECT g{ _masterBox.left, _masterBox.top - offset, _masterBox.right, _masterBox.bottom - offset };
        if (g.bottom > client.top && g.top < client.bottom) {
            SelectObject(hdc, _accentPen);
            SelectObject(hdc, GetStockObject(HOLLOW_BRUSH));
            const int grad = S(8);
            RoundRect(hdc, g.left, g.top, g.right, g.bottom, grad, grad);
            SelectObject(hdc, _cardBgBrush);
        }
    }
    SelectObject(hdc, oldBrush);
    SelectObject(hdc, oldPen);
}

void SettingsWindow::UpdateTaskbarControlStates() {
    if (!_hwnd || !_app) return;
    const auto& s = _app->Settings();
    const BOOL on = s.taskbarEnabled ? TRUE : FALSE;
    // The master switch itself always stays available; everything it owns follows it, and the
    // effect combo keeps showing the stored style while disabled so the default is never lost.
    EnableWindow(_cmbTbDesktop, on);
    EnableWindow(_chkTbHideLine, on);
    EnableWindow(_cmbTbIconStyle, on);
    EnableWindow(_chkTbDynMax, on);
    EnableWindow(_cmbTbMax, (on && s.taskbarDynamicMaximized) ? TRUE : FALSE);
    EnableWindow(_chkTbDynStart, on);
    EnableWindow(_cmbTbStart, (on && s.taskbarDynamicStart) ? TRUE : FALSE);
    if (IsWindowVisible(_hwnd)) {
        RedrawWindow(_hwnd, nullptr, nullptr, RDW_INVALIDATE | RDW_ALLCHILDREN);
    }
}

void SettingsWindow::SyncStatusOnly() {
    if (!_hwnd || !_app || _sessionEnding) return;
    const auto& lang = _app->Settings().language;
    const char* key = _app->HasWallpaperError() ? "StatusFailed" :
        !_app->HasActiveWallpaper() ? "StatusIdle" :
        _app->IsEffectivelyPaused() ? "StatusPaused" :
        _app->IsWallpaperLoading() ? "StatusLoading" : "StatusRunning";
    SetWindowTextW(_lblStatus, Tr(key, lang));
    EnableWindow(_btnPause, _app->HasActiveWallpaper());
}

void SettingsWindow::SyncFromController(bool refreshLibrary) {
    if (!_hwnd || !IsWindow(_hwnd) || !_app) return;
    if (_sessionEnding) return;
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
    if (!_hwnd || !_app) return;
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
    if (!_hwnd || !_app) return;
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
    SetWindowTextW(_lblTbDesktop, Tr("TbEffectLabel", lang));
    SetWindowTextW(_chkTbHideLine, Tr("OptTbHideLine", lang));
    SetWindowTextW(_lblTbIconStyle, Tr("TbIconStyleLabel", lang));
    SetWindowTextW(_chkTbDynMax, Tr("OptTbMaxEffect", lang));
    SetWindowTextW(_chkTbDynStart, Tr("OptTbStartEffect", lang));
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
    const int sel = (lang == L"zh-CN") ? 1 : (lang == L"en-US" ? 2 : 0);
    SendMessageW(_cmbLang, CB_SETCURSEL, sel, 0);

    RecreateFonts();        // English uses Segoe UI, Chinese uses Microsoft YaHei UI
    LayoutAllControls();
}

void SettingsWindow::RefreshLibrary() {
    if (!_hwnd || !_app || _sessionEnding) return;
    _libraryFiles = ListLocalWallpapers();
    SendMessageW(_listLib, LB_RESETCONTENT, 0, 0);
    int activeIdx = -1;
    for (size_t i = 0; i < _libraryFiles.size(); ++i) {
        auto rel = ToPortablePath(_libraryFiles[i]);
        bool active = (_wcsicmp(rel.c_str(), _app->Settings().activeWallpaper.c_str()) == 0);
        if (active) activeIdx = static_cast<int>(i);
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
    for (int i = 0; i < 6; ++i) {
        if (isCanceled()) return 0;
        Sleep(30);
    }
    if (isCanceled()) return 0;

    // Temporary file sits next to the final name (same volume => the commit below is a rename) and is
    // recognisable by the SettingsStore startup sweep: ".leapaper-import-<pid>-<tid>.tmp".
    const fs::path tmp = GetWallpapersDir() / (L".leapaper-import-" + std::to_wstring(GetCurrentProcessId()) + L"-" +
                                               std::to_wstring(GetCurrentThreadId()) + L".tmp");
    // Never adopt a file we did not create: a stale orphan is left for CleanInterruptedImports().
    const BOOL copied = CopyFileExW(args->src.c_str(), tmp.c_str(), nullptr, nullptr,
                                    args->cancelFlag ? args->cancelFlag.get() : nullptr,
                                    COPY_FILE_FAIL_IF_EXISTS);
    if (copied && !isCanceled()) {
        // No MOVEFILE_REPLACE_EXISTING: if something else claimed the destination meanwhile we drop
        // our copy instead of overwriting a file this process does not own.
        if (MoveFileExW(tmp.c_str(), args->dest.c_str(), 0)) {
            guard.succeeded = true;
            guard.PostNow();
            return 0;
        }
    }
    const DWORD copyError = copied ? ERROR_SUCCESS : GetLastError();
    if (copyError != ERROR_FILE_EXISTS && copyError != ERROR_ALREADY_EXISTS) DeleteFileW(tmp.c_str());
    guard.PostNow();
    return 0;
}

void SettingsWindow::OnChooseVideo() {
    if (!_hwnd || !_app || _sessionEnding) return;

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
    // Session end / window teardown can happen while the dialog's modal loop is running: in that case
    // _app and the controls may already be going away, so do not touch anything else.
    if (_sessionEnding || !dialogOk || !_hwnd || !IsWindow(_hwnd) || !_app) return;

    fs::path src(fileBuf);
    fs::path dest = GetWallpapersDir() / src.filename();
    std::error_code ec;
    if (fs::equivalent(src, dest, ec)) {
        _app->ApplyWallpaper(dest);
        return;
    }

    // Cancel the previous copy. Its reserved name stays reserved until completion.
    std::shared_ptr<BOOL> cancelFlag = _app->BeginNewImportCancelFlag();

    std::error_code ecDst;
    if (fs::exists(dest, ecDst) || ecDst || _app->IsImportDestPending(dest)) {
        // Matching a few sampled blocks is not proof two video files are identical.
        // Reuse only an identical file identity (above); otherwise give the import its own name.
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

    // Start loading directly from the source, then copy into the portable library in the background.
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
    _tabStops.clear();
    _lastFocus = nullptr;
    _scrollY = 0;
    _contentH = 0;
    _viewH = 0;
    _scrollEnabled = false;
}

LRESULT CALLBACK SettingsWindow::ControlSubclassProc(HWND hwnd, UINT msg, WPARAM wParam, LPARAM lParam,
                                                     UINT_PTR /*uIdSubclass*/, DWORD_PTR dwRefData) {
    auto* self = reinterpret_cast<SettingsWindow*>(dwRefData);
    if (!self) return DefSubclassProc(hwnd, msg, wParam, lParam);

    switch (msg) {
    case WM_SETFOCUS:
        self->_lastFocus = hwnd;
        self->EnsureControlVisible(hwnd);
        break;

    case WM_MOUSEWHEEL:
        // Combo boxes change their selection on wheel and trackbars move on wheel. Forward the wheel
        // to the page instead so scrolling the settings never silently rewrites a setting.
        if (IsClassName(hwnd, L"ComboBox") || IsClassName(hwnd, TRACKBAR_CLASSW)) {
            SendMessageW(GetParent(hwnd), WM_MOUSEWHEEL, wParam, lParam);
            return 0;
        }
        break;

    case WM_KEYDOWN:
        switch (wParam) {
        case VK_TAB:
            self->FocusStep((GetKeyState(VK_SHIFT) & 0x8000) != 0);
            return 0;
        case VK_RETURN:
            if (IsClassName(hwnd, L"Button")) {
                SendMessageW(hwnd, BM_CLICK, 0, 0);
                return 0;
            }
            break;
        case VK_PRIOR:
        case VK_NEXT:
            if (self->_scrollEnabled && IsClassName(hwnd, L"Button")) {
                const int page = std::max<int>(self->S(64), self->_viewH - self->S(32));
                self->ScrollTo(self->_scrollY + (wParam == VK_PRIOR ? -page : page));
                return 0;
            }
            break;
        default:
            break;
        }
        break;

    case WM_CHAR:
        // Swallow the characters TranslateMessage() derives from Tab/Enter so the controls never see them.
        if (wParam == L'\t' || wParam == L'\r' || wParam == L'\n') return 0;
        break;

    default:
        break;
    }
    return DefSubclassProc(hwnd, msg, wParam, lParam);
}

LRESULT CALLBACK SettingsWindow::WndProc(HWND hwnd, UINT msg, WPARAM wParam, LPARAM lParam) {
    SettingsWindow* self = nullptr;
    if (msg == WM_NCCREATE) {
        auto* cs = reinterpret_cast<CREATESTRUCTW*>(lParam);
        self = reinterpret_cast<SettingsWindow*>(cs->lpCreateParams);
        SetWindowLongPtrW(hwnd, GWLP_USERDATA, reinterpret_cast<LONG_PTR>(self));
        if (self) self->_hwnd = hwnd;
    } else {
        self = reinterpret_cast<SettingsWindow*>(GetWindowLongPtrW(hwnd, GWLP_USERDATA));
    }
    if (msg == WM_NCDESTROY) {
        SetWindowLongPtrW(hwnd, GWLP_USERDATA, 0);
        if (self) {
            self->_hwnd = nullptr;
            self->ResetChildHandles();
            self->ReleaseGdiObjects();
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

    case WM_ACTIVATE:
        // Make Tab work as soon as the window is activated, without stealing focus from a modal dialog.
        if (LOWORD(wParam) != WA_INACTIVE && !_inModalDialog) {
            HWND focus = GetFocus();
            if (!focus || !IsChild(hwnd, focus)) FocusFirstControl();
        }
        return 0;

    case WM_SETFOCUS:
        // Clicking the card background (or Alt+Tab) focuses the window itself; hand the keyboard to
        // the control column so Tab/arrow keys always have a starting point.
        if (!_inModalDialog && !_sessionEnding) FocusFirstControl();
        return 0;

    case WM_DPICHANGED: {
        const UINT nextDpi = HIWORD(wParam) ? HIWORD(wParam) : LOWORD(wParam);
        if (nextDpi >= 96) _dpi = nextDpi;
        RecreateFonts();
        if (auto* suggested = reinterpret_cast<const RECT*>(lParam)) {
            SetWindowPos(hwnd, nullptr, suggested->left, suggested->top, 0, 0,
                         SWP_NOSIZE | SWP_NOZORDER | SWP_NOACTIVATE);
        }
        // LayoutAllControls() re-derives the whole size for the new DPI and keeps the position above.
        LayoutAllControls();
        return 0;
    }

    case WM_SETTINGCHANGE: {
        if (lParam != 0 && _wcsicmp(reinterpret_cast<const wchar_t*>(lParam), L"ImmersiveColorSet") == 0) {
            const bool nextDark = IsWindowsDarkTheme();
            if (nextDark != _isDark) {
                _isDark = nextDark;
                ApplyTitleBarDarkMode();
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
        if (mis && IsOwnerDrawComboId(static_cast<int>(mis->CtlID))) {
            mis->itemHeight = static_cast<UINT>(static_cast<int>(mis->CtlID) == ID_CMB_LANG ? S(22) : S(24));
            return TRUE;
        }
        break;
    }

    case WM_DRAWITEM: {
        auto* dis = reinterpret_cast<DRAWITEMSTRUCT*>(lParam);
        if (!dis || !IsOwnerDrawComboId(static_cast<int>(dis->CtlID))) break;

        HDC hdc = dis->hDC;
        const bool selected = (dis->itemState & ODS_SELECTED) != 0;
        const bool disabled = (dis->itemState & ODS_DISABLED) != 0;
        const bool inEdit   = (dis->itemState & ODS_COMBOBOXEDIT) != 0;
        const bool focused  = (dis->itemState & ODS_FOCUS) != 0;

        COLORREF bg;
        if (disabled) {
            bg = _isDark ? RGB(30, 34, 42) : RGB(244, 246, 249);
        } else if (selected && !inEdit) {
            bg = _isDark ? RGB(52, 92, 150) : RGB(224, 238, 255);
        } else {
            bg = _isDark ? RGB(36, 41, 52) : RGB(255, 255, 255);
        }
        const COLORREF fg = disabled ? (_isDark ? RGB(106, 114, 128) : RGB(150, 158, 170))
                                     : (_isDark ? RGB(238, 241, 246) : RGB(24, 28, 36));

        FillRectColor(hdc, dis->rcItem, bg);

        // Some combos report the selection field as itemID -1; draw the current selection in that
        // case so the field is never left blank.
        UINT itemId = dis->itemID;
        if (itemId == static_cast<UINT>(-1)) {
            const LRESULT sel = SendMessageW(dis->hwndItem, CB_GETCURSEL, 0, 0);
            if (sel >= 0 && sel != CB_ERR) itemId = static_cast<UINT>(sel);
        }
        if (itemId != static_cast<UINT>(-1)) {
            const LRESULT len = SendMessageW(dis->hwndItem, CB_GETLBTEXTLEN, itemId, 0);
            if (len > 0 && len < 512) {
                std::wstring text(static_cast<size_t>(len) + 1, L'\0');
                if (SendMessageW(dis->hwndItem, CB_GETLBTEXT, itemId, reinterpret_cast<LPARAM>(text.data())) != CB_ERR) {
                    RECT textRc = dis->rcItem;
                    textRc.left  += S(5);
                    textRc.right -= S(2);
                    SetBkMode(hdc, TRANSPARENT);
                    SetTextColor(hdc, fg);
                    HGDIOBJ oldFont = SelectObject(hdc, static_cast<int>(dis->CtlID) == ID_CMB_LANG ? _fontSmall : _fontRegular);
                    DrawTextW(hdc, text.c_str(), static_cast<int>(len), &textRc,
                              DT_LEFT | DT_VCENTER | DT_SINGLELINE | DT_NOPREFIX);
                    SelectObject(hdc, oldFont);
                }
            }
        }

        // Keyboard users need to see which combo has focus: the themed field draws no focus cue of
        // its own once the background is owner-drawn.
        if (focused && inEdit && !disabled) {
            RECT fr = dis->rcItem;
            HGDIOBJ oldPen = SelectObject(hdc, _accentPen);
            HGDIOBJ oldBrush = SelectObject(hdc, GetStockObject(HOLLOW_BRUSH));
            Rectangle(hdc, fr.left + S(1), fr.top + S(1), fr.right - S(1), fr.bottom - S(1));
            SelectObject(hdc, oldBrush);
            SelectObject(hdc, oldPen);
        }
        return TRUE;
    }

    case WM_CTLCOLORSTATIC:
    case WM_CTLCOLORBTN: {
        HDC hdc = (HDC)wParam;
        HWND ctrl = (HWND)lParam;
        const bool isHeader  = (ctrl == _lblStatus || ctrl == _lblLang);
        const bool isSection = (ctrl == _lblSecWp || ctrl == _lblSecTaskbar || ctrl == _lblSecAudioPerf ||
                                ctrl == _lblSecCodec || ctrl == _lblSecGeneral);
        const bool isMuted   = (ctrl == _lblStatus || ctrl == _lblLang || ctrl == _lblCurWp ||
                                ctrl == _lblLib || ctrl == _lblCodecStatus || ctrl == _lblVolVal);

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

    case WM_VSCROLL: {
        if (!_scrollEnabled) return 0;
        SCROLLINFO si{ sizeof(si) };
        si.fMask = SIF_ALL;
        GetScrollInfo(hwnd, SB_VERT, &si);
        int pos = si.nPos;
        const int lineStep = S(28);
        const int pageStep = std::max<int>(S(64), static_cast<int>(si.nPage) - S(28));
        switch (LOWORD(wParam)) {
        case SB_TOP:        pos = si.nMin; break;
        case SB_BOTTOM:     pos = si.nMax; break;
        case SB_LINEUP:     pos -= lineStep; break;
        case SB_LINEDOWN:   pos += lineStep; break;
        case SB_PAGEUP:     pos -= pageStep; break;
        case SB_PAGEDOWN:   pos += pageStep; break;
        case SB_THUMBTRACK:
        case SB_THUMBPOSITION: pos = si.nTrackPos; break;
        default: break;
        }
        ScrollTo(pos);
        return 0;
    }

    case WM_MOUSEWHEEL: {
        if (!_scrollEnabled) break;
        UINT lines = 3;
        SystemParametersInfoW(SPI_GETWHEELSCROLLLINES, 0, &lines, 0);
        if (lines == 0) return 0;
        const int delta = GET_WHEEL_DELTA_WPARAM(wParam);
        const int step = S(28) * static_cast<int>(std::min<UINT>(lines, 20));
        ScrollTo(_scrollY - (delta * step) / WHEEL_DELTA);
        return 0;
    }

    case WM_HSCROLL:
        if (!_syncing && (HWND)lParam == _trkVol) {
            const int vol = (int)SendMessageW(_trkVol, TBM_GETPOS, 0, 0);
            SetWindowTextW(_lblVolVal, (std::to_wstring(vol) + L"%").c_str());
            // Keyboard/click moves end with TB_LINEUP/TB_PAGEDOWN/TB_TOP/... and never send
            // TB_ENDTRACK, so persisting only on ENDTRACK used to drop arrow-key volume changes.
            const WORD code = LOWORD(wParam);
            const bool persist = (code == TB_ENDTRACK || code == SB_ENDSCROLL ||
                                  code == TB_LINEUP || code == TB_LINEDOWN ||
                                  code == TB_PAGEUP || code == TB_PAGEDOWN ||
                                  code == TB_TOP || code == TB_BOTTOM ||
                                  code == TB_THUMBPOSITION);
            _app->SetVolumeLive(vol, persist);
        }
        return 0;

    case WM_COMMAND: {
        if (_syncing) return 0;
        const int id = LOWORD(wParam);
        const int code = HIWORD(wParam);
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
            // Only the master flag changes here. taskbarDesktopStyle keeps its stored value so
            // turning the switch off and on again restores the user's effect (and the app default).
            _app->Settings().taskbarEnabled = (SendMessageW(_chkTbEnable, BM_GETCHECK, 0, 0) == BST_CHECKED);
            UpdateTaskbarControlStates();
            _app->ApplySettingsChanged();
            break;
        case ID_CMB_TB_DESKTOP:
            if (code == CBN_SELCHANGE) {
                const int sel = (int)SendMessageW(_cmbTbDesktop, CB_GETCURSEL, 0, 0);
                _app->Settings().taskbarDesktopStyle = std::clamp(sel, 0, 3);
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
                const int sel = (int)SendMessageW(_cmbTbMax, CB_GETCURSEL, 0, 0);
                _app->Settings().taskbarMaximizedStyle = std::clamp(sel, 0, 3);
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
                const int sel = (int)SendMessageW(_cmbTbStart, CB_GETCURSEL, 0, 0);
                _app->Settings().taskbarStartStyle = std::clamp(sel, 0, 3);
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
                const int sel = (int)SendMessageW(_cmbTbIconStyle, CB_GETCURSEL, 0, 0);
                _app->Settings().taskbarIconStyle = std::clamp(sel, 0, 2);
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
                const int sel = (int)SendMessageW(_cmbLang, CB_GETCURSEL, 0, 0);
                _app->Settings().language = (sel == 1) ? L"zh-CN" : (sel == 2 ? L"en-US" : L"system");
                _app->ApplySettingsChanged(true);
            }
            break;
        default:
            break;
        }
        return 0;
    }

    case WM_QUERYENDSESSION:
        return TRUE;

    case WM_ENDSESSION:
        if (wParam) PrepareForAppExit();
        return 0;

    case WM_CLOSE:
        if (_inModalDialog) return 0;  // let the modal call stack finish first
        DestroyWindow(hwnd);
        return 0;

    case WM_DESTROY:
        _libraryFiles.clear();
        _libraryFiles.shrink_to_fit();
        _lastCodecResult.codecs.clear();
        _lastCodecResult.codecs.shrink_to_fit();
        _appliedLang.clear();
        return 0;

    default:
        break;
    }
    return DefWindowProcW(hwnd, msg, wParam, lParam);
}

} // namespace leapaper
