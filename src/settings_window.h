#pragma once
#include "app_controller.h"
#include "codec_checker.h"
#include <windows.h>
#include <vector>

namespace leapaper {

// Short-lived helper entry point invoked via `Leapaper.exe --pick-video <ownerHwndHex> <lang>`
// so GetOpenFileNameW's Explorer/OneDrive/Shell extensions never remain resident in the main process.
// Returns 1 before creating any UI when stdout was not plumbed through (the chosen path could not be
// delivered) or when the owner window is null/gone; 0 only after the path was written to stdout.
int RunVideoFilePickerSubprocess(HWND ownerHwnd, const std::wstring& langPref);

class SettingsWindow {
public:
    SettingsWindow(HINSTANCE hInst, IAppController* app);
    ~SettingsWindow();

    void ShowOrActivate();
    void SyncFromController(bool refreshLibrary = false);
    void SyncStatusOnly();
    HWND Handle() const { return _hwnd; }
    bool IsOpen() const { return _hwnd != nullptr && IsWindow(_hwnd); }
    bool PrepareForAppExit();

private:
    // One laid-out control in content space: (0, 0) is the client origin at scroll offset zero.
    struct Placement {
        HWND hwnd = nullptr;
        int x = 0, y = 0, w = 0, h = 0;
    };
    // Text is measured once per language/DPI change; scrolling only replays these coordinates.
    struct LayoutPlan {
        std::vector<Placement> items;
        RECT cards[5]{};
        int contentW = 0;
        int contentH = 0;
    };

    static LRESULT CALLBACK WndProc(HWND hwnd, UINT msg, WPARAM wParam, LPARAM lParam);
    static LRESULT CALLBACK ControlSubclassProc(HWND hwnd, UINT msg, WPARAM wParam, LPARAM lParam,
                                               UINT_PTR uIdSubclass, DWORD_PTR dwRefData);

    LRESULT HandleMessage(HWND hwnd, UINT msg, WPARAM wParam, LPARAM lParam);
    int S(int px) const { return MulDiv(px, static_cast<int>(_dpi), 96); }

    // Palette. Every color used by a custom-drawn part comes from here so the light and dark
    // variants stay in sync (and keep a readable contrast on their own background).
    COLORREF BgColor() const;
    COLORREF CardBgColor() const;
    COLORREF TextColor() const;
    COLORREF MutedColor() const;
    COLORREF DisabledTextColor() const;
    COLORREF AccentColor() const;
    COLORREF BorderColor() const;
    COLORREF FieldBorderColor() const;   // outline of a drop-down field; darker than a card edge
    COLORREF ListBgColor() const;        // library list surface (brush and SetBkColor must agree)
    // Surface behind a drop-down field: the status strip sits on the page, everything else on a card.
    // The field itself is always card-coloured, so its rounded corners fall on the right surface.
    COLORREF ComboSurfaceColor(HWND combo) const;

    void CreateControls();
    void RecreateFonts();
    void RebuildThemeBrushes();
    void ReleaseGdiObjects();
    void ReleaseThemeObjects();   // the brushes/pens RebuildThemeBrushes() owns
    void ResetChildHandles();

    void LayoutAllControls();   // recompute metrics for the current text/DPI, then apply them
    void RebuildLayout();
    void ApplyPlacements(bool positionOnly = false);     // scroll offset only: no text measuring, no GDI object churn
    bool UpdateScrollMetrics(bool clampPosition = true);
    void CloseOpenCombos() const;
    // The cached plan no longer matches the current text/DPI; the next LayoutAllControls() rebuilds it.
    void InvalidateLayout() { _layoutValid = false; }
    void ScrollTo(int y);
    void ScrollToX(int x);
    void EnsureControlVisible(HWND ctrl);
    void RegisterTabStops();
    void FocusStep(bool backwards) const;
    void FocusFirstControl();
    void SetControlEnabled(HWND ctrl, bool enabled);
    void ApplyTitleBarDarkMode();
    void ApplyLocalization();
    void UpdateCodecStatusLabel();
    void UpdateOptimizeButton();  // label and enabled state follow the library job
    void UpdateMuteLabel();     // the audio switch names its own state (静音 / 音量)
    void UpdateTaskbarControlStates();
    void PaintCards(HDC hdc, const RECT* paintRect = nullptr);
    void DrawCheckboxOverlay(HDC hdc, HWND hwnd, const RECT& rc, UINT itemState);
    // The field outline pens are built with the theme (RebuildThemeBrushes), so painting allocates
    // no GDI objects.
    void PaintComboField(HWND combo, HDC hdc) const;
    void RefreshLibrary();
    // Queue work that must not run inside a control's own notification (see kMsgDeferred).
    void RequestDeferred(UINT work);
    void RunDeferredWork();
    void OnChooseVideo();
    void OnCheckCodecs();
    void OnInstallCodecs();

