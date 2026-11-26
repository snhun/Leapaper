#include "settings_window.h"
#include "desktop_host.h"
#include "localization.h"
#include "resource.h"
#include <commctrl.h>
#include <commdlg.h>
#include <dwmapi.h>
#include <shellapi.h>
#include <algorithm>
#include <iterator>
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
// A combo's selection field is drawn with a 6 px frame around the height passed to
// CB_SETITEMHEIGHT(-1), so a 20 px field is exactly 26 px tall on screen. The row height matches
// that total: a checkbox, its label and the combo field then share one baseline.
constexpr int kMargin         = 12;   // window edge -> card edge
constexpr int kCardPadX       = 16;   // card edge -> card content
constexpr int kCardPadTop     = 10;
constexpr int kCardPadBottom  = 8;
constexpr int kCardGap        = 8;    // card -> card
constexpr int kRowH           = 26;   // one label/checkbox/combo row (matches the field + frame)
constexpr int kComboFieldH    = 20;   // combo selection field content (CB_SETITEMHEIGHT -1)
constexpr int kComboItemH     = 24;   // combo list item
constexpr int kComboDropH     = 120;  // combo window height: field + drop-down list
constexpr int kButtonH        = 28;
constexpr int kListH          = 56;
constexpr int kTopInset       = 10;   // window top -> status strip
constexpr int kTopBarH        = 24;   // status strip height
constexpr int kMinContentW    = 360;  // keeps the layout from collapsing into a narrow column

const wchar_t* UiFontFamily(const std::wstring& langPref) {
    // Chinese UI needs YaHei's CJK metrics; English reads better with the native Segoe UI.
    return IsChineseUi(langPref) ? L"Microsoft YaHei UI" : L"Segoe UI";
}

bool IsCtrlEnabled(HWND ctrl) {
    return ctrl && IsWindowEnabled(ctrl) != FALSE;
}

bool IsCheckboxId(int id) {
    switch (id) {
    case ID_CHK_TB_ENABLE:
    case ID_CHK_TB_DYN_MAX:
    case ID_CHK_TB_DYN_START:
    case ID_CHK_TB_HIDE_LINE:
    case ID_CHK_MUTE:
    case ID_CHK_FULL:
    case ID_CHK_MAX:
    case ID_CHK_BAT:
    case ID_CHK_AUTOSTART:
        return true;
    default:
        return false;
    }
}

// SetWindowTextW() invalidates the control even when the text did not change; the status line is
// refreshed from several events per second, so compare first.
void SetTextIfChanged(HWND ctrl, const wchar_t* text) {
    if (!ctrl || !text) return;
    wchar_t current[512]{};
    const int len = GetWindowTextW(ctrl, current, static_cast<int>(std::size(current)));
    if (len > 0 && wcscmp(current, text) == 0) return;
    SetWindowTextW(ctrl, text);
}

// BM_SETCHECK alone does not repaint a checkbox reliably once custom drawing is in play.
void SetCheckState(HWND ctrl, bool checked) {
    if (!ctrl) return;
    const LRESULT want = checked ? BST_CHECKED : BST_UNCHECKED;
    if (SendMessageW(ctrl, BM_GETCHECK, 0, 0) == want) return;
    SendMessageW(ctrl, BM_SETCHECK, want, 0);
    InvalidateRect(ctrl, nullptr, FALSE);
}

void SetComboSelection(HWND combo, int index) {
    if (!combo) return;
    if (static_cast<int>(SendMessageW(combo, CB_GETCURSEL, 0, 0)) == index) return;
    SendMessageW(combo, CB_SETCURSEL, static_cast<WPARAM>(index), 0);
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
    if (_groupPen)      { DeleteObject(_groupPen);      _groupPen = nullptr; }
    if (_accentPen)     { DeleteObject(_accentPen);     _accentPen = nullptr; }
    if (_checkPen)      { DeleteObject(_checkPen);      _checkPen = nullptr; }
}

COLORREF SettingsWindow::BgColor() const {
    return _isDark ? RGB(22, 25, 32) : RGB(242, 244, 248);
}

COLORREF SettingsWindow::CardBgColor() const {
    return _isDark ? RGB(32, 36, 45) : RGB(255, 255, 255);
}

COLORREF SettingsWindow::TextColor() const {
    return _isDark ? RGB(238, 241, 246) : RGB(24, 28, 36);
}

COLORREF SettingsWindow::MutedColor() const {
    // Kept above 6:1 against the card in both themes so secondary text never fades out.
    return _isDark ? RGB(168, 178, 196) : RGB(88, 100, 118);
}

COLORREF SettingsWindow::DisabledTextColor() const {
    // Disabled text is still content the user has to read (for example which effect is retained
    // while the master switch is off); keep it clearly dimmer but not illegible.
    return _isDark ? RGB(138, 148, 164) : RGB(105, 113, 125);
}

COLORREF SettingsWindow::AccentColor() const {
    return _isDark ? RGB(98, 178, 255) : RGB(0, 103, 192);
}

COLORREF SettingsWindow::BorderColor() const {
    return _isDark ? RGB(50, 56, 68) : RGB(222, 227, 236);
}

void SettingsWindow::RebuildThemeBrushes() {
    if (_bgBrush)       { DeleteObject(_bgBrush);       _bgBrush = nullptr; }
    if (_cardBgBrush)   { DeleteObject(_cardBgBrush);   _cardBgBrush = nullptr; }
    if (_listBgBrush)   { DeleteObject(_listBgBrush);   _listBgBrush = nullptr; }
    if (_cardBorderPen) { DeleteObject(_cardBorderPen); _cardBorderPen = nullptr; }
    if (_groupPen)      { DeleteObject(_groupPen);      _groupPen = nullptr; }
    if (_accentPen)     { DeleteObject(_accentPen);     _accentPen = nullptr; }
    if (_checkPen)      { DeleteObject(_checkPen);      _checkPen = nullptr; }
    _bgBrush       = CreateSolidBrush(BgColor());
    _cardBgBrush   = CreateSolidBrush(CardBgColor());
    _listBgBrush   = CreateSolidBrush(_isDark ? RGB(26, 30, 38) : RGB(250, 251, 253));
    _cardBorderPen = CreatePen(PS_SOLID, 1, BorderColor());
    // The frame around the merged taskbar group is a hint, not a focus cue: keep it soft so the
    // stronger accent stays meaningful for keyboard focus and checked boxes.
    _groupPen      = CreatePen(PS_SOLID, 1, _isDark ? RGB(58, 100, 160) : RGB(176, 203, 235));
    _accentPen     = CreatePen(PS_SOLID, std::max<int>(1, S(1)), AccentColor());
    _checkPen      = CreatePen(PS_SOLID, std::max<int>(1, S(2)), _isDark ? RGB(16, 22, 32) : RGB(255, 255, 255));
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

    // One field height and one list item height for every combo: the layout assumes a 22 px
    // closed field on a 24 px row, and mixed heights made the rows look misaligned at high DPI.
    for (HWND c : { _cmbLang, _cmbTbDesktop, _cmbTbMax, _cmbTbStart, _cmbTbIconStyle }) {
        if (!c) continue;
        SendMessageW(c, CB_SETITEMHEIGHT, static_cast<WPARAM>(-1), S(kComboFieldH));
        SendMessageW(c, CB_SETITEMHEIGHT, 0, S(kComboItemH));
    }

    if (_fontRegular) DeleteObject(_fontRegular);
    if (_fontBold)    DeleteObject(_fontBold);
    if (_fontSmall)   DeleteObject(_fontSmall);
    _fontRegular = newReg;
    _fontBold    = newBold;
    _fontSmall   = newSmall;
    _fontLang    = _app ? _app->Settings().language : std::wstring();
    // Text metrics changed: the cached layout must be measured again before the next paint.
    InvalidateLayout();
}

