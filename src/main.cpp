#include "app_controller.h"
#include "desktop_host.h"
#include "localization.h"
#include "mf_player.h"
#include "resource.h"
#include "settings_store.h"
#include "settings_window.h"
#include "taskbar_manager.h"
#include <windows.h>
#include <commctrl.h>
#include <shellapi.h>
#include <wtsapi32.h>
#include <mfapi.h>
#include <algorithm>
#include <cwctype>
#include <memory>
#include <unordered_map>
#include <vector>

namespace fs = std::filesystem;

namespace leapaper {

static constexpr UINT WM_TRAYICON = WM_APP + 1;
static constexpr UINT WM_WAKE_SETTINGS = WM_APP + 2;
static constexpr UINT WM_START_VISIBILITY = WM_APP + 3;
static constexpr UINT WM_TAP_ATTACHED = WM_APP + 4;
static constexpr UINT_PTR TIMER_WATCHDOG = 1;
static constexpr UINT_PTR TIMER_EVAL_DEBOUNCE = 2;
static constexpr UINT_PTR TIMER_IDLE_TRIM = 3;
static constexpr UINT_PTR TIMER_RESUME_POLL = 4;
static constexpr UINT_PTR TIMER_TASKBAR_KEEPALIVE = 5;
static constexpr UINT_PTR TIMER_STARTUP_TRIM = 6;
static constexpr UINT_PTR TIMER_REATTACH_RETRY = 7;
static constexpr UINT_PTR TIMER_PREWARM_PLAYER = 8;

enum TrayMenuId : UINT {
    IDM_OPEN_SETTINGS = 2001,
    IDM_PAUSE,
    IDM_MUTE,
    IDM_TB_OFF,
    IDM_TB_CLEAR,
    IDM_TB_ACRYLIC,
    IDM_TB_BLUR,
    IDM_AUTOSTART,
    IDM_EXIT
};

// Opt out of Windows 11 background EcoQoS & timer-resolution throttling so Media Foundation
// loop markers and WinEvent/Taskbar callbacks execute without background throttling lag.
static void DisableBackgroundPowerThrottling() {
    PROCESS_POWER_THROTTLING_STATE pts{};
    pts.Version = PROCESS_POWER_THROTTLING_CURRENT_VERSION;
    pts.ControlMask = PROCESS_POWER_THROTTLING_EXECUTION_SPEED | PROCESS_POWER_THROTTLING_IGNORE_TIMER_RESOLUTION;
    pts.StateMask = 0;
    SetProcessInformation(GetCurrentProcess(), ProcessPowerThrottling, &pts, sizeof(pts));
}

static TaskbarConfig BuildTaskbarConfig(const AppSettings& s) {
    TaskbarConfig cfg{};
    cfg.enabled = s.taskbarEnabled;
    cfg.desktopStyle = static_cast<TaskbarStyle>(std::clamp(s.taskbarDesktopStyle, 0, 3));
    cfg.dynamicMaximized = s.taskbarDynamicMaximized;
    cfg.maximizedStyle = static_cast<TaskbarStyle>(std::clamp(s.taskbarMaximizedStyle, 0, 3));
    cfg.dynamicStart = s.taskbarDynamicStart;
    cfg.startStyle = static_cast<TaskbarStyle>(std::clamp(s.taskbarStartStyle, 0, 3));
    cfg.iconStyle = static_cast<TaskbarIconStyle>(std::clamp(s.taskbarIconStyle, 0, 2));
    cfg.hideTaskbarLine = s.taskbarHideLine;
    return cfg;
}

class LeapaperApp final : public IAppController {
public:
    explicit LeapaperApp(HINSTANCE hInst) : _hInst(hInst) {}
    ~LeapaperApp() { Shutdown(); }

    bool Initialize() {
        // Request early WM_ENDSESSION notification before explorer.exe exits on shutdown/restart
        SetProcessShutdownParameters(0x3FF, 0);
        DisableBackgroundPowerThrottling();
        _settings = LoadSettings();
        SyncAutoStartRegistry(_settings.autoStart);

        _iconActive = LoadIconW(_hInst, MAKEINTRESOURCEW(IDI_APP_ICON));
        _iconPaused = LoadIconW(_hInst, MAKEINTRESOURCEW(IDI_PAUSED_ICON));
        _wmTaskbarCreated = RegisterWindowMessageW(L"TaskbarCreated");

        WNDCLASSEXW wc{};
        wc.cbSize = sizeof(wc);
        wc.lpfnWndProc = HostWndProc;
        wc.hInstance = _hInst;
        wc.hbrBackground = nullptr;
        wc.lpszClassName = L"LeapaperDesktopHostClass";
        RegisterClassExW(&wc);

        g_instance = this;
        if (!CreateHostWindow()) {
            g_instance = nullptr;
            return false;
        }

        WNDCLASSEXW twc{};
        twc.cbSize = sizeof(twc);
        twc.lpfnWndProc = TrayWndProc;
        twc.hInstance = _hInst;
        twc.lpszClassName = L"LeapaperTrayOwnerClass";
        RegisterClassExW(&twc);

        _trayHwnd = CreateWindowExW(0, L"LeapaperTrayOwnerClass", L"LeapaperTray", 0, 0, 0, 0, 0, nullptr, nullptr, _hInst, this);
        if (!_trayHwnd) {
            g_instance = nullptr;
            return false;
        }

        WTSRegisterSessionNotification(_trayHwnd, NOTIFY_FOR_THIS_SESSION);

        _nid.cbSize = sizeof(_nid);
        _nid.hWnd = _trayHwnd;
        _nid.uID = 1;
        _nid.uFlags = NIF_MESSAGE | NIF_ICON | NIF_TIP;
        _nid.uCallbackMessage = WM_TRAYICON;
        _nid.hIcon = _iconActive;
        wcsncpy_s(_nid.szTip, Tr("AppName", _settings.language), _TRUNCATE);
        _trayIconAdded = (Shell_NotifyIconW(NIM_ADD, &_nid) != FALSE);

        _settingsWnd = std::make_unique<SettingsWindow>(_hInst, this);

        EvaluateAutoPause(false);
        auto active = ResolvePortablePath(_settings.activeWallpaper);
        std::error_code existEc;
        if (!active.empty() && fs::exists(active, existEc)) {
            RecoverSuspendedSlideshowIfNeeded(false);
            if (_player.Initialize(_hostHwnd, _settings.mute, _settings.volume) &&
                _player.LoadFile(active.wstring(), IsEffectivelyPaused())) {
                AttachWallpaperWithRetry(false);
            } else {
                AppendLog(L"Startup: failed to initialize/load saved activeWallpaper; skipping desktop attach.");
            }
        } else {
            if (!_settings.activeWallpaper.empty()) {
                _settings.activeWallpaper.clear();
                SaveSettings(_settings);
            }
            RecoverSuspendedSlideshowIfNeeded(true);
            // First launch (or deleted wallpaper): show Settings UI immediately, then pre-warm D3D11/MF
            // while the user browses for a video so first playback starts immediately.
            _settingsWnd->ShowOrActivate();
            SetTimer(_trayHwnd, TIMER_PREWARM_PLAYER, 200, nullptr);
        }

        _taskbar.Initialize(_trayHwnd, _hostHwnd, WM_START_VISIBILITY, WM_TAP_ATTACHED, BuildTaskbarConfig(_settings));
        SyncTaskbarKeepAliveTimer();

        _lastAutoPauseMask = CurrentAutoPauseMask();
        ApplyPauseState(false);
        // Keep NORMAL priority during first-frame decode; drop to BELOW_NORMAL once Frame 0 is settled
        SetTimer(_trayHwnd, TIMER_STARTUP_TRIM, 5000, nullptr);
        return true;
    }

