#include "app_controller.h"
#include "desktop_host.h"
#include "localization.h"
#include "mf_player.h"
#include "resource.h"
#include "settings_store.h"
#include "settings_window.h"
#include "taskbar_manager.h"
#include <windows.h>
#include <objbase.h>
#include <shellapi.h>
#include <wtsapi32.h>
#include <algorithm>
#include <cwchar>
#include <cwctype>
#include <memory>
#include <utility>
#include <vector>

namespace fs = std::filesystem;

namespace leapaper {

static constexpr UINT WM_TRAYICON = WM_APP + 1;
static constexpr UINT WM_WAKE_SETTINGS = WM_APP + 2;
static constexpr UINT WM_START_VISIBILITY = WM_APP + 3;
static constexpr UINT WM_TAP_ATTACHED = WM_APP + 4;
static constexpr UINT WM_START_BACKGROUND = WM_APP + 5;
static constexpr UINT_PTR TIMER_WATCHDOG = 1;
static constexpr UINT_PTR TIMER_EVAL_DEBOUNCE = 2;
static constexpr UINT_PTR TIMER_IDLE_TRIM = 3;
static constexpr UINT_PTR TIMER_RESUME_POLL = 4;
static constexpr UINT_PTR TIMER_TASKBAR_KEEPALIVE = 5;
static constexpr UINT_PTR TIMER_REATTACH_RETRY = 7;
static constexpr UINT_PTR TIMER_SAVE_PREFERENCES = 8;

enum TrayMenuId : UINT {
    IDM_OPEN_SETTINGS = 2001,
    IDM_PAUSE,
    IDM_MUTE,
    IDM_TB_OFF,
    IDM_TB_CLEAR,
    IDM_TB_ACRYLIC,
    IDM_TB_BLUR,
    IDM_AUTOSTART,
    IDM_EXIT,
    IDM_OPEN_FOLDER,
    IDM_CURRENT_WALLPAPER   // informational (disabled) row
};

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
        SetProcessShutdownParameters(0x3FF, SHUTDOWN_NORETRY);
        _settings = LoadSettings();
        _confirmedWallpaper = _settings.activeWallpaper;

        auto loadTrayIcon = [this](WORD resId) -> HICON {
            HICON ico = static_cast<HICON>(LoadImageW(
                _hInst, MAKEINTRESOURCEW(resId), IMAGE_ICON,
                GetSystemMetrics(SM_CXSMICON), GetSystemMetrics(SM_CYSMICON), LR_SHARED));
            return ico ? ico : LoadIconW(_hInst, MAKEINTRESOURCEW(resId));
        };
        _iconActive = loadTrayIcon(IDI_APP_ICON);
        _iconPaused = loadTrayIcon(IDI_PAUSED_ICON);
        _wmTaskbarCreated = RegisterWindowMessageW(L"TaskbarCreated");

        WNDCLASSEXW wc{};
        wc.cbSize = sizeof(wc);
        wc.lpfnWndProc = HostWndProc;
        wc.hInstance = _hInst;
        wc.hbrBackground = nullptr;
        wc.lpszClassName = L"LeapaperDesktopHostClass";
        RegisterClassExW(&wc);

        g_instance = this;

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

        // Allow Explorer's TaskbarCreated broadcast and standard-user single-instance wake even if elevated.
        ChangeWindowMessageFilterEx(_trayHwnd, WM_WAKE_SETTINGS, MSGFLT_ALLOW, nullptr);
        if (_wmTaskbarCreated) {
            ChangeWindowMessageFilterEx(_trayHwnd, _wmTaskbarCreated, MSGFLT_ALLOW, nullptr);
        }

        EnsureSessionNotification();

        _nid.cbSize = sizeof(_nid);
        _nid.hWnd = _trayHwnd;
        _nid.uID = 1;
        _nid.uFlags = NIF_MESSAGE | NIF_ICON | NIF_TIP;
        _nid.uCallbackMessage = WM_TRAYICON;
        _nid.hIcon = _iconActive;
        wcsncpy_s(_nid.szTip, Tr("AppName", _settings.language), _TRUNCATE);
        _trayIconAdded = (Shell_NotifyIconW(NIM_ADD, &_nid) != FALSE);
        if (_trayIconAdded) {
            _lastTrayIcon = _iconActive;
            _lastTrayLang = _settings.language;
        }

        _settingsWnd = std::make_unique<SettingsWindow>(_hInst, this);