void SettingsWindow::CreateControls() {
    _dpi = GetDpiForWindow(_hwnd);
    if (_dpi < 96) _dpi = 96;
    _appliedLang.clear();

    constexpr DWORD kComboStyle = WS_CHILD | WS_VISIBLE | WS_TABSTOP | WS_VSCROLL |
                                  CBS_DROPDOWNLIST | CBS_OWNERDRAWFIXED | CBS_HASSTRINGS;
    constexpr DWORD kCheckStyle = WS_CHILD | WS_VISIBLE | WS_TABSTOP | BS_AUTOCHECKBOX;
    constexpr DWORD kButtonStyle = WS_CHILD | WS_VISIBLE | WS_TABSTOP | BS_PUSHBUTTON;
    // SS_CENTERIMAGE keeps every single-line label on the same baseline as the 24 px controls
    // next to it, independent of the font's ascent/descent at a given DPI.
    constexpr DWORD kLabelStyle = WS_CHILD | WS_VISIBLE | SS_CENTERIMAGE;
    constexpr DWORD kRightLabelStyle = kLabelStyle | SS_RIGHT;

    _lblStatus = CreateWindowW(L"STATIC",   L"", kLabelStyle | SS_LEFTNOWORDWRAP | SS_ENDELLIPSIS, 0, 0, 10, 10, _hwnd, nullptr, _hInst, nullptr);
    _lblLang   = CreateWindowW(L"STATIC",   L"", kRightLabelStyle, 0, 0, 10, 10, _hwnd, nullptr, _hInst, nullptr);
    _cmbLang   = CreateWindowW(L"COMBOBOX", L"", kComboStyle, 0, 0, 10, 10, _hwnd, (HMENU)ID_CMB_LANG, _hInst, nullptr);

    _lblSecWp   = CreateWindowW(L"STATIC", L"", kLabelStyle, 0, 0, 10, 10, _hwnd, nullptr, _hInst, nullptr);
    _lblCurWp   = CreateWindowW(L"STATIC", L"", kLabelStyle | SS_PATHELLIPSIS, 0, 0, 10, 10, _hwnd, nullptr, _hInst, nullptr);
    _btnImport  = CreateWindowW(L"BUTTON", L"", WS_CHILD | WS_VISIBLE | WS_TABSTOP | BS_DEFPUSHBUTTON, 0, 0, 10, 10, _hwnd, (HMENU)ID_BTN_IMPORT, _hInst, nullptr);
    _btnPause   = CreateWindowW(L"BUTTON", L"", kButtonStyle, 0, 0, 10, 10, _hwnd, (HMENU)ID_BTN_PAUSE, _hInst, nullptr);
    _btnOpenDir = CreateWindowW(L"BUTTON", L"", kButtonStyle, 0, 0, 10, 10, _hwnd, (HMENU)ID_BTN_OPENDIR, _hInst, nullptr);
    _lblLib     = CreateWindowW(L"STATIC", L"", kLabelStyle, 0, 0, 10, 10, _hwnd, nullptr, _hInst, nullptr);
    _listLib    = CreateWindowExW(WS_EX_CLIENTEDGE, L"LISTBOX", L"", WS_CHILD | WS_VISIBLE | WS_TABSTOP | WS_VSCROLL | LBS_NOTIFY,
                                  0, 0, 10, 10, _hwnd, (HMENU)ID_LIST_LIB, _hInst, nullptr);

    _lblSecTaskbar = CreateWindowW(L"STATIC",   L"", kLabelStyle, 0, 0, 10, 10, _hwnd, nullptr, _hInst, nullptr);
    _chkTbEnable   = CreateWindowW(L"BUTTON",   L"", kCheckStyle, 0, 0, 10, 10, _hwnd, (HMENU)ID_CHK_TB_ENABLE, _hInst, nullptr);
    _lblTbDesktop  = CreateWindowW(L"STATIC",   L"", kRightLabelStyle, 0, 0, 10, 10, _hwnd, nullptr, _hInst, nullptr);
    _cmbTbDesktop  = CreateWindowW(L"COMBOBOX", L"", kComboStyle, 0, 0, 10, 10, _hwnd, (HMENU)ID_CMB_TB_DESKTOP, _hInst, nullptr);
    _chkTbHideLine = CreateWindowW(L"BUTTON",   L"", kCheckStyle, 0, 0, 10, 10, _hwnd, (HMENU)ID_CHK_TB_HIDE_LINE, _hInst, nullptr);
    _lblTbIconStyle = CreateWindowW(L"STATIC",  L"", kRightLabelStyle, 0, 0, 10, 10, _hwnd, nullptr, _hInst, nullptr);
    _cmbTbIconStyle = CreateWindowW(L"COMBOBOX", L"", kComboStyle, 0, 0, 10, 10, _hwnd, (HMENU)ID_CMB_TB_ICON_STYLE, _hInst, nullptr);
    _chkTbDynMax   = CreateWindowW(L"BUTTON",   L"", kCheckStyle, 0, 0, 10, 10, _hwnd, (HMENU)ID_CHK_TB_DYN_MAX, _hInst, nullptr);
    _cmbTbMax      = CreateWindowW(L"COMBOBOX", L"", kComboStyle, 0, 0, 10, 10, _hwnd, (HMENU)ID_CMB_TB_MAX, _hInst, nullptr);
    _chkTbDynStart = CreateWindowW(L"BUTTON",   L"", kCheckStyle, 0, 0, 10, 10, _hwnd, (HMENU)ID_CHK_TB_DYN_START, _hInst, nullptr);
    _cmbTbStart    = CreateWindowW(L"COMBOBOX", L"", kComboStyle, 0, 0, 10, 10, _hwnd, (HMENU)ID_CMB_TB_START, _hInst, nullptr);

    _lblSecAudioPerf = CreateWindowW(L"STATIC", L"", kLabelStyle, 0, 0, 10, 10, _hwnd, nullptr, _hInst, nullptr);
    _chkMute   = CreateWindowW(L"BUTTON", L"", kCheckStyle, 0, 0, 10, 10, _hwnd, (HMENU)ID_CHK_MUTE, _hInst, nullptr);
    _lblVol    = CreateWindowW(L"STATIC", L"", kLabelStyle, 0, 0, 10, 10, _hwnd, nullptr, _hInst, nullptr);
    _trkVol    = CreateWindowW(TRACKBAR_CLASSW, L"", WS_CHILD | WS_VISIBLE | WS_TABSTOP | TBS_HORZ | TBS_NOTICKS,
                               0, 0, 10, 10, _hwnd, (HMENU)ID_TRK_VOL, _hInst, nullptr);
    SendMessageW(_trkVol, TBM_SETRANGE, TRUE, MAKELPARAM(0, 100));
    _lblVolVal = CreateWindowW(L"STATIC", L"35%", kRightLabelStyle, 0, 0, 10, 10, _hwnd, nullptr, _hInst, nullptr);
    _chkFull   = CreateWindowW(L"BUTTON", L"", kCheckStyle, 0, 0, 10, 10, _hwnd, (HMENU)ID_CHK_FULL, _hInst, nullptr);
    _chkMax    = CreateWindowW(L"BUTTON", L"", kCheckStyle, 0, 0, 10, 10, _hwnd, (HMENU)ID_CHK_MAX, _hInst, nullptr);
    _chkBat    = CreateWindowW(L"BUTTON", L"", kCheckStyle, 0, 0, 10, 10, _hwnd, (HMENU)ID_CHK_BAT, _hInst, nullptr);

    _lblSecCodec     = CreateWindowW(L"STATIC", L"", kLabelStyle, 0, 0, 10, 10, _hwnd, nullptr, _hInst, nullptr);
    _btnCheckCodec   = CreateWindowW(L"BUTTON", L"", kButtonStyle, 0, 0, 10, 10, _hwnd, (HMENU)ID_BTN_CHECK_CODEC, _hInst, nullptr);
    _btnInstallCodec = CreateWindowW(L"BUTTON", L"", kButtonStyle, 0, 0, 10, 10, _hwnd, (HMENU)ID_BTN_INSTALL_CODEC, _hInst, nullptr);
    EnableWindow(_btnInstallCodec, FALSE);
    // Missing codec lists are concatenated at runtime, so let the label ellipsize instead of clipping.
    _lblCodecStatus  = CreateWindowW(L"STATIC", L"", kLabelStyle | SS_LEFTNOWORDWRAP | SS_ENDELLIPSIS,
                                     0, 0, 10, 10, _hwnd, nullptr, _hInst, nullptr);

    _lblSecGeneral = CreateWindowW(L"STATIC", L"", kLabelStyle, 0, 0, 10, 10, _hwnd, nullptr, _hInst, nullptr);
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
    if (!_hwnd || !ctrl) return;
    const Placement* found = nullptr;
    for (const Placement& p : _plan.items) {
        if (p.hwnd == ctrl) { found = &p; break; }
    }
    if (!found) return;
    // A combo's placement is as tall as its drop-down list; only the field is on screen.
    const int visibleH = std::min(found->h, S(30));
    const int pad = S(10);
    if (_scrollV) {
        const int top = found->y - _scrollY;
        if (top < pad) {
            ScrollTo(_scrollY + top - pad);
        } else if (top + visibleH > _viewH - pad) {
            ScrollTo(_scrollY + top + visibleH - _viewH + pad);
        }
    }
    if (_scrollH) {
        const int left = found->x - _scrollX;
        if (left < pad) {
            ScrollToX(_scrollX + left - pad);
        } else if (left + found->w > _viewW - pad) {
            ScrollToX(_scrollX + left + found->w - _viewW + pad);
        }
    }
}