    AppSettings& Settings() override { return _settings; }
    HWND TrayHandle() const override { return _trayHwnd; }
    static std::wstring NormalizePathKey(const fs::path& p) {
        std::wstring s = p.wstring();
        std::transform(s.begin(), s.end(), s.begin(), ::towlower);
        return s;
    }
    std::shared_ptr<BOOL> BeginNewImportCancelFlag() override {
        if (_importCancelFlag) {
            InterlockedExchange(reinterpret_cast<volatile LONG*>(_importCancelFlag.get()), TRUE);
        }
        if (!_importThreads.empty()) {
            const DWORD count = static_cast<DWORD>(std::min<size_t>(_importThreads.size(), MAXIMUM_WAIT_OBJECTS));
            WaitForMultipleObjects(count, _importThreads.data(), TRUE, 60);
            TrackImportThread(nullptr);
        }
        if (_trayHwnd) {
            MSG pending{};
            while (PeekMessageW(&pending, _trayHwnd, WM_IMPORT_COPY_DONE, WM_IMPORT_COPY_DONE, PM_REMOVE)) {
                std::unique_ptr<ImportCopyDonePayload> payload(reinterpret_cast<ImportCopyDonePayload*>(pending.lParam));
                if (payload) ReleaseImportDest(payload->dest);
            }
        }
        _importCancelFlag = std::make_shared<BOOL>(FALSE);
        return _importCancelFlag;
    }
    bool IsImportDestPending(const fs::path& dest) const override {
        auto it = _pendingImportDests.find(NormalizePathKey(dest));
        return it != _pendingImportDests.end() && it->second > 0;
    }
    void ReserveImportDest(const fs::path& dest) override {
        ++_pendingImportDests[NormalizePathKey(dest)];
    }
    void ReleaseImportDest(const fs::path& dest) override {
        auto it = _pendingImportDests.find(NormalizePathKey(dest));
        if (it != _pendingImportDests.end()) {
            if (it->second <= 1) _pendingImportDests.erase(it);
            else --it->second;
        }
    }
    void TrackImportThread(HANDLE hThread) override {
        const DWORD waitMs = hThread ? 0u : 15u;
        for (auto it = _importThreads.begin(); it != _importThreads.end(); ) {
            if (WaitForSingleObject(*it, waitMs) == WAIT_OBJECT_0) {
                CloseHandle(*it);
                it = _importThreads.erase(it);
            } else {
                ++it;
            }
        }
        if (hThread) _importThreads.push_back(hThread);
    }
    bool IsEffectivelyPaused() const override { return _manualPaused || _autoPaused || _sessionLocked; }
    bool HasActiveWallpaper() const override { return !_settings.activeWallpaper.empty(); }

    bool ApplyWallpaper(const fs::path& fullPath) override {
        std::error_code ec;
        if (!fs::exists(fullPath, ec) || ec) return false;
        if (_trayHwnd) KillTimer(_trayHwnd, TIMER_PREWARM_PLAYER);
        if (!_player.Initialize(_hostHwnd, _settings.mute, _settings.volume)) {
            AppendLog(L"ApplyWallpaper: MediaFoundationPlayer::Initialize failed.");
            return false;
        }
        const std::wstring prevWallpaper = _settings.activeWallpaper;
        const bool prevManualPaused = _manualPaused;
        _manualPaused = false;
        EvaluateAutoPause(false);
        // Kick off async MF source open/decode before desktop attachment and settings save.
        if (!_player.LoadFile(fullPath.wstring(), IsEffectivelyPaused())) {
            _settings.activeWallpaper = prevWallpaper;
            _manualPaused = prevManualPaused;
            AppendLog(L"ApplyWallpaper: LoadFile failed; keeping previous activeWallpaper.");
            return false;
        }
        _settings.activeWallpaper = ToPortablePath(fullPath);
        AttachWallpaperWithRetry(false);
        ApplyPauseState(false);
        SaveSettings(_settings);
        if (_trayHwnd) SetTimer(_trayHwnd, TIMER_STARTUP_TRIM, 5000, nullptr);
        if (_settingsWnd && _settingsWnd->IsOpen()) _settingsWnd->SyncFromController(true);
        return true;
    }

    void ToggleManualPause() override {
        _manualPaused = !_manualPaused;
        if (!_manualPaused) {
            EvaluateAutoPause(false);
        }
        ApplyPauseState(false);
        if (_settingsWnd && _settingsWnd->IsOpen()) _settingsWnd->SyncStatusOnly();
    }

    void SetAutoStart(bool enabled) override {
        _settings.autoStart = enabled;
        SaveSettings(_settings);
        SyncAutoStartRegistry(enabled);
        if (_settingsWnd && _settingsWnd->IsOpen()) _settingsWnd->SyncFromController(false);
    }

    void SetVolumeLive(int volume, bool persist) override {
        _settings.volume = volume;
        _player.SetVolume(volume);
        if (persist) SaveSettings(_settings);
    }