        if (_settings.activeWallpaper.empty()) _settingsWnd->ShowOrActivate();
        // Publish the tray/settings window before setup. No MF/D3D allocation on taskbar-only runs.
        if (!PostMessageW(_trayHwnd, WM_START_BACKGROUND, 0, 0)) StartBackgroundServices();
        return true;
    }

    AppSettings& Settings() override { return _settings; }
    HWND TrayHandle() const override { return _trayHwnd; }
    static std::wstring NormalizePathKey(const fs::path& p) {
        std::wstring s = p.lexically_normal().wstring();
        std::transform(s.begin(), s.end(), s.begin(), ::towlower);
        return s;
    }
    std::shared_ptr<BOOL> BeginNewImportCancelFlag(const fs::path& src) override {
        if (_importCancelFlag) {
            InterlockedExchange(reinterpret_cast<volatile LONG*>(_importCancelFlag.get()), TRUE);
        }
        TrackImportThread(nullptr);
        _activeImportSrc = src;
        _importCancelFlag = std::make_shared<BOOL>(FALSE);
        return _importCancelFlag;
    }
    bool IsImportDestPending(const fs::path& dest) const override {
        const std::wstring key = NormalizePathKey(dest);
        for (const auto& [k, count] : _pendingImportDests) {
            if (k == key) return count > 0;
        }
        return false;
    }
    void ReserveImportDest(const fs::path& dest) override {
        const std::wstring key = NormalizePathKey(dest);
        for (auto& [k, count] : _pendingImportDests) {
            if (k == key) {
                ++count;
                return;
            }
        }
        _pendingImportDests.emplace_back(key, 1u);
    }
    void ReleaseImportDest(const fs::path& dest) override {
        const std::wstring key = NormalizePathKey(dest);
        for (auto it = _pendingImportDests.begin(); it != _pendingImportDests.end(); ++it) {
            if (it->first == key) {
                if (it->second <= 1u) _pendingImportDests.erase(it);
                else --it->second;
                return;
            }
        }
    }
    void TrackImportThread(HANDLE hThread) override {
        for (auto it = _importThreads.begin(); it != _importThreads.end(); ) {
            if (WaitForSingleObject(*it, 0) == WAIT_OBJECT_0) {
                CloseHandle(*it);
                it = _importThreads.erase(it);
            } else {
                ++it;
            }
        }
        if (hThread) _importThreads.push_back(hThread);
    }
    bool IsEffectivelyPaused() const override { return _manualPaused || _autoPaused || _sessionLocked || _systemSuspended; }
    bool HasActiveWallpaper() const override { return _wallpaperLoaded; }
    bool IsWallpaperLoading() const override { return _wallpaperLoaded && !_player.HasPresentedFrame(); }
    bool HasWallpaperError() const override { return _wallpaperError; }

    bool ApplyWallpaper(const fs::path& fullPath) override {
        std::error_code ec;
        if (_shutdownDone) return false;
        if (!fs::is_regular_file(fullPath, ec) || !PreparePlayer()) {
            ShowWallpaperError();
            AppendLog(L"ApplyWallpaper: media file unavailable or player initialization failed.");
            return false;
        }
        _wallpaperError = false;
        const bool prevManualPaused = _manualPaused;
        const std::wstring targetPortable = ToPortablePath(fullPath);
        _manualPaused = false;
        EvaluateAutoPause(false);
        if (!_player.LoadFile(fullPath.wstring(), IsEffectivelyPaused())) {
            _manualPaused = prevManualPaused;
            AppendLog(L"ApplyWallpaper: LoadFile failed to start.");
            if (!_lastPlayableWallpaper.empty() && targetPortable != _lastPlayableWallpaper) {
                const auto fallback = ResolvePortablePath(_lastPlayableWallpaper);
                _lastPlayableWallpaper.clear();
                if (ApplyWallpaper(fallback)) {
                    return false;
                }
            }
            _wallpaperLoaded = true;
            _settings.activeWallpaper = targetPortable;
            CheckSourceStatus();
            return false;
        }
        _wallpaperLoaded = true;
        _settings.activeWallpaper = targetPortable;
        // New source allocated fresh decode/swapchain buffers; re-arm idle GPU trim if starting paused.
        _pauseApplied = false;
        // Keep the existing host and composition tree for ordinary source switches.
        if (!_hostAttached || !IsWallpaperProperlyAttached(_hostHwnd)) AttachWallpaperWithRetry(false);
        // The pre-load check ran while the host was still hidden, so it could not see a covering
        // fullscreen/maximized window. Re-judge now that the host is live before applying the state.
        EvaluateAutoPause(false);
        ApplyPauseState();
        if (_settingsWnd && _settingsWnd->IsOpen()) _settingsWnd->SyncFromController(true);
        return true;
    }

    void ToggleManualPause() override {
        if (_shutdownDone || !HasActiveWallpaper()) return;
        _manualPaused = !_manualPaused;
        if (!_manualPaused) EvaluateAutoPause(false);
        ApplyPauseState();
        if (_settingsWnd && _settingsWnd->IsOpen()) _settingsWnd->SyncStatusOnly();
    }

    void SetAutoStart(bool enabled) override {
        if (_shutdownDone) return;
        _settings.autoStart = enabled;
        SavePreferences();
        SyncAutoStartRegistry(enabled);
        if (_settingsWnd && _settingsWnd->IsOpen()) _settingsWnd->SyncFromController(false);
    }

    void SetVolumeLive(int volume, bool persist) override {
        if (_shutdownDone) return;
        _settings.volume = volume;
        _player.SetVolume(volume);
        if (persist) QueuePreferenceSave();
    }

    void ApplySettingsChanged(bool languageChanged) override {
        if (_shutdownDone) return;
        _taskbar.ApplyConfig(BuildTaskbarConfig(_settings));
        SyncTaskbarKeepAliveTimer();
        _player.SetMuted(_settings.mute);
        _player.SetVolume(_settings.volume);
        QueuePreferenceSave();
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

    void Shutdown(bool endingSession = false) {
        if (_shutdownDone) return;
        _shutdownDone = true;
        g_instance = nullptr;
        if (_importCancelFlag) {
            InterlockedExchange(reinterpret_cast<volatile LONG*>(_importCancelFlag.get()), TRUE);
        }
        if (_settingsWnd) _settingsWnd->PrepareForAppExit();
        // Revert Explorer changes before video teardown, which can be delayed by a codec.
        if (_hostAttached && _hostHwnd) ShowWindow(_hostHwnd, SW_HIDE);
        _taskbar.Shutdown(endingSession);
        RestoreSystemSlideshow();
        if (_hostAttached) RefreshDesktopAfterDetach();
        FlushPreferenceSave();

        // Workers have independent state and write only to staging files until commit.
        const ULONGLONG importDeadline = GetTickCount64() + (endingSession ? 100u : 500u);
        for (HANDLE h : _importThreads) {
            const ULONGLONG now = GetTickCount64();
            WaitForSingleObject(h, now < importDeadline ? static_cast<DWORD>(importDeadline - now) : 0u);
            CloseHandle(h);
        }
        _importThreads.clear();
        _pendingImportDests.clear();
        _activeImportSrc.clear();
        UnhookUnifiedWinEvents();
        if (_progmanHook) { UnhookWinEvent(_progmanHook); _progmanHook = nullptr; }
        if (_trayHwnd) {
            KillTimer(_trayHwnd, TIMER_WATCHDOG);
            KillTimer(_trayHwnd, TIMER_EVAL_DEBOUNCE);
            KillTimer(_trayHwnd, TIMER_IDLE_TRIM);
            _idleTrimActive = false;
            KillTimer(_trayHwnd, TIMER_RESUME_POLL);
            _resumePollActive = false;
            KillTimer(_trayHwnd, TIMER_TASKBAR_KEEPALIVE);
            KillTimer(_trayHwnd, TIMER_REATTACH_RETRY);
            if (_sessionRegistered) {
                WTSUnRegisterSessionNotification(_trayHwnd);
                _sessionRegistered = false;
            }
            if (_trayIconAdded) {
                Shell_NotifyIconW(NIM_DELETE, &_nid);
                _trayIconAdded = false;
            }
        }
        // Keep SettingsWindow alive until the outer message loop unwinds; its file picker can be modal.
        _player.Shutdown();
        if (_hostHwnd) {
            DestroyWindow(_hostHwnd);
            _hostHwnd = nullptr;
        }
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
    void QueuePreferenceSave() {
        _preferencesDirty = true;
        if (_trayHwnd && SetTimer(_trayHwnd, TIMER_SAVE_PREFERENCES, 250, nullptr)) return;
        SavePreferences();
    }

    void FlushPreferenceSave() {
        if (_preferencesDirty) SavePreferences();
    }

    void SavePreferences() {
        if (_trayHwnd) KillTimer(_trayHwnd, TIMER_SAVE_PREFERENCES);
        _preferencesDirty = false;
        // A pending source must not replace the last known wallpaper on disk.
        AppSettings snapshot = _settings;
        snapshot.activeWallpaper = _confirmedWallpaper;
        SaveSettings(snapshot);
    }

    void ShowWallpaperError() {
        _wallpaperError = true;
        if (_settingsWnd && _settingsWnd->IsOpen()) _settingsWnd->SyncStatusOnly();
    }

    bool PreparePlayer() {
        if ((!_hostHwnd || !IsWindow(_hostHwnd)) && !CreateHostWindow()) return false;
        return _player.Initialize(_hostHwnd, _settings.mute, _settings.volume);
    }

    void EnsureSessionNotification() {
        if (!_sessionRegistered) {
            _sessionRegistered = WTSRegisterSessionNotification(_trayHwnd, NOTIFY_FOR_THIS_SESSION) != FALSE;
        }
    }

    void StartBackgroundServices() {
        if (_backgroundStarted) return;
        _backgroundStarted = true;
        _taskbar.Initialize(_trayHwnd, WM_START_VISIBILITY, WM_TAP_ATTACHED, BuildTaskbarConfig(_settings));
        if (_sessionLocked || _systemSuspended) _taskbar.OnSessionLockChanged(true);
        SyncTaskbarKeepAliveTimer();

        const auto active = ResolvePortablePath(_settings.activeWallpaper);
        if (!HasActiveWallpaper() && !active.empty()) {
            std::error_code ec;
            if (fs::is_regular_file(active, ec)) {
                EvaluateAutoPause(false);
                _wallpaperLoaded = PreparePlayer() && _player.LoadFile(active.wstring(), IsEffectivelyPaused());
                if (_wallpaperLoaded) AttachWallpaperWithRetry(false);
            }
            if (!HasActiveWallpaper()) {
                _wallpaperError = true;
                AppendLog(L"Startup: saved wallpaper unavailable or could not be loaded.");
                _settingsWnd->ShowOrActivate();
            }
        }
        if (!HasActiveWallpaper() || !_hostAttached || IsEffectivelyPaused()) RestoreSystemSlideshow();
        SyncAutoStartRegistry(_settings.autoStart);
        CleanInterruptedImports();
        _lastAutoPauseMask = CurrentAutoPauseMask();
        ApplyPauseState();
        if (_settingsWnd->IsOpen()) _settingsWnd->SyncStatusOnly();
    }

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
        const bool interactive = !_sessionLocked && !_systemSuspended;
        const bool needAutoPause = interactive && HasActiveWallpaper() && !_manualPaused && !_pausedByBattery &&
                                   (_settings.pauseOnFullscreen || _settings.pauseOnMaximized);
        const bool needTbMax   = interactive && _taskbar.NeedsDynamicMaxHooks();
        const bool needTbStart = interactive && _taskbar.NeedsDynamicStartHooks();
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
        // Peek only alters taskbar appearance when a dynamic maximized/Start style is enabled.
        syncHook(_peekHook,     needTbMax || needTbStart,                  kEventSystemPeekStart, kEventSystemPeekEnd);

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
                _currentKeepAliveMs = SetTimer(_trayHwnd, TIMER_TASKBAR_KEEPALIVE, nextMs, nullptr) ? nextMs : 0;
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

    bool EnsureHostAttached(bool recreateDCompTarget) {
        bool recreated = false;
        if (!_hostHwnd || !IsWindow(_hostHwnd)) {
            if (!CreateHostWindow()) return false;
            recreated = true;
            _hostAttached = false;
        }

        _suppressSizeBind = true;
        _hostAttached = AttachWindowToDesktop(_hostHwnd);
        _suppressSizeBind = false;
        if (!_hostAttached) {
            return false;
        }

        if (_player.HasPresentedFrame()) SuspendSystemSlideshowIfActive();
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
        if (EnsureHostAttached(recreateDCompTarget)) {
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
        if (_trayHwnd && !_sessionLocked && !_systemSuspended) {
            _reattachTimerActive = SetTimer(_trayHwnd, TIMER_REATTACH_RETRY, 500, nullptr) != 0;
        }
    }

    void CheckSourceStatus() {
        if (!_player.IsSourceFailed() || !HasActiveWallpaper()) return;
        AppendLog(L"Media Engine could not open the selected wallpaper or it contains no video track.");
        if (_importCancelFlag && !_activeImportSrc.empty()) {
            const fs::path failedPath = ResolvePortablePath(_settings.activeWallpaper);
            std::error_code eqEc;
            if (!failedPath.empty() &&
                ((fs::equivalent(failedPath, _activeImportSrc, eqEc) && !eqEc) ||
                 _wcsicmp(failedPath.c_str(), _activeImportSrc.c_str()) == 0)) {
                InterlockedExchange(reinterpret_cast<volatile LONG*>(_importCancelFlag.get()), TRUE);
                _activeImportSrc.clear();
            }
        }
        if (!_lastPlayableWallpaper.empty() && _settings.activeWallpaper != _lastPlayableWallpaper) {
            const auto fallback = ResolvePortablePath(_lastPlayableWallpaper);
            _lastPlayableWallpaper.clear(); // do not loop if the previously playable source also fails
            if (ApplyWallpaper(fallback)) return;
        }
        _wallpaperLoaded = false;
        _confirmedWallpaper.clear();
        _settings.activeWallpaper.clear();
        SavePreferences();
        _player.Shutdown();
        _manualPaused = _autoPaused = _pausedByBattery = false;
        KillTimer(_trayHwnd, TIMER_REATTACH_RETRY);
        _reattachTimerActive = false;
        if (_progmanHook) { UnhookWinEvent(_progmanHook); _progmanHook = nullptr; }
        if (_hostHwnd) ShowWindow(_hostHwnd, SW_HIDE);
        _hostAttached = false;
        RestoreSystemSlideshow();
        RefreshDesktopAfterDetach();
        ApplyPauseState();
        ShowWallpaperError();
        if (_settingsWnd && _settingsWnd->IsOpen()) _settingsWnd->SyncFromController(true);
    }

    void OnWallpaperFirstFrame() {
        _player.OnFirstFrameReady();
        if (!HasActiveWallpaper() || !_player.HasPresentedFrame()) return;
        _lastPlayableWallpaper = _settings.activeWallpaper;
        if (_confirmedWallpaper != _lastPlayableWallpaper) {
            _confirmedWallpaper = _lastPlayableWallpaper;
            SavePreferences();
        }
        if (_hostAttached) SuspendSystemSlideshowIfActive();
        if (_settingsWnd && _settingsWnd->IsOpen()) _settingsWnd->SyncStatusOnly();
    }

    void UpdateTrayIconAndTip() {
        HICON desiredIcon = IsEffectivelyPaused() ? _iconPaused : _iconActive;

        // Hover text names the app and its current state, so the tray icon alone answers "is the
        // wallpaper actually running?" without opening anything.
        const char* statusKey = _wallpaperError ? "StatusFailed" :
            !HasActiveWallpaper() ? "StatusIdle" :
            IsEffectivelyPaused() ? "StatusPaused" :
            IsWallpaperLoading() ? "StatusLoading" : "StatusRunning";
        std::wstring desiredTip = Tr("AppName", _settings.language);
        desiredTip += L" · ";
        desiredTip += Tr(statusKey, _settings.language);

        if (_trayIconAdded && desiredIcon == _lastTrayIcon &&
            _settings.language == _lastTrayLang && desiredTip == _nid.szTip) {
            return;
        }
        wcsncpy_s(_nid.szTip, desiredTip.c_str(), _TRUNCATE);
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

    void ApplyPauseState(bool immediateTrim = false) {
        const bool paused = IsEffectivelyPaused();
        // Let pause/resume go straight to Media Engine before optional shell maintenance.
        _player.SetPaused(paused || !HasActiveWallpaper());
        if (!paused && HasActiveWallpaper() && !_reattachTimerActive &&
            (!_hostAttached || !IsWallpaperProperlyAttached(_hostHwnd))) {
            AttachWallpaperWithRetry(true);
        }
        // If startup began paused (and therefore left Windows slideshow enabled), suspend it as
        // soon as active playback resumes with a presented frame.
        if (!paused && HasActiveWallpaper() && _hostAttached && _player.HasPresentedFrame()) {
            SuspendSystemSlideshowIfActive();
        }
        if (paused && HasActiveWallpaper() && immediateTrim) {
            if (_idleTrimActive) {
                KillTimer(_trayHwnd, TIMER_IDLE_TRIM);
                _idleTrimActive = false;
            }
            _player.TrimGpuMemory();
        } else if (paused && HasActiveWallpaper() && !_pauseApplied) {
            _idleTrimActive = (SetTimer(_trayHwnd, TIMER_IDLE_TRIM, 5000, nullptr) != 0);
        } else if (!paused && _idleTrimActive) {
            KillTimer(_trayHwnd, TIMER_IDLE_TRIM);
            _idleTrimActive = false;
        }
        _pauseApplied = paused;

        // The shell notifies us of Explorer restarts; the fallback only checks active wallpaper or a missing tray icon.
        UpdateTrayIconAndTip();
        SyncHealthWatchdog();
        const bool needWindowPoll = _settings.pauseOnFullscreen || _settings.pauseOnMaximized;
        const bool wantResumePoll = HasActiveWallpaper() && _autoPaused && !_pausedByBattery && !_manualPaused &&
                                    !_sessionLocked && !_systemSuspended && needWindowPoll;
        if (wantResumePoll != _resumePollActive) {
            if (wantResumePoll) {
                _resumePollActive = (SetTimer(_trayHwnd, TIMER_RESUME_POLL, 3000, nullptr) != 0);
            } else {
                KillTimer(_trayHwnd, TIMER_RESUME_POLL);
                _resumePollActive = false;
            }
        }
        SyncAutoPauseHooks();
    }

    void SyncHealthWatchdog() {
        // Use notifications for regular Explorer/display transitions. Keep a slow
        // safety net only for active playback, absent tray icons or WTS registration.
        const UINT interval = (_systemSuspended || _sessionLocked) ? 0u :
            (!_trayIconAdded || !_sessionRegistered) ? 5000u :
            (HasActiveWallpaper() && !IsEffectivelyPaused()) ? 30000u : 0u;
        if (_watchdogInterval == interval) return;
        if (interval) _watchdogInterval = SetTimer(_trayHwnd, TIMER_WATCHDOG, interval, nullptr) ? interval : 0u;
        else {
            KillTimer(_trayHwnd, TIMER_WATCHDOG);
            _watchdogInterval = 0;
        }
    }

    void EnterQuietState() {
        KillTimer(_trayHwnd, TIMER_REATTACH_RETRY);
        _reattachTimerActive = false;
        _taskbar.OnSessionLockChanged(true);
        SyncTaskbarKeepAliveTimer();
        ApplyPauseState(true);
    }

    void LeaveQuietState() {
        EvaluateAutoPause(false);
        if (HasActiveWallpaper()) AttachWallpaperWithRetry(true);
        _taskbar.OnSessionLockChanged(false);
        SyncTaskbarKeepAliveTimer();
        ApplyPauseState();
        if (_settingsWnd && _settingsWnd->IsOpen()) _settingsWnd->SyncStatusOnly();
    }

    void ScheduleDebouncedEval() {
        if (_evalPending || !_trayHwnd || _sessionLocked || _systemSuspended) return;
        // Bound the wait from the first event, even when a window generates continuous location updates.
        _evalPending = SetTimer(_trayHwnd, TIMER_EVAL_DEBOUNCE, 140u, nullptr) != 0;
    }

    void EvaluateAutoPause(bool applyImmediately = true) {
        if (_sessionLocked || _systemSuspended) return;
        HWND settingsHwnd = _settingsWnd ? _settingsWnd->Handle() : nullptr;
        const bool byBattery = (_settings.pauseOnBattery && IsOnBatteryPower());
        // No shell enumeration during manual pause, or on unrelated events in taskbar-only mode.
        if (applyImmediately && (!HasActiveWallpaper() || _manualPaused)) return;
        const bool shouldPause = byBattery ||
            IsDesktopOccluded(_hostHwnd, settingsHwnd, _settings.pauseOnFullscreen, _settings.pauseOnMaximized);
        const bool batteryChanged = (byBattery != _pausedByBattery);
        _pausedByBattery = byBattery;
        if (shouldPause != _autoPaused || (shouldPause && batteryChanged)) {
            _autoPaused = shouldPause;
            if (applyImmediately) {
                ApplyPauseState();
                if (_settingsWnd && _settingsWnd->IsOpen()) _settingsWnd->SyncStatusOnly();
            }
        }
    }

    // Tray menu caption for the active wallpaper: file name only, ellipsized so a long name cannot
    // stretch the menu off screen. Menu labels have no ellipsis style of their own.
    std::wstring CurrentWallpaperMenuLabel() const {
        if (_settings.activeWallpaper.empty()) {
            return Tr("StatusIdle", _settings.language);
        }
        std::wstring name = fs::path(_settings.activeWallpaper).filename().wstring();
        if (name.empty()) name = _settings.activeWallpaper;
        constexpr size_t kMaxChars = 44;
        if (name.size() > kMaxChars) {
            name.resize(kMaxChars - 1);
            name += L'…';
        }
        // "&" would be parsed as a mnemonic prefix by the menu; double it.
        std::wstring escaped;
        escaped.reserve(name.size() + 4);
        for (wchar_t ch : name) {
            if (ch == L'&') escaped += L"&&";
            else escaped += ch;
        }
        return escaped;
    }

    void ShowTrayContextMenu() {
        const auto& lang = _settings.language;
        HMENU menu = CreatePopupMenu();
        if (!menu) return;
        AppendMenuW(menu, MF_STRING | MF_GRAYED, IDM_CURRENT_WALLPAPER, CurrentWallpaperMenuLabel().c_str());
        AppendMenuW(menu, MF_SEPARATOR, 0, nullptr);
        AppendMenuW(menu, MF_STRING, IDM_OPEN_SETTINGS, Tr("TrayOpenSettings", lang));
        SetMenuDefaultItem(menu, IDM_OPEN_SETTINGS, FALSE);
        AppendMenuW(menu, MF_SEPARATOR, 0, nullptr);
        AppendMenuW(menu, MF_STRING | (HasActiveWallpaper() ? MF_ENABLED : MF_GRAYED),
                    IDM_PAUSE, Tr(_manualPaused ? "TrayResume" : "TrayPause", lang));
        AppendMenuW(menu, MF_STRING, IDM_MUTE, Tr(_settings.mute ? "TrayUnmute" : "TrayMute", lang));

        if (HMENU tbMenu = CreatePopupMenu()) {
            const bool tbOn = _settings.taskbarEnabled;
            const int tbStyle = _settings.taskbarDesktopStyle;
            AppendMenuW(tbMenu, MF_STRING | (!tbOn ? MF_CHECKED : MF_UNCHECKED), IDM_TB_OFF, Tr("TrayTbOff", lang));
            AppendMenuW(tbMenu, MF_SEPARATOR, 0, nullptr);
            AppendMenuW(tbMenu, MF_STRING | (tbOn && tbStyle == 1 ? MF_CHECKED : MF_UNCHECKED), IDM_TB_CLEAR, Tr("TbStyleClear", lang));
            AppendMenuW(tbMenu, MF_STRING | (tbOn && tbStyle == 2 ? MF_CHECKED : MF_UNCHECKED), IDM_TB_BLUR, Tr("TbStyleBlur", lang));
            AppendMenuW(tbMenu, MF_STRING | (tbOn && tbStyle == 3 ? MF_CHECKED : MF_UNCHECKED), IDM_TB_ACRYLIC, Tr("TbStyleAcrylic", lang));
            if (!AppendMenuW(menu, MF_POPUP, reinterpret_cast<UINT_PTR>(tbMenu), Tr("TrayTaskbarMenu", lang))) {
                DestroyMenu(tbMenu);
            }
        }

        AppendMenuW(menu, MF_STRING | (_settings.autoStart ? MF_CHECKED : MF_UNCHECKED), IDM_AUTOSTART, Tr("OptAutoStart", lang));
        AppendMenuW(menu, MF_STRING, IDM_OPEN_FOLDER, Tr("TrayOpenFolder", lang));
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
        if (!g_instance || g_instance->_sessionLocked || g_instance->_systemSuspended) return;

        constexpr DWORD kEventSystemPeekStart = 0x0021;
        constexpr DWORD kEventSystemPeekEnd   = 0x0022;
        const bool isSystemGlobalEvt = (event == EVENT_SYSTEM_FOREGROUND ||
                                        event == kEventSystemPeekStart ||
                                        event == kEventSystemPeekEnd);
        if (!isSystemGlobalEvt && (idObject != OBJID_WINDOW || idChild != CHILDID_SELF || !hwnd)) {
            return;
        }
        // Drop child-control object events immediately; only top-level windows affect taskbar or occlusion.
        if (!isSystemGlobalEvt && event != EVENT_OBJECT_DESTROY &&
            (GetWindowLongPtrW(hwnd, GWL_STYLE) & WS_CHILD) != 0) {
            return;
        }

        // Dispatch to TaskbarManager only when taskbar styling is enabled
        if (g_instance->_settings.taskbarEnabled) {
            g_instance->_taskbar.HandleWinEvent(event, hwnd, idObject, idChild);
        }

        // Dispatch to AutoPause evaluator only when active and event is window-level
        if (!g_instance->_autoPauseHooksActive || g_instance->_evalPending) return;
        if (idObject != OBJID_WINDOW || idChild != CHILDID_SELF) return;

        if (event == EVENT_SYSTEM_FOREGROUND ||
            event == EVENT_SYSTEM_MINIMIZESTART ||
            event == EVENT_SYSTEM_MINIMIZEEND ||
            event == EVENT_SYSTEM_MOVESIZEEND) {
            g_instance->ScheduleDebouncedEval();
        } else if (event == EVENT_OBJECT_LOCATIONCHANGE && hwnd) {
            const bool isMax = g_instance->_settings.pauseOnMaximized && IsZoomed(hwnd) != FALSE;
            if (isMax) {
                g_instance->ScheduleDebouncedEval();
            } else if (hwnd == GetForegroundWindow()) {
                if (g_instance->_autoPaused) {
                    g_instance->ScheduleDebouncedEval();
                } else {
                    RECT rc{};
                    if (GetWindowRect(hwnd, &rc) && (rc.right - rc.left) >= 400 && (rc.bottom - rc.top) >= 300) {
                        g_instance->ScheduleDebouncedEval();
                    }
                }
            }
        }
    }

    static void CALLBACK ProgmanReorderHookProc(HWINEVENTHOOK, DWORD, HWND hwnd, LONG, LONG, DWORD, DWORD) {
        if (!g_instance || g_instance->_sessionLocked || g_instance->_systemSuspended || !g_instance->HasActiveWallpaper()) return;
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
                g_instance->CheckSourceStatus();
                return 0;
            case WM_MF_BIND_SURFACE:
                if (wParam == 0) {
                    g_instance->OnWallpaperFirstFrame();
                } else {
                    g_instance->_player.BindDirectCompositionSurface(true);
                }
                return 0;
            case WM_MF_ENDED:
                g_instance->_player.OnPlaybackEnded();
                return 0;
            case WM_MF_LOOP_MARKER:
                g_instance->_player.OnLoopMarker();
                return 0;
            case WM_MF_SEEKED:
                g_instance->_player.OnSeekCompleted();
                return 0;
            case WM_MF_CROP_READY:
                g_instance->_player.OnCropReady(static_cast<uint32_t>(wParam));
                return 0;
            case WM_MF_ERROR:
                g_instance->_player.OnPlaybackError();
                g_instance->CheckSourceStatus();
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
            g_instance->_taskbar.OnTaskbarCreated();
            g_instance->SyncTaskbarKeepAliveTimer();
            g_instance->SyncHealthWatchdog();
            if (g_instance->HasActiveWallpaper() && !g_instance->_sessionLocked && !g_instance->_systemSuspended) {
                g_instance->AttachWallpaperWithRetry(true);
            }
            return 0;
        }
        if (!g_instance) return DefWindowProcW(hwnd, msg, wParam, lParam);

        switch (msg) {
        case WM_START_BACKGROUND:
            g_instance->StartBackgroundServices();
            return 0;
        case WM_QUERYENDSESSION:
            return TRUE;
        case WM_ENDSESSION:
            if (wParam) {
                g_instance->Shutdown(true);
                PostQuitMessage(0);
            }
            return 0;
        case WM_CLOSE:
            g_instance->Shutdown();
            PostQuitMessage(0);
            return 0;
        case WM_TRAYICON:
            if (lParam == WM_RBUTTONUP) {
                g_instance->ShowTrayContextMenu();
            } else if (lParam == WM_LBUTTONUP || lParam == WM_LBUTTONDBLCLK) {
                // Left click is the only pointer action the icon offers; open settings with it.
                g_instance->_settingsWnd->ShowOrActivate();
            }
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
                if (!g_instance->_activeImportSrc.empty() &&
                    _wcsicmp(g_instance->_activeImportSrc.c_str(), payload->src.c_str()) == 0) {
                    g_instance->_activeImportSrc.clear();
                }
            }
            g_instance->TrackImportThread(nullptr); // Reap finished background import thread handles promptly
            std::error_code ec;
            if (payload && payload->succeeded && fs::exists(payload->dest, ec) && !ec) {
                const fs::path curResolved = ResolvePortablePath(g_instance->_settings.activeWallpaper);
                std::error_code eqEc;
                const bool sameFile = !curResolved.empty() && fs::equivalent(curResolved, payload->src, eqEc) && !eqEc;
                const bool samePath = !curResolved.empty() && (_wcsicmp(curResolved.c_str(), payload->src.c_str()) == 0);
                if (g_instance->HasActiveWallpaper() && (sameFile || samePath)) {
                    const bool knownPlayable = g_instance->_lastPlayableWallpaper == g_instance->_settings.activeWallpaper;
                    g_instance->_settings.activeWallpaper = ToPortablePath(payload->dest);
                    if (knownPlayable) {
                        g_instance->_lastPlayableWallpaper = g_instance->_confirmedWallpaper = g_instance->_settings.activeWallpaper;
                        g_instance->SavePreferences();
                    }
                    g_instance->_player.UpdateCurrentPath(payload->dest.wstring());
                }
                if (g_instance->_settingsWnd && g_instance->_settingsWnd->IsOpen()) {
                    g_instance->_settingsWnd->SyncFromController(true);
                }
            }
            return 0;
        }
        case WM_SETTINGCHANGE:
            if (wParam == SPI_SETDESKWALLPAPER) {
                if (g_instance->_hostAttached && g_instance->_player.HasPresentedFrame()) SuspendSystemSlideshowIfActive();
                if (!g_instance->IsEffectivelyPaused() && IsWindowVisible(g_instance->_hostHwnd)) {
                    if (EnsureDesktopZOrder(g_instance->_hostHwnd)) g_instance->_player.CommitSurface();
                }
            }
            g_instance->_taskbar.OnSettingChange(static_cast<UINT>(wParam), lParam);
            return 0;
        case WM_DISPLAYCHANGE:
            if (!g_instance->_sessionLocked && !g_instance->_systemSuspended) {
                if (g_instance->HasActiveWallpaper()) {
                    g_instance->AttachWallpaperWithRetry(true);
                }
                g_instance->_taskbar.OnDisplayChange();
                g_instance->SyncTaskbarKeepAliveTimer();
            }
            return 0;
        case WM_TIMER:
            if (wParam == TIMER_SAVE_PREFERENCES) {
                g_instance->FlushPreferenceSave();
            } else if (wParam == TIMER_EVAL_DEBOUNCE) {
                KillTimer(hwnd, TIMER_EVAL_DEBOUNCE);
                g_instance->_evalPending = false;
                g_instance->EvaluateAutoPause();
            } else if (wParam == TIMER_RESUME_POLL) {
                g_instance->EvaluateAutoPause();
            } else if (wParam == TIMER_IDLE_TRIM) {
                KillTimer(hwnd, TIMER_IDLE_TRIM);
                g_instance->_idleTrimActive = false;
                if (g_instance->IsEffectivelyPaused()) g_instance->_player.TrimGpuMemory();
            } else if (wParam == TIMER_TASKBAR_KEEPALIVE) {
                g_instance->_taskbar.TickKeepAlive();
                g_instance->SyncTaskbarKeepAliveTimer();
            } else if (wParam == TIMER_REATTACH_RETRY) {
                if (!g_instance->HasActiveWallpaper() ||
                    g_instance->EnsureHostAttached(g_instance->_pendingRecreateDComp)) {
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
                g_instance->EnsureSessionNotification();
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
                g_instance->SyncHealthWatchdog();
            }
            return 0;
        case WM_POWERBROADCAST:
            if (wParam == PBT_APMPOWERSTATUSCHANGE) {
                if (g_instance->_settings.pauseOnBattery &&
                    IsOnBatteryPower() != g_instance->_pausedByBattery) {
                    g_instance->EvaluateAutoPause();
                }
            } else if (wParam == PBT_APMSUSPEND) {
                g_instance->_systemSuspended = true;
                g_instance->EnterQuietState();
            } else if (wParam == PBT_APMRESUMEAUTOMATIC || wParam == PBT_APMRESUMESUSPEND) {
                // Windows can broadcast both resume messages for the same transition.
                if (g_instance->_systemSuspended) {
                    g_instance->_systemSuspended = false;
                    if (!g_instance->_sessionLocked) g_instance->LeaveQuietState();
                }
            }
            return TRUE;
        case WM_WTSSESSION_CHANGE:
            if (wParam == WTS_SESSION_LOCK || wParam == WTS_REMOTE_DISCONNECT) {
                if (!g_instance->_sessionLocked) {
                    g_instance->_sessionLocked = true;
                    g_instance->EnterQuietState();
                }
            } else if (wParam == WTS_SESSION_UNLOCK || wParam == WTS_REMOTE_CONNECT) {
                if (g_instance->_sessionLocked) {
                    g_instance->_sessionLocked = false;
                    if (!g_instance->_systemSuspended) g_instance->LeaveQuietState();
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
            case IDM_OPEN_FOLDER:
                ShellExecuteW(g_instance->_trayHwnd, L"open", GetWallpapersDir().c_str(),
                              nullptr, nullptr, SW_SHOWNORMAL);
                break;
            case IDM_EXIT:
                g_instance->Shutdown();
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
    UINT _watchdogInterval = 0;

    AppSettings _settings;
    MediaFoundationPlayer _player;
    TaskbarManager _taskbar;
    std::unique_ptr<SettingsWindow> _settingsWnd;
    std::shared_ptr<BOOL> _importCancelFlag;
    fs::path _activeImportSrc;
    std::vector<HANDLE> _importThreads;
    std::vector<std::pair<std::wstring, uint32_t>> _pendingImportDests;
    HICON _lastTrayIcon = nullptr;
    std::wstring _lastTrayLang;
    std::wstring _lastPlayableWallpaper;
    std::wstring _confirmedWallpaper;
    bool _hostAttached = false;
    bool _suppressSizeBind = false;
    bool _pendingRecreateDComp = false;
    bool _reattachTimerActive = false;
    bool _manualPaused = false;
    bool _autoPaused = false;
    bool _pausedByBattery = false;
    bool _sessionLocked = false;
    bool _systemSuspended = false;
    bool _backgroundStarted = false;
    bool _sessionRegistered = false;
    bool _wallpaperLoaded = false;
    bool _wallpaperError = false;
    bool _preferencesDirty = false;
    bool _pauseApplied = false;
    bool _idleTrimActive = false;
    bool _evalPending = false;
    bool _resumePollActive = false;
    bool _autoPauseHooksActive = false;
    bool _trayIconAdded = false;
    bool _shutdownDone = false;
    uint8_t _lastAutoPauseMask = 0;
    uint8_t _reattachRetries = 0;
};

} // namespace leapaper

int WINAPI wWinMain(HINSTANCE hInst, HINSTANCE, PWSTR, int) {
    // Dispatch isolated short-lived helper modes before acquiring the single-instance mutex so
    // GetOpenFileNameW Shell extensions and mfreadwrite border probes never bloat the main process.
    int argc = 0;
    if (LPWSTR* argv = CommandLineToArgvW(GetCommandLineW(), &argc)) {
        if (argc >= 3 && wcscmp(argv[1], L"--probe-crop") == 0) {
            std::wstring path(argv[2]);
            LocalFree(argv);
            return leapaper::RunBorderCropProbeSubprocess(path);
        }
        if (argc >= 4 && wcscmp(argv[1], L"--pick-video") == 0) {
            HWND ownerHwnd = reinterpret_cast<HWND>(static_cast<uintptr_t>(wcstoull(argv[2], nullptr, 16)));
            std::wstring lang(argv[3]);
            LocalFree(argv);
            return leapaper::RunVideoFilePickerSubprocess(ownerHwnd, lang);
        }
        LocalFree(argv);
    }

    HANDLE hMutex = CreateMutexW(nullptr, TRUE, L"Local\\Leapaper.Native.SingleInstance");
    const DWORD mutexErr = GetLastError();
    if (mutexErr == ERROR_ALREADY_EXISTS || (!hMutex && mutexErr == ERROR_ACCESS_DENIED)) {
        if (HWND existing = FindWindowW(L"LeapaperTrayOwnerClass", L"LeapaperTray")) {
            PostMessageW(existing, leapaper::WM_WAKE_SETTINGS, 0, 0);
        }
        if (hMutex) CloseHandle(hMutex);
        return 0;
    }

    if (!hMutex) return 1;
    const HRESULT coHr = CoInitializeEx(nullptr, COINIT_APARTMENTTHREADED);
    if (FAILED(coHr)) {
        CloseHandle(hMutex);
        return 1;
    }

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

    CoUninitialize();
    CloseHandle(hMutex);
    return 0;
}