    HINSTANCE _hInst;
    IAppController* _app;   // set by the constructor and never cleared: never null after construction
    HWND _hwnd = nullptr;
    UINT _dpi = 96;
    HFONT _fontRegular = nullptr;
    HFONT _fontBold = nullptr;
    HFONT _fontSmall = nullptr;
    HBRUSH _bgBrush = nullptr;
    HBRUSH _cardBgBrush = nullptr;
    HBRUSH _listBgBrush = nullptr;
    HPEN _cardBorderPen = nullptr;
    HPEN _accentPen = nullptr;         // strong accent: focus rings and check marks
    HPEN _checkPen = nullptr;          // check-mark stroke (contrast against the accent fill)
    HPEN _disabledCheckPen = nullptr;  // check-mark stroke inside disabled checkboxes
    HPEN _glyphPen = nullptr;          // soft glyphs: the combo chevron and other secondary marks
    HPEN _disabledGlyphPen = nullptr;  // dimmed combo chevron for disabled pickers
    HPEN _fieldPen = nullptr;          // combo-field outline wider than 1px (high DPI); see PaintComboField()
    HPEN _fieldHotPen = nullptr;       // same, under the pointer
    HPEN _fieldDisabledPen = nullptr;  // same, disabled picker
    bool _isDark = false;
    bool _syncing = false;
    bool _inListNotify = false;    // a library-list notification is in flight: rebuilding the rows here is unsafe
    UINT _deferred = 0;            // DeferredWork bits waiting for the next message-loop iteration
    bool _inModalDialog = false;
    bool _closeAfterModal = false;  // WM_CLOSE arrived while the picker was modal: close once it returns
    HANDLE _pickerProcess = nullptr;
    bool _layingOut = false;
    bool _sessionEnding = false;
    bool _inSizeMove = false;
    bool _metricsDirty = false;
    bool _layoutValid = false;    // the cached plan matches the current fonts and DPI
    bool _layoutPending = false;  // another layout was requested while a pass was running
    bool _scrollV = false;
    bool _scrollH = false;
    int _scrollX = 0;
    int _scrollY = 0;
    int _wheelRemX = 0;
    int _wheelRemY = 0;
    int _viewW = 0;
    int _viewH = 0;

    LayoutPlan _plan;
    HWND _lastFocus = nullptr;
    HWND _hotCombo = nullptr;       // combo under the pointer, for its hover tint
    std::vector<HWND> _tabStops;    // keyboard order, refreshed on every control creation
    std::wstring _appliedLang;
    bool _fontIsZh = false;       // script family the current font set was created for (YaHei vs Segoe UI)
    std::vector<std::filesystem::path> _libraryFiles;
    int _libraryActiveIdx = -1;
    int _listItemH = 0;           // measured height of one library row at the current font/DPI
    CodecCheckResult _lastCodecResult;
    bool _codecInstallLaunched = false;  // an installer chain was started; stays off until a re-check

    HWND _lblStatus = nullptr, _lblLang = nullptr, _cmbLang = nullptr;
    HWND _lblSecWp = nullptr, _lblCurWp = nullptr, _btnImport = nullptr, _btnPause = nullptr, _btnOpenDir = nullptr;
    HWND _btnOptimize = nullptr;
    HWND _lblLib = nullptr, _listLib = nullptr;
    HWND _lblSecTaskbar = nullptr, _chkTbEnable = nullptr, _cmbTbDesktop = nullptr;
    HWND _chkTbDynMax = nullptr, _cmbTbMax = nullptr, _chkTbDynStart = nullptr, _cmbTbStart = nullptr;
    HWND _chkTbHideLine = nullptr, _lblTbIconStyle = nullptr, _cmbTbIconStyle = nullptr;
    HWND _lblSecAudioPerf = nullptr, _chkMute = nullptr, _trkVol = nullptr, _lblVolVal = nullptr;
    HWND _chkFull = nullptr, _chkMax = nullptr, _chkBat = nullptr;
    HWND _lblSecCodec = nullptr, _btnCheckCodec = nullptr, _btnInstallCodec = nullptr, _lblCodecStatus = nullptr;
    HWND _lblSecGeneral = nullptr, _chkAutoStart = nullptr;
};

} // namespace leapaper