    void ApplySettingsChanged(bool languageChanged) override {
        _taskbar.ApplyConfig(BuildTaskbarConfig(_settings));
        SyncTaskbarKeepAliveTimer();
        _player.SetMuted(_settings.mute);
        _player.SetVolume(_settings.volume);
        SaveSettings(_settings);
        SyncAutoPauseHooks();
        const uint8_t mask = CurrentAutoPauseMask();
        if (mask != _lastAutoPauseMask) {
            _lastAutoPauseMask = mask;
            EvaluateAutoPause();
        }
        if (languageChanged) {
            UpdateTrayIconAndTip();
            if (_settingsWnd && _settingsWnd->IsOpen()) _settingsWnd->SyncFromController(false);
        }
    }

    void Shutdown() {
        if (_shutdownDone) return;
        _shutdownDone = true;
        g_instance = nullptr;
        if (_importCancelFlag) {
            InterlockedExchange(reinterpret_cast<volatile LONG*>(_importCancelFlag.get()), TRUE);
        }
        if (!_importThreads.empty()) {
            const DWORD count = static_cast<DWORD>(std::min<size_t>(_importThreads.size(), MAXIMUM_WAIT_OBJECTS));
            WaitForMultipleObjects(count, _importThreads.data(), TRUE, 500);
            for (HANDLE h : _importThreads) {
                if (h) CloseHandle(h);
            }
            _importThreads.clear();
        }
        _pendingImportDests.clear();
        UnhookUnifiedWinEvents();
        if (_progmanHook) { UnhookWinEvent(_progmanHook); _progmanHook = nullptr; }
        if (_trayHwnd) {
            KillTimer(_trayHwnd, TIMER_WATCHDOG);
            KillTimer(_trayHwnd, TIMER_EVAL_DEBOUNCE);
            KillTimer(_trayHwnd, TIMER_IDLE_TRIM);
            KillTimer(_trayHwnd, TIMER_RESUME_POLL);
            KillTimer(_trayHwnd, TIMER_TASKBAR_KEEPALIVE);
            KillTimer(_trayHwnd, TIMER_STARTUP_TRIM);
            KillTimer(_trayHwnd, TIMER_REATTACH_RETRY);
            KillTimer(_trayHwnd, TIMER_PREWARM_PLAYER);
            WTSUnRegisterSessionNotification(_trayHwnd);
            if (_trayIconAdded) {
                Shell_NotifyIconW(NIM_DELETE, &_nid);
                _trayIconAdded = false;
            }
        }
        _taskbar.Shutdown();
        _settingsWnd.reset();
        _player.Shutdown();
        if (_hostHwnd) {
            ShowWindow(_hostHwnd, SW_HIDE);
            SetParent(_hostHwnd, nullptr);
            DestroyWindow(_hostHwnd);
            _hostHwnd = nullptr;
        }
        RestoreSystemSlideshow();
        RefreshDesktopAfterDetach();
        if (_trayHwnd) {
            // Drain any queued WM_IMPORT_COPY_DONE payloads so no heap object leaks on exit
            MSG pending{};
            while (PeekMessageW(&pending, _trayHwnd, WM_IMPORT_COPY_DONE, WM_IMPORT_COPY_DONE, PM_REMOVE)) {
                delete reinterpret_cast<ImportCopyDonePayload*>(pending.lParam);
            }
            DestroyWindow(_trayHwnd);
            _trayHwnd = nullptr;
        }
    }

private:
    uint8_t CurrentAutoPauseMask() const {
        return static_cast<uint8_t>(
            (_settings.pauseOnFullscreen ? 1u : 0u) |
            (_settings.pauseOnMaximized ? 2u : 0u) |
            (_settings.pauseOnBattery ? 4u : 0u));
    }

    void UnhookUnifiedWinEvents() {
        if (_fgHook) { UnhookWinEvent(_fgHook); _fgHook = nullptr; }
        if (_minHook) { UnhookWinEvent(_minHook); _minHook = nullptr; }
        if (_moveSizeHook) { UnhookWinEvent(_moveSizeHook); _moveSizeHook = nullptr; }
        if (_locHook) { UnhookWinEvent(_locHook); _locHook = nullptr; }
        if (_destroyHook) { UnhookWinEvent(_destroyHook); _destroyHook = nullptr; }
        if (_showHideHook) { UnhookWinEvent(_showHideHook); _showHideHook = nullptr; }
        if (_cloakHook) { UnhookWinEvent(_cloakHook); _cloakHook = nullptr; }
        if (_peekHook) { UnhookWinEvent(_peekHook); _peekHook = nullptr; }
    }

    void SyncAutoPauseHooks() {
        // Unified WinEvent router: register each global hook at most once across AutoPause & TaskbarManager (Sec 6.1)
        const bool needAutoPause = HasActiveWallpaper() && !_manualPaused && !_sessionLocked && !_pausedByBattery &&
                                   (_settings.pauseOnFullscreen || _settings.pauseOnMaximized);
        const bool needTbMax   = !_sessionLocked && _taskbar.NeedsDynamicMaxHooks();
        const bool needTbStart = !_sessionLocked && _taskbar.NeedsDynamicStartHooks();
        _autoPauseHooksActive  = needAutoPause;

        constexpr DWORD kFlags = WINEVENT_OUTOFCONTEXT | WINEVENT_SKIPOWNPROCESS;
        constexpr DWORD kEventSystemPeekStart = 0x0021;
        constexpr DWORD kEventSystemPeekEnd   = 0x0022;

        auto syncHook = [&](HWINEVENTHOOK& h, bool want, DWORD minEvt, DWORD maxEvt) {
            if (want) {
                if (!h) h = SetWinEventHook(minEvt, maxEvt, nullptr, UnifiedWinEventProc, 0, 0, kFlags);
            } else if (h) {
                UnhookWinEvent(h);
                h = nullptr;
            }
        };

        syncHook(_fgHook,       needAutoPause || needTbMax || needTbStart,             EVENT_SYSTEM_FOREGROUND, EVENT_SYSTEM_FOREGROUND);
        syncHook(_minHook,      needAutoPause || needTbMax,                            EVENT_SYSTEM_MINIMIZESTART, EVENT_SYSTEM_MINIMIZEEND);
        syncHook(_moveSizeHook, needAutoPause || needTbMax,                            EVENT_SYSTEM_MOVESIZEEND, EVENT_SYSTEM_MOVESIZEEND);
        // Suppress global LOCATIONCHANGE while auto-paused (resume is handled by FG/MINIMIZE/RESUME_POLL) (OPT-1)
        syncHook(_locHook,      needTbMax || (needAutoPause && !_autoPaused),          EVENT_OBJECT_LOCATIONCHANGE, EVENT_OBJECT_LOCATIONCHANGE);
        syncHook(_destroyHook,  needTbMax || needTbStart,                  EVENT_OBJECT_DESTROY, EVENT_OBJECT_DESTROY);
        syncHook(_showHideHook, needTbMax || needTbStart,                  EVENT_OBJECT_SHOW, EVENT_OBJECT_HIDE);
        syncHook(_cloakHook,    needTbMax || needTbStart,                  EVENT_OBJECT_CLOAKED, EVENT_OBJECT_UNCLOAKED);
        syncHook(_peekHook,     !_sessionLocked && _settings.taskbarEnabled, kEventSystemPeekStart, kEventSystemPeekEnd);

        if (!needAutoPause && _trayHwnd && _evalPending) {
            KillTimer(_trayHwnd, TIMER_EVAL_DEBOUNCE);
            _evalPending = false;
        }
    }