void SettingsWindow::ScrollTo(int y) {
    if (!_hwnd || !IsWindow(_hwnd)) return;
    const int next = std::clamp(y, 0, std::max(0, _contentH - _viewH));
    if (next == _scrollY) return;
    _scrollY = next;
    SCROLLINFO si{};
    si.cbSize = sizeof(si);
    si.fMask = SIF_POS;
    si.nPos = _scrollY;
    SetScrollInfo(_hwnd, SB_VERT, &si, TRUE);
    // Only the offset changed: replay the cached rectangles instead of re-measuring the text.
    ApplyPlacements();
}

void SettingsWindow::ScrollToX(int x) {
    if (!_hwnd || !IsWindow(_hwnd)) return;
    const int next = std::clamp(x, 0, std::max(0, _contentW - _viewW));
    if (next == _scrollX) return;
    _scrollX = next;
    SCROLLINFO si{};
    si.cbSize = sizeof(si);
    si.fMask = SIF_POS;
    si.nPos = _scrollX;
    SetScrollInfo(_hwnd, SB_HORZ, &si, TRUE);
    ApplyPlacements();
}

void SettingsWindow::LayoutAllControls() {
    if (!_hwnd || !IsWindow(_hwnd) || !_app) return;
    if (_layingOut) {
        // A DPI change can arrive while the window is being resized below; remember to redo the
        // measurement instead of leaving a layout built for the previous monitor.
        _layoutDirty = true;
        return;
    }
    _layingOut = true;
    for (int pass = 0; pass < 3; ++pass) {
        _layoutDirty = false;
        RebuildLayout();
        UpdateScrollMetrics();
        ApplyPlacements();
        if (!_layoutDirty) break;
    }
    _layingOut = false;
}

