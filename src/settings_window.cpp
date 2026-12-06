#include "settings_window.h"
#include "desktop_host.h"
#include "localization.h"
#include "resource.h"
#include <commctrl.h>
#include <commdlg.h>
#include <dwmapi.h>
#include <objbase.h>
#include <shellapi.h>
#include <algorithm>
#include <iterator>
#include <cwchar>
#include <utility>

namespace fs = std::filesystem;

namespace leapaper {

namespace {

enum ControlIds : INT_PTR {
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
    ID_CMB_LANG,
    ID_BTN_OPTIMIZE
};

constexpr wchar_t kSettingsClass[] = L"LeapaperSettingsWindowClass";

// Design metrics at 96 DPI; every value below goes through SettingsWindow::S() before use.
//
// The window is a single portrait column: the cards stack in reading order and every card spans
// the same width, so the layout only has to pick one content width and one vertical rhythm.
// A combo's selection field is drawn by PaintComboField() and keeps the height the combo class
// gives the closed field (kComboFieldH + the class frame), so kRowH is also the row height a
// checkbox, its label and a picker share.
constexpr int kMargin         = 12;   // window edge -> card edge
constexpr int kCardPadX       = 16;   // card edge -> card content
constexpr int kCardPadTop     = 10;
constexpr int kCardPadBottom  = 8;
constexpr int kCardGap        = 8;    // card -> card
constexpr int kRowH           = 26;   // one label/checkbox/combo row (matches the field + frame)
constexpr int kRowGap         = 3;    // row -> row inside a card
constexpr int kComboFieldH    = 20;   // probe height for a combo field; the real one fills kRowH
constexpr int kComboItemH     = 24;   // combo list item
constexpr int kComboDropH     = 148;  // combo window height: closed field + room for four options
constexpr int kButtonH        = 28;
constexpr int kListItemH      = 22;   // library row; raised when the font needs more
constexpr int kLibraryRows    = 5;    // the library box always shows exactly this many rows
constexpr int kTopInset       = 10;   // window top -> status strip
constexpr int kTopBarH        = 24;   // status strip height
constexpr int kMinContentW    = 360;  // keeps the layout from collapsing into a narrow column
constexpr int kSectionTitleH  = 20;   // card title line
constexpr int kSectionGap     = 4;    // card title -> first row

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

bool IsPushButtonId(int id) {
    switch (id) {
    case ID_BTN_IMPORT:
    case ID_BTN_PAUSE:
    case ID_BTN_OPENDIR:
    case ID_BTN_OPTIMIZE:
    case ID_BTN_CHECK_CODEC:
    case ID_BTN_INSTALL_CODEC:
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
    if (len >= 0 && static_cast<size_t>(len) < std::size(current) - 1 && wcscmp(current, text) == 0) return;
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
    InvalidateRect(combo, nullptr, FALSE);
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

// Deletes one owned GDI object and clears its handle, so releasing twice is a no-op.
template <typename T>
void DeleteGdiObject(T& obj) {
    if (obj) {
        DeleteObject(obj);
        obj = nullptr;
    }
}

void FillRectColor(HDC hdc, const RECT& rc, COLORREF color) {
    SetDCBrushColor(hdc, color);
    FillRect(hdc, &rc, static_cast<HBRUSH>(GetStockObject(DC_BRUSH)));
}

// Percent of `b` mixed into `a`; used for the soft hover tint so it follows both themes.
COLORREF MixColor(COLORREF a, COLORREF b, int percentB) {
    const int w = std::clamp(percentB, 0, 100);
    const int rest = 100 - w;
    return RGB((GetRValue(a) * rest + GetRValue(b) * w) / 100,
               (GetGValue(a) * rest + GetGValue(b) * w) / 100,
               (GetBValue(a) * rest + GetBValue(b) * w) / 100);
}

RECT MonitorWorkArea(HWND hwnd) {
    MONITORINFO mi{};
    mi.cbSize = sizeof(mi);
    if (GetMonitorInfoW(MonitorFromWindow(hwnd, MONITOR_DEFAULTTONEAREST), &mi)) return mi.rcWork;
    RECT work{};
    SystemParametersInfoW(SPI_GETWORKAREA, 0, &work, 0);
    return work;
}

bool IsOwnerDrawComboId(int id) {
    return id == ID_CMB_LANG || id == ID_CMB_TB_DESKTOP || id == ID_CMB_TB_MAX ||
           id == ID_CMB_TB_START || id == ID_CMB_TB_ICON_STYLE;
}

// WM_COMMAND/WM_HSCROLL ignore input while the window re-reads the controller, so the flag must be
// released on every exit path: an exception thrown by the refresh would otherwise leave the page
// silently dropping every later control change. The previous value is restored, so a nested sync
// keeps the outer guard in place. The same guard marks a library-list notification in flight.
struct ScopedFlag {
    explicit ScopedFlag(bool& target) : flag(target), wasSet(target) { flag = true; }
    ~ScopedFlag() { flag = wasSet; }
    ScopedFlag(const ScopedFlag&) = delete;
    ScopedFlag& operator=(const ScopedFlag&) = delete;
    bool& flag;
    bool wasSet;
};

// Work that must not run inside a control's own notification. Refilling a combo box's item list
// from its CBN_SELCHANGE handler, or resetting a list box's rows from its LBN_SELCHANGE handler,
// pulls the content out from under the control that is still unwinding that notification. The same
// work is harmless one message-loop iteration later, so it is replayed through this posted message.
constexpr UINT kMsgDeferred = WM_APP + 0x4B;   // private to the settings window class
enum DeferredWork : UINT {
    kDeferLibraryRefresh = 1u,   // the library rows no longer match the controller
    kDeferApplyLanguage  = 2u,   // a language picked in the combo still has to reach the controller
};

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
    DeleteGdiObject(_fontRegular);
    DeleteGdiObject(_fontBold);
    DeleteGdiObject(_fontSmall);
    ReleaseThemeObjects();
}

// Everything RebuildThemeBrushes() creates; shared by the rebuild and the final release so the two
// lists cannot drift apart.
void SettingsWindow::ReleaseThemeObjects() {
    DeleteGdiObject(_bgBrush);
    DeleteGdiObject(_cardBgBrush);
    DeleteGdiObject(_listBgBrush);
    DeleteGdiObject(_cardBorderPen);
    DeleteGdiObject(_accentPen);
    DeleteGdiObject(_checkPen);
    DeleteGdiObject(_disabledCheckPen);
    DeleteGdiObject(_glyphPen);
    DeleteGdiObject(_disabledGlyphPen);
    DeleteGdiObject(_fieldPen);
    DeleteGdiObject(_fieldHotPen);
    DeleteGdiObject(_fieldDisabledPen);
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

COLORREF SettingsWindow::FieldBorderColor() const {
    // A field edge has to be visible on the card it sits on, so it is a step darker than the card
    // outline; the accent replaces it only while the field owns the keyboard focus.
    return _isDark ? RGB(74, 84, 100) : RGB(198, 205, 216);
}

COLORREF SettingsWindow::ListBgColor() const {
    // Slightly recessed against the card so the library box reads as an input field. The brush and
    // the WM_CTLCOLORLISTBOX background both come from here, so they can never drift apart.
    return _isDark ? RGB(26, 30, 38) : RGB(250, 251, 253);
}

COLORREF SettingsWindow::ComboSurfaceColor(HWND combo) const {
    // Only the language picker lives on the window background (the status strip); every other field
    // sits on a card. The fill behind its rounded corners has to match, or they show as square.
    return (combo && combo == _cmbLang) ? BgColor() : CardBgColor();
}

void SettingsWindow::RebuildThemeBrushes() {
    ReleaseThemeObjects();
    _bgBrush          = CreateSolidBrush(BgColor());
    _cardBgBrush      = CreateSolidBrush(CardBgColor());
    _listBgBrush      = CreateSolidBrush(ListBgColor());
    _cardBorderPen    = CreatePen(PS_SOLID, 1, BorderColor());
    // Accent is reserved for real state: keyboard focus rings and checked boxes. Nothing in the
    // static layout is framed with it, so the cue never fades into the decoration.
    const int pen1    = std::max<int>(1, S(1));
    const int pen2    = std::max<int>(1, S(2));
    _accentPen        = CreatePen(PS_SOLID, pen1, AccentColor());
    _checkPen         = CreatePen(PS_SOLID, pen2, _isDark ? RGB(16, 22, 32) : RGB(255, 255, 255));
    _disabledCheckPen = CreatePen(PS_SOLID, pen2, DisabledTextColor());
    _glyphPen         = CreatePen(PS_SOLID, pen1, MutedColor());
    _disabledGlyphPen = CreatePen(PS_SOLID, pen1, DisabledTextColor());
    // Combo-field outlines wider than one pixel (DC_PEN cannot draw them). The non-focus states are
    // fixed per theme/DPI, so they are built here instead of on each paint; focus reuses _accentPen,
    // which has the same colour and width. At 1px PaintComboField() keeps the stock DC_PEN.
    if (pen1 > 1) {
        _fieldPen         = CreatePen(PS_SOLID, pen1, FieldBorderColor());
        _fieldHotPen      = CreatePen(PS_SOLID, pen1, MixColor(FieldBorderColor(), TextColor(), 30));
        _fieldDisabledPen = CreatePen(PS_SOLID, pen1, MixColor(FieldBorderColor(), CardBgColor(), 55));
    }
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

    auto setFont = [](HWND h, HFONT f) { if (h) SendMessageW(h, WM_SETFONT, (WPARAM)f, FALSE); };
    setFont(_lblStatus, newSmall);
    setFont(_lblLang, newSmall);
    setFont(_cmbLang, newSmall);
    setFont(_lblSecWp, newBold);
    setFont(_lblCurWp, newSmall);
    setFont(_btnImport, newBold);
    setFont(_btnPause, newReg);
    setFont(_btnOpenDir, newReg);
    setFont(_btnOptimize, newReg);
    setFont(_lblLib, newSmall);
    setFont(_listLib, newReg);
    setFont(_lblSecTaskbar, newBold);
    setFont(_chkTbEnable, newReg);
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

    // One field height and one list item height for every combo. The combo class draws a frame around
    // the item height and only the class knows how thick it is, so measure it once: with a known item
    // height the window is item + frame and nothing else. The edge metric is the fallback for the
    // case where no picker exists yet. Asking for "kRowH minus the frame" makes the closed field
    // exactly kRowH tall, so a picker lines up with the label of its row at every DPI instead of
    // sitting a few pixels high on scaled screens.
    int frameH = 2 * std::max<int>(1, GetSystemMetricsForDpi(SM_CYEDGE, _dpi));
    HWND probe = nullptr;
    for (HWND c : { _cmbLang, _cmbTbDesktop, _cmbTbMax, _cmbTbStart, _cmbTbIconStyle }) {
        if (c) { probe = c; break; }
    }
    if (probe) {
        const int probeItemH = S(kComboFieldH);
        SendMessageW(probe, CB_SETITEMHEIGHT, static_cast<WPARAM>(-1), static_cast<LPARAM>(probeItemH));
        RECT probeRc{};
        if (GetWindowRect(probe, &probeRc)) {
            const int measured = static_cast<int>(probeRc.bottom - probeRc.top) - probeItemH;
            if (measured > 0) frameH = measured;
        }
    }
    const int fieldH = std::max<int>(S(12), S(kRowH) - frameH);
    for (HWND c : { _cmbLang, _cmbTbDesktop, _cmbTbMax, _cmbTbStart, _cmbTbIconStyle }) {
        if (!c) continue;
        SendMessageW(c, CB_SETITEMHEIGHT, static_cast<WPARAM>(-1), static_cast<LPARAM>(fieldH));
        SendMessageW(c, CB_SETITEMHEIGHT, 0, static_cast<LPARAM>(S(kComboItemH)));
    }

    if (_fontRegular) DeleteObject(_fontRegular);
    if (_fontBold)    DeleteObject(_fontBold);
    if (_fontSmall)   DeleteObject(_fontSmall);
    _fontRegular = newReg;
    _fontBold    = newBold;
    _fontSmall   = newSmall;
    _fontIsZh    = IsChineseUi(_app ? _app->Settings().language : std::wstring(L"zh-CN"));

    // The library box is sized by rows, not by a fixed pixel height: measure the list font at the
    // current DPI and store the item height the list box really uses. The layout then adds the
    // box's own frame to place exactly kLibraryRows rows.
    int rowH = S(kListItemH);
    {
        HWND owner = _listLib ? _listLib : _hwnd;
        HDC measureDc = GetDC(owner);
        if (measureDc) {
            HGDIOBJ oldFont = _fontRegular ? SelectObject(measureDc, _fontRegular) : nullptr;
            TEXTMETRICW tm{};
            if (GetTextMetricsW(measureDc, &tm)) {
                rowH = std::max<int>(rowH, static_cast<int>(tm.tmHeight) + S(2));
            }
            if (oldFont) SelectObject(measureDc, oldFont);
            ReleaseDC(owner, measureDc);
        }
    }
    if (_listLib) {
        SendMessageW(_listLib, LB_SETITEMHEIGHT, 0, static_cast<LPARAM>(rowH));
        const LRESULT applied = SendMessageW(_listLib, LB_GETITEMHEIGHT, 0, 0);
        if (applied > 0) rowH = static_cast<int>(applied);
    }
    _listItemH = rowH;

    // Text metrics changed: the cached layout must be measured again before the next paint.
    InvalidateLayout();
}

void SettingsWindow::CreateControls() {
    const UINT prevDpi = _dpi;
    _dpi = GetDpiForWindow(_hwnd);
    if (_dpi < 96) _dpi = 96;
    if (_dpi != prevDpi) RebuildThemeBrushes();
    _appliedLang.clear();

    constexpr DWORD kComboStyle = WS_CHILD | WS_VISIBLE | WS_TABSTOP | WS_VSCROLL |
                                  CBS_DROPDOWNLIST | CBS_OWNERDRAWFIXED | CBS_HASSTRINGS;
    constexpr DWORD kCheckStyle = WS_CHILD | WS_VISIBLE | WS_TABSTOP | BS_AUTOCHECKBOX;
    constexpr DWORD kButtonStyle = WS_CHILD | WS_VISIBLE | WS_TABSTOP | BS_PUSHBUTTON;
    // SS_CENTERIMAGE keeps every single-line label on the same baseline as the kRowH-high controls
    // next to it, independent of the font's ascent/descent at a given DPI.
    constexpr DWORD kLabelStyle = WS_CHILD | WS_VISIBLE | SS_CENTERIMAGE;
    constexpr DWORD kRightLabelStyle = kLabelStyle | SS_RIGHT;

    _lblStatus = CreateWindowW(L"STATIC",   L"", kLabelStyle | SS_LEFTNOWORDWRAP | SS_ENDELLIPSIS, 0, 0, 10, 10, _hwnd, nullptr, _hInst, nullptr);
    _lblLang   = CreateWindowW(L"STATIC",   L"", kRightLabelStyle, 0, 0, 10, 10, _hwnd, nullptr, _hInst, nullptr);
    _cmbLang   = CreateWindowW(L"COMBOBOX", L"", kComboStyle, 0, 0, 10, 10, _hwnd, reinterpret_cast<HMENU>(ID_CMB_LANG), _hInst, nullptr);

    _lblSecWp   = CreateWindowW(L"STATIC", L"", kLabelStyle, 0, 0, 10, 10, _hwnd, nullptr, _hInst, nullptr);
    _lblCurWp   = CreateWindowW(L"STATIC", L"", kLabelStyle | SS_PATHELLIPSIS, 0, 0, 10, 10, _hwnd, nullptr, _hInst, nullptr);
    _btnImport  = CreateWindowW(L"BUTTON", L"", WS_CHILD | WS_VISIBLE | WS_TABSTOP | BS_DEFPUSHBUTTON, 0, 0, 10, 10, _hwnd, reinterpret_cast<HMENU>(ID_BTN_IMPORT), _hInst, nullptr);
    _btnPause   = CreateWindowW(L"BUTTON", L"", kButtonStyle, 0, 0, 10, 10, _hwnd, reinterpret_cast<HMENU>(ID_BTN_PAUSE), _hInst, nullptr);
    _btnOpenDir = CreateWindowW(L"BUTTON", L"", kButtonStyle, 0, 0, 10, 10, _hwnd, reinterpret_cast<HMENU>(ID_BTN_OPENDIR), _hInst, nullptr);
    _btnOptimize = CreateWindowW(L"BUTTON", L"", kButtonStyle, 0, 0, 10, 10, _hwnd, reinterpret_cast<HMENU>(ID_BTN_OPTIMIZE), _hInst, nullptr);
    _lblLib     = CreateWindowW(L"STATIC", L"", kLabelStyle, 0, 0, 10, 10, _hwnd, nullptr, _hInst, nullptr);
    _listLib    = CreateWindowExW(WS_EX_CLIENTEDGE, L"LISTBOX", L"",
                                  WS_CHILD | WS_VISIBLE | WS_TABSTOP | WS_VSCROLL | LBS_NOTIFY | LBS_NOINTEGRALHEIGHT,
                                  0, 0, 10, 10, _hwnd, reinterpret_cast<HMENU>(ID_LIST_LIB), _hInst, nullptr);

    _lblSecTaskbar = CreateWindowW(L"STATIC",   L"", kLabelStyle, 0, 0, 10, 10, _hwnd, nullptr, _hInst, nullptr);
    _chkTbEnable   = CreateWindowW(L"BUTTON",   L"", kCheckStyle, 0, 0, 10, 10, _hwnd, reinterpret_cast<HMENU>(ID_CHK_TB_ENABLE), _hInst, nullptr);
    _cmbTbDesktop  = CreateWindowW(L"COMBOBOX", L"", kComboStyle, 0, 0, 10, 10, _hwnd, reinterpret_cast<HMENU>(ID_CMB_TB_DESKTOP), _hInst, nullptr);
    _chkTbHideLine = CreateWindowW(L"BUTTON",   L"", kCheckStyle, 0, 0, 10, 10, _hwnd, reinterpret_cast<HMENU>(ID_CHK_TB_HIDE_LINE), _hInst, nullptr);
    _lblTbIconStyle = CreateWindowW(L"STATIC",  L"", kRightLabelStyle, 0, 0, 10, 10, _hwnd, nullptr, _hInst, nullptr);
    _cmbTbIconStyle = CreateWindowW(L"COMBOBOX", L"", kComboStyle, 0, 0, 10, 10, _hwnd, reinterpret_cast<HMENU>(ID_CMB_TB_ICON_STYLE), _hInst, nullptr);
    _chkTbDynMax   = CreateWindowW(L"BUTTON",   L"", kCheckStyle, 0, 0, 10, 10, _hwnd, reinterpret_cast<HMENU>(ID_CHK_TB_DYN_MAX), _hInst, nullptr);
    _cmbTbMax      = CreateWindowW(L"COMBOBOX", L"", kComboStyle, 0, 0, 10, 10, _hwnd, reinterpret_cast<HMENU>(ID_CMB_TB_MAX), _hInst, nullptr);
    _chkTbDynStart = CreateWindowW(L"BUTTON",   L"", kCheckStyle, 0, 0, 10, 10, _hwnd, reinterpret_cast<HMENU>(ID_CHK_TB_DYN_START), _hInst, nullptr);
    _cmbTbStart    = CreateWindowW(L"COMBOBOX", L"", kComboStyle, 0, 0, 10, 10, _hwnd, reinterpret_cast<HMENU>(ID_CMB_TB_START), _hInst, nullptr);

    _lblSecAudioPerf = CreateWindowW(L"STATIC", L"", kLabelStyle, 0, 0, 10, 10, _hwnd, nullptr, _hInst, nullptr);
    _chkMute   = CreateWindowW(L"BUTTON", L"", kCheckStyle, 0, 0, 10, 10, _hwnd, reinterpret_cast<HMENU>(ID_CHK_MUTE), _hInst, nullptr);
    _trkVol    = CreateWindowW(TRACKBAR_CLASSW, L"", WS_CHILD | WS_VISIBLE | WS_TABSTOP | TBS_HORZ | TBS_NOTICKS,
                               0, 0, 10, 10, _hwnd, reinterpret_cast<HMENU>(ID_TRK_VOL), _hInst, nullptr);
    SendMessageW(_trkVol, TBM_SETRANGE, TRUE, MAKELPARAM(0, 100));
    _lblVolVal = CreateWindowW(L"STATIC", L"35%", kLabelStyle, 0, 0, 10, 10, _hwnd, nullptr, _hInst, nullptr);
    _chkFull   = CreateWindowW(L"BUTTON", L"", kCheckStyle, 0, 0, 10, 10, _hwnd, reinterpret_cast<HMENU>(ID_CHK_FULL), _hInst, nullptr);
    _chkMax    = CreateWindowW(L"BUTTON", L"", kCheckStyle, 0, 0, 10, 10, _hwnd, reinterpret_cast<HMENU>(ID_CHK_MAX), _hInst, nullptr);
    _chkBat    = CreateWindowW(L"BUTTON", L"", kCheckStyle, 0, 0, 10, 10, _hwnd, reinterpret_cast<HMENU>(ID_CHK_BAT), _hInst, nullptr);

    _lblSecCodec     = CreateWindowW(L"STATIC", L"", kLabelStyle, 0, 0, 10, 10, _hwnd, nullptr, _hInst, nullptr);
    _btnCheckCodec   = CreateWindowW(L"BUTTON", L"", kButtonStyle, 0, 0, 10, 10, _hwnd, reinterpret_cast<HMENU>(ID_BTN_CHECK_CODEC), _hInst, nullptr);
    _btnInstallCodec = CreateWindowW(L"BUTTON", L"", kButtonStyle, 0, 0, 10, 10, _hwnd, reinterpret_cast<HMENU>(ID_BTN_INSTALL_CODEC), _hInst, nullptr);
    // Missing codec lists are concatenated at runtime, so let the label ellipsize instead of clipping.
    _lblCodecStatus  = CreateWindowW(L"STATIC", L"", kLabelStyle | SS_LEFTNOWORDWRAP | SS_ENDELLIPSIS,
                                     0, 0, 10, 10, _hwnd, nullptr, _hInst, nullptr);

    _lblSecGeneral = CreateWindowW(L"STATIC", L"", kLabelStyle, 0, 0, 10, 10, _hwnd, nullptr, _hInst, nullptr);
    _chkAutoStart  = CreateWindowW(L"BUTTON", L"", kCheckStyle, 0, 0, 10, 10, _hwnd, reinterpret_cast<HMENU>(ID_CHK_AUTOSTART), _hInst, nullptr);

    RecreateFonts();
    RegisterTabStops();
    SyncFromController(true);
}

void SettingsWindow::RegisterTabStops() {
    // Reading order. main.cpp's message loop does not call IsDialogMessage(), so the window owns
    // Tab/Shift+Tab navigation itself through ControlSubclassProc().
    _tabStops = { _cmbLang, _btnImport, _btnPause, _btnOpenDir, _btnOptimize, _listLib,
                  _chkTbEnable, _cmbTbDesktop, _cmbTbIconStyle, _chkTbHideLine,
                  _chkTbDynMax, _cmbTbMax, _chkTbDynStart, _cmbTbStart,
                  _chkMute, _trkVol, _chkFull, _chkMax, _chkBat,
                  _btnCheckCodec, _btnInstallCodec, _chkAutoStart };
    for (HWND h : _tabStops) {
        if (!h) continue;
        SetWindowSubclass(h, ControlSubclassProc, static_cast<UINT_PTR>(GetDlgCtrlID(h)),
                          reinterpret_cast<DWORD_PTR>(this));
    }
}

void SettingsWindow::FocusStep(bool backwards) const {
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
    const int pad = S(10);
    // A combo's placement includes its drop-down list height; only its closed field sits on screen.
    // All other controls (including the 5-row library list) use their real height, capped to the viewport.
    const int rawVisibleH = IsOwnerDrawComboId(GetDlgCtrlID(ctrl)) ? S(kRowH) : found->h;
    const int visibleH = std::min(rawVisibleH, std::max(S(kRowH), _viewH - 2 * pad));
    if (_scrollV) {
        const int top = found->y - _scrollY;
        if (top < pad) {
            ScrollTo(_scrollY + top - pad);
        } else if (top + visibleH > _viewH - pad) {
            ScrollTo(_scrollY + top + visibleH - _viewH + pad);
        }
    }
    if (_scrollH) {
        const int visibleW = std::min(found->w, std::max(S(80), _viewW - 2 * pad));
        const int left = found->x - _scrollX;
        if (left < pad) {
            ScrollToX(_scrollX + left - pad);
        } else if (left + visibleW > _viewW - pad) {
            ScrollToX(_scrollX + left + visibleW - _viewW + pad);
        }
    }
}

void SettingsWindow::CloseOpenCombos() const {
    for (HWND c : { _cmbLang, _cmbTbDesktop, _cmbTbMax, _cmbTbStart, _cmbTbIconStyle }) {
        if (c && SendMessageW(c, CB_GETDROPPEDSTATE, 0, 0) != FALSE) {
            SendMessageW(c, CB_SHOWDROPDOWN, FALSE, 0);
        }
    }
}

void SettingsWindow::ScrollTo(int y) {
    if (!_hwnd || !IsWindow(_hwnd)) return;
    const int next = std::clamp(y, 0, std::max(0, _plan.contentH - _viewH));
    if (next == _scrollY) return;
    CloseOpenCombos();
    _scrollY = next;
    SCROLLINFO si{};
    si.cbSize = sizeof(si);
    si.fMask = SIF_POS;
    si.nPos = _scrollY;
    SetScrollInfo(_hwnd, SB_VERT, &si, TRUE);
    // Only the offset changed: replay the cached coordinates with SWP_NOSIZE.
    ApplyPlacements(/*positionOnly=*/true);
}

void SettingsWindow::ScrollToX(int x) {
    if (!_hwnd || !IsWindow(_hwnd)) return;
    const int next = std::clamp(x, 0, std::max(0, _plan.contentW - _viewW));
    if (next == _scrollX) return;
    CloseOpenCombos();
    _scrollX = next;
    SCROLLINFO si{};
    si.cbSize = sizeof(si);
    si.fMask = SIF_POS;
    si.nPos = _scrollX;
    SetScrollInfo(_hwnd, SB_HORZ, &si, TRUE);
    ApplyPlacements(/*positionOnly=*/true);
}

void SettingsWindow::LayoutAllControls() {
    if (!_hwnd || !IsWindow(_hwnd) || !_app) return;
    if (_layingOut) {
        // A DPI change can arrive while the window is being resized below; remember to redo the
        // measurement instead of leaving a layout built for the previous monitor.
        _layoutPending = true;
        return;
    }
    ScopedFlag layingOut(_layingOut);
    for (int pass = 0; pass < 3; ++pass) {
        _layoutPending = false;
        RebuildLayout();
        UpdateScrollMetrics(!_inSizeMove);
        ApplyPlacements();
        if (!_layoutPending) break;
    }
}

void SettingsWindow::RebuildLayout() {
    _layoutValid = false;
    _plan.items.clear();
    if (!_hwnd || !IsWindow(_hwnd) || !_app) return;

    const auto& lang = _app->Settings().language;

    struct ScopedDc {
        HWND hwnd = nullptr;
        HDC dc = nullptr;
        ~ScopedDc() { if (dc) ReleaseDC(hwnd, dc); }
    } measureDcGuard{ _hwnd, GetDC(_hwnd) };
    HDC measureDc = measureDcGuard.dc;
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
    const int rowGap = S(kRowGap);
    const int btnH   = S(kButtonH);
    const int gap    = S(8);
    const int boxW   = S(16);   // checkbox glyph
    const int boxGap = S(8);    // glyph -> label

    // Library box: exactly kLibraryRows rows. Compute the WS_EX_CLIENTEDGE frame directly for _dpi
    // instead of querying _listLib's pre-DPI window rect during WM_DPICHANGED.
    int listRowH = (_listItemH > 0) ? _listItemH : S(kListItemH);
    if (_listLib) {
        const LRESULT applied = SendMessageW(_listLib, LB_GETITEMHEIGHT, 0, 0);
        if (applied > 0) listRowH = static_cast<int>(applied);
    }
    RECT listFrame{};
    int listFrameH = 0;
    if (AdjustWindowRectExForDpi(&listFrame, WS_CHILD, FALSE, WS_EX_CLIENTEDGE, _dpi)) {
        listFrameH = std::max<int>(0, static_cast<int>(listFrame.bottom - listFrame.top));
    }
    if (listFrameH <= 0) {
        listFrameH = 2 * std::max<int>(1, GetSystemMetricsForDpi(SM_CYEDGE, _dpi));
    }
    const int listH = kLibraryRows * listRowH + listFrameH;

    // A frameless picker needs no room for a button: its width is the widest value plus the value
    // inset, the gap and the chevron. The drop-down list is widened separately so every option
    // stays readable without stretching the row that holds the picker.
    auto fitCombos = [&](std::initializer_list<HWND> combos, HFONT font, std::initializer_list<const char*> keys, int minW) -> int {
        int maxTxt = 0;
        for (const char* k : keys) maxTxt = std::max(maxTxt, textW(font, Tr(k, lang)));
        const int field = std::max(minW, maxTxt + S(8) + S(6) + S(8) + S(8));
        const int dropW = std::max(field, maxTxt + S(24));
        for (HWND combo : combos) {
            if (combo) SendMessageW(combo, CB_SETDROPPEDWIDTH, dropW, 0);
        }
        return field;
    };
    // Every check row shares one metric: left inset + glyph + gap + text + right padding. The
    // custom draw puts the glyph at x+2 and the text after it, so the padding must match exactly
    // or the last character would be ellipsized by the control's own width. The trailing padding is
    // also what keeps the colon-to-field distance equal to a plain label's (see gapField below).
    auto chkW = [&](const char* key) {
        return S(2) + boxW + boxGap + textW(_fontRegular, Tr(key, lang)) + S(4);
    };

    const std::initializer_list<const char*> styleKeys = { "TbStyleNormal", "TbStyleClear", "TbStyleBlur", "TbStyleAcrylic" };
    const std::initializer_list<const char*> iconKeys  = { "TbIconAuto", "TbIconLight", "TbIconDark" };
    const std::initializer_list<const char*> langKeys  = { "LangSystem", "LangZh", "LangEn" };

    const int styleCmbW  = fitCombos({ _cmbTbDesktop, _cmbTbMax, _cmbTbStart }, _fontRegular, styleKeys, S(80));
    const int iconCmbW   = fitCombos({ _cmbTbIconStyle }, _fontRegular, iconKeys, S(64));
    const int langComboW = fitCombos({ _cmbLang }, _fontSmall, langKeys, S(64));

    // ---- intrinsic widths -------------------------------------------------------------------
    const int wEnable    = chkW("OptTbEnable");
    const int wHideLine  = chkW("OptTbHideLine");
    const int wIconLbl   = textW(_fontRegular, Tr("TbIconStyleLabel", lang));
    const int wDynMax    = chkW("OptTbMaxEffect");
    const int wDynStart  = chkW("OptTbStartEffect");

    const int wImport  = std::max<int>(S(140), textW(_fontBold, Tr("BtnImport", lang)) + S(26));
    const int wPause   = std::max<int>(S(104), textW(_fontRegular, Tr("BtnPause", lang)) + S(26));
    const int wOpenDir = std::max<int>(S(96), textW(_fontRegular, Tr("BtnOpenDir", lang)) + S(26));
    // The optimize button swaps its label while the library job runs; fit the wider one.
    const int wOptimize = std::max<int>(S(96), std::max(textW(_fontRegular, Tr("BtnOptimizeLib", lang)),
                                                        textW(_fontRegular, Tr("BtnOptimizing", lang))) + S(26));
    const int wLibLbl  = textW(_fontSmall, Tr("LibraryLabel", lang)) + S(4);

    // The audio switch swaps between two labels, so its box has to fit the wider one.
    const int wMute   = std::max(chkW("OptMute"), chkW("OptVolume"));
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

    const int gapLbl = S(6);    // label -> control that follows it
    // Every row keeps the same visible distance from the label's colon to the field edge (gapField).
    // A check-box label ends checkTail pixels before its control edge, a plain right-aligned label
    // ends exactly on it, so the two need different offsets to land on the same visual gap.
    const int gapField = S(6);
    const int checkTail = S(4);
    const int gapCheckField = std::max<int>(0, gapField - checkTail);
    const int gapCtrl = S(12);
    const int gapValue = S(8);  // track -> value; the value belongs to the control, not to the row edge
    const int groupGap = S(16); // between two switch+picker groups on one row
    const int rowBtnsW = wImport + gap + wPause + gap + wOpenDir + gap + wOptimize;
    const int rowVolW = wMute + S(24) + S(40) + gapValue + wVolVal;
    const int rowGuardW = wFull + groupGap + wMaxChk + groupGap + wBatChk;
    const int rowCodecW = wCheck + S(12) + wInstall;
    // Row 1 pairs the two pickers that are always active; the divider switch keeps its own row, and
    // each conditional style gets a full row of its own below it.
    const int taskbarRow1W = wEnable + gapCheckField + styleCmbW + groupGap +
                             wIconLbl + gapField + iconCmbW;
    const int taskbarRow3W = wDynMax + gapCheckField + styleCmbW;
    const int taskbarRow4W = wDynStart + gapCheckField + styleCmbW;
    const int taskbarW = std::max({ taskbarRow1W, wHideLine, taskbarRow3W, taskbarRow4W });

    // Single column: one content width fits the widest row of any card, and every card spans it.
    // The cards stack in reading order, so the window grows downwards to fit all five sections.
    const int margin = S(kMargin);
    const int pad = S(kCardPadX);
    const int sectionGap = S(kCardGap);
    const int cardW = std::max({ S(kMinContentW), rowBtnsW, wLibLbl, wNoWp, rowVolW,
                                 rowGuardW, taskbarW, rowCodecW, wAutoStart, topBarW }) + 2 * pad;
    const int cardX = margin;
    const int right = cardX + cardW - pad;
    const int topY = S(kTopInset);
    const int langCmbX = right - langComboW;
    const int langLblX = langCmbX - gapLbl - langLblW;
    place(_lblStatus, cardX + pad, topY + S(1), langLblX - cardX - pad - gapCtrl, S(kTopBarH));
    place(_lblLang, langLblX, topY + S(1), langLblW, S(kTopBarH));
    place(_cmbLang, langCmbX, topY, langComboW, S(kComboDropH));

    auto section = [&](HWND title, int top) {
        const int headerY = top + S(kCardPadTop);
        place(title, cardX + pad, headerY, cardW - 2 * pad, S(kSectionTitleH));
        return headerY + S(kSectionTitleH) + S(kSectionGap);
    };
    auto wallpaper = [&](int top) {
        const int x = cardX + pad, cw = cardW - 2 * pad;
        int y = section(_lblSecWp, top);
        place(_lblCurWp, x, y, cw, S(20));
        y += S(20) + S(4);
        place(_btnImport, x, y, wImport, btnH);
        place(_btnPause, x + wImport + gap, y, wPause, btnH);
        place(_btnOpenDir, x + wImport + wPause + gap * 2, y, wOpenDir, btnH);
        place(_btnOptimize, x + wImport + wPause + wOpenDir + gap * 3, y, wOptimize, btnH);
        y += btnH + S(6);
        place(_lblLib, x, y, cw, S(18));
        y += S(18) + S(2);
        place(_listLib, x, y, cw, listH);
        return y + listH + S(kCardPadBottom);
    };
    auto taskbar = [&](int top) {
        const int x = cardX + pad;
        int y = section(_lblSecTaskbar, top);
        // Row 1: the switch for the active style, then the icon style beside it.
        int cx = x;
        place(_chkTbEnable, cx, y, wEnable, rowH);
        cx += wEnable + gapCheckField;
        place(_cmbTbDesktop, cx, y, styleCmbW, S(kComboDropH));
        cx += styleCmbW + groupGap;
        place(_lblTbIconStyle, cx, y, wIconLbl, rowH);
        cx += wIconLbl + gapField;
        place(_cmbTbIconStyle, cx, y, iconCmbW, S(kComboDropH));
        // Row 2: the divider switch on its own.
        y += rowH + rowGap;
        place(_chkTbHideLine, x, y, wHideLine, rowH);
        // Row 3 and row 4: one conditional style each.
        y += rowH + rowGap;
        place(_chkTbDynMax, x, y, wDynMax, rowH);
        place(_cmbTbMax, x + wDynMax + gapCheckField, y, styleCmbW, S(kComboDropH));
        y += rowH + rowGap;
        place(_chkTbDynStart, x, y, wDynStart, rowH);
        place(_cmbTbStart, x + wDynStart + gapCheckField, y, styleCmbW, S(kComboDropH));
        return y + rowH + S(kCardPadBottom);
    };
    auto audio = [&](int top) {
        const int x = cardX + pad;
        int y = section(_lblSecAudioPerf, top);
        // One row: the audio switch (its label names the state), then the short track with its value.
        // Track and value are one group: the value sits right behind the track and the group is
        // centred in the row, so the white space on both sides of it is the same.
        const int switchEnd = x + wMute;
        const int trkH = std::min(rowH, S(20));
        const int freeSpace = std::max<int>(0, right - switchEnd);
        const int barW = std::max<int>(S(40), std::min(freeSpace - 2 * S(24) - gapValue - wVolVal, S(260)));
        const int groupW = barW + gapValue + wVolVal;
        const int groupX = switchEnd + std::max<int>(0, (freeSpace - groupW) / 2);
        place(_chkMute, x, y, wMute, rowH);
        place(_trkVol, groupX, y + (rowH - trkH) / 2, barW, trkH);
        place(_lblVolVal, groupX + barW + gapValue, y, wVolVal, rowH);
        y += rowH + rowGap;
        // The three pause guards share one row, in the order they apply to the user.
        place(_chkFull, x, y, wFull, rowH);
        place(_chkMax, x + wFull + groupGap, y, wMaxChk, rowH);
        place(_chkBat, x + wFull + groupGap + wMaxChk + groupGap, y, wBatChk, rowH);
        return y + rowH + S(kCardPadBottom);
    };
    auto codecs = [&](int top) {
        const int x = cardX + pad;
        int y = section(_lblSecCodec, top);
        place(_btnCheckCodec, x, y, wCheck, btnH);
        place(_btnInstallCodec, x + wCheck + gapCtrl, y, wInstall, btnH);
        y += btnH + S(6);
        place(_lblCodecStatus, x, y, cardW - 2 * pad, S(18));
        return y + S(18) + S(kCardPadBottom);
    };
    auto general = [&](int top) {
        const int y = section(_lblSecGeneral, top);
        place(_chkAutoStart, cardX + pad, y, wAutoStart, rowH);
        return y + rowH + S(kCardPadBottom);
    };
    const int bodyTop = topY + S(kTopBarH) + S(8);
    const int wpBottom = wallpaper(bodyTop);
    const int tbTop = wpBottom + sectionGap;
    const int tbBottom = taskbar(tbTop);
    const int audioTop = tbBottom + sectionGap;
    const int audioBottom = audio(audioTop);
    const int codecTop = audioBottom + sectionGap;
    const int codecBottom = codecs(codecTop);
    const int generalTop = codecBottom + sectionGap;
    const int generalBottom = general(generalTop);
    _plan.cards[0] = { cardX, bodyTop, cardX + cardW, wpBottom };
    _plan.cards[1] = { cardX, tbTop, cardX + cardW, tbBottom };
    _plan.cards[2] = { cardX, audioTop, cardX + cardW, audioBottom };
    _plan.cards[3] = { cardX, codecTop, cardX + cardW, codecBottom };
    _plan.cards[4] = { cardX, generalTop, cardX + cardW, generalBottom };
    _plan.contentW = cardW + 2 * margin;
    _plan.contentH = generalBottom + margin;

    _layoutValid = true;
}

bool SettingsWindow::UpdateScrollMetrics(bool clampPosition) {
    if (!_hwnd || !IsWindow(_hwnd)) return false;
    // Never resize or move an iconic (minimized) window; its GetWindowRect() is (-32000, -32000)
    // and calling SetWindowPos while WS_MINIMIZE is set corrupts its restore geometry.
    if (IsIconic(_hwnd)) {
        _metricsDirty = true;
        return false;
    }
    _metricsDirty = false;
    const bool prevScrollV = _scrollV;
    const bool prevScrollH = _scrollH;
    const int prevScrollX = _scrollX;
    const int prevScrollY = _scrollY;
    const int prevViewW = _viewW;
    const int prevViewH = _viewH;
    const int contentW = _plan.contentW;
    const int contentH = _plan.contentH;

    // On smaller work areas preserve access to all controls with scrollbars.
    const RECT work = MonitorWorkArea(_hwnd);
    int workW = work.right - work.left;
    int workH = work.bottom - work.top;
    if (workW <= 0) workW = S(1024);
    if (workH <= 0) workH = S(720);

    const DWORD baseStyle = static_cast<DWORD>(GetWindowLongPtrW(_hwnd, GWL_STYLE)) & ~(WS_VSCROLL | WS_HSCROLL);
    RECT frame{}; // Measure non-client chrome only; the content width is added below.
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
        const bool v = contentH > maxViewH - (needH ? sbH : 0);
        const bool h = contentW > maxViewW - (v ? sbW : 0);
        if (v == needV && h == needH) break;
        needV = v;
        needH = h;
    }
    _scrollV = needV;
    _scrollH = needH;
    _viewW = std::min(contentW, std::max(0, maxViewW - (needV ? sbW : 0)));
    _viewH = std::min(contentH, std::max(0, maxViewH - (needH ? sbH : 0)));
    _scrollX = std::clamp(_scrollX, 0, std::max(0, contentW - _viewW));
    _scrollY = std::clamp(_scrollY, 0, std::max(0, contentH - _viewH));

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
    vsi.nMax = std::max(0, contentH - 1);
    vsi.nPage = static_cast<UINT>(std::max(0, _viewH));
    vsi.nPos = _scrollY;
    SetScrollInfo(_hwnd, SB_VERT, &vsi, TRUE);

    SCROLLINFO hsi{};
    hsi.cbSize = sizeof(hsi);
    hsi.fMask = SIF_RANGE | SIF_PAGE | SIF_POS;
    hsi.nMin = 0;
    hsi.nMax = std::max(0, contentW - 1);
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

    // A language switch or display change can grow the window past the work area; clamp it back
    // unless the user is mid-drag across a multi-monitor DPI boundary.
    if (clampPosition && !_inSizeMove) {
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
    return styleChanged ||
           prevScrollV != _scrollV || prevScrollH != _scrollH ||
           prevScrollX != _scrollX || prevScrollY != _scrollY ||
           prevViewW != _viewW || prevViewH != _viewH;
}

void SettingsWindow::ApplyPlacements(bool positionOnly) {
    if (!_hwnd || !IsWindow(_hwnd) || _plan.items.empty()) return;
    const UINT swpFlags = SWP_NOZORDER | SWP_NOACTIVATE | SWP_NOREDRAW | (positionOnly ? SWP_NOSIZE : 0u);
    HDWP hdwp = BeginDeferWindowPos(static_cast<int>(_plan.items.size()) + 1);
    bool deferFailed = (hdwp == nullptr);
    if (hdwp) {
        for (const Placement& p : _plan.items) {
            if (!p.hwnd || !IsWindow(p.hwnd)) continue;
            const int px = p.x - _scrollX;
            const int py = p.y - _scrollY;
            HDWP next = DeferWindowPos(hdwp, p.hwnd, nullptr, px, py, p.w, p.h, swpFlags);
            if (!next) {
                // On failure DeferWindowPos already freed hdwp; do not call EndDeferWindowPos,
                // and replay all items via SetWindowPos so earlier entries are not stranded.
                hdwp = nullptr;
                deferFailed = true;
                break;
            }
            hdwp = next;
        }
        if (hdwp && !EndDeferWindowPos(hdwp)) {
            deferFailed = true;
        }
    }
    if (deferFailed) {
        for (const Placement& p : _plan.items) {
            if (!p.hwnd || !IsWindow(p.hwnd)) continue;
            SetWindowPos(p.hwnd, nullptr, p.x - _scrollX, p.y - _scrollY, p.w, p.h, swpFlags);
        }
    }

    if (IsWindowVisible(_hwnd)) {
        // Children were moved with SWP_NOREDRAW; invalidate and erase them so controls that rely
        // on WM_ERASEBKGND (trackbar, static labels, listbox) repaint cleanly. No RDW_UPDATENOW:
        // letting the normal paint cycle coalesce avoids per-wheel-notch stutter.
        RedrawWindow(_hwnd, nullptr, nullptr, RDW_INVALIDATE | RDW_ERASE | RDW_ALLCHILDREN);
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

bool SettingsWindow::PrepareForAppExit() {
    // Report whether a deferred language change had not yet been persisted, and also notify the
    // controller directly in case WM_ENDSESSION reached the settings window before Shutdown().
    const bool persistLang = (std::exchange(_deferred, 0u) & kDeferApplyLanguage) != 0;
    _sessionEnding = true;
    if (persistLang && _app) {
        _app->ApplySettingsChanged(false);
    }
    if (_pickerProcess) {
        TerminateProcess(_pickerProcess, 1);
    }
    if (_inModalDialog && _hwnd) {
        HWND popup = GetLastActivePopup(_hwnd);
        if (popup && popup != _hwnd) PostMessageW(popup, WM_CLOSE, 0, 0);
    } else if (_hwnd && IsWindow(_hwnd)) {
        ShowWindow(_hwnd, SW_HIDE);
    }
    return persistLang;
}

void SettingsWindow::ShowOrActivate() {
    if (!_app || _sessionEnding) return;
    if (_inModalDialog) {
        // While the file picker is modal, the settings window is disabled and must not steal
        // activation; bring its open dialog popup to the foreground instead.
        if (_hwnd && IsWindow(_hwnd)) {
            HWND popup = GetLastActivePopup(_hwnd);
            if (popup && popup != _hwnd && IsWindow(popup)) {
                if (IsIconic(popup)) ShowWindow(popup, SW_RESTORE);
                SetForegroundWindow(popup);
            }
        }
        return;
    }

    static bool s_iccInitialized = false;
    if (!s_iccInitialized) {
        INITCOMMONCONTROLSEX icc{ sizeof(icc), ICC_BAR_CLASSES | ICC_STANDARD_CLASSES };
        InitCommonControlsEx(&icc);
        s_iccInitialized = true;
    }

    if (_hwnd && IsWindow(_hwnd)) {
        if (IsIconic(_hwnd)) ShowWindow(_hwnd, SW_RESTORE);
        else ShowWindow(_hwnd, SW_SHOW);
        if (_metricsDirty && _layoutValid && UpdateScrollMetrics(true)) ApplyPlacements();
        HWND fgTarget = GetLastActivePopup(_hwnd);
        SetForegroundWindow((fgTarget && IsWindow(fgTarget)) ? fgTarget : _hwnd);
        SyncFromController(true);
        FocusFirstControl();
        return;
    }

    POINT curPt{};
    GetCursorPos(&curPt);
    HMONITOR targetMon = MonitorFromPoint(curPt, MONITOR_DEFAULTTOPRIMARY);
    RECT workArea{};
    MONITORINFO mi{};
    mi.cbSize = sizeof(mi);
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
            // Cast through void(*)(): the documented way to retype a GetProcAddress result without
            // tripping -Wcast-function-type (and accepted unchanged by MSVC).
            const FARPROC proc = shcore ? GetProcAddress(shcore, "GetDpiForMonitor") : nullptr;
            return proc ? reinterpret_cast<PFN_GetDpiForMonitor>(reinterpret_cast<void (*)()>(proc)) : nullptr;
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
    _scrollX = 0;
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
        const int cx = std::max<int>(workArea.left, workArea.left + ((workArea.right - workArea.left) - realW) / 2);
        const int cy = std::max<int>(workArea.top, workArea.top + ((workArea.bottom - workArea.top) - realH) / 2);
        SetWindowPos(_hwnd, nullptr, cx, cy, 0, 0, SWP_NOSIZE | SWP_NOZORDER | SWP_NOACTIVATE);
    }

    ShowWindow(_hwnd, SW_SHOW);
    UpdateWindow(_hwnd);
    FocusFirstControl();
}

void SettingsWindow::PaintCards(HDC hdc, const RECT* paintRect) {
    RECT client{};
    GetClientRect(_hwnd, &client);
    const RECT dirty = (paintRect && paintRect->right > paintRect->left && paintRect->bottom > paintRect->top)
        ? *paintRect : client;
    FillRect(hdc, &dirty, _bgBrush);

    HGDIOBJ oldPen = SelectObject(hdc, _cardBorderPen);
    HGDIOBJ oldBrush = SelectObject(hdc, _cardBgBrush);
    const int rad = S(10);
    for (const RECT& r : _plan.cards) {
        if (r.right <= r.left || r.bottom <= r.top) continue;
        RECT rr{ r.left - _scrollX, r.top - _scrollY, r.right - _scrollX, r.bottom - _scrollY };
        if (rr.bottom <= dirty.top || rr.top >= dirty.bottom) continue;
        if (rr.right <= dirty.left || rr.left >= dirty.right) continue;
        RoundRect(hdc, rr.left, rr.top, rr.right, rr.bottom, rad, rad);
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
        HPEN checkPen = disabled ? _disabledCheckPen : _checkPen;
        HGDIOBJ oldCheckPen = checkPen ? SelectObject(hdc, checkPen) : nullptr;
        const int cx1 = boxRc.left + box * 24 / 100;
        const int cy1 = boxRc.top  + box * 52 / 100;
        const int cx2 = boxRc.left + box * 43 / 100;
        const int cy2 = boxRc.top  + box * 71 / 100;
        const int cx3 = boxRc.left + box * 78 / 100;
        const int cy3 = boxRc.top  + box * 29 / 100;
        MoveToEx(hdc, cx1, cy1, nullptr);
        LineTo(hdc, cx2, cy2);
        LineTo(hdc, cx3, cy3);
        if (oldCheckPen) SelectObject(hdc, oldCheckPen);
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

// The field outline is redrawn on every scroll step and on every focus/hover change. At high DPI the
// hairline is 2px wide, which the stock DC_PEN cannot draw; the state pens for that case are built
// with the theme (RebuildThemeBrushes) and only selected here, so a paint never allocates a pen. A
// single colour-keyed cache used to be recreated whenever two neighbouring fields differed in state
// (one focused, or the taskbar pickers disabled), i.e. on most repaints of the page.
void SettingsWindow::PaintComboField(HWND combo, HDC hdc) const {
    if (!combo || !hdc) return;
    RECT rc{};
    if (!GetClientRect(combo, &rc) || rc.right <= rc.left || rc.bottom <= rc.top) return;

    const bool disabled = !IsCtrlEnabled(combo);
    const bool focused = !disabled && GetFocus() == combo;
    const bool hot = !disabled && !focused && _hotCombo == combo;
    const COLORREF surface = ComboSurfaceColor(combo);
    const COLORREF fill = hot ? MixColor(CardBgColor(), TextColor(), 5) : CardBgColor();

    // The field is one framed box. Its text keeps a fixed inset from the left edge and the chevron a
    // fixed inset from the right one, so every row starts its value at the same distance inside the
    // box and no value ever touches an edge. Focus recolours the outline only.
    COLORREF stroke = FieldBorderColor();
    HPEN statePen = _fieldPen;
    if (disabled) {
        stroke = MixColor(stroke, CardBgColor(), 55);
        statePen = _fieldDisabledPen;
    } else if (focused) {
        stroke = AccentColor();
        statePen = _accentPen;
    } else if (hot) {
        stroke = MixColor(stroke, TextColor(), 30);
        statePen = _fieldHotPen;
    }

    FillRectColor(hdc, rc, surface);  // rounded corners must fall back on the surface behind the field
    const int penW = std::max<int>(1, S(1));
    const int inset = penW;
    const int radius = S(6);
    HGDIOBJ oldBrush = SelectObject(hdc, GetStockObject(DC_BRUSH));
    SetDCBrushColor(hdc, fill);
    // penW == 1 keeps the stock DC_PEN (no owned object); wider hairlines use the prebuilt state pen.
    HPEN strokePen = (penW > 1) ? statePen : nullptr;
    HGDIOBJ oldPen = SelectObject(hdc, strokePen ? static_cast<HGDIOBJ>(strokePen) : GetStockObject(DC_PEN));
    if (!strokePen) SetDCPenColor(hdc, stroke);
    RoundRect(hdc, rc.left + inset, rc.top + inset, rc.right - inset, rc.bottom - inset, radius, radius);
    SelectObject(hdc, oldPen);
    SelectObject(hdc, oldBrush);

    const HFONT font = (combo == _cmbLang) ? _fontSmall : _fontRegular;
    HGDIOBJ oldFont = font ? SelectObject(hdc, font) : nullptr;
    const int sel = static_cast<int>(SendMessageW(combo, CB_GETCURSEL, 0, 0));
    wchar_t text[256]{};
    if (sel >= 0) {
        const LRESULT len = SendMessageW(combo, CB_GETLBTEXTLEN, static_cast<WPARAM>(sel), 0);
        if (len > 0 && static_cast<size_t>(len) < std::size(text)) {
            SendMessageW(combo, CB_GETLBTEXT, static_cast<WPARAM>(sel), reinterpret_cast<LPARAM>(text));
        }
    }

    const int half = std::max<int>(2, S(4));
    const int drop = std::max<int>(2, S(2));
    const int textLeft = static_cast<int>(rc.left) + S(8);
    const int chevronCx = static_cast<int>(rc.right) - S(8) - half;
    const int textEnd = std::max<int>(textLeft, chevronCx - half - S(6));
    const int cy = (rc.top + rc.bottom) / 2;

    if (text[0] && textEnd > textLeft) {
        RECT textRc{ textLeft, rc.top, textEnd, rc.bottom };
        SetBkMode(hdc, TRANSPARENT);
        SetTextColor(hdc, disabled ? DisabledTextColor() : TextColor());
        DrawTextW(hdc, text, -1, &textRc,
                  DT_LEFT | DT_VCENTER | DT_SINGLELINE | DT_NOPREFIX | DT_END_ELLIPSIS);
    }

    if (HPEN chevronPen = disabled ? _disabledGlyphPen : _glyphPen) {
        HGDIOBJ oldGlyphPen = SelectObject(hdc, chevronPen);
        MoveToEx(hdc, chevronCx - half, cy - drop, nullptr);
        LineTo(hdc, chevronCx, cy + drop);
        LineTo(hdc, chevronCx + half, cy - drop);
        SelectObject(hdc, oldGlyphPen);
    }
    if (oldFont) SelectObject(hdc, oldFont);
}

void SettingsWindow::SetControlEnabled(HWND ctrl, bool enabled) {
    if (!ctrl || IsCtrlEnabled(ctrl) == enabled) return;
    // Win32 sets focus to NULL when the currently focused child is disabled, which would strand
    // Tab/Shift+Tab/Esc navigation because this window does not run IsDialogMessageW. Move focus
    // to the next tab stop (or the parent window) before disabling.
    const bool hadFocus = (!enabled && GetFocus() == ctrl);
    if (hadFocus) FocusStep(false);
    EnableWindow(ctrl, enabled ? TRUE : FALSE);
    if (hadFocus && (!GetFocus() || GetFocus() == ctrl) && _hwnd && IsWindow(_hwnd)) SetFocus(_hwnd);
    InvalidateRect(ctrl, nullptr, FALSE);
}

void SettingsWindow::UpdateTaskbarControlStates() {
    if (!_hwnd || !_app) return;
    const auto& s = _app->Settings();
    const bool on = s.taskbarEnabled;
    const bool wasOn = IsCtrlEnabled(_cmbTbDesktop);

    // The master switch itself always stays available; everything it owns follows it, and the
    // effect combo keeps showing the stored style while disabled so the default is never lost.
    SetControlEnabled(_cmbTbDesktop, on);
    SetControlEnabled(_chkTbHideLine, on);
    SetControlEnabled(_cmbTbIconStyle, on);
    SetControlEnabled(_chkTbDynMax, on);
    SetControlEnabled(_cmbTbMax, on && s.taskbarDynamicMaximized);
    SetControlEnabled(_chkTbDynStart, on);
    SetControlEnabled(_cmbTbStart, on && s.taskbarDynamicStart);

    if (wasOn != on) {
        // The labels next to those controls dim with them instead of looking actionable.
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
    SetControlEnabled(_btnPause, _app->HasActiveWallpaper());
    UpdateOptimizeButton();
}

void SettingsWindow::UpdateOptimizeButton() {
    if (!_btnOptimize || !_app) return;
    const bool running = _app->IsOptimizingLibrary();
    SetTextIfChanged(_btnOptimize, Tr(running ? "BtnOptimizing" : "BtnOptimizeLib", _app->Settings().language));
    SetControlEnabled(_btnOptimize, !running && !_libraryFiles.empty());
}

void SettingsWindow::SyncFromController(bool refreshLibrary) {
    if (!_hwnd || !IsWindow(_hwnd) || !_app) return;
    if (_sessionEnding) return;
    ScopedFlag syncing(_syncing);
    const auto& s = _app->Settings();

    SetCheckState(_chkMute, s.mute);
    if (static_cast<int>(SendMessageW(_trkVol, TBM_GETPOS, 0, 0)) != s.volume) {
        SendMessageW(_trkVol, TBM_SETPOS, TRUE, s.volume);
    }
    SetControlEnabled(_trkVol, !s.mute);
    wchar_t volBuf[16]{};
    swprintf_s(volBuf, L"%d%%", s.volume);
    SetTextIfChanged(_lblVolVal, volBuf);

    SetCheckState(_chkTbEnable, s.taskbarEnabled);
    SetCheckState(_chkTbDynMax, s.taskbarDynamicMaximized);
    SetCheckState(_chkTbDynStart, s.taskbarDynamicStart);
    SetCheckState(_chkTbHideLine, s.taskbarHideLine);

    SetCheckState(_chkFull, s.pauseOnFullscreen);
    SetCheckState(_chkMax, s.pauseOnMaximized);
    SetCheckState(_chkBat, s.pauseOnBattery);
    SetCheckState(_chkAutoStart, s.autoStart);

    // Refresh the library list before ApplyLocalization() so SyncStatusOnly() sees the updated
    // _libraryFiles emptiness once instead of toggling _btnOptimize disabled -> enabled.
    if (refreshLibrary) RefreshLibrary();
    ApplyLocalization();
    UpdateTaskbarControlStates();
}

void SettingsWindow::UpdateMuteLabel() {
    if (!_hwnd || !_app || !_chkMute) return;
    // The audio switch names the state it holds rather than the action it performs: 静音 while the
    // sound is off, 音量 while it plays. The control is laid out for the wider of the two labels, so
    // swapping the text never moves the row.
    const auto& s = _app->Settings();
    SetTextIfChanged(_chkMute, Tr(s.mute ? "OptMute" : "OptVolume", s.language));
}

void SettingsWindow::UpdateCodecStatusLabel() {
    if (!_hwnd || !_app) return;
    const auto& lang = _app->Settings().language;
    if (_lastCodecResult.codecs.empty()) {
        SetTextIfChanged(_lblCodecStatus, Tr(_lastCodecResult.unavailable ? "CodecUnavailable" : "CodecHint", lang));
        SetControlEnabled(_btnInstallCodec, false);
        return;
    }
    if (_lastCodecResult.allInstalled()) {
        SetTextIfChanged(_lblCodecStatus, Tr("CodecAllOk", lang));
        SetControlEnabled(_btnInstallCodec, false);
        return;
    }
    if (!_lastCodecResult.hasMissing()) {
        SetTextIfChanged(_lblCodecStatus, Tr("CodecUnavailable", lang));
        SetControlEnabled(_btnInstallCodec, false);
        return;
    }
    if (_codecInstallLaunched) {
        SetTextIfChanged(_lblCodecStatus, Tr("CodecInstalling", lang));
        SetControlEnabled(_btnInstallCodec, false);
        return;
    }
    std::wstring text = Tr("CodecMissingPrefix", lang);
    bool first = true;
    for (const auto& c : _lastCodecResult.codecs) {
        if (c.detected && !c.installed) {
            if (!first) text += L", ";
            text += c.name;
            first = false;
        }
    }
    SetTextIfChanged(_lblCodecStatus, text.c_str());
    // Both installers are one-shot chains (winget / Store pages): once one was started the button
    // stays off until the user probes again, so a second click cannot queue duplicate installers.
    SetControlEnabled(_btnInstallCodec, true);
}

void SettingsWindow::ApplyLocalization() {
    if (!_hwnd || !_app) return;
    const auto& s = _app->Settings();
    const auto& lang = s.language;
    const bool langChanged = (_appliedLang != lang);

    SyncStatusOnly();
    UpdateMuteLabel();  // 静音 / 音量 depends on both mute state and active language
    SetTextIfChanged(_lblCurWp, s.activeWallpaper.empty() ? Tr("NoWallpaper", lang) : s.activeWallpaper.c_str());

    if (!langChanged) {
        // Same language: only reflect values that can change from the tray or another window.
        SetComboSelection(_cmbTbDesktop, std::clamp(s.taskbarDesktopStyle, 0, 3));
        SetComboSelection(_cmbTbMax, std::clamp(s.taskbarMaximizedStyle, 0, 3));
        SetComboSelection(_cmbTbStart, std::clamp(s.taskbarStartStyle, 0, 3));
        SetComboSelection(_cmbTbIconStyle, std::clamp(s.taskbarIconStyle, 0, 2));
        return;
    }

    SetWindowTextW(_hwnd, Tr("SettingsTitle", lang));
    SetWindowTextW(_lblLang, Tr("LangLabel", lang));

    SetWindowTextW(_lblSecWp, Tr("SecWallpaper", lang));
    SetWindowTextW(_btnImport, Tr("BtnImport", lang));
    SetWindowTextW(_btnPause, Tr("BtnPause", lang));
    SetWindowTextW(_btnOpenDir, Tr("BtnOpenDir", lang));
    SetWindowTextW(_lblLib, Tr("LibraryLabel", lang));

    SetWindowTextW(_lblSecTaskbar, Tr("SecTaskbar", lang));
    SetWindowTextW(_chkTbEnable, Tr("OptTbEnable", lang));
    SetWindowTextW(_chkTbHideLine, Tr("OptTbHideLine", lang));
    SetWindowTextW(_lblTbIconStyle, Tr("TbIconStyleLabel", lang));
    SetWindowTextW(_chkTbDynMax, Tr("OptTbMaxEffect", lang));
    SetWindowTextW(_chkTbDynStart, Tr("OptTbStartEffect", lang));
    PopulateStyleCombo(_cmbTbDesktop, lang, s.taskbarDesktopStyle);
    PopulateStyleCombo(_cmbTbMax, lang, s.taskbarMaximizedStyle);
    PopulateStyleCombo(_cmbTbStart, lang, s.taskbarStartStyle);
    PopulateIconStyleCombo(_cmbTbIconStyle, lang, s.taskbarIconStyle);

    SetWindowTextW(_lblSecAudioPerf, Tr("SecAudioPerf", lang));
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

    // English uses Segoe UI, Chinese uses Microsoft YaHei UI; skip font churn when switching
    // between "system" and the OS's own language (same font family).
    if (!_fontRegular || _fontIsZh != IsChineseUi(lang)) RecreateFonts();
    LayoutAllControls();
    // The new labels have different metrics; keep the keyboard focus inside the visible viewport.
    if (HWND focus = GetFocus(); focus && IsChild(_hwnd, focus)) EnsureControlVisible(focus);
    // Recorded last: a throw part-way through leaves _appliedLang stale, so the next sync re-runs the
    // whole pass instead of leaving the page half-translated until it is closed and reopened.
    _appliedLang = lang;
}

void SettingsWindow::RequestDeferred(UINT work) {
    const UINT prev = _deferred;
    if (prev & work) return;   // one posted message carries every pending kind
    _deferred |= work;
    if (prev == 0) {
        // If the post fails there is no next iteration to replay it on; drop the pending bits so
        // a later RequestDeferred() can queue the work again instead of being blocked by a stale flag.
        if (!_hwnd || !IsWindow(_hwnd) || !PostMessageW(_hwnd, kMsgDeferred, 0, 0)) _deferred = 0;
    }
}

void SettingsWindow::RunDeferredWork() {
    // Taken out first: anything requested from inside these calls queues a fresh message instead of
    // being cleared with the batch we are running now.
    const UINT work = std::exchange(_deferred, 0u);
    if ((work & kDeferApplyLanguage) && _app && !_sessionEnding && _hwnd && IsWindow(_hwnd)) {
        _app->ApplySettingsChanged(true);
    }
    if (work & kDeferLibraryRefresh) RefreshLibrary();
}

void SettingsWindow::RefreshLibrary() {
    if (!_hwnd || !_listLib || !_app || _sessionEnding) return;
    if (_inListNotify) {
        // LBN_SELCHANGE/LBN_DBLCLK is still unwinding inside the list box, which keeps working with
        // the row it just reported; LB_RESETCONTENT/LB_ADDSTRING here would free those rows (and the
        // _libraryFiles entry ApplyWallpaper() is reading) underneath it. Replay the rebuild on the
        // next message-loop iteration instead. Behaviour is unchanged: nothing visible happens in
        // between except that the rows settle one message later.
        RequestDeferred(kDeferLibraryRefresh);
        return;
    }
    std::vector<fs::path> files = ListLocalWallpapers();
    const auto active = ResolvePortablePath(_app->Settings().activeWallpaper);

    bool sameSet = (files.size() == _libraryFiles.size());
    if (sameSet) {
        for (size_t i = 0; i < files.size(); ++i) {
            if (files[i] != _libraryFiles[i]) { sameSet = false; break; }
        }
    }

    int activeIdx = -1;
    if (!active.empty()) {
        for (size_t i = 0; i < files.size(); ++i) {
            if (CompareStringOrdinal(files[i].c_str(), -1, active.c_str(), -1, TRUE) == CSTR_EQUAL) {
                activeIdx = static_cast<int>(i);
                break;
            }
        }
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
    SendMessageW(_listLib, WM_SETREDRAW, FALSE, 0);
    SendMessageW(_listLib, LB_RESETCONTENT, 0, 0);
    SendMessageW(_listLib, LB_INITSTORAGE, _libraryFiles.size(), _libraryFiles.size() * 64u);
    int keepIdx = -1;
    size_t added = 0;
    for (; added < _libraryFiles.size(); ++added) {
        const bool isActive = (static_cast<int>(added) == activeIdx);
        const std::wstring label = (isActive ? L"✓ " : L"   ") + _libraryFiles[added].filename().wstring();
        const auto row = SendMessageW(_listLib, LB_ADDSTRING, 0, reinterpret_cast<LPARAM>(label.c_str()));
        if (row == LB_ERR || row == LB_ERRSPACE) break;
        if (!keepSelected.empty() &&
            CompareStringOrdinal(_libraryFiles[added].c_str(), -1, keepSelected.c_str(), -1, TRUE) == CSTR_EQUAL) {
            keepIdx = static_cast<int>(added);
        }
    }
    // Keep visual row indices aligned with the files even if the list box ran out of space.
    _libraryFiles.resize(added);
    if (activeIdx >= 0 && static_cast<size_t>(activeIdx) >= added) activeIdx = -1;
    const int target = (keepIdx >= 0) ? keepIdx : activeIdx;
    if (target >= 0) SendMessageW(_listLib, LB_SETCURSEL, target, 0);
    if (keepIdx >= 0 && keepTop > 0) {
        // Restore the previous viewport; when we fell back to the active row, let LB_SETCURSEL
        // scroll that row into view instead.
        SendMessageW(_listLib, LB_SETTOPINDEX,
                     std::min<int>(keepTop, static_cast<int>(_libraryFiles.size()) - 1), 0);
    }
    SendMessageW(_listLib, WM_SETREDRAW, TRUE, 0);
    InvalidateRect(_listLib, nullptr, TRUE);
    _libraryActiveIdx = activeIdx;
    UpdateOptimizeButton();
}

namespace {

std::wstring PickVideoFile(HWND owner, const std::wstring& lang) {
    wchar_t path[4096]{};
    OPENFILENAMEW ofn{};
    ofn.lStructSize = sizeof(ofn);
    ofn.hwndOwner = owner;
    ofn.lpstrFilter = VideoFileDialogFilter();
    ofn.lpstrFile = path;
    ofn.nMaxFile = ARRAYSIZE(path);
    ofn.lpstrTitle = Tr("OpenDialogTitle", lang);
    ofn.Flags = OFN_FILEMUSTEXIST | OFN_PATHMUSTEXIST | OFN_NOCHANGEDIR;
    return GetOpenFileNameW(&ofn) ? std::wstring(path) : std::wstring{};
}

} // namespace

int RunVideoFilePickerSubprocess(HWND ownerHwnd, const std::wstring& langPref) {
    // This helper exists to hand exactly one path back over the stdout pipe it was started with, so
    // a missing pipe or a dead owner window means the dialog must not appear at all: it used to pop
    // an ownerless dialog whose selection the parent could never read, leaving the user with a window
    // that did nothing. Both checks run before any UI, and both report a plain failure.
    HANDLE output = GetStdHandle(STD_OUTPUT_HANDLE);
    if (!output || output == INVALID_HANDLE_VALUE || GetFileType(output) != FILE_TYPE_PIPE) return 1;
    if (!ownerHwnd || !IsWindow(ownerHwnd)) return 1;

    const HRESULT coHr = CoInitializeEx(nullptr, COINIT_APARTMENTTHREADED);
    if (FAILED(coHr)) return 1;
    const auto path = PickVideoFile(ownerHwnd, langPref);
    // Grant foreground activation back to the parent settings window while this helper still
    // owns foreground rights right after closing the modal file dialog.
    DWORD ownerPid = 0;
    GetWindowThreadProcessId(ownerHwnd, &ownerPid);
    if (ownerPid != 0) AllowSetForegroundWindow(ownerPid);
    const auto utf8 = WideToUtf8(path);
    DWORD written = 0;
    const bool ok = !utf8.empty() &&
                    WriteFile(output, utf8.data(), static_cast<DWORD>(utf8.size()), &written, nullptr) &&
                    written == utf8.size();
    CoUninitialize();
    return ok ? 0 : 1;
}

void SettingsWindow::OnChooseVideo() {
    if (!_hwnd || !_app || _sessionEnding || _inModalDialog) return;

    std::wstring chosenPath;
    bool launchedHelper = false;

    wchar_t hwndHex[24]{};
    swprintf_s(hwndHex, L"%llx", static_cast<unsigned long long>(reinterpret_cast<uintptr_t>(_hwnd)));
    const std::wstring& lang = _app->Settings().language;
    std::wstring pickerArgs;
    pickerArgs.reserve(48);
    pickerArgs += L"--pick-video ";
    pickerArgs += hwndHex;
    pickerArgs += L" ";
    pickerArgs += lang.empty() ? L"system" : lang;

    HelperProcessPipe child{};
    if (SpawnSelfWithStdoutPipe(pickerArgs, 0, 16384, child)) {
        launchedHelper = true;
        AllowSetForegroundWindow(child.processId);

        // Guard every handle and modal flag with RAII so an exception inside the nested message
        // dispatch or UTF-8 buffer allocation can never orphan the picker child or leak handles.
        struct PickerScope {
            SettingsWindow* self;
            HelperProcessPipe& child;
            HANDLE job = nullptr;
            bool finished = false;
            ~PickerScope() {
                if (!finished && child.hProcess) {
                    TerminateProcess(child.hProcess, 1);
                    WaitForSingleObject(child.hProcess, 250);
                }
                self->_pickerProcess = nullptr;
                self->_inModalDialog = false;
                if (child.hThread) { CloseHandle(child.hThread); child.hThread = nullptr; }
                if (child.hProcess) { CloseHandle(child.hProcess); child.hProcess = nullptr; }
                if (child.hStdoutRead) { CloseHandle(child.hStdoutRead); child.hStdoutRead = nullptr; }
                if (job) { CloseHandle(job); job = nullptr; }
                if (self->_hwnd && IsWindow(self->_hwnd)) {
                    EnableWindow(self->_hwnd, TRUE);
                    if (!self->_sessionEnding) SetForegroundWindow(self->_hwnd);
                }
            }
        } pickerScope{ this, child, AttachProcessToKillOnCloseJob(child.hProcess) };

        _pickerProcess = child.hProcess;
        _inModalDialog = true;
        EnableWindow(_hwnd, FALSE);

        bool quitReceived = false;
        WPARAM quitCode = 0;
        while (true) {
            const DWORD waitRes = MsgWaitForMultipleObjectsEx(1, &child.hProcess, INFINITE, QS_ALLINPUT, MWMO_INPUTAVAILABLE);
            if (waitRes == WAIT_OBJECT_0) {
                pickerScope.finished = true;
                break;
            }
            if (waitRes != WAIT_OBJECT_0 + 1) {
                TerminateProcess(child.hProcess, 1);
                WaitForSingleObject(child.hProcess, 250);
                pickerScope.finished = true;
                break;
            }
            MSG msg{};
            while (PeekMessageW(&msg, nullptr, 0, 0, PM_REMOVE)) {
                if (msg.message == WM_QUIT) {
                    quitReceived = true;
                    quitCode = msg.wParam;
                    TerminateProcess(child.hProcess, 1);
                    break;
                }
                TranslateMessage(&msg);
                DispatchMessageW(&msg);
            }
            if (quitReceived) {
                WaitForSingleObject(child.hProcess, 250);
                pickerScope.finished = true;
                break;
            }
        }

        DWORD exitCode = 1;
        GetExitCodeProcess(child.hProcess, &exitCode);

        if (exitCode == 0 && !_sessionEnding) {
            // The helper has exited and writes only one bounded path. Read only what is
            // buffered, rather than waiting for EOF from any inherited writer.
            DWORD available = 0;
            if (PeekNamedPipe(child.hStdoutRead, nullptr, 0, nullptr, &available, nullptr) &&
                available > 0 && available < 16384) {
                std::string utf8(available, '\0');
                DWORD read = 0;
                if (ReadFile(child.hStdoutRead, utf8.data(), available, &read, nullptr) && read == available) {
                    chosenPath = Utf8ToWide(utf8);
                }
            }
        }
        if (quitReceived) {
            PostQuitMessage(static_cast<int>(quitCode));
            return;
        }
    }

    if (!launchedHelper) {
        // Fallback to an in-process picker only when helper creation failed.
        _inModalDialog = true;
        chosenPath = PickVideoFile(_hwnd, _app->Settings().language);
        _inModalDialog = false;
    }

    // A close request that arrived while the picker was modal was deferred, not dropped: honour it
    // now that nothing owns the interaction any more.
    const bool closeWhenDone = std::exchange(_closeAfterModal, false);

    // Session end / window teardown can happen while the dialog's modal loop is running: in that case
    // the controls may already be going away, so do not touch anything else.
    if (_sessionEnding || !_hwnd || !IsWindow(_hwnd)) return;

    // _app is set once by the constructor and never cleared, so the guard at the top of this function
    // already covers it.
    if (!chosenPath.empty() && chosenPath.find(L'\0') == std::wstring::npos) {
        _app->ImportWallpaper(fs::path(chosenPath));
    }
    if (closeWhenDone && _hwnd && IsWindow(_hwnd)) SendMessageW(_hwnd, WM_CLOSE, 0, 0);
}

void SettingsWindow::OnCheckCodecs() {
    if (!_hwnd || !_app || _sessionEnding) return;
    _codecInstallLaunched = false;  // a fresh probe is what re-arms the installer button
    _lastCodecResult = CheckVideoCodecs();
    UpdateCodecStatusLabel();
}

void SettingsWindow::OnInstallCodecs() {
    if (!_hwnd || !_app || _sessionEnding) return;
    if (_codecInstallLaunched || !_lastCodecResult.hasMissing()) return;
    SetWindowTextW(_lblCodecStatus, Tr("CodecInstalling", _app->Settings().language));
    _codecInstallLaunched = true;
    SetControlEnabled(_btnInstallCodec, false);
    try {
        _codecInstallLaunched = InstallMissingCodecs(_lastCodecResult);
    } catch (...) {
        _codecInstallLaunched = false;
        UpdateCodecStatusLabel();
        throw;
    }
    UpdateCodecStatusLabel();
}

void SettingsWindow::ResetChildHandles() {
    _lblStatus = _lblLang = _cmbLang = nullptr;
    _lblSecWp = _lblCurWp = _btnImport = _btnPause = _btnOpenDir = _btnOptimize = nullptr;
    _lblLib = _listLib = nullptr;
    _lblSecTaskbar = _chkTbEnable = _cmbTbDesktop = nullptr;
    _chkTbDynMax = _cmbTbMax = _chkTbDynStart = _cmbTbStart = nullptr;
    _chkTbHideLine = _lblTbIconStyle = _cmbTbIconStyle = nullptr;
    _lblSecAudioPerf = _chkMute = _trkVol = _lblVolVal = nullptr;
    _chkFull = _chkMax = _chkBat = nullptr;
    _lblSecCodec = _btnCheckCodec = _btnInstallCodec = _lblCodecStatus = nullptr;
    _lblSecGeneral = _chkAutoStart = nullptr;
    _tabStops.clear();
    _tabStops.shrink_to_fit();
    _lastFocus = nullptr;
    _hotCombo = nullptr;
    // The helper process (if any) is terminated by PrepareForAppExit(); the handle itself is owned
    // and closed by OnChooseVideo's wait loop, so only the tracking pointer is dropped here.
    _pickerProcess = nullptr;
    _closeAfterModal = false;
    // Deferred bits belong to the window that posted them: a message queued for the old HWND is
    // discarded when it is destroyed, so keeping the bits here would silently swallow the next
    // request of the same kind on a recreated window.
    _inListNotify = false;
    _deferred = 0;
    _codecInstallLaunched = false;
    _fontIsZh = false;
    _listItemH = 0;
    _plan = LayoutPlan{};
    _layoutValid = false;
    _inSizeMove = false;
    _metricsDirty = false;
    _libraryActiveIdx = -1;
    _scrollX = 0;
    _scrollY = 0;
    _wheelRemX = 0;
    _wheelRemY = 0;
    _viewW = 0;
    _viewH = 0;
    _scrollV = false;
    _scrollH = false;
}

LRESULT CALLBACK SettingsWindow::ControlSubclassProc(HWND hwnd, UINT msg, WPARAM wParam, LPARAM lParam,
                                                     UINT_PTR uIdSubclass, DWORD_PTR dwRefData) {
    auto* self = reinterpret_cast<SettingsWindow*>(dwRefData);
    if (msg == WM_NCDESTROY) {
        if (self) {
            if (self->_hotCombo == hwnd) self->_hotCombo = nullptr;
            if (self->_lastFocus == hwnd) self->_lastFocus = nullptr;
        }
        RemoveWindowSubclass(hwnd, ControlSubclassProc, uIdSubclass);
        return DefSubclassProc(hwnd, msg, wParam, lParam);
    }
    if (!self) return DefSubclassProc(hwnd, msg, wParam, lParam);

    // RegisterTabStops() installs each subclass with the control's own ID as uIdSubclass; reading it
    // back avoids GetDlgCtrlID()/GetClassNameW() on every message (mouse moves, wheels, keys, paints).
    const int ctrlId = static_cast<int>(uIdSubclass);
    const bool isCombo = IsOwnerDrawComboId(ctrlId);
    const bool isTrackBar = (ctrlId == ID_TRK_VOL);
    const bool isListBox = (ctrlId == ID_LIST_LIB);
    const bool isButton = IsCheckboxId(ctrlId) || IsPushButtonId(ctrlId);

    switch (msg) {
    case WM_SETFOCUS:
        self->_lastFocus = hwnd;
        self->EnsureControlVisible(hwnd);
        // The accent ring around an open picker is drawn by our own paint code.
        if (isCombo) InvalidateRect(hwnd, nullptr, FALSE);
        break;

    case WM_KILLFOCUS:
        if (isCombo) InvalidateRect(hwnd, nullptr, FALSE);
        break;

    case WM_PAINT:
        // Owner-drawn pickers paint their whole field: the frame the combo class would draw is the
        // "inner box" the merged switch row must not have. The drop-down list is a separate window
        // and still gets its items through WM_DRAWITEM.
        if (isCombo) {
            PAINTSTRUCT ps{};
            HDC hdc = BeginPaint(hwnd, &ps);
            self->PaintComboField(hwnd, hdc);
            EndPaint(hwnd, &ps);
            return 0;
        }
        break;

    case WM_PRINTCLIENT:
        // PrintWindow() renders screenshots through this message; keep it in sync with WM_PAINT.
        if (isCombo) {
            self->PaintComboField(hwnd, reinterpret_cast<HDC>(wParam));
            return 0;
        }
        break;

    case WM_ERASEBKGND:
        if (isCombo) return 1;
        break;

    case WM_ENABLE:
        if (isCombo) {
            if (wParam == FALSE && self->_hotCombo == hwnd) self->_hotCombo = nullptr;
            InvalidateRect(hwnd, nullptr, FALSE);
        }
        break;

    case WM_MOUSEMOVE:
        if (isCombo && self->_hotCombo != hwnd) {
            HWND prev = std::exchange(self->_hotCombo, hwnd);
            if (prev && IsWindow(prev)) InvalidateRect(prev, nullptr, FALSE);
            TRACKMOUSEEVENT tme{ sizeof(tme), TME_LEAVE, hwnd, 0 };
            TrackMouseEvent(&tme);
            InvalidateRect(hwnd, nullptr, FALSE);
        }
        break;

    case WM_MOUSELEAVE:
        if (isCombo) {
            if (self->_hotCombo == hwnd) {
                self->_hotCombo = nullptr;
                InvalidateRect(hwnd, nullptr, FALSE);
            }
            return 0;
        }
        break;

    case WM_MOUSEWHEEL:
        // Combo boxes change their selection on wheel and trackbars move on wheel. Forward the wheel
        // to the page instead so scrolling the settings never silently rewrites a setting—unless
        // the combo's own drop-down list is currently open.
        if ((isCombo && SendMessageW(hwnd, CB_GETDROPPEDSTATE, 0, 0) == FALSE) || isTrackBar) {
            SendMessageW(GetParent(hwnd), WM_MOUSEWHEEL, wParam, lParam);
            return 0;
        }
        // A library list that already shows every row has nothing of its own to scroll; swallowing
        // the wheel there left the page unable to scroll while the pointer sat on the list box.
        if (isListBox) {
            RECT client{};
            const LRESULT rows = SendMessageW(hwnd, LB_GETCOUNT, 0, 0);
            const int itemH = (self->_listItemH > 0)
                                  ? self->_listItemH
                                  : static_cast<int>(SendMessageW(hwnd, LB_GETITEMHEIGHT, 0, 0));
            // Only when the box really has hidden rows of its own does it keep the wheel.
            const bool canScroll = GetClientRect(hwnd, &client) && rows > 0 && itemH > 0 &&
                                   rows * itemH > static_cast<LRESULT>(client.bottom - client.top);
            if (!canScroll) {
                SendMessageW(GetParent(hwnd), WM_MOUSEWHEEL, wParam, lParam);
                return 0;
            }
        }
        break;

    case WM_MOUSEHWHEEL:
        if (isCombo || isTrackBar || isListBox) {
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
            if (isButton) {
                SendMessageW(hwnd, BM_CLICK, 0, 0);
                return 0;
            }
            break;
        case VK_ESCAPE:
            // Esc closes the settings page, except while a drop-down list is open (the combo owns
            // that key then) or while a modal picker is running.
            if (self->_hwnd && !self->_inModalDialog && !self->_sessionEnding) {
                const bool comboDropOpen = isCombo &&
                                           SendMessageW(hwnd, CB_GETDROPPEDSTATE, 0, 0) != FALSE;
                if (!comboDropOpen) {
                    PostMessageW(self->_hwnd, WM_CLOSE, 0, 0);
                    return 0;
                }
            }
            break;
        case VK_PRIOR:
        case VK_NEXT: {
            // Page keys belong to the focused list box / trackbar / combo; anywhere else they page
            // the whole settings body, so every card stays reachable without a mouse.
            const bool nativePage = isCombo || isListBox || isTrackBar;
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
    if (!self) return DefWindowProcW(hwnd, msg, wParam, lParam);
    // No C++ exception may unwind through the Win32 dispatcher: it would terminate the process with
    // the window still registered and its GDI objects unreleased. The per-function guards restore
    // their own flags while unwinding; the ones a half-finished message can leave set are reset here
    // so the page keeps reacting instead of silently ignoring every later control change.
    try {
        return self->HandleMessage(hwnd, msg, wParam, lParam);
    } catch (...) {
        self->_syncing = false;
        self->_layingOut = false;
        self->_inSizeMove = false;
        if (self->_inModalDialog) {
            self->_inModalDialog = false;
            if (self->_hwnd && IsWindow(self->_hwnd)) {
                EnableWindow(self->_hwnd, TRUE);
            }
        }
        if (std::exchange(self->_closeAfterModal, false) && self->_hwnd && IsWindow(self->_hwnd)) {
            PostMessageW(self->_hwnd, WM_CLOSE, 0, 0);
        }
        return (msg == WM_CREATE) ? -1 : 0;
    }
}

LRESULT SettingsWindow::HandleMessage(HWND hwnd, UINT msg, WPARAM wParam, LPARAM lParam) {
    switch (msg) {
    case WM_CREATE:
        CreateControls();
        return 0;

    case kMsgDeferred: {
        // Replayed work that could not run inside a control notification (see RequestDeferred).
        RunDeferredWork();
        return 0;
    }

    case WM_ERASEBKGND:
        return 1;

    case WM_ACTIVATE:
        // Restore focus on keyboard/programmatic activation (WA_ACTIVE, not minimized). On
        // WA_CLICKACTIVE let the clicked child take focus naturally so EnsureControlVisible()
        // never scrolls controls out from under the cursor before WM_LBUTTONDOWN arrives.
        if (LOWORD(wParam) == WA_ACTIVE && HIWORD(wParam) == 0 && !_inModalDialog) {
            HWND focus = GetFocus();
            if (!focus || !IsChild(hwnd, focus)) FocusFirstControl();
        }
        return 0;

    case WM_ENTERSIZEMOVE:
        _inSizeMove = true;
        return 0;

    case WM_EXITSIZEMOVE:
        _inSizeMove = false;
        if (!_sessionEnding && _layoutValid && UpdateScrollMetrics(true)) ApplyPlacements();
        return 0;

    case WM_SIZE:
        if (wParam == SIZE_RESTORED && !_sessionEnding && _metricsDirty && _layoutValid) {
            if (UpdateScrollMetrics(true)) ApplyPlacements();
        }
        return 0;

    case WM_SETFOCUS:
        // Clicking the card background (or Alt+Tab) focuses the window itself; hand the keyboard to
        // the control column so Tab/arrow keys always have a starting point.
        if (!_inModalDialog && !_sessionEnding) FocusFirstControl();
        return 0;

    case WM_KEYDOWN:
        // The window keeps focus only when no control can take it; Esc must still close the page,
        // and it goes through WM_CLOSE exactly like the controls' Esc so there is one close path.
        if (wParam == VK_ESCAPE && !_inModalDialog && !_sessionEnding) {
            PostMessageW(hwnd, WM_CLOSE, 0, 0);
            return 0;
        }
        break;

    case WM_DPICHANGED: {
        if (_sessionEnding) return 0;
        const UINT nextDpi = HIWORD(wParam) ? HIWORD(wParam) : LOWORD(wParam);
        if (nextDpi >= 96) _dpi = nextDpi;
        RebuildThemeBrushes();
        RecreateFonts();
        if (!IsIconic(hwnd)) {
            if (auto* suggested = reinterpret_cast<const RECT*>(lParam)) {
                // Apply the suggested width/height as well as position so MonitorFromWindow() inside
                // LayoutAllControls() resolves the destination monitor when dragging high-DPI -> low-DPI.
                SetWindowPos(hwnd, nullptr, suggested->left, suggested->top,
                             suggested->right - suggested->left, suggested->bottom - suggested->top,
                             SWP_NOZORDER | SWP_NOACTIVATE);
            }
        }
        // LayoutAllControls() re-derives the whole size for the new DPI and keeps the position above.
        LayoutAllControls();
        return 0;
    }

    case WM_SETTINGCHANGE: {
        if (_sessionEnding) return 0;
        if (wParam == 0 && lParam != 0) {
            const wchar_t* area = reinterpret_cast<const wchar_t*>(lParam);
            if (_wcsicmp(area, L"ImmersiveColorSet") == 0) {
                const bool nextDark = IsWindowsDarkTheme();
                if (nextDark != _isDark) {
                    _isDark = nextDark;
                    ApplyTitleBarDarkMode();
                    RebuildThemeBrushes();
                    RedrawWindow(hwnd, nullptr, nullptr, RDW_INVALIDATE | RDW_ERASE | RDW_ALLCHILDREN);
                }
            }
        }
        if (wParam == SPI_SETWORKAREA && _layoutValid) {
            if (UpdateScrollMetrics(true)) ApplyPlacements();
        }
        return 0;
    }

    case WM_DISPLAYCHANGE:
        if (!_sessionEnding && _layoutValid && UpdateScrollMetrics(true)) ApplyPlacements();
        return 0;

    case WM_PAINT: {
        PAINTSTRUCT ps{};
        HDC hdc = BeginPaint(hwnd, &ps);
        if (hdc) PaintCards(hdc, &ps.rcPaint);
        EndPaint(hwnd, &ps);
        return 0;
    }

    case WM_PRINTCLIENT: {
        if (HDC hdc = reinterpret_cast<HDC>(wParam)) PaintCards(hdc);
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
        if (hdr && hdr->code == NM_CUSTOMDRAW && IsCheckboxId(static_cast<int>(hdr->idFrom))) {
            auto* cd = reinterpret_cast<NMCUSTOMDRAW*>(lParam);
            if (!cd) break;
            if (cd->dwDrawStage == CDDS_PREPAINT) {
                // Draw the entire checkbox ourselves in PREPAINT and skip the native pass to avoid
                // double-painting over the ComCtl6 glyph and text on every repaint.
                DrawCheckboxOverlay(cd->hdc, hdr->hwndFrom, cd->rc, cd->uItemState);
                return CDRF_SKIPDEFAULT;
            }
            return CDRF_DODEFAULT;
        }
        break;
    }

    case WM_DRAWITEM: {
        auto* dis = reinterpret_cast<DRAWITEMSTRUCT*>(lParam);
        if (!dis || !IsOwnerDrawComboId(static_cast<int>(dis->CtlID))) break;

        // Win32 updates the closed combo field directly via GetDC + WM_DRAWITEM(ODS_COMBOBOXEDIT)
        // on focus, CB_SETCURSEL, keyboard navigation, and dropdown commit, bypassing WM_PAINT.
        // Redirect that repaint to PaintComboField() so the rounded border and chevron stay intact.
        if (dis->itemState & ODS_COMBOBOXEDIT) {
            InvalidateRect(dis->hwndItem, nullptr, FALSE);
            return TRUE;
        }
        if (dis->itemID == static_cast<UINT>(-1)) return TRUE;
        HDC hdc = dis->hDC;
        const bool selected = (dis->itemState & ODS_SELECTED) != 0;
        const bool disabled = (dis->itemState & ODS_DISABLED) != 0;

        COLORREF bg;
        if (disabled) {
            bg = _isDark ? RGB(30, 34, 42) : RGB(244, 246, 249);
        } else if (selected) {
            bg = _isDark ? RGB(52, 92, 150) : RGB(224, 238, 255);
        } else {
            bg = _isDark ? RGB(36, 41, 52) : RGB(255, 255, 255);
        }
        const COLORREF fg = disabled ? DisabledTextColor() : TextColor();

        FillRectColor(hdc, dis->rcItem, bg);

        const UINT itemId = dis->itemID;
        const LRESULT len = SendMessageW(dis->hwndItem, CB_GETLBTEXTLEN, itemId, 0);
        if (len > 0 && len < 512) {
            wchar_t stackText[256]{};
            std::wstring heapText;
            wchar_t* textBuf = stackText;
            if (static_cast<size_t>(len) >= std::size(stackText)) {
                heapText.resize(static_cast<size_t>(len) + 1, L'\0');
                textBuf = heapText.data();
            }
            if (SendMessageW(dis->hwndItem, CB_GETLBTEXT, itemId, reinterpret_cast<LPARAM>(textBuf)) != CB_ERR) {
                RECT textRc = dis->rcItem;
                textRc.left  += S(5);
                textRc.right -= S(2);
                SetBkMode(hdc, TRANSPARENT);
                SetTextColor(hdc, fg);
                HGDIOBJ oldFont = SelectObject(hdc, static_cast<int>(dis->CtlID) == ID_CMB_LANG ? _fontSmall : _fontRegular);
                DrawTextW(hdc, textBuf, static_cast<int>(len), &textRc,
                          DT_LEFT | DT_VCENTER | DT_SINGLELINE | DT_NOPREFIX);
                SelectObject(hdc, oldFont);
            }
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
        const bool isDimmed  = ctrl == _lblTbIconStyle &&
                               _app && !_app->Settings().taskbarEnabled;

        COLORREF textCol = TextColor();
        if (isSection) {
            textCol = AccentColor();
        } else if (isDimmed) {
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
        SetBkColor(hdc, ListBgColor());
        return (LRESULT)_listBgBrush;
    }

    case WM_VSCROLL: {
        if (_sessionEnding || !_scrollV) return 0;
        SCROLLINFO si{};
        si.cbSize = sizeof(si);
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
        if (_sessionEnding) return 0;
        if (!_syncing && _app && (HWND)lParam == _trkVol) {
            const int vol = (int)SendMessageW(_trkVol, TBM_GETPOS, 0, 0);
            wchar_t volBuf[16]{};
            swprintf_s(volBuf, L"%d%%", vol);
            SetTextIfChanged(_lblVolVal, volBuf);
            // Keyboard/click moves end with TB_LINEUP/TB_PAGEDOWN/TB_TOP/... and never send
            // TB_ENDTRACK, so persisting only on ENDTRACK used to drop arrow-key volume changes.
            const WORD code = LOWORD(wParam);
            const bool persist = (code == TB_ENDTRACK ||
                                  code == TB_LINEUP || code == TB_LINEDOWN ||
                                  code == TB_PAGEUP || code == TB_PAGEDOWN ||
                                  code == TB_TOP || code == TB_BOTTOM ||
                                  code == TB_THUMBPOSITION);
            _app->SetVolumeLive(vol, persist);
            return 0;
        }
        // lParam == 0 is the window's own horizontal scrollbar (the trackbar passes its handle).
        if (lParam != 0 || !_scrollH) return 0;
        SCROLLINFO si{};
        si.cbSize = sizeof(si);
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
        if (_sessionEnding || (!_scrollV && !_scrollH)) break;
        UINT lines = 3;
        SystemParametersInfoW(SPI_GETWHEELSCROLLLINES, 0, &lines, 0);
        if (lines == 0) return 0;
        const int delta = GET_WHEEL_DELTA_WPARAM(wParam);
        const bool shift = (LOWORD(wParam) & MK_SHIFT) != 0;
        const bool horizontal = _scrollH && (shift || !_scrollV);
        // "One screen at a time" reports WHEEL_PAGESCROLL instead of a line count; any other value is
        // the user's lines-per-notch setting (up to 100), which must not be silently clamped.
        const int pageSpan = horizontal ? _viewW : _viewH;
        const int step = (lines == WHEEL_PAGESCROLL)
            ? std::max<int>(S(64), pageSpan - S(40))
            : S(30) * static_cast<int>(std::min<UINT>(lines, 100));
        // Store _wheelRemX in scroll-offset sign (+ = scroll right) to match WM_MOUSEHWHEEL.
        int& rem = horizontal ? _wheelRemX : _wheelRemY;
        const int scaled = (horizontal ? -delta : delta) * step;
        if ((rem > 0 && scaled < 0) || (rem < 0 && scaled > 0)) rem = 0;
        const int total = rem + scaled;
        const int amount = total / WHEEL_DELTA;
        rem = total % WHEEL_DELTA;
        // Shift+wheel pans sideways where there is a horizontal scrollbar; on a screen that only
        // scrolls sideways the plain wheel does the same instead of doing nothing.
        if (horizontal) {
            if (amount != 0) ScrollToX(_scrollX + amount);
        } else {
            if (amount != 0) ScrollTo(_scrollY - amount);
        }
        return 0;
    }

    case WM_MOUSEHWHEEL: {
        if (_sessionEnding || !_scrollH) break;
        const int delta = GET_WHEEL_DELTA_WPARAM(wParam);
        const int scaled = delta * S(30);
        if ((_wheelRemX > 0 && scaled < 0) || (_wheelRemX < 0 && scaled > 0)) _wheelRemX = 0;
        const int total = _wheelRemX + scaled;
        const int amount = total / WHEEL_DELTA;
        _wheelRemX = total % WHEEL_DELTA;
        if (amount != 0) ScrollToX(_scrollX + amount);
        return 0;
    }

    case WM_COMMAND: {
        if (_syncing || _sessionEnding || !_app) return 0;
        const int id = LOWORD(wParam);
        const int code = HIWORD(wParam);
        switch (id) {
        case ID_BTN_IMPORT: if (code == BN_CLICKED) OnChooseVideo(); break;
        case ID_BTN_PAUSE: if (code == BN_CLICKED) _app->ToggleManualPause(); break;
        case ID_BTN_OPTIMIZE: if (code == BN_CLICKED) _app->OptimizeLibrary(); break;
        case ID_BTN_OPENDIR:
            if (code == BN_CLICKED) {
                ShellExecuteW(_hwnd, L"open", GetWallpapersDir().c_str(), nullptr, nullptr, SW_SHOWNORMAL);
            }
            break;
        case ID_LIST_LIB: {
            const bool retryNeeded = !_app->HasActiveWallpaper() || _app->HasWallpaperError();
            if (code == LBN_SELCHANGE || (code == LBN_DBLCLK && retryNeeded)) {
                int idx = (int)SendMessageW(_listLib, LB_GETCURSEL, 0, 0);
                if (idx >= 0 && idx < (int)_libraryFiles.size()) {
                    const fs::path curActive = ResolvePortablePath(_app->Settings().activeWallpaper);
                    std::error_code eqEc;
                    if (retryNeeded || curActive.empty() ||
                        !fs::equivalent(fs::path(NativePath(curActive)), fs::path(NativePath(_libraryFiles[idx])), eqEc)) {
                        // Applying pushes a fresh library back through SyncFromController(), and the
                        // row being applied is a reference into _libraryFiles: neither may be
                        // rebuilt while the list box is still unwinding this notification.
                        ScopedFlag inList(_inListNotify);
                        _app->ApplyWallpaper(_libraryFiles[idx]);
                    }
                }
            }
            break;
        }
        case ID_CHK_MUTE:
            if (code != BN_CLICKED) break;
            _app->Settings().mute = (SendMessageW(_chkMute, BM_GETCHECK, 0, 0) == BST_CHECKED);
            SetControlEnabled(_trkVol, !_app->Settings().mute);
            UpdateMuteLabel();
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
                if (sel >= 0) {
                    _app->Settings().taskbarDesktopStyle = std::clamp(sel, 0, 3);
                    _app->ApplySettingsChanged();
                }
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
                if (sel >= 0) {
                    _app->Settings().taskbarMaximizedStyle = std::clamp(sel, 0, 3);
                    _app->ApplySettingsChanged();
                }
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
                if (sel >= 0) {
                    _app->Settings().taskbarStartStyle = std::clamp(sel, 0, 3);
                    _app->ApplySettingsChanged();
                }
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
                if (sel >= 0) {
                    _app->Settings().taskbarIconStyle = std::clamp(sel, 0, 2);
                    _app->ApplySettingsChanged();
                }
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
        case ID_BTN_CHECK_CODEC: if (code == BN_CLICKED) OnCheckCodecs(); break;
        case ID_BTN_INSTALL_CODEC: if (code == BN_CLICKED) OnInstallCodecs(); break;
        case ID_CHK_AUTOSTART:
            if (code != BN_CLICKED) break;
            _app->SetAutoStart(SendMessageW(_chkAutoStart, BM_GETCHECK, 0, 0) == BST_CHECKED);
            break;
        case ID_CMB_LANG:
            if (code == CBN_SELCHANGE) {
                const int sel = (int)SendMessageW(_cmbLang, CB_GETCURSEL, 0, 0);
                if (sel >= 0) {
                    _app->Settings().language = (sel == 1) ? L"zh-CN" : (sel == 2 ? L"en-US" : L"system");
                    // Re-localizing refills this very combo (CB_RESETCONTENT/CB_ADDSTRING), which must
                    // not happen inside the CBN_SELCHANGE notification the combo is still processing;
                    // the controller applies the new language on the next message-loop iteration.
                    RequestDeferred(kDeferApplyLanguage);
                }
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

    case WM_CLOSE: {
        if (_inModalDialog) {
            // The picker owns a modal loop on this thread, so the window cannot go away yet; remember
            // the request and close as soon as the dialog returns (see OnChooseVideo).
            _closeAfterModal = true;
            return 0;
        }
        // Destroy the window first so ApplySettingsChanged(true) persists the pending language and
        // updates the tray without triggering a wasted relayout/font rebuild on a closing page.
        const bool persistLang = (std::exchange(_deferred, 0u) & kDeferApplyLanguage) != 0;
        DestroyWindow(hwnd);
        if (persistLang && _app && !_sessionEnding) {
            _app->ApplySettingsChanged(true);
        }
        return 0;
    }

    case WM_DESTROY:
        _libraryFiles.clear();
        _libraryFiles.shrink_to_fit();
        // Reset the whole result: a stale "media services unavailable" verdict must not survive into
        // the next time this window is created from the tray.
        _lastCodecResult = CodecCheckResult{};
        _appliedLang.clear();
        return 0;

    default:
        break;
    }
    return DefWindowProcW(hwnd, msg, wParam, lParam);
}

} // namespace leapaper