    void InstallProgmanReorderHook() {
        if (_progmanHook) { UnhookWinEvent(_progmanHook); _progmanHook = nullptr; }
        HWND progman = GetCachedProgman();
        if (!progman) return;
        DWORD pid = 0;
        DWORD tid = GetWindowThreadProcessId(progman, &pid);
        if (pid && tid) {
            _progmanHook = SetWinEventHook(
                EVENT_OBJECT_REORDER, EVENT_OBJECT_REORDER, nullptr,
                ProgmanReorderHookProc, pid, tid, WINEVENT_OUTOFCONTEXT);
        }
    }

    void SyncTaskbarKeepAliveTimer() {
        if (!_trayHwnd) return;
        if (_taskbar.NeedsKeepAliveTimer()) {
            UINT nextMs = _taskbar.KeepAliveIntervalMs();
            if (_currentKeepAliveMs != nextMs) {
                SetTimer(_trayHwnd, TIMER_TASKBAR_KEEPALIVE, nextMs, nullptr);
                _currentKeepAliveMs = nextMs;
            }
        } else if (_currentKeepAliveMs != 0) {
            KillTimer(_trayHwnd, TIMER_TASKBAR_KEEPALIVE);
            _currentKeepAliveMs = 0;
        }
    }

    void SetQuickTaskbarMode(bool enabled, int style) {
        _settings.taskbarEnabled = enabled;
        if (enabled) _settings.taskbarDesktopStyle = style;
        ApplySettingsChanged(false);
        if (_settingsWnd && _settingsWnd->IsOpen()) {
            _settingsWnd->SyncFromController(false);
        }
    }

    bool CreateHostWindow() {
        _hostHwnd = CreateWindowExW(
            WS_EX_NOREDIRECTIONBITMAP | WS_EX_TOOLWINDOW | WS_EX_NOACTIVATE | WS_EX_TRANSPARENT,
            L"LeapaperDesktopHostClass",
            L"LeapaperHost",
            WS_POPUP,
            GetSystemMetrics(SM_XVIRTUALSCREEN), GetSystemMetrics(SM_YVIRTUALSCREEN),
            GetSystemMetrics(SM_CXVIRTUALSCREEN), GetSystemMetrics(SM_CYVIRTUALSCREEN),
            nullptr, nullptr, _hInst, this);
        return _hostHwnd != nullptr;
    }

    bool EnsureHostAttached(bool forceReattach = false, bool recreateDCompTarget = false) {
        bool recreated = false;
        if (!_hostHwnd || !IsWindow(_hostHwnd)) {
            if (!CreateHostWindow()) return false;
            recreated = true;
            _hostAttached = false;
            forceReattach = true;
        }
        if (!forceReattach && _hostAttached && IsWallpaperProperlyAttached(_hostHwnd)) {
            return true;
        }

        _suppressSizeBind = true;
        _hostAttached = AttachWindowToDesktop(_hostHwnd);
        _suppressSizeBind = false;
        if (!_hostAttached) {
            return false;
        }

        SuspendSystemSlideshowIfActive();
        EnsureDesktopZOrder(_hostHwnd);
        InstallProgmanReorderHook();
        if (recreated) {
            _player.RebindHost(_hostHwnd);
        } else if (recreateDCompTarget) {
            _player.RecreateDCompTarget();
        } else {
            _player.OnResize();
        }
        return true;
    }

    void AttachWallpaperWithRetry(bool recreateDCompTarget) {
        if (!HasActiveWallpaper()) return;
        if (EnsureHostAttached(true, recreateDCompTarget)) {
            if (_trayHwnd && _reattachTimerActive) {
                KillTimer(_trayHwnd, TIMER_REATTACH_RETRY);
                _reattachTimerActive = false;
            }
            _reattachRetries = 0;
            _pendingRecreateDComp = false;
            if (!IsEffectivelyPaused()) {
                _player.SetPaused(false);
            }
            return;
        }
        _pendingRecreateDComp = _pendingRecreateDComp || recreateDCompTarget;
        _reattachRetries = 0;
        if (_trayHwnd) {
            SetTimer(_trayHwnd, TIMER_REATTACH_RETRY, 500, nullptr);
            _reattachTimerActive = true;
        }
    }

    void UpdateTrayIconAndTip() {
        HICON desiredIcon = IsEffectivelyPaused() ? _iconPaused : _iconActive;
        if (_trayIconAdded && desiredIcon == _lastTrayIcon && _settings.language == _lastTrayLang) {
            return;
        }
        wcsncpy_s(_nid.szTip, Tr("AppName", _settings.language), _TRUNCATE);
        _nid.hIcon = desiredIcon;
        if (!_trayIconAdded) {
            _trayIconAdded = (Shell_NotifyIconW(NIM_ADD, &_nid) != FALSE);
            if (_trayIconAdded) {
                _lastTrayIcon = desiredIcon;
                _lastTrayLang = _settings.language;
            }
        } else if (Shell_NotifyIconW(NIM_MODIFY, &_nid)) {
            _lastTrayIcon = desiredIcon;
            _lastTrayLang = _settings.language;
        }
    }