void SettingsWindow::RebuildLayout() {
    _layoutValid = false;
    _plan.items.clear();
    if (!_hwnd || !IsWindow(_hwnd) || !_app) return;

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

    auto place = [&](HWND ctrl, int cx, int cy, int w, int h) {
        if (!ctrl) return;
        _plan.items.push_back(Placement{ ctrl, cx, cy, w, h });
    };

    const int rowH   = S(kRowH);
    const int btnH   = S(kButtonH);
    const int gap    = S(8);
    const int boxW   = S(16);   // checkbox glyph
    const int boxGap = S(8);    // glyph -> label

    const int arrowW  = std::max<int>(S(17), GetSystemMetricsForDpi(SM_CXVSCROLL, _dpi));
    auto fitCombo = [&](HWND combo, HFONT font, std::initializer_list<const char*> keys, int minW) -> int {
        int maxTxt = 0;
        for (const char* k : keys) maxTxt = std::max(maxTxt, textW(font, Tr(k, lang)));
        const int box = std::max(minW, maxTxt + arrowW + S(16));
        if (combo) SendMessageW(combo, CB_SETDROPPEDWIDTH, box + S(6), 0);
        return box;
    };
    // Every check row shares one metric: left inset + glyph + gap + text + right padding. The
    // custom draw puts the glyph at x+2 and the text after it, so the padding must match exactly
    // or the last character would be ellipsized by the control's own width.
    auto chkW = [&](const char* key) {
        return S(2) + boxW + boxGap + textW(_fontRegular, Tr(key, lang)) + S(4);
    };

    const std::initializer_list<const char*> styleKeys = { "TbStyleNormal", "TbStyleClear", "TbStyleBlur", "TbStyleAcrylic" };
    const std::initializer_list<const char*> iconKeys  = { "TbIconAuto", "TbIconLight", "TbIconDark" };
    const std::initializer_list<const char*> langKeys  = { "LangSystem", "LangZh", "LangEn" };

    const int styleCmbW  = fitCombo(_cmbTbDesktop, _fontRegular, styleKeys, S(96));
    fitCombo(_cmbTbMax, _fontRegular, styleKeys, S(96));
    fitCombo(_cmbTbStart, _fontRegular, styleKeys, S(96));
    const int iconCmbW   = fitCombo(_cmbTbIconStyle, _fontRegular, iconKeys, S(96));
    const int langComboW = fitCombo(_cmbLang, _fontSmall, langKeys, S(88));

    // ---- intrinsic widths -------------------------------------------------------------------
    const int wEnable    = chkW("OptTbEnable");
    const int wEffect    = textW(_fontRegular, Tr("TbEffectLabel", lang)) + S(2);
    const int wHideLine  = chkW("OptTbHideLine");
    const int wIconLbl   = textW(_fontRegular, Tr("TbIconStyleLabel", lang)) + S(2);
    const int wDynMax    = chkW("OptTbMaxEffect");
    const int wDynStart  = chkW("OptTbStartEffect");

    const int wImport  = std::max<int>(S(140), textW(_fontBold, Tr("BtnImport", lang)) + S(26));
    const int wPause   = std::max<int>(S(104), textW(_fontRegular, Tr("BtnPause", lang)) + S(26));
    const int wOpenDir = std::max<int>(S(96), textW(_fontRegular, Tr("BtnOpenDir", lang)) + S(26));
    const int wLibLbl  = textW(_fontSmall, Tr("LibraryLabel", lang)) + S(4);

    const int wMute   = chkW("OptMute");
    const int wVolLbl = textW(_fontRegular, Tr("VolLabel", lang)) + S(4);
    const int wVolVal = std::max<int>(S(44), textW(_fontSmall, L"100%") + S(8));

    const int wFull   = chkW("OptFullscreen");
    const int wMaxChk = chkW("OptMaximized");
    const int wBatChk = chkW("OptBattery");

    const int wCheck     = std::max<int>(S(140), textW(_fontRegular, Tr("BtnCheckCodec", lang)) + S(26));
    const int wInstall   = std::max<int>(S(156), textW(_fontBold, Tr("BtnInstallCodec", lang)) + S(26));
    const int wAutoStart = chkW("OptAutoStart");

    // The status line changes at runtime (playing / loading / failed); reserve room for the worst
    // case now so a state change never resizes or clips the whole layout.
    const int wStatusTs = std::max({ textW(_fontSmall, Tr("StatusRunning", lang)),
                                     textW(_fontSmall, Tr("StatusLoading", lang)),
                                     textW(_fontSmall, Tr("StatusFailed", lang)),
                                     textW(_fontSmall, Tr("StatusPaused", lang)),
                                     textW(_fontSmall, Tr("StatusIdle", lang)) }) + S(8);
    const int wNoWp    = std::max<int>(wStatusTs, textW(_fontSmall, Tr("NoWallpaper", lang)) + S(8));
    const int langLblW = textW(_fontSmall, Tr("LangLabel", lang)) + S(4);
    const int topBarW  = std::max<int>(S(160), wStatusTs) + S(12) + langLblW + S(8) + langComboW;

    // ---- row requirements -------------------------------------------------------------------
    const int gapLbl    = S(8);   // right-aligned label -> its combo
    const int gapCtrl   = S(16);  // left checkbox -> right-hand control on the same row
    const int groupPadX = S(12);  // frame inset around the merged taskbar group
    const int rowMasterW = wEnable + gapCtrl + wEffect + gapLbl + styleCmbW + groupPadX * 2;
    const int rowIconW   = wHideLine + gapCtrl + wIconLbl + gapLbl + iconCmbW;
    const int rowDynW    = std::max(wDynMax, wDynStart) + gapCtrl + styleCmbW;
    const int rowBtnsW   = wImport + gap + wPause + gap + wOpenDir;
    const int rowVolW    = wMute + S(12) + wVolLbl + S(8) + S(120) + S(8) + wVolVal;
    const int rowGuardW  = wMaxChk + S(20) + wBatChk;
    const int rowCodecW  = wCheck + S(12) + wInstall;

    const int cw = std::max({ S(kMinContentW), rowMasterW, rowIconW, rowDynW, rowBtnsW, wLibLbl,
                              rowVolW, wFull, rowGuardW, rowCodecW, wAutoStart, wNoWp, topBarW });

    // ---- horizontal frame --------------------------------------------------------------------
    const int margin = S(kMargin);
    const int padX   = S(kCardPadX);
    const int cardW  = cw + padX * 2;
    const int x      = margin + padX;
    const int right  = x + cw;
    const int fieldYOff = 0;  // 20 px field + 6 px frame = one 26 px row

    // ---- top strip: status (left) + language (right) -----------------------------------------
    const int topY     = S(kTopInset);
    // The combo's visible field is 26 px (20 px content + its 6 px frame); the 24 px labels sit one
    // pixel lower so their text shares the field's centre line.
    const int topTextY = topY + S(1);
    const int langCmbX = right - langComboW;
    const int langLblX = langCmbX - S(8) - langLblW;
    const int statusW  = std::max<int>(S(160), langLblX - x - S(12));
    place(_lblStatus, x, topTextY, statusW, S(kTopBarH));
    place(_lblLang,   langLblX, topTextY, langLblW, S(kTopBarH));
    place(_cmbLang,   langCmbX, topY, langComboW, S(kComboDropH));

    // ---- card 0: wallpaper & local library ---------------------------------------------------
    int cTop = topY + S(kTopBarH) + S(10);
    int y = cTop + S(kCardPadTop);
    place(_lblSecWp, x, y, cw, S(20));
    y += S(20) + S(2);
    place(_lblCurWp, x, y, cw, S(20));
    y += S(20) + S(2);
    place(_btnImport,  x,                                      y, wImport,  btnH);
    place(_btnPause,   x + wImport + gap,                      y, wPause,   btnH);
    place(_btnOpenDir, x + wImport + gap + wPause + gap,        y, wOpenDir, btnH);
    y += btnH + S(4);
    place(_lblLib,  x, y, cw, S(20));
    y += S(20) + S(2);
    place(_listLib, x, y, cw, S(kListH));
    y += S(kListH) + S(kCardPadBottom);
    _plan.cards[0] = { margin, cTop, margin + cardW, y };

    // ---- card 1: taskbar transparency --------------------------------------------------------
    cTop = y + S(kCardGap);
    y = cTop + S(kCardPadTop);
    place(_lblSecTaskbar, x, y, cw, S(20));
    y += S(20) + S(4);

    // The master switch and the effect it applies share one framed group that spans the card.
    const int boxTop    = y;
    const int rowY      = boxTop + S(6);
    const int innerX    = x + groupPadX;
    const int innerRight = right - groupPadX;
    const int effectCmbX = innerRight - styleCmbW;
    const int effectLblX = effectCmbX - gapLbl - wEffect;
    place(_chkTbEnable,  innerX,    rowY, wEnable, rowH);
    place(_lblTbDesktop, effectLblX, rowY, wEffect, rowH);
    place(_cmbTbDesktop, effectCmbX, rowY + fieldYOff, styleCmbW, S(kComboDropH));
    const int boxBot = rowY + rowH + S(6);
    _plan.masterBox = { x, boxTop, right, boxBot };
    y = boxBot + S(6);

    // Hide the top border line · icon style (label and combo share the right-hand column).
    place(_chkTbHideLine, x, y, wHideLine, rowH);
    const int iconCmbX = right - iconCmbW;
    const int iconLblX = iconCmbX - gapLbl - wIconLbl;
    place(_lblTbIconStyle, iconLblX, y, wIconLbl, rowH);
    place(_cmbTbIconStyle, iconCmbX, y + fieldYOff, iconCmbW, S(kComboDropH));
    y += rowH + S(4);

    // Advanced: own effect while a window is maximized / while the Start menu is open.
    place(_chkTbDynMax, x, y, wDynMax, rowH);
    place(_cmbTbMax, right - styleCmbW, y + fieldYOff, styleCmbW, S(kComboDropH));
    y += rowH + S(4);

    place(_chkTbDynStart, x, y, wDynStart, rowH);
    place(_cmbTbStart, right - styleCmbW, y + fieldYOff, styleCmbW, S(kComboDropH));
    y += rowH + S(kCardPadBottom);
    _plan.cards[1] = { margin, cTop, margin + cardW, y };

    // ---- card 2: audio & power saving --------------------------------------------------------
    cTop = y + S(kCardGap);
    y = cTop + S(kCardPadTop);
    place(_lblSecAudioPerf, x, y, cw, S(20));
    y += S(20) + S(4);

    place(_chkMute, x, y, wMute, rowH);
    const int volLblX  = x + wMute + S(12);
    const int trkX     = volLblX + wVolLbl + S(8);
    const int volValX  = right - wVolVal;
    const int trkW     = std::max<int>(S(120), volValX - S(8) - trkX);
    place(_lblVol,    volLblX, y, wVolLbl, rowH);
    place(_trkVol,    trkX,    y, trkW,    rowH);
    place(_lblVolVal, volValX, y, wVolVal, rowH);
    y += rowH + S(2);

    place(_chkFull, x, y, wFull, rowH);
    y += rowH + S(2);

    place(_chkMax, x, y, wMaxChk, rowH);
    place(_chkBat, x + wMaxChk + S(20), y, wBatChk, rowH);
    y += rowH + S(kCardPadBottom);
    _plan.cards[2] = { margin, cTop, margin + cardW, y };

    // ---- card 3: video codecs ----------------------------------------------------------------
    cTop = y + S(kCardGap);
    y = cTop + S(kCardPadTop);
    place(_lblSecCodec, x, y, cw, S(20));
    y += S(20) + S(4);
    place(_btnCheckCodec,   x,                y, wCheck,   btnH);
    place(_btnInstallCodec, x + wCheck + S(12), y, wInstall, btnH);
    y += btnH + S(4);
    place(_lblCodecStatus, x, y, cw, S(20));
    y += S(20) + S(kCardPadBottom);
    _plan.cards[3] = { margin, cTop, margin + cardW, y };

    // ---- card 4: general ---------------------------------------------------------------------
    cTop = y + S(kCardGap);
    y = cTop + S(kCardPadTop);
    place(_lblSecGeneral, x, y, cw, S(20));
    y += S(20) + S(4);
    place(_chkAutoStart, x, y, wAutoStart, rowH);
    y += rowH + S(kCardPadBottom);
    _plan.cards[4] = { margin, cTop, margin + cardW, y };

    _plan.contentW = cardW + margin * 2;
    _plan.contentH = y + S(kCardGap);   // bottom margin below the last card

    if (measureDc) ReleaseDC(_hwnd, measureDc);
    _layoutValid = true;
}

