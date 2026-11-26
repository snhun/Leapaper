#pragma once
#include "app_controller.h"
#include "codec_checker.h"
#include <windows.h>
#include <vector>

namespace leapaper {

class SettingsWindow {
public:
    SettingsWindow(HINSTANCE hInst, IAppController* app);
    ~SettingsWindow();

    void ShowOrActivate();
    void SyncFromController(bool refreshLibrary = false);
    void SyncStatusOnly();
    HWND Handle() const { return _hwnd; }
    bool IsOpen() const { return _hwnd != nullptr && IsWindow(_hwnd); }
    void PrepareForAppExit();

private:
    static LRESULT CALLBACK WndProc(HWND hwnd, UINT msg, WPARAM wParam, LPARAM lParam);
    static LRESULT CALLBACK ControlSubclassProc(HWND hwnd, UINT msg, WPARAM wParam, LPARAM lParam,
                                               UINT_PTR uIdSubclass, DWORD_PTR dwRefData);

    LRESULT HandleMessage(HWND hwnd, UINT msg, WPARAM wParam, LPARAM lParam);
    int S(int px) const { return MulDiv(px, static_cast<int>(_dpi), 96); }

    void CreateControls();
    void RecreateFonts();
    void RebuildThemeBrushes();
    void ReleaseGdiObjects();
    void ResetChildHandles();
    void LayoutAllControls();
    void ApplyWindowSizeAndScroll(int contentW, int contentH);
    void ScrollTo(int y);
    void EnsureControlVisible(HWND ctrl);
    void RegisterTabStops();
    void FocusStep(bool backwards);
    void FocusFirstControl();
    void ApplyTitleBarDarkMode();
    void ApplyLocalization();
    void UpdateCodecStatusLabel();
    void UpdateTaskbarControlStates();
    void PaintCards(HDC hdc);
    void RefreshLibrary();
    void OnChooseVideo();
    void OnCheckCodecs();
    void OnInstallCodecs();

    HINSTANCE _hInst;
    IAppController* _app;
    HWND _hwnd = nullptr;
    UINT _dpi = 96;
    HFONT _fontRegular = nullptr;
    HFONT _fontBold = nullptr;
    HFONT _fontSmall = nullptr;
    HBRUSH _bgBrush = nullptr;
    HBRUSH _cardBgBrush = nullptr;
    HBRUSH _listBgBrush = nullptr;
    HPEN _cardBorderPen = nullptr;
    HPEN _accentPen = nullptr;
    bool _isDark = false;
    bool _syncing = false;
    bool _inModalDialog = false;
    bool _layingOut = false;
    bool _sessionEnding = false;
    bool _scrollEnabled = false;
    int _scrollY = 0;
    int _contentH = 0;
    int _viewH = 0;

    RECT _cardRects[5]{};
    RECT _masterBox{};              // taskbar master switch + desktop effect frame (content space)
    HWND _lastFocus = nullptr;
    std::vector<HWND> _tabStops;    // keyboard order, refreshed on every control creation
    std::wstring _appliedLang;
    std::vector<std::filesystem::path> _libraryFiles;
    CodecCheckResult _lastCodecResult;

    HWND _lblStatus = nullptr, _lblLang = nullptr, _cmbLang = nullptr;
    HWND _lblSecWp = nullptr, _lblCurWp = nullptr, _btnImport = nullptr, _btnPause = nullptr, _btnOpenDir = nullptr;
    HWND _lblLib = nullptr, _listLib = nullptr;
    HWND _lblSecTaskbar = nullptr, _chkTbEnable = nullptr, _lblTbDesktop = nullptr, _cmbTbDesktop = nullptr;
    HWND _chkTbDynMax = nullptr, _cmbTbMax = nullptr, _chkTbDynStart = nullptr, _cmbTbStart = nullptr;
    HWND _chkTbHideLine = nullptr, _lblTbIconStyle = nullptr, _cmbTbIconStyle = nullptr;
    HWND _lblSecAudioPerf = nullptr, _chkMute = nullptr, _lblVol = nullptr, _trkVol = nullptr, _lblVolVal = nullptr;
    HWND _chkFull = nullptr, _chkMax = nullptr, _chkBat = nullptr;
    HWND _lblSecCodec = nullptr, _btnCheckCodec = nullptr, _btnInstallCodec = nullptr, _lblCodecStatus = nullptr;
    HWND _lblSecGeneral = nullptr, _chkAutoStart = nullptr;
};

} // namespace leapaper