    void ApplyPauseState(bool immediateTrim) {
        bool paused = IsEffectivelyPaused();
        if (!paused && HasActiveWallpaper()) {
            if (_hostAttached && IsWallpaperProperlyAttached(_hostHwnd)) {
                EnsureDesktopZOrder(_hostHwnd);
            } else if (!_reattachTimerActive) {
                if (!EnsureHostAttached(false, false)) {
                    AttachWallpaperWithRetry(true);
                }
            }
        }
        _player.SetPaused(paused);
        const bool needWatchdog = HasActiveWallpaper() || _settings.taskbarEnabled || !_trayIconAdded;
        if (paused) {
            if (immediateTrim) {
                KillTimer(_trayHwnd, TIMER_IDLE_TRIM);
                _player.TrimGpuMemory();
                TrimWorkingSet();
            } else {
                SetTimer(_trayHwnd, TIMER_IDLE_TRIM, 10000, nullptr);
            }
            // Keep low-frequency (30s) Explorer/tray health watchdog while paused (zero wakeups on lock/battery/idle) (BUG-06, OPT-2)
            if (_sessionLocked || _pausedByBattery || !needWatchdog) {
                KillTimer(_trayHwnd, TIMER_WATCHDOG);
            } else {
                SetTimer(_trayHwnd, TIMER_WATCHDOG, 30000, nullptr);
            }
            const bool needWindowPoll = (_settings.pauseOnFullscreen || _settings.pauseOnMaximized);
            // Zero periodic wakeups when paused on battery (WM_POWERBROADCAST resumes immediately on AC)
            if (_autoPaused && !_pausedByBattery && !_manualPaused && !_sessionLocked && needWindowPoll) {
                SetTimer(_trayHwnd, TIMER_RESUME_POLL, 3000, nullptr);
            } else {
                KillTimer(_trayHwnd, TIMER_RESUME_POLL);
            }
        } else {
            KillTimer(_trayHwnd, TIMER_IDLE_TRIM);
            KillTimer(_trayHwnd, TIMER_RESUME_POLL);
            if (needWatchdog) {
                SetTimer(_trayHwnd, TIMER_WATCHDOG, 15000, nullptr);
            } else {
                KillTimer(_trayHwnd, TIMER_WATCHDOG);
            }
        }
        SyncAutoPauseHooks();
        UpdateTrayIconAndTip();
    }

    void ScheduleDebouncedEval(bool trailingReset = false) {
        if (!_trayHwnd || _sessionLocked) return;
        if (!_evalPending || trailingReset) {
            _evalPending = true;
            SetTimer(_trayHwnd, TIMER_EVAL_DEBOUNCE, trailingReset ? 200u : 150u, nullptr);
        }
    }

    void EvaluateAutoPause(bool applyImmediately = true) {
        if (_sessionLocked) return;
        HWND settingsHwnd = _settingsWnd ? _settingsWnd->Handle() : nullptr;
        const bool byBattery = (_settings.pauseOnBattery && IsOnBatteryPower());
        const bool shouldPause = byBattery ||
            IsDesktopOccluded(_hostHwnd, settingsHwnd, _settings.pauseOnFullscreen, _settings.pauseOnMaximized);
        const bool batteryChanged = (byBattery != _pausedByBattery);
        _pausedByBattery = byBattery;
        if (shouldPause != _autoPaused || (shouldPause && batteryChanged)) {
            _autoPaused = shouldPause;
            if (applyImmediately) {
                ApplyPauseState(false);
                if (_settingsWnd && _settingsWnd->IsOpen()) _settingsWnd->SyncStatusOnly();
            }
        }
    }

    void ShowTrayContextMenu() {
        const auto& lang = _settings.language;
        HMENU menu = CreatePopupMenu();
        if (!menu) return;
        AppendMenuW(menu, MF_STRING, IDM_OPEN_SETTINGS, Tr("TrayOpenSettings", lang));
        SetMenuDefaultItem(menu, IDM_OPEN_SETTINGS, FALSE);
        AppendMenuW(menu, MF_SEPARATOR, 0, nullptr);
        AppendMenuW(menu, MF_STRING, IDM_PAUSE, Tr(_manualPaused ? "TrayResume" : "TrayPause", lang));
        AppendMenuW(menu, MF_STRING, IDM_MUTE, Tr(_settings.mute ? "TrayUnmute" : "TrayMute", lang));

        if (HMENU tbMenu = CreatePopupMenu()) {
            const bool tbOn = _settings.taskbarEnabled;
            const int tbStyle = _settings.taskbarDesktopStyle;
            AppendMenuW(tbMenu, MF_STRING | ((!tbOn || tbStyle == 0) ? MF_CHECKED : MF_UNCHECKED), IDM_TB_OFF, Tr("TrayTbOff", lang));
            AppendMenuW(tbMenu, MF_SEPARATOR, 0, nullptr);
            AppendMenuW(tbMenu, MF_STRING | (tbOn && tbStyle == 1 ? MF_CHECKED : MF_UNCHECKED), IDM_TB_CLEAR, Tr("TbStyleClear", lang));
            AppendMenuW(tbMenu, MF_STRING | (tbOn && tbStyle == 2 ? MF_CHECKED : MF_UNCHECKED), IDM_TB_BLUR, Tr("TbStyleBlur", lang));
            AppendMenuW(tbMenu, MF_STRING | (tbOn && tbStyle == 3 ? MF_CHECKED : MF_UNCHECKED), IDM_TB_ACRYLIC, Tr("TbStyleAcrylic", lang));
            if (!AppendMenuW(menu, MF_POPUP, reinterpret_cast<UINT_PTR>(tbMenu), Tr("TrayTaskbarMenu", lang))) {
                DestroyMenu(tbMenu);
            }
        }

        AppendMenuW(menu, MF_STRING | (_settings.autoStart ? MF_CHECKED : MF_UNCHECKED), IDM_AUTOSTART, Tr("OptAutoStart", lang));
        AppendMenuW(menu, MF_SEPARATOR, 0, nullptr);
        AppendMenuW(menu, MF_STRING, IDM_EXIT, Tr("TrayExit", lang));

        POINT pt{};
        GetCursorPos(&pt);
        SetForegroundWindow(_trayHwnd);
        TrackPopupMenu(menu, TPM_RIGHTBUTTON, pt.x, pt.y, 0, _trayHwnd, nullptr);
        PostMessageW(_trayHwnd, WM_NULL, 0, 0);
        DestroyMenu(menu);
    }