void SettingsWindow::UpdateScrollMetrics() {
    if (!_hwnd || !IsWindow(_hwnd)) return;
    _contentW = _plan.contentW;
    _contentH = _plan.contentH;

    // Never grow past the working area of the monitor the window currently lives on: at 125 %/150 %
    // DPI on small screens the card stack is taller than the screen, so the body scrolls instead.
    RECT work{};
    if (HMONITOR mon = MonitorFromWindow(_hwnd, MONITOR_DEFAULTTONEAREST)) {
        MONITORINFO mi{};
        mi.cbSize = sizeof(mi);
        if (GetMonitorInfoW(mon, &mi)) work = mi.rcWork;
    }
    if (IsRectEmpty(&work)) {
        SystemParametersInfoW(SPI_GETWORKAREA, 0, &work, 0);
    }
    int workW = work.right - work.left;
    int workH = work.bottom - work.top;
    if (workW <= 0) workW = S(1024);
    if (workH <= 0) workH = S(720);

    const DWORD baseStyle = static_cast<DWORD>(GetWindowLongPtrW(_hwnd, GWL_STYLE)) & ~(WS_VSCROLL | WS_HSCROLL);
    RECT frame{ 0, 0, _contentW, 0 };
    AdjustWindowRectExForDpi(&frame, baseStyle, FALSE, 0, _dpi);
    const int frameW = std::max<int>(0, static_cast<int>(frame.right - frame.left));
    const int frameH = std::max<int>(0, static_cast<int>(frame.bottom - frame.top));
    const int sbW = std::max<int>(S(12), GetSystemMetricsForDpi(SM_CXVSCROLL, _dpi));
    const int sbH = std::max<int>(S(12), GetSystemMetricsForDpi(SM_CYHSCROLL, _dpi));

    // Keep a usable view, but never let that minimum push the frame past the work area on a
    // tiny screen: falling back to the full work area is better than an unreachable edge.
    int maxViewW = workW - frameW - S(8);
    int maxViewH = workH - frameH - S(16);
    if (maxViewW < S(80)) maxViewW = workW - frameW;
    if (maxViewH < S(80)) maxViewH = workH - frameH;
    maxViewW = std::max(0, maxViewW);
    maxViewH = std::max(0, maxViewH);

    // The two scrollbars consume each other's space; settle both flags before using the extents.
    bool needV = false;
    bool needH = false;
    for (int i = 0; i < 4; ++i) {
        const bool v = _contentH > maxViewH - (needH ? sbH : 0);
        const bool h = _contentW > maxViewW - (v ? sbW : 0);
        if (v == needV && h == needH) break;
        needV = v;
        needH = h;
    }
    _scrollV = needV;
    _scrollH = needH;
    _viewW = std::min(_contentW, std::max(0, maxViewW - (needV ? sbW : 0)));
    _viewH = std::min(_contentH, std::max(0, maxViewH - (needH ? sbH : 0)));
    _scrollX = std::clamp(_scrollX, 0, std::max(0, _contentW - _viewW));
    _scrollY = std::clamp(_scrollY, 0, std::max(0, _contentH - _viewH));

    DWORD newStyle = baseStyle;
    if (needV) newStyle |= WS_VSCROLL;
    if (needH) newStyle |= WS_HSCROLL;
    const DWORD oldStyle = static_cast<DWORD>(GetWindowLongPtrW(_hwnd, GWL_STYLE));
    const bool styleChanged = (newStyle != oldStyle);
    if (styleChanged) SetWindowLongPtrW(_hwnd, GWL_STYLE, static_cast<LONG_PTR>(newStyle));

    SCROLLINFO vsi{};
    vsi.cbSize = sizeof(vsi);
    vsi.fMask = SIF_RANGE | SIF_PAGE | SIF_POS;
    vsi.nMin = 0;
    vsi.nMax = std::max(0, _contentH - 1);
    vsi.nPage = static_cast<UINT>(std::max(0, _viewH));
    vsi.nPos = _scrollY;
    SetScrollInfo(_hwnd, SB_VERT, &vsi, TRUE);

    SCROLLINFO hsi{};
    hsi.cbSize = sizeof(hsi);
    hsi.fMask = SIF_RANGE | SIF_PAGE | SIF_POS;
    hsi.nMin = 0;
    hsi.nMax = std::max(0, _contentW - 1);
    hsi.nPage = static_cast<UINT>(std::max(0, _viewW));
    hsi.nPos = _scrollX;
    SetScrollInfo(_hwnd, SB_HORZ, &hsi, TRUE);

    const int winW = frameW + _viewW + (needV ? sbW : 0);
    const int winH = frameH + _viewH + (needH ? sbH : 0);
    RECT cur{};
    GetWindowRect(_hwnd, &cur);
    // A style flip must go through SWP_FRAMECHANGED so the non-client area is recalculated.
    if (styleChanged || (cur.right - cur.left) != winW || (cur.bottom - cur.top) != winH) {
        SetWindowPos(_hwnd, nullptr, 0, 0, winW, winH,
                     SWP_NOMOVE | SWP_NOZORDER | SWP_NOACTIVATE | (styleChanged ? SWP_FRAMECHANGED : 0));
    }

    // A language switch changes the window size; keep the frame on the monitor instead of letting
    // it grow past the bottom/right edge of the work area.
    GetWindowRect(_hwnd, &cur);
    int nx = cur.left;
    int ny = cur.top;
    if (cur.right > work.right) nx = work.right - (cur.right - cur.left);
    if (cur.bottom > work.bottom) ny = work.bottom - (cur.bottom - cur.top);
    if (nx < work.left) nx = work.left;
    if (ny < work.top) ny = work.top;
    if (nx != cur.left || ny != cur.top) {
        SetWindowPos(_hwnd, nullptr, nx, ny, 0, 0, SWP_NOSIZE | SWP_NOZORDER | SWP_NOACTIVATE);
    }
}