    static void CALLBACK UnifiedWinEventProc(HWINEVENTHOOK, DWORD event, HWND hwnd, LONG idObject, LONG idChild, DWORD, DWORD) {
        if (!g_instance || g_instance->_sessionLocked) return;

        constexpr DWORD kEventSystemPeekStart = 0x0021;
        constexpr DWORD kEventSystemPeekEnd   = 0x0022;
        const bool isSystemGlobalEvt = (event == EVENT_SYSTEM_FOREGROUND ||
                                        event == kEventSystemPeekStart ||
                                        event == kEventSystemPeekEnd);
        if (!isSystemGlobalEvt && (idObject != OBJID_WINDOW || idChild != CHILDID_SELF || !hwnd)) {
            return;
        }

        // Dispatch to TaskbarManager only when taskbar styling is enabled
        if (g_instance->_settings.taskbarEnabled) {
            g_instance->_taskbar.HandleWinEvent(event, hwnd, idObject, idChild);
        }

        // Dispatch to AutoPause evaluator only when active and event is window-level
        if (!g_instance->_autoPauseHooksActive) return;
        if (idObject != OBJID_WINDOW || idChild != CHILDID_SELF) return;

        if (event == EVENT_SYSTEM_FOREGROUND ||
            event == EVENT_SYSTEM_MINIMIZESTART ||
            event == EVENT_SYSTEM_MINIMIZEEND ||
            event == EVENT_SYSTEM_MOVESIZEEND) {
            if (!g_instance->_evalPending) g_instance->ScheduleDebouncedEval(false);
        } else if (event == EVENT_OBJECT_LOCATIONCHANGE && hwnd) {
            HWND fg = GetForegroundWindow();
            if ((fg && (hwnd == fg || GetAncestor(hwnd, GA_ROOT) == fg)) ||
                (g_instance->_settings.pauseOnMaximized && IsZoomed(hwnd) != FALSE)) {
                // Trailing-edge 200ms debounce avoids repeated EnumWindows while dragging windows (OPT-1)
                g_instance->ScheduleDebouncedEval(true);
            }
        }
    }

    static void CALLBACK ProgmanReorderHookProc(HWINEVENTHOOK, DWORD, HWND hwnd, LONG, LONG, DWORD, DWORD) {
        if (!g_instance || g_instance->IsEffectivelyPaused()) return;
        HWND progman = GetCachedProgman();
        if (progman && (hwnd == progman || GetParent(hwnd) == progman) && IsWindowVisible(g_instance->_hostHwnd)) {
            if (EnsureDesktopZOrder(g_instance->_hostHwnd)) g_instance->_player.CommitSurface();
        }
    }

    static LRESULT CALLBACK HostWndProc(HWND hwnd, UINT msg, WPARAM wParam, LPARAM lParam) {
        if (msg == WM_NCHITTEST) return HTTRANSPARENT;
        if (msg == WM_ERASEBKGND) return 1;
        if (msg == WM_PAINT) {
            ValidateRect(hwnd, nullptr);
            return 0;
        }
        if (g_instance) {
            switch (msg) {
            case WM_MF_META_READY:
                g_instance->_player.OnMetadataReady();
                return 0;
            case WM_MF_BIND_SURFACE:
                if (wParam == 0) g_instance->_player.OnFirstFrameReady();
                else g_instance->_player.BindDirectCompositionSurface(true);
                return 0;
            case WM_MF_LOOP_SEEK:
                g_instance->_player.OnLoopMarker();
                return 0;
            case WM_MF_SEEKED:
                g_instance->_player.OnSeekCompleted();
                return 0;
            case WM_MF_ENDED:
                g_instance->_player.OnPlaybackEnded();
                return 0;
            case WM_MF_CROP_READY:
                g_instance->_player.OnCropReady(static_cast<uint32_t>(wParam));
                return 0;
            case WM_MF_ERROR:
                g_instance->_player.OnPlaybackError();
                return 0;
            case WM_SIZE:
                if (!g_instance->_suppressSizeBind && IsWindowVisible(hwnd)) {
                    g_instance->_player.OnResize();
                }
                break;
            default:
                break;
            }
        }
        return DefWindowProcW(hwnd, msg, wParam, lParam);
    }

    static LRESULT CALLBACK TrayWndProc(HWND hwnd, UINT msg, WPARAM wParam, LPARAM lParam) {
        if (g_instance && g_instance->_wmTaskbarCreated && msg == g_instance->_wmTaskbarCreated) {
            g_instance->_trayIconAdded = false;
            g_instance->_lastTrayIcon = nullptr;
            g_instance->UpdateTrayIconAndTip();
            ResetDesktopHostCache();
            if (g_instance->HasActiveWallpaper()) {
                g_instance->AttachWallpaperWithRetry(true);
            }
            g_instance->_taskbar.OnTaskbarCreated();
            g_instance->SyncTaskbarKeepAliveTimer();
            return 0;
        }
        if (!g_instance) return DefWindowProcW(hwnd, msg, wParam, lParam);

        switch (msg) {
        case WM_QUERYENDSESSION:
            return TRUE;
        case WM_ENDSESSION:
            if (wParam) {
                g_instance->Shutdown();
                PostQuitMessage(0);
            }
            return 0;
        case WM_TRAYICON:
            if (lParam == WM_RBUTTONUP) g_instance->ShowTrayContextMenu();
            else if (lParam == WM_LBUTTONDBLCLK) g_instance->_settingsWnd->ShowOrActivate();
            return 0;
        case WM_WAKE_SETTINGS:
            g_instance->_settingsWnd->ShowOrActivate();
            return 0;
        case WM_START_VISIBILITY:
            g_instance->_taskbar.OnStartMenuVisibilityChanged(wParam != 0);
            return 0;
        case WM_TAP_ATTACHED:
            g_instance->_taskbar.OnTapAttached();
            g_instance->SyncTaskbarKeepAliveTimer();
            return 0;
        case WM_IMPORT_COPY_DONE: {
            std::unique_ptr<ImportCopyDonePayload> payload(reinterpret_cast<ImportCopyDonePayload*>(lParam));
            if (payload) {
                g_instance->ReleaseImportDest(payload->dest);
            }
            g_instance->TrackImportThread(nullptr); // Reap finished background import thread handles promptly
            std::error_code ec;
            if (payload && payload->succeeded && fs::exists(payload->dest, ec) && !ec) {
                const fs::path curResolved = ResolvePortablePath(g_instance->_settings.activeWallpaper);
                std::error_code eqEc;
                const bool sameFile = !curResolved.empty() && fs::equivalent(curResolved, payload->src, eqEc) && !eqEc;
                const bool samePath = !curResolved.empty() && (_wcsicmp(curResolved.c_str(), payload->src.c_str()) == 0);
                if (sameFile || samePath) {
                    g_instance->_settings.activeWallpaper = ToPortablePath(payload->dest);
                    g_instance->_player.UpdateCurrentPath(payload->dest.wstring());
                    SaveSettings(g_instance->_settings);
                }
                if (g_instance->_settingsWnd && g_instance->_settingsWnd->IsOpen()) {
                    g_instance->_settingsWnd->SyncFromController(true);
                }
            }
            return 0;
        }
        case WM_SETTINGCHANGE:
            if (wParam == SPI_SETDESKWALLPAPER) {
                SuspendSystemSlideshowIfActive();
                if (!g_instance->IsEffectivelyPaused() && IsWindowVisible(g_instance->_hostHwnd)) {
                    if (EnsureDesktopZOrder(g_instance->_hostHwnd)) g_instance->_player.CommitSurface();
                }
            }
            g_instance->_taskbar.OnSettingChange(static_cast<UINT>(wParam), lParam);
            return 0;
        case WM_DISPLAYCHANGE:
            if (!g_instance->_sessionLocked) {
                if (g_instance->HasActiveWallpaper()) {
                    g_instance->AttachWallpaperWithRetry(true);
                }
                g_instance->_taskbar.OnDisplayChange();
                g_instance->SyncTaskbarKeepAliveTimer();
            }
            return 0;
        case WM_TIMER:
            if (wParam == TIMER_EVAL_DEBOUNCE) {
                KillTimer(hwnd, TIMER_EVAL_DEBOUNCE);
                g_instance->_evalPending = false;
                g_instance->EvaluateAutoPause();
            } else if (wParam == TIMER_RESUME_POLL) {
                g_instance->EvaluateAutoPause();
            } else if (wParam == TIMER_PREWARM_PLAYER) {
                KillTimer(hwnd, TIMER_PREWARM_PLAYER);
                if (!g_instance->HasActiveWallpaper() && g_instance->_hostHwnd) {
                    g_instance->_player.Initialize(g_instance->_hostHwnd, g_instance->_settings.mute, g_instance->_settings.volume);
                }
            } else if (wParam == TIMER_STARTUP_TRIM) {
                KillTimer(hwnd, TIMER_STARTUP_TRIM);
                if (!g_instance->_priorityLowered) {
                    SetPriorityClass(GetCurrentProcess(), BELOW_NORMAL_PRIORITY_CLASS);
                    g_instance->_priorityLowered = true;
                }
                TrimWorkingSet();
            } else if (wParam == TIMER_IDLE_TRIM) {
                KillTimer(hwnd, TIMER_IDLE_TRIM);
                if (g_instance->IsEffectivelyPaused()) {
                    g_instance->_player.TrimGpuMemory();
                    TrimWorkingSet();
                }
            } else if (wParam == TIMER_TASKBAR_KEEPALIVE) {
                g_instance->_taskbar.TickKeepAlive();
                g_instance->SyncTaskbarKeepAliveTimer();
            } else if (wParam == TIMER_REATTACH_RETRY) {
                if (!g_instance->HasActiveWallpaper() ||
                    g_instance->EnsureHostAttached(true, g_instance->_pendingRecreateDComp)) {
                    KillTimer(hwnd, TIMER_REATTACH_RETRY);
                    g_instance->_reattachTimerActive = false;
                    g_instance->_reattachRetries = 0;
                    g_instance->_pendingRecreateDComp = false;
                    if (g_instance->HasActiveWallpaper() && !g_instance->IsEffectivelyPaused()) {
                        g_instance->_player.SetPaused(false);
                    }
                } else if (++g_instance->_reattachRetries >= 20) {
                    KillTimer(hwnd, TIMER_REATTACH_RETRY);
                    g_instance->_reattachTimerActive = false;
                    g_instance->_reattachRetries = 0;
                    g_instance->_pendingRecreateDComp = false;
                    AppendLog(L"Timed out re-attaching wallpaper host after Explorer/display change.");
                }
            } else if (wParam == TIMER_WATCHDOG) {
                if (!g_instance->_trayIconAdded) {
                    g_instance->UpdateTrayIconAndTip();
                }
                if (!g_instance->IsEffectivelyPaused() && g_instance->HasActiveWallpaper()) {
                    if (!IsWallpaperProperlyAttached(g_instance->_hostHwnd)) {
                        ResetDesktopHostCache();
                        g_instance->AttachWallpaperWithRetry(true);
                    } else if (EnsureDesktopZOrder(g_instance->_hostHwnd)) {
                        g_instance->_player.CommitSurface();
                    }
                }
                g_instance->_taskbar.CheckExplorerAlive();
                g_instance->SyncTaskbarKeepAliveTimer();
                if (++g_instance->_watchdogTicks >= 20) {
                    g_instance->_watchdogTicks = 0;
                    TrimWorkingSetIfAboveMb(48);
                }
            }
            return 0;
        case WM_POWERBROADCAST:
            if (wParam == PBT_APMPOWERSTATUSCHANGE) {
                g_instance->EvaluateAutoPause();
            } else if (wParam == PBT_APMSUSPEND) {
                // Release GPU/RAM cleanly before Modern Standby or sleep (P1-3)
                g_instance->_player.SetPaused(true);
                g_instance->_player.TrimGpuMemory();
                TrimWorkingSet();
            } else if (wParam == PBT_APMRESUMEAUTOMATIC || wParam == PBT_APMRESUMESUSPEND) {
                if (!g_instance->_sessionLocked) {
                    const ULONGLONG now = GetTickCount64();
                    if (now - g_instance->_lastPowerResumeTick >= 1500u) {
                        g_instance->_lastPowerResumeTick = now;
                        if (g_instance->HasActiveWallpaper()) {
                            g_instance->AttachWallpaperWithRetry(true);
                        }
                        g_instance->_taskbar.OnDisplayChange();
                        g_instance->SyncTaskbarKeepAliveTimer();
                    }
                    g_instance->EvaluateAutoPause(false);
                    g_instance->ApplyPauseState(false);
                }
            }
            return 0;
        case WM_WTSSESSION_CHANGE:
            if (wParam == WTS_SESSION_LOCK || wParam == WTS_REMOTE_DISCONNECT) {
                g_instance->_sessionLocked = true;
                KillTimer(hwnd, TIMER_WATCHDOG);
                KillTimer(hwnd, TIMER_EVAL_DEBOUNCE);
                KillTimer(hwnd, TIMER_RESUME_POLL);
                KillTimer(hwnd, TIMER_TASKBAR_KEEPALIVE);
                KillTimer(hwnd, TIMER_STARTUP_TRIM);
                KillTimer(hwnd, TIMER_REATTACH_RETRY);
                KillTimer(hwnd, TIMER_PREWARM_PLAYER);
                if (!g_instance->_priorityLowered) {
                    SetPriorityClass(GetCurrentProcess(), BELOW_NORMAL_PRIORITY_CLASS);
                    g_instance->_priorityLowered = true;
                }
                g_instance->_currentKeepAliveMs = 0;
                g_instance->_evalPending = false;
                g_instance->_reattachTimerActive = false;
                g_instance->_reattachRetries = 0;
                g_instance->_taskbar.OnSessionLockChanged(true);
                g_instance->ApplyPauseState(true);
            } else if (wParam == WTS_SESSION_UNLOCK || wParam == WTS_REMOTE_CONNECT) {
                g_instance->_sessionLocked = false;
                g_instance->EvaluateAutoPause(false);
                if (g_instance->HasActiveWallpaper()) {
                    // Use retry queue on unlock/RDP reconnect in case Progman/WorkerW is still initializing (BUG-07)
                    g_instance->AttachWallpaperWithRetry(true);
                }
                g_instance->_taskbar.OnSessionLockChanged(false);
                g_instance->SyncTaskbarKeepAliveTimer();
                g_instance->ApplyPauseState(false);
                if (g_instance->_settingsWnd && g_instance->_settingsWnd->IsOpen()) {
                    g_instance->_settingsWnd->SyncStatusOnly();
                }
            }
            return 0;
        case WM_COMMAND:
            switch (LOWORD(wParam)) {
            case IDM_OPEN_SETTINGS: g_instance->_settingsWnd->ShowOrActivate(); break;
            case IDM_PAUSE: g_instance->ToggleManualPause(); break;
            case IDM_MUTE:
                g_instance->_settings.mute = !g_instance->_settings.mute;
                g_instance->ApplySettingsChanged(false);
                if (g_instance->_settingsWnd && g_instance->_settingsWnd->IsOpen()) {
                    g_instance->_settingsWnd->SyncFromController(false);
                }
                break;
            case IDM_TB_OFF: g_instance->SetQuickTaskbarMode(false, 0); break;
            case IDM_TB_CLEAR: g_instance->SetQuickTaskbarMode(true, 1); break;
            case IDM_TB_BLUR: g_instance->SetQuickTaskbarMode(true, 2); break;
            case IDM_TB_ACRYLIC: g_instance->SetQuickTaskbarMode(true, 3); break;
            case IDM_AUTOSTART:
                g_instance->SetAutoStart(!g_instance->_settings.autoStart);
                break;
            case IDM_EXIT:
                // Prevent UAF if user exits from tray while GetOpenFileNameW modal dialog is active (P0-5)
                if (g_instance->_settingsWnd && g_instance->_settingsWnd->IsInModalDialog()) {
                    g_instance->_settingsWnd->ShowOrActivate();
                    break;
                }
                PostQuitMessage(0);
                break;
            }
            return 0;
        }
        return DefWindowProcW(hwnd, msg, wParam, lParam);
    }