void SettingsWindow::ApplyPlacements() {
    if (!_hwnd || !IsWindow(_hwnd) || _plan.items.empty()) return;
    HDWP hdwp = BeginDeferWindowPos(static_cast<int>(_plan.items.size()) + 1);
    for (const Placement& p : _plan.items) {
        if (!p.hwnd || !IsWindow(p.hwnd)) continue;
        const int px = p.x - _scrollX;
        const int py = p.y - _scrollY;
        if (hdwp) {
            HDWP next = DeferWindowPos(hdwp, p.hwnd, nullptr, px, py, p.w, p.h,
                                       SWP_NOZORDER | SWP_NOACTIVATE | SWP_NOREDRAW);
            if (next) { hdwp = next; continue; }
            // Deferred batch failed: flush what it holds, then fall back to direct moves.
            EndDeferWindowPos(hdwp);
            hdwp = nullptr;
        }
        MoveWindow(p.hwnd, px, py, p.w, p.h, FALSE);
    }
    if (hdwp) EndDeferWindowPos(hdwp);

    if (IsWindowVisible(_hwnd)) {
        // Children were moved with SWP_NOREDRAW; repaint the card background and every control in
        // one pass so a scroll step never leaves trails behind.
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

    HGDIOBJ oldPen = SelectObject(hdc, _cardBorderPen);
    HGDIOBJ oldBrush = SelectObject(hdc, _cardBgBrush);
    const int rad = S(10);
    for (const RECT& r : _plan.cards) {
        if (r.right <= r.left || r.bottom <= r.top) continue;
        RECT rr{ r.left - _scrollX, r.top - _scrollY, r.right - _scrollX, r.bottom - _scrollY };
        if (rr.bottom <= client.top || rr.top >= client.bottom) continue;
        if (rr.right <= client.left || rr.left >= client.right) continue;
        RoundRect(hdc, rr.left, rr.top, rr.right, rr.bottom, rad, rad);
    }

    // Frame around the merged "enable + effect" group so it reads as one setting.
    const RECT& mb = _plan.masterBox;
    if (mb.right > mb.left && mb.bottom > mb.top) {
        RECT g{ mb.left - _scrollX, mb.top - _scrollY, mb.right - _scrollX, mb.bottom - _scrollY };
        if (g.bottom > client.top && g.top < client.bottom) {
            SelectObject(hdc, _groupPen);
            SelectObject(hdc, GetStockObject(HOLLOW_BRUSH));
            const int grad = S(8);
            RoundRect(hdc, g.left, g.top, g.right, g.bottom, grad, grad);
            SelectObject(hdc, _cardBgBrush);
        }
    }
    SelectObject(hdc, oldBrush);
    SelectObject(hdc, oldPen);
}

void SettingsWindow::DrawCheckboxOverlay(HDC hdc, HWND hwnd, const RECT& rc, UINT itemState) {
    if (!hdc || !hwnd) return;
    const bool disabled = (itemState & CDIS_DISABLED) != 0;
    const bool pressed  = (itemState & CDIS_SELECTED) != 0;
    const bool focused  = ((itemState & CDIS_FOCUS) != 0) || GetFocus() == hwnd;
    const bool checked  = SendMessageW(hwnd, BM_GETCHECK, 0, 0) == BST_CHECKED;

    // The system paints the themed glyph and its own text colour first; repaint the whole client
    // area so the label is readable on a dark card and a disabled row keeps enough contrast.
    FillRectColor(hdc, rc, CardBgColor());

    const int box = S(16);
    const int boxTop = rc.top + std::max<int>(0, ((rc.bottom - rc.top) - box) / 2);
    const int boxLeft = rc.left + S(2);
    RECT boxRc{ boxLeft, boxTop, boxLeft + box, boxTop + box };

    COLORREF boxFill = CardBgColor();
    COLORREF boxBorder = _isDark ? RGB(112, 126, 146) : RGB(122, 134, 150);
    if (disabled) {
        // A disabled box keeps the card background and only a faint frame; a check mark inside it
        // still shows the stored state without competing with the active controls above it.
        boxBorder = _isDark ? RGB(84, 94, 110) : RGB(164, 172, 184);
    } else if (checked) {
        boxFill = pressed ? (_isDark ? RGB(96, 164, 232) : RGB(0, 84, 160))
                          : (_isDark ? RGB(122, 190, 255) : RGB(0, 103, 192));
        boxBorder = boxFill;
    } else if (pressed) {
        boxFill = _isDark ? RGB(48, 54, 66) : RGB(238, 242, 248);
    }

    HGDIOBJ oldPen = SelectObject(hdc, GetStockObject(DC_PEN));
    HGDIOBJ oldBrush = SelectObject(hdc, GetStockObject(DC_BRUSH));
    SetDCPenColor(hdc, boxBorder);
    SetDCBrushColor(hdc, boxFill);
    const int round = S(4);
    RoundRect(hdc, boxRc.left, boxRc.top, boxRc.right, boxRc.bottom, round, round);

    if (checked) {
        // The disabled box is not filled, so the mark needs the muted text colour instead of the
        // white/near-black stroke used on the accent fill.
        HPEN disabledPen = disabled ? CreatePen(PS_SOLID, std::max<int>(1, S(2)), DisabledTextColor()) : nullptr;
        HGDIOBJ oldCheckPen = SelectObject(hdc, disabledPen ? disabledPen : _checkPen);
        const int cx1 = boxRc.left + box * 24 / 100;
        const int cy1 = boxRc.top  + box * 52 / 100;
        const int cx2 = boxRc.left + box * 43 / 100;
        const int cy2 = boxRc.top  + box * 71 / 100;
        const int cx3 = boxRc.left + box * 78 / 100;
        const int cy3 = boxRc.top  + box * 29 / 100;
        MoveToEx(hdc, cx1, cy1, nullptr);
        LineTo(hdc, cx2, cy2);
        LineTo(hdc, cx3, cy3);
        SelectObject(hdc, oldCheckPen);
        if (disabledPen) DeleteObject(disabledPen);
    }

    wchar_t text[256]{};
    GetWindowTextW(hwnd, text, static_cast<int>(std::size(text)));
    if (text[0]) {
        RECT textRc{ boxRc.right + S(8), rc.top, rc.right - S(4), rc.bottom };
        if (textRc.right > textRc.left) {
            SetBkMode(hdc, TRANSPARENT);
            SetTextColor(hdc, disabled ? DisabledTextColor() : TextColor());
            HGDIOBJ oldFont = _fontRegular ? SelectObject(hdc, _fontRegular) : nullptr;
            DrawTextW(hdc, text, -1, &textRc, DT_LEFT | DT_VCENTER | DT_SINGLELINE | DT_NOPREFIX | DT_END_ELLIPSIS);
            if (oldFont) SelectObject(hdc, oldFont);
        }
    }

    if (focused && !disabled) {
        RECT fr = rc;
        InflateRect(&fr, -S(1), -S(1));
        SelectObject(hdc, _accentPen);
        SelectObject(hdc, GetStockObject(HOLLOW_BRUSH));
        Rectangle(hdc, fr.left, fr.top, fr.right, fr.bottom);
    }

    SelectObject(hdc, oldBrush);
    SelectObject(hdc, oldPen);
}

void SettingsWindow::UpdateTaskbarControlStates() {
    if (!_hwnd || !_app) return;
    const auto& s = _app->Settings();
    const BOOL on = s.taskbarEnabled ? TRUE : FALSE;
    const bool wasOn = IsCtrlEnabled(_cmbTbDesktop);

    auto setEnabled = [](HWND ctrl, BOOL enabled) {
        if (!ctrl) return;
        if (IsCtrlEnabled(ctrl) == (enabled != FALSE)) return;
        EnableWindow(ctrl, enabled);
        InvalidateRect(ctrl, nullptr, FALSE);
    };
    // The master switch itself always stays available; everything it owns follows it, and the
    // effect combo keeps showing the stored style while disabled so the default is never lost.
    setEnabled(_cmbTbDesktop, on);
    setEnabled(_chkTbHideLine, on);
    setEnabled(_cmbTbIconStyle, on);
    setEnabled(_chkTbDynMax, on);
    setEnabled(_cmbTbMax, (on && s.taskbarDynamicMaximized) ? TRUE : FALSE);
    setEnabled(_chkTbDynStart, on);
    setEnabled(_cmbTbStart, (on && s.taskbarDynamicStart) ? TRUE : FALSE);

    if (wasOn != (on != FALSE)) {
        // The labels next to those controls dim with them instead of looking actionable.
        InvalidateRect(_lblTbDesktop, nullptr, FALSE);
        InvalidateRect(_lblTbIconStyle, nullptr, FALSE);
    }
}

void SettingsWindow::SyncStatusOnly() {
    if (!_hwnd || !_app || _sessionEnding) return;
    const auto& lang = _app->Settings().language;
    const char* key = _app->HasWallpaperError() ? "StatusFailed" :
        !_app->HasActiveWallpaper() ? "StatusIdle" :
        _app->IsEffectivelyPaused() ? "StatusPaused" :
        _app->IsWallpaperLoading() ? "StatusLoading" : "StatusRunning";
    SetTextIfChanged(_lblStatus, Tr(key, lang));
    const BOOL canPause = _app->HasActiveWallpaper() ? TRUE : FALSE;
    if (IsCtrlEnabled(_btnPause) != (canPause != FALSE)) EnableWindow(_btnPause, canPause);
}

void SettingsWindow::SyncFromController(bool refreshLibrary) {
    if (!_hwnd || !IsWindow(_hwnd) || !_app) return;
    if (_sessionEnding) return;
    _syncing = true;
    const auto& s = _app->Settings();

    const bool muteWas = SendMessageW(_chkMute, BM_GETCHECK, 0, 0) == BST_CHECKED;
    SetCheckState(_chkMute, s.mute);
    SendMessageW(_trkVol, TBM_SETPOS, TRUE, s.volume);
    if (IsCtrlEnabled(_trkVol) == s.mute) EnableWindow(_trkVol, s.mute ? FALSE : TRUE);
    SetTextIfChanged(_lblVolVal, (std::to_wstring(s.volume) + L"%").c_str());
    if (muteWas != s.mute) InvalidateRect(_lblVol, nullptr, FALSE);

    SetCheckState(_chkTbEnable, s.taskbarEnabled);
    SetCheckState(_chkTbDynMax, s.taskbarDynamicMaximized);
    SetCheckState(_chkTbDynStart, s.taskbarDynamicStart);
    SetCheckState(_chkTbHideLine, s.taskbarHideLine);

    SetCheckState(_chkFull, s.pauseOnFullscreen);
    SetCheckState(_chkMax, s.pauseOnMaximized);
    SetCheckState(_chkBat, s.pauseOnBattery);
    SetCheckState(_chkAutoStart, s.autoStart);

    ApplyLocalization();
    UpdateTaskbarControlStates();
    if (refreshLibrary) RefreshLibrary();
    _syncing = false;
}

void SettingsWindow::UpdateCodecStatusLabel() {
    if (!_hwnd || !_app) return;
    const auto& lang = _app->Settings().language;
    auto setInstallEnabled = [](HWND ctrl, bool on) {
        if (IsCtrlEnabled(ctrl) != on) EnableWindow(ctrl, on ? TRUE : FALSE);
    };
    if (_lastCodecResult.codecs.empty()) {
        SetTextIfChanged(_lblCodecStatus, Tr("CodecHint", lang));
        setInstallEnabled(_btnInstallCodec, false);
        return;
    }
    if (_lastCodecResult.allInstalled()) {
        SetTextIfChanged(_lblCodecStatus, Tr("CodecAllOk", lang));
        setInstallEnabled(_btnInstallCodec, false);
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
    const std::wstring text = ss.str();
    SetTextIfChanged(_lblCodecStatus, text.c_str());
    setInstallEnabled(_btnInstallCodec, true);
}

void SettingsWindow::ApplyLocalization() {
    if (!_hwnd || !_app) return;
    const auto& s = _app->Settings();
    const auto& lang = s.language;
    const bool langChanged = (_appliedLang != lang);

    SyncStatusOnly();
    SetTextIfChanged(_lblCurWp, s.activeWallpaper.empty() ? Tr("NoWallpaper", lang) : s.activeWallpaper.c_str());

    if (!langChanged) {
        // Same language: only reflect values that can change from the tray or another window.
        SetComboSelection(_cmbTbDesktop, std::clamp(s.taskbarDesktopStyle, 0, 3));
        SetComboSelection(_cmbTbMax, std::clamp(s.taskbarMaximizedStyle, 0, 3));
        SetComboSelection(_cmbTbStart, std::clamp(s.taskbarStartStyle, 0, 3));
        SetComboSelection(_cmbTbIconStyle, std::clamp(s.taskbarIconStyle, 0, 2));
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

    // English uses Segoe UI, Chinese uses Microsoft YaHei UI; CreateControls already built the
    // first font set, so a switch back to the same language does not churn GDI objects again.
    if (_fontLang != lang) RecreateFonts();
    LayoutAllControls();
    // The new labels have different metrics; keep the keyboard focus inside the visible viewport.
    if (HWND focus = GetFocus(); focus && IsChild(_hwnd, focus)) EnsureControlVisible(focus);
}

void SettingsWindow::RefreshLibrary() {
    if (!_hwnd || !_app || _sessionEnding) return;
    std::vector<fs::path> files = ListLocalWallpapers();
    const std::wstring& activeRel = _app->Settings().activeWallpaper;

    bool sameSet = (files.size() == _libraryFiles.size());
    if (sameSet) {
        for (size_t i = 0; i < files.size(); ++i) {
            if (files[i] != _libraryFiles[i]) { sameSet = false; break; }
        }
    }

    auto isActive = [&](size_t i) {
        return _wcsicmp(ToPortablePath(files[i]).c_str(), activeRel.c_str()) == 0;
    };
    int activeIdx = -1;
    for (size_t i = 0; i < files.size(); ++i) {
        if (isActive(i)) { activeIdx = static_cast<int>(i); break; }
    }

    // Nothing changed at all: touching the list here would steal the user's selection and scroll
    // position every time the window is activated.
    if (sameSet && activeIdx == _libraryActiveIdx) return;

    // List boxes have no "set item text" message, so the check mark is refreshed by rebuilding the
    // rows; keep the selected file and the top row so the visible state does not jump.
    std::wstring keepSelected;
    const int sel = static_cast<int>(SendMessageW(_listLib, LB_GETCURSEL, 0, 0));
    if (sel >= 0 && sel < static_cast<int>(_libraryFiles.size())) {
        keepSelected = _libraryFiles[sel].wstring();
    }
    const int keepTop = static_cast<int>(SendMessageW(_listLib, LB_GETTOPINDEX, 0, 0));

    _libraryFiles = std::move(files);
    SendMessageW(_listLib, LB_RESETCONTENT, 0, 0);
    int keepIdx = -1;
    for (size_t i = 0; i < _libraryFiles.size(); ++i) {
        const bool active = (static_cast<int>(i) == activeIdx);
        if (!keepSelected.empty() && _wcsicmp(_libraryFiles[i].c_str(), keepSelected.c_str()) == 0) {
            keepIdx = static_cast<int>(i);
        }
        const std::wstring label = (active ? L"✓ " : L"   ") + _libraryFiles[i].filename().wstring();
        SendMessageW(_listLib, LB_ADDSTRING, 0, reinterpret_cast<LPARAM>(label.c_str()));
    }
    const int target = (keepIdx >= 0) ? keepIdx : activeIdx;
    if (target >= 0) SendMessageW(_listLib, LB_SETCURSEL, target, 0);
    if (keepIdx >= 0 && keepTop > 0) {
        // Restore the previous viewport; when we fell back to the active row, let LB_SETCURSEL
        // scroll that row into view instead.
        SendMessageW(_listLib, LB_SETTOPINDEX,
                     std::min<int>(keepTop, static_cast<int>(_libraryFiles.size()) - 1), 0);
    }
    _libraryActiveIdx = activeIdx;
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
    _fontLang.clear();
    _plan.items.clear();
    _plan = LayoutPlan{};
    _layoutValid = false;
    _libraryActiveIdx = -1;
    _scrollX = 0;
    _scrollY = 0;
    _contentW = 0;
    _contentH = 0;
    _viewW = 0;
    _viewH = 0;
    _scrollV = false;
    _scrollH = false;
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

    case WM_MOUSEHWHEEL:
        if (IsClassName(hwnd, L"ComboBox") || IsClassName(hwnd, TRACKBAR_CLASSW)) {
            SendMessageW(GetParent(hwnd), WM_MOUSEHWHEEL, wParam, lParam);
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
        case VK_NEXT: {
            // Page keys belong to the focused list box / trackbar / combo; anywhere else they page
            // the whole settings body, so every card stays reachable without a mouse.
            const bool nativePage = IsClassName(hwnd, L"ComboBox") ||
                                    IsClassName(hwnd, L"ListBox") ||
                                    IsClassName(hwnd, TRACKBAR_CLASSW);
            if (self->_scrollV && !nativePage) {
                const int page = std::max<int>(self->S(64), self->_viewH - self->S(40));
                self->ScrollTo(self->_scrollY + (wParam == VK_PRIOR ? -page : page));
                return 0;
            }
            break;
        }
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
        if (lParam != 0) {
            const wchar_t* area = reinterpret_cast<const wchar_t*>(lParam);
            if (_wcsicmp(area, L"ImmersiveColorSet") == 0) {
                const bool nextDark = IsWindowsDarkTheme();
                if (nextDark != _isDark) {
                    _isDark = nextDark;
                    ApplyTitleBarDarkMode();
                    RebuildThemeBrushes();
                    RedrawWindow(hwnd, nullptr, nullptr, RDW_INVALIDATE | RDW_ERASE | RDW_ALLCHILDREN);
                }
            } else if (_wcsicmp(area, L"WorkArea") == 0 && _layoutValid) {
                // The taskbar moved or resized: the work area cap for the scroll view changed.
                UpdateScrollMetrics();
                ApplyPlacements();
            }
        }
        return 0;
    }

    case WM_DISPLAYCHANGE:
        if (_layoutValid) {
            UpdateScrollMetrics();
            ApplyPlacements();
        }
        return 0;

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
            // Must match CB_SETITEMHEIGHT(0) in RecreateFonts(); a mismatch clips the list items.
            mis->itemHeight = static_cast<UINT>(S(kComboItemH));
            return TRUE;
        }
        break;
    }

    case WM_NOTIFY: {
        auto* hdr = reinterpret_cast<NMHDR*>(lParam);
        if (hdr && hdr->code == NM_CUSTOMDRAW && IsCheckboxId(GetDlgCtrlID(hdr->hwndFrom))) {
            auto* cd = reinterpret_cast<NMCUSTOMDRAW*>(lParam);
            if (!cd) break;
            if (cd->dwDrawStage == CDDS_PREPAINT) {
                // The native button draws first (state, focus, hot tracking); we repaint the label
                // and glyph afterwards in colors that stay readable on the card background.
                return CDRF_NOTIFYPOSTPAINT;
            }
            if (cd->dwDrawStage == CDDS_POSTPAINT) {
                DrawCheckboxOverlay(cd->hdc, hdr->hwndFrom, cd->rc, cd->uItemState);
                return CDRF_DODEFAULT;
            }
            return CDRF_DODEFAULT;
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
        const COLORREF fg = disabled ? DisabledTextColor() : TextColor();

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
        const bool isMuted   = (ctrl == _lblLang || ctrl == _lblCurWp || ctrl == _lblLib ||
                                ctrl == _lblCodecStatus || ctrl == _lblVolVal);
        // A label that describes a disabled control dims with it; otherwise the row reads as if
        // the setting were still active.
        const bool isDimmed  = (ctrl == _lblTbDesktop || ctrl == _lblTbIconStyle) &&
                               _app && !_app->Settings().taskbarEnabled;
        const bool volDimmed = (ctrl == _lblVol) && _app && _app->Settings().mute;

        COLORREF textCol = TextColor();
        if (isSection) {
            textCol = AccentColor();
        } else if (isDimmed || volDimmed) {
            textCol = DisabledTextColor();
        } else if (isMuted) {
            textCol = MutedColor();
        }
        SetTextColor(hdc, textCol);

        if (isHeader) {
            SetBkColor(hdc, BgColor());
            return (LRESULT)_bgBrush;
        }
        SetBkColor(hdc, CardBgColor());
        return (LRESULT)_cardBgBrush;
    }

    case WM_CTLCOLORLISTBOX: {
        HDC hdc = (HDC)wParam;
        SetTextColor(hdc, TextColor());
        SetBkColor(hdc, _isDark ? RGB(26, 30, 38) : RGB(250, 251, 253));
        return (LRESULT)_listBgBrush;
    }

    case WM_VSCROLL: {
        if (!_scrollV) return 0;
        SCROLLINFO si{ sizeof(si) };
        si.fMask = SIF_ALL;
        if (!GetScrollInfo(hwnd, SB_VERT, &si)) return 0;
        int pos = si.nPos;
        const int lineStep = S(30);
        const int pageStep = std::max<int>(S(64), static_cast<int>(si.nPage) - S(40));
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

    case WM_HSCROLL: {
        if (!_syncing && (HWND)lParam == _trkVol) {
            const int vol = (int)SendMessageW(_trkVol, TBM_GETPOS, 0, 0);
            SetTextIfChanged(_lblVolVal, (std::to_wstring(vol) + L"%").c_str());
            // Keyboard/click moves end with TB_LINEUP/TB_PAGEDOWN/TB_TOP/... and never send
            // TB_ENDTRACK, so persisting only on ENDTRACK used to drop arrow-key volume changes.
            const WORD code = LOWORD(wParam);
            const bool persist = (code == TB_ENDTRACK || code == SB_ENDSCROLL ||
                                  code == TB_LINEUP || code == TB_LINEDOWN ||
                                  code == TB_PAGEUP || code == TB_PAGEDOWN ||
                                  code == TB_TOP || code == TB_BOTTOM ||
                                  code == TB_THUMBPOSITION);
            _app->SetVolumeLive(vol, persist);
            return 0;
        }
        // lParam == 0 is the window's own horizontal scrollbar (the trackbar passes its handle).
        if (lParam != 0 || !_scrollH) return 0;
        SCROLLINFO si{ sizeof(si) };
        si.fMask = SIF_ALL;
        if (!GetScrollInfo(hwnd, SB_HORZ, &si)) return 0;
        int pos = si.nPos;
        const int lineStep = S(30);
        const int pageStep = std::max<int>(S(64), static_cast<int>(si.nPage) - S(40));
        switch (LOWORD(wParam)) {
        case SB_LEFT:       pos = si.nMin; break;
        case SB_RIGHT:      pos = si.nMax; break;
        case SB_LINELEFT:   pos -= lineStep; break;
        case SB_LINERIGHT:  pos += lineStep; break;
        case SB_PAGELEFT:   pos -= pageStep; break;
        case SB_PAGERIGHT:  pos += pageStep; break;
        case SB_THUMBTRACK:
        case SB_THUMBPOSITION: pos = si.nTrackPos; break;
        default: break;
        }
        ScrollToX(pos);
        return 0;
    }

    case WM_MOUSEWHEEL: {
        if (!_scrollV && !_scrollH) break;
        UINT lines = 3;
        SystemParametersInfoW(SPI_GETWHEELSCROLLLINES, 0, &lines, 0);
        if (lines == 0) return 0;
        const int delta = GET_WHEEL_DELTA_WPARAM(wParam);
        const int step = S(30) * static_cast<int>(std::min<UINT>(lines, 20));
        const int amount = (delta * step) / WHEEL_DELTA;
        const bool shift = (LOWORD(wParam) & MK_SHIFT) != 0;
        // Shift+wheel pans sideways where there is a horizontal scrollbar; on a screen that only
        // scrolls sideways the plain wheel does the same instead of doing nothing.
        if (_scrollH && (shift || !_scrollV)) {
            ScrollToX(_scrollX - amount);
        } else {
            ScrollTo(_scrollY - amount);
        }
        return 0;
    }

    case WM_MOUSEHWHEEL: {
        if (!_scrollH) break;
        const int delta = GET_WHEEL_DELTA_WPARAM(wParam);
        ScrollToX(_scrollX + delta * S(30) / WHEEL_DELTA);
        return 0;
    }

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
            if (IsCtrlEnabled(_trkVol) == _app->Settings().mute) {
                EnableWindow(_trkVol, _app->Settings().mute ? FALSE : TRUE);
            }
            InvalidateRect(_lblVol, nullptr, FALSE);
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
        _libraryActiveIdx = -1;
        _lastCodecResult.codecs.clear();
        _lastCodecResult.codecs.shrink_to_fit();
        _appliedLang.clear();
        _plan.items.clear();
        _plan = LayoutPlan{};
        _layoutValid = false;
        return 0;

    default:
        break;
    }
    return DefWindowProcW(hwnd, msg, wParam, lParam);
}

} // namespace leapaper