    static inline LeapaperApp* g_instance = nullptr;
    HINSTANCE _hInst;
    HWND _hostHwnd = nullptr;
    HWND _trayHwnd = nullptr;
    UINT _wmTaskbarCreated = 0;
    HICON _iconActive = nullptr;
    HICON _iconPaused = nullptr;
    NOTIFYICONDATAW _nid{};
    HWINEVENTHOOK _fgHook = nullptr;
    HWINEVENTHOOK _minHook = nullptr;
    HWINEVENTHOOK _moveSizeHook = nullptr;
    HWINEVENTHOOK _locHook = nullptr;
    HWINEVENTHOOK _destroyHook = nullptr;
    HWINEVENTHOOK _showHideHook = nullptr;
    HWINEVENTHOOK _cloakHook = nullptr;
    HWINEVENTHOOK _peekHook = nullptr;
    HWINEVENTHOOK _progmanHook = nullptr;
    UINT _currentKeepAliveMs = 0;

    AppSettings _settings;
    MediaFoundationPlayer _player;
    TaskbarManager _taskbar;
    std::unique_ptr<SettingsWindow> _settingsWnd;
    std::shared_ptr<BOOL> _importCancelFlag = std::make_shared<BOOL>(FALSE);
    std::vector<HANDLE> _importThreads;
    std::unordered_map<std::wstring, uint32_t> _pendingImportDests;
    ULONGLONG _lastPowerResumeTick = 0;
    HICON _lastTrayIcon = nullptr;
    std::wstring _lastTrayLang;
    bool _hostAttached = false;
    bool _suppressSizeBind = false;
    bool _pendingRecreateDComp = false;
    bool _reattachTimerActive = false;
    bool _manualPaused = false;
    bool _autoPaused = false;
    bool _pausedByBattery = false;
    bool _sessionLocked = false;
    bool _evalPending = false;
    bool _autoPauseHooksActive = false;
    bool _priorityLowered = false;
    bool _trayIconAdded = false;
    bool _shutdownDone = false;
    uint8_t _lastAutoPauseMask = 0;
    uint8_t _watchdogTicks = 0;
    uint8_t _reattachRetries = 0;
};

} // namespace leapaper

int WINAPI wWinMain(HINSTANCE hInst, HINSTANCE, PWSTR, int) {
    HANDLE hMutex = CreateMutexW(nullptr, TRUE, L"Local\\Leapaper.Native.SingleInstance");
    if (GetLastError() == ERROR_ALREADY_EXISTS) {
        if (HWND existing = FindWindowW(L"LeapaperTrayOwnerClass", L"LeapaperTray")) {
            PostMessageW(existing, leapaper::WM_WAKE_SETTINGS, 0, 0);
        }
        if (hMutex) CloseHandle(hMutex);
        return 0;
    }

    HRESULT coHr = CoInitializeEx(nullptr, COINIT_APARTMENTTHREADED);
    HRESULT mfHr = MFStartup(MF_VERSION);

    INITCOMMONCONTROLSEX icc{ sizeof(icc), ICC_BAR_CLASSES | ICC_STANDARD_CLASSES };
    InitCommonControlsEx(&icc);

    {
        leapaper::LeapaperApp app(hInst);
        if (app.Initialize()) {
            MSG msg{};
            while (GetMessageW(&msg, nullptr, 0, 0) > 0) {
                TranslateMessage(&msg);
                DispatchMessageW(&msg);
            }
        }
        app.Shutdown();
    }

    if (SUCCEEDED(mfHr)) MFShutdown();
    if (SUCCEEDED(coHr)) CoUninitialize();
    if (hMutex) CloseHandle(hMutex);
    return 0;
}
