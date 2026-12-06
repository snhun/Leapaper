#include "app_controller.h"
#include "desktop_host.h"
#include "localization.h"
#include "mf_player.h"
#include "resource.h"
#include "settings_store.h"
#include "settings_window.h"
#include "srw_lock.h"
#include "taskbar_manager.h"
#include "video_optimizer.h"
#include "win_utils.h"
#include <windows.h>
#include <objbase.h>
#include <shellapi.h>
#include <wtsapi32.h>
#include <process.h>
#include <algorithm>
#include <array>
#include <atomic>
#include <cstdint>
#include <cstring>
#include <cwchar>
#include <limits>
#include <memory>
#include <string_view>
#include <utility>

namespace fs = std::filesystem;

namespace leapaper {

static constexpr UINT WM_TRAYICON = WM_APP + 1;
static constexpr UINT WM_WAKE_SETTINGS = WM_APP + 2;
static constexpr UINT WM_START_VISIBILITY = WM_APP + 3;
static constexpr UINT WM_TAP_ATTACHED = WM_APP + 4;
static constexpr UINT WM_START_BACKGROUND = WM_APP + 5;
static constexpr UINT WM_HOST_LOST = WM_APP + 6;
static constexpr UINT WM_IMPORT_COPY_DONE = WM_APP + 40;
static constexpr UINT WM_LIBRARY_OPTIMIZE_UPDATE = WM_APP + 41;
static constexpr UINT_PTR TIMER_WATCHDOG = 1;
static constexpr UINT_PTR TIMER_EVAL_DEBOUNCE = 2;
static constexpr UINT_PTR TIMER_IDLE_TRIM = 3;
static constexpr UINT_PTR TIMER_RESUME_POLL = 4;
static constexpr UINT_PTR TIMER_TASKBAR_KEEPALIVE = 5;
static constexpr UINT_PTR TIMER_REATTACH_RETRY = 6;
static constexpr UINT_PTR TIMER_SAVE_PREFERENCES = 7;
static constexpr UINT_PTR TIMER_IMPORT_COMPLETION = 8;
static constexpr UINT_PTR TIMER_LIBRARY_OPTIMIZE = 9;

// A copy that has not moved a byte for this long is treated as stuck (dead share, offline drive).
static constexpr ULONGLONG kImportStallTimeoutMs = 120000ull;

enum TrayMenuId : UINT {
    IDM_OPEN_SETTINGS = 2001,
    IDM_PAUSE,
    IDM_MUTE,
    IDM_TB_OFF,
    IDM_TB_DEFAULT,
    IDM_TB_CLEAR,
    IDM_TB_ACRYLIC,
    IDM_TB_BLUR,
    IDM_AUTOSTART,
    IDM_EXIT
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

namespace {

bool ParsePickerOwner(std::wstring_view text, HWND& hwnd) noexcept {
    // Only accept the unprefixed, unsigned hexadecimal form emitted by OnChooseVideo.
    uintptr_t value = 0;
    for (wchar_t ch : text) {
        unsigned digit;
        if (ch >= L'0' && ch <= L'9') digit = static_cast<unsigned>(ch - L'0');
        else if (ch >= L'a' && ch <= L'f') digit = static_cast<unsigned>(ch - L'a') + 10;
        else if (ch >= L'A' && ch <= L'F') digit = static_cast<unsigned>(ch - L'A') + 10;
        else return false;
        if (value > ((std::numeric_limits<uintptr_t>::max)() - digit) / 16) return false;
        value = value * 16 + digit;
    }
    if (value == 0) return false;
    hwnd = reinterpret_cast<HWND>(value);
    return true;
}

struct ImportJob {
    fs::path source;
    fs::path destination;  // the worker may switch it to a free .mp4 name when it re-encodes
    VideoTarget target;    // display size captured on the UI thread when the import started
    // Detach the notification before destroying the tray HWND, even for abandoned workers.
    SrwLock notifyLock;
    HWND notify = nullptr;
    std::atomic<bool> cancelled{false};
    std::atomic<bool> finished{false};
    // CopyFileExW only reports progress while data actually moves, so a dead share can block it for
    // ever without a single callback. This stamp is what lets the 1 Hz fallback notice a stuck job.
    std::atomic<ULONGLONG> lastProgressTick{GetTickCount64()};
    bool succeeded = false;   // Published by finished (release/acquire), as is everything below.
    bool transcoded = false;  // destination is a smaller rendition, not a byte copy of source
};

// GUID_CONSOLE_DISPLAY_STATE ({6FE69556-704A-47A0-8F24-C28D936FDA47}): pauses video & trims VRAM
// when the monitor powers off without a session lock or full system suspend.
constexpr GUID kGuidConsoleDisplayState = {
    0x6fe69556, 0x704a, 0x47a0, { 0x8f, 0x24, 0xc2, 0x8d, 0x93, 0x6f, 0xda, 0x47 }
};

// Staging names follow the pattern CleanInterruptedImports() removes after a crash.
// Use a monotonic sequence rather than thread ID so back-to-back calls on the same worker
// (e.g. optimize fallback copy or library optimization loop) always get a fresh filename.
fs::path StagingPathIn(const fs::path& dir) {
    static std::atomic<uint32_t> s_seq{ 0 };
    const uint32_t seq = s_seq.fetch_add(1, std::memory_order_relaxed) + 1u;
    return dir / (L".leapaper-import-" + std::to_wstring(GetCurrentProcessId()) + L"-" +
                  std::to_wstring(seq) + L".tmp");
}

// First "<stem><ext>", "<stem>_2<ext>", ... that does not exist yet; empty when none can be chosen.
fs::path ChooseFreeLibraryName(const fs::path& dir, const std::wstring& stem, const std::wstring& ext) {
    fs::path candidate = dir / (stem + ext);
    for (int i = 2; ; ++i) {
        std::error_code ec;
        const bool exists = fs::exists(fs::path(NativePath(candidate)), ec);
        if (!exists && !ec) return candidate;
        if (ec || i > 999) return {};
        candidate = dir / (stem + L"_" + std::to_wstring(i) + ext);
    }
}

// Atomically moves a staged file into a free name in `dir`, retrying with a fresh name if a
// concurrent import or library optimization claimed the candidate between choosing and moving.
bool MoveToFreeLibraryName(const std::wstring& nativeSrc, const fs::path& dir, const std::wstring& stem,
                           const std::wstring& ext, fs::path& outDest, const fs::path& preferred = {}) {
    fs::path candidate = preferred.empty() ? ChooseFreeLibraryName(dir, stem, ext) : preferred;
    for (int attempt = 0; attempt < 16 && !candidate.empty(); ++attempt) {
        if (MoveFileExW(nativeSrc.c_str(), NativePath(candidate).c_str(), 0)) {
            outDest = std::move(candidate);
            return true;
        }
        const DWORD err = GetLastError();
        if (err != ERROR_ALREADY_EXISTS && err != ERROR_FILE_EXISTS) return false;
        candidate = ChooseFreeLibraryName(dir, stem, ext);
    }
    return false;
}

bool HasMp4Extension(const fs::path& p) {
    return _wcsicmp(p.extension().c_str(), L".mp4") == 0;
}

bool SamePath(const fs::path& a, const fs::path& b) {
    return !a.empty() && !b.empty() && _wcsicmp(a.lexically_normal().c_str(), b.lexically_normal().c_str()) == 0;
}

DWORD CALLBACK CheckImportCancellation(LARGE_INTEGER, LARGE_INTEGER, LARGE_INTEGER, LARGE_INTEGER,
                                        DWORD, DWORD, HANDLE, HANDLE, LPVOID context) {
    auto* job = static_cast<ImportJob*>(context);
    job->lastProgressTick.store(GetTickCount64(), std::memory_order_relaxed);
    return job->cancelled.load() ? PROGRESS_CANCEL : PROGRESS_CONTINUE;
}

unsigned __stdcall CopyWallpaper(void* param) {
    const std::unique_ptr<std::shared_ptr<ImportJob>> owner(static_cast<std::shared_ptr<ImportJob>*>(param));
    auto& job = **owner;
    try {
        if (!job.cancelled.load()) {
            const fs::path staging = StagingPathIn(job.destination.parent_path());
            const auto nativeSource = NativePath(job.source);
            const auto nativeStaging = NativePath(staging);
            // A video larger than the desktop or faster than kWallpaperMaxFps is stored as a smaller
            // rendition: playback memory scales with decoded pixels x frame rate. Anything the helper
            // cannot or need not re-encode falls through to the plain copy below.
            bool handled = false;
            const OptimizeOutcome outcome =
                OptimizeVideoViaHelper(job.source, staging, job.target, job.cancelled, &job.lastProgressTick);
            if (outcome == OptimizeOutcome::Cancelled) {
                handled = true;
            } else if (outcome == OptimizeOutcome::Written) {
                const fs::path dir = job.destination.parent_path();
                const std::wstring stem = job.destination.stem().wstring();
                const fs::path preferred = HasMp4Extension(job.destination) ? job.destination : fs::path{};
                fs::path movedDest;
                if (!job.cancelled.load() &&
                    MoveToFreeLibraryName(nativeStaging, dir, stem, L".mp4", movedDest, preferred)) {
                    job.destination = std::move(movedDest);
                    job.transcoded = true;
                    job.succeeded = true;
                    handled = true;
                } else {
                    DeleteFileW(nativeStaging.c_str());
                    handled = job.cancelled.load();
                }
            } else if (outcome == OptimizeOutcome::Unsupported || outcome == OptimizeOutcome::Failed) {
                AppendLog(L"Wallpaper import: the video was kept as is (not re-encodable here).");
            }
            if (!handled && !job.cancelled.load()) {
                // Use a fresh staging name for the fallback copy so a slow-exiting optimizer child
                // still closing its handle to `staging` cannot trigger ERROR_FILE_EXISTS.
                const fs::path copyStaging = StagingPathIn(job.destination.parent_path());
                const auto nativeCopyStaging = NativePath(copyStaging);
                job.lastProgressTick.store(GetTickCount64(), std::memory_order_relaxed);
                const BOOL copied = CopyFileExW(nativeSource.c_str(), nativeCopyStaging.c_str(), CheckImportCancellation,
                                               &job, nullptr, COPY_FILE_FAIL_IF_EXISTS);
                const DWORD copyError = copied ? ERROR_SUCCESS : GetLastError();
                fs::path movedDest;
                // Never overwrite a destination claimed since the UI chose its name; pick a fresh
                // free library name on collision instead of discarding the finished copy.
                job.succeeded = copied && !job.cancelled.load() &&
                                MoveToFreeLibraryName(nativeCopyStaging, job.destination.parent_path(),
                                                      job.destination.stem().wstring(),
                                                      job.destination.extension().wstring(),
                                                      movedDest, job.destination);
                if (job.succeeded) {
                    job.destination = std::move(movedDest);
                } else if (copyError != ERROR_FILE_EXISTS && copyError != ERROR_ALREADY_EXISTS) {
                    DeleteFileW(nativeCopyStaging.c_str());
                }
            }
        }
    } catch (...) {
        // No exception may unwind across the CRT thread entry point.
    }
    job.finished.store(true, std::memory_order_release);
    SrwLockGuard lock(job.notifyLock);
    if (job.notify) PostMessageW(job.notify, WM_IMPORT_COPY_DONE, 0, 0);
    return 0;
}

void DetachImportNotification(ImportJob& job) {
    SrwLockGuard lock(job.notifyLock);
    job.notify = nullptr;
}

// "Optimize library": re-encodes the oversized videos already in data/wallpapers. The originals are
// moved to data/wallpapers/originals/ (the library copy may be the only one the user has), and the
// smaller rendition takes over the library name. Media Foundation opens files with delete sharing,
// so this works while the file is the playing wallpaper (verified); the UI thread then reloads it.
struct LibraryOptimizeJob {
    struct Replaced {
        fs::path oldPath;   // library entry that was re-encoded (no longer exists under this name
        fs::path newPath;   //   unless newPath == oldPath)
        fs::path original;  // where the untouched original now lives
    };
    std::vector<fs::path> files;
    VideoTarget target;
    SrwLock notifyLock;
    HWND notify = nullptr;
    std::atomic<bool> cancelled{false};
    std::atomic<bool> finished{false};
    SrwLock lock;                    // guards replaced
    std::vector<Replaced> replaced;  // drained by the UI thread
    int optimized = 0, alreadyFit = 0, unsupported = 0, failed = 0;  // published by finished
};

void DetachLibraryNotification(LibraryOptimizeJob& job) {
    SrwLockGuard lock(job.notifyLock);
    job.notify = nullptr;
}

void NotifyLibraryOptimizeUi(LibraryOptimizeJob& job) {
    SrwLockGuard lock(job.notifyLock);
    if (job.notify) PostMessageW(job.notify, WM_LIBRARY_OPTIMIZE_UPDATE, 0, 0);
}

unsigned __stdcall OptimizeLibraryWorker(void* param) {
    const std::unique_ptr<std::shared_ptr<LibraryOptimizeJob>> owner(static_cast<std::shared_ptr<LibraryOptimizeJob>*>(param));
    auto& job = **owner;
    try {
        const fs::path dir = GetWallpapersDir();
        const fs::path originals = dir / L"originals";
        for (const fs::path& file : job.files) {
            if (job.cancelled.load()) break;
            const fs::path staging = StagingPathIn(dir);
            const auto nativeStaging = NativePath(staging);
            const OptimizeOutcome outcome = OptimizeVideoViaHelper(file, staging, job.target, job.cancelled, nullptr);
            if (outcome == OptimizeOutcome::Cancelled) break;
            if (outcome != OptimizeOutcome::Written) {
                if (outcome == OptimizeOutcome::NotNeeded) ++job.alreadyFit;
                else if (outcome == OptimizeOutcome::Unsupported) ++job.unsupported;
                else ++job.failed;
                continue;
            }
            if (job.cancelled.load()) {
                DeleteFileW(nativeStaging.c_str());
                break;
            }
            std::error_code ec;
            fs::create_directories(fs::path(NativePath(originals)), ec);
            fs::path keep;
            if (!MoveToFreeLibraryName(NativePath(file), originals, file.stem().wstring(),
                                       file.extension().wstring(), keep)) {
                DeleteFileW(nativeStaging.c_str());
                ++job.failed;
                continue;
            }
            fs::path target;
            const fs::path preferred = HasMp4Extension(file) ? file : fs::path{};
            if (!MoveToFreeLibraryName(nativeStaging, dir, file.stem().wstring(), L".mp4", target, preferred)) {
                MoveFileExW(NativePath(keep).c_str(), NativePath(file).c_str(), 0);  // put the original back
                DeleteFileW(nativeStaging.c_str());
                ++job.failed;
                continue;
            }
            ++job.optimized;
            {
                SrwLockGuard lock(job.lock);
                job.replaced.push_back({ file, target, keep });
            }
            NotifyLibraryOptimizeUi(job);
        }
    } catch (...) {
        // No exception may unwind across the CRT thread entry point.
    }
    job.finished.store(true, std::memory_order_release);
    NotifyLibraryOptimizeUi(job);
    return 0;
}

} // namespace

class LeapaperApp final : public IAppController {
public:
    explicit LeapaperApp(HINSTANCE hInst) : _hInst(hInst) {}
    ~LeapaperApp() override { Shutdown(); }

    bool Initialize() {
        // Request early WM_ENDSESSION notification before explorer.exe exits on shutdown/restart
        SetProcessShutdownParameters(0x3FF, SHUTDOWN_NORETRY);
        _canPersistSettings = LoadSettings(_settings);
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

        _trayHwnd = CreateWindowExW(0, L"LeapaperTrayOwnerClass", L"LeapaperTray", 0, 0, 0, 0, 0, nullptr, nullptr, _hInst, nullptr);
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
        _displayPowerNotify = RegisterPowerSettingNotification(
            _trayHwnd, &kGuidConsoleDisplayState, DEVICE_NOTIFY_WINDOW_HANDLE);

        _nid.cbSize = sizeof(_nid);
        _nid.hWnd = _trayHwnd;
        _nid.uID = 1;
        _nid.uFlags = NIF_MESSAGE | NIF_ICON | NIF_TIP;
        _nid.uCallbackMessage = WM_TRAYICON;
        UpdateTrayIconAndTip();

        _settingsWnd = std::make_unique<SettingsWindow>(_hInst, this);

        if (_settings.activeWallpaper.empty()) _settingsWnd->ShowOrActivate();
        // Publish the tray/settings window before setup. No MF/D3D allocation on taskbar-only runs.
        if (!PostMessageW(_trayHwnd, WM_START_BACKGROUND, 0, 0)) StartBackgroundServices();
        return true;
    }

    AppSettings& Settings() override { return _settings; }
    void ImportWallpaper(const fs::path& source) override {
        const fs::path local = GetWallpapersDir() / source.filename();
        std::error_code ec;
        if (fs::equivalent(fs::path(NativePath(source)), fs::path(NativePath(local)), ec)) {
            ApplyWallpaper(local);
        } else if (ApplyWallpaper(source)) {
            // Only the newest accepted selection can update the active path.
            _queuedImportSource = source;
            StartQueuedImport();
        }
    }
    bool IsQuietState() const { return _sessionLocked || _systemSuspended || _displayOff; }
    bool IsEffectivelyPaused() const override { return _manualPaused || _autoPaused || IsQuietState(); }
    bool HasActiveWallpaper() const override { return _wallpaperLoaded; }
    bool IsWallpaperLoading() const override {
        return _wallpaperLoaded && (!_hostAttached || !_player.HasPresentedFrame());
    }
    bool HasWallpaperError() const override { return _wallpaperError || _attachTimedOut; }

    bool ApplyWallpaper(const fs::path& fullPath) override {
        _fallbackWallpaper.clear();
        return ApplyWallpaperInternal(fullPath, true);
    }

    void OptimizeLibrary() override {
        if (_shutdownDone || _libraryJob || !_trayHwnd) return;
        auto files = ListLocalWallpapers();
        if (files.empty()) return;
        CleanInterruptedImportsOnce();  // before this job creates staging files of its own
        auto job = std::make_shared<LibraryOptimizeJob>();
        job->files = std::move(files);
        job->target = CurrentWallpaperTarget();
        job->notify = _trayHwnd;
        if (!SetTimer(_trayHwnd, TIMER_LIBRARY_OPTIMIZE, 1000, nullptr)) {
            AppendLog(L"Library optimization: unable to schedule progress checks.");
            return;
        }
        auto workerArg = std::make_unique<std::shared_ptr<LibraryOptimizeJob>>(job);
        auto* rawArg = workerArg.release();  // Ownership transfers as soon as the thread starts.
        _libraryThread = reinterpret_cast<HANDLE>(_beginthreadex(nullptr, 0, OptimizeLibraryWorker, rawArg, 0, nullptr));
        if (!_libraryThread) {
            delete rawArg;
            KillTimer(_trayHwnd, TIMER_LIBRARY_OPTIMIZE);
            AppendLog(L"Library optimization: unable to start the worker.");
            return;
        }
        SetThreadPriority(_libraryThread, THREAD_PRIORITY_BELOW_NORMAL);
        _libraryJob = std::move(job);
        SyncSettingsAll(false);
    }

    bool IsOptimizingLibrary() const override { return _libraryJob != nullptr; }

private:
    bool ApplyWallpaperInternal(fs::path fullPath, bool allowFallback,
                                bool preserveManualPause = false, bool cancelImport = true) {
        std::error_code ec;
        if (_shutdownDone) return false;
        if (!fs::is_regular_file(fs::path(NativePath(fullPath)), ec) || !PreparePlayer()) {
            // Only latch the persistent error state when no wallpaper is currently playing;
            // clicking a deleted library entry while another clip is active should refresh the
            // library rather than leaving the status stuck on "Failed" permanently.
            if (!HasActiveWallpaper()) {
                ShowWallpaperError();
            } else {
                SyncSettingsAll(true);
            }
            AppendLog(L"ApplyWallpaper: media file unavailable or player initialization failed.");
            return false;
        }
        _wallpaperError = false;
        const bool prevManualPaused = _manualPaused;
        const std::wstring targetPortable = ToPortablePath(fullPath);
        if (!preserveManualPause) _manualPaused = false;
        if (cancelImport) CancelImport();
        EvaluateAutoPause(false);
        const bool hostReady = _hostAttached && IsWallpaperProperlyAttached(_hostHwnd);
        if (!_player.LoadFile(fullPath.wstring(), !hostReady || IsEffectivelyPaused())) {
            _manualPaused = prevManualPaused;
            AppendLog(L"ApplyWallpaper: LoadFile failed to start.");
            _wallpaperLoaded = true;
            _settings.activeWallpaper = targetPortable;
            CheckSourceStatus(allowFallback, preserveManualPause);
            return false;
        }
        _wallpaperLoaded = true;
        _settings.activeWallpaper = targetPortable;
        // New source allocated fresh decode/swapchain buffers; re-arm idle GPU trim if starting paused.
        _pauseApplied = false;
        // Keep the existing host and composition tree for ordinary source switches.
        if (hostReady || IsQuietState()) ApplyPauseState();
        else AttachWallpaperWithRetry(false);
        SyncSettingsAll(true);
        return true;
    }

public:
    void ToggleManualPause() override {
        if (_shutdownDone || !HasActiveWallpaper()) return;
        _manualPaused = !_manualPaused;
        if (!_manualPaused) EvaluateAutoPause(false);
        ApplyPauseState();
        SyncSettingsStatus();
    }

    void SetAutoStart(bool enabled) override {
        if (_shutdownDone) return;
        if (SyncAutoStartRegistry(enabled)) {
            _settings.autoStart = enabled;
            SavePreferences();
        } else {
            AppendLog(L"AutoStart: failed to update the Windows Run key.");
        }
        SyncSettingsAll(false);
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
            SyncSettingsAll(false);
        }
    }

    void Shutdown(bool endingSession = false) {
        if (_shutdownDone) return;
        _shutdownDone = true;
        g_instance = nullptr;
        CancelImport();
        if (_importJob) DetachImportNotification(*_importJob);
        if (_libraryJob) {
            DetachLibraryNotification(*_libraryJob);
            _libraryJob->cancelled.store(true);
        }
        if (_settingsWnd && _settingsWnd->PrepareForAppExit()) _preferencesDirty = true;
        // Revert Explorer changes before video teardown, which can be delayed by a codec.
        if (_hostAttached && _hostHwnd) ShowWindow(_hostHwnd, SW_HIDE);
        _taskbar.Shutdown(endingSession);
        RestoreSystemSlideshow();
        if (_hostAttached) RefreshDesktopAfterDetach();

        // Wait on the library worker before flushing settings so any in-flight non-.mp4 replacement
        // updates _confirmedWallpaper instead of leaving settings.ini pointing at a moved file.
        if (_libraryThread) {
            WaitForSingleObject(_libraryThread, endingSession ? 100u : 500u);
            CloseHandle(_libraryThread);
            _libraryThread = nullptr;
        }
        if (_libraryJob) {
            std::vector<LibraryOptimizeJob::Replaced> replaced;
            {
                SrwLockGuard lock(_libraryJob->lock);
                replaced.swap(_libraryJob->replaced);
            }
            for (const auto& item : replaced) {
                if (SamePath(ResolvePortablePath(_confirmedWallpaper), item.oldPath)) {
                    std::error_code existEc;
                    const fs::path next = fs::is_regular_file(fs::path(NativePath(item.newPath)), existEc)
                        ? item.newPath : item.original;
                    _confirmedWallpaper = ToPortablePath(next);
                    _preferencesDirty = true;
                }
            }
            _libraryJob.reset();
        }
        FlushPreferenceSave();

        // The worker owns its job and has no pointer into the controller.
        if (_importThread) {
            WaitForSingleObject(_importThread, endingSession ? 100u : 500u);
            CloseHandle(_importThread);
            _importThread = nullptr;
        }
        _importJob.reset();
        for (HANDLE& worker : _abandonedImports) {
            if (worker) CloseHandle(std::exchange(worker, nullptr));
        }
        UnhookUnifiedWinEvents();
        RemoveProgmanReorderHook();
        if (_trayHwnd) {
            KillTimer(_trayHwnd, TIMER_WATCHDOG);
            KillTimer(_trayHwnd, TIMER_EVAL_DEBOUNCE);
            KillTimer(_trayHwnd, TIMER_IDLE_TRIM);
            _idleTrimActive = false;
            KillTimer(_trayHwnd, TIMER_RESUME_POLL);
            _resumePollActive = false;
            KillTimer(_trayHwnd, TIMER_TASKBAR_KEEPALIVE);
            KillTimer(_trayHwnd, TIMER_REATTACH_RETRY);
            KillTimer(_trayHwnd, TIMER_SAVE_PREFERENCES);
            KillTimer(_trayHwnd, TIMER_IMPORT_COMPLETION);
            KillTimer(_trayHwnd, TIMER_LIBRARY_OPTIMIZE);
            if (_displayPowerNotify) {
                UnregisterPowerSettingNotification(_displayPowerNotify);
                _displayPowerNotify = nullptr;
            }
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
            DestroyWindow(_trayHwnd);
            _trayHwnd = nullptr;
        }
    }

private:
    void CancelImport() {
        _queuedImportSource.clear();
        if (_importJob) {
            _importJob->cancelled.store(true);
            if (_importThread) CancelSynchronousIo(_importThread); // Best effort; a driver may not cancel.
        }
    }

    void CleanInterruptedImportsOnce() {
        if (_importsCleaned) return;
        _importsCleaned = true;
        CleanInterruptedImports();
    }

    HANDLE* FreeAbandonedImportSlot() {
        for (auto& worker : _abandonedImports) {
            if (worker && WaitForSingleObject(worker, 0) == WAIT_OBJECT_0) {
                CloseHandle(std::exchange(worker, nullptr));
            }
            if (!worker) return &worker;
        }
        return nullptr;
    }

    void StartQueuedImport() {
        if (_shutdownDone || !_trayHwnd || _importJob || _queuedImportSource.empty()) return;
        CleanInterruptedImportsOnce();
        const auto source = std::exchange(_queuedImportSource, fs::path{});
        fs::path destination = ChooseFreeLibraryName(GetWallpapersDir(), source.stem().wstring(),
                                                     source.extension().wstring());
        if (destination.empty()) {
            // Leave direct playback intact if a portable copy cannot be made.
            AppendLog(L"Wallpaper import: unable to choose a free library filename.");
            return;
        }
        auto job = std::make_shared<ImportJob>();
        job->source = source;
        job->destination = std::move(destination);
        job->target = CurrentWallpaperTarget();
        job->notify = _trayHwnd;
        auto workerArg = std::make_unique<std::shared_ptr<ImportJob>>(job);
        // Arm the low-rate fallback for the duration of a copy only (PostMessage can fail).
        if (!SetTimer(_trayHwnd, TIMER_IMPORT_COMPLETION, 1000, nullptr)) {
            AppendLog(L"Wallpaper import: unable to schedule copy completion.");
            return;
        }
        auto* rawArg = workerArg.release(); // Ownership transfers as soon as the thread starts.
        _importThread = reinterpret_cast<HANDLE>(_beginthreadex(nullptr, 0, CopyWallpaper, rawArg, 0, nullptr));
        if (!_importThread) {
            delete rawArg;
            KillTimer(_trayHwnd, TIMER_IMPORT_COMPLETION);
            AppendLog(L"Wallpaper import: unable to start the copy worker.");
            return;
        }
        SetThreadPriority(_importThread, THREAD_PRIORITY_BELOW_NORMAL);
        _importJob = std::move(job);
    }

    void FinishImportIfReady() {
        if (!_importJob) return;
        if (!_importJob->finished.load(std::memory_order_acquire)) {
            // A driver can ignore cancellation and never invoke the progress callback again.
            // Bound the number of such workers instead of spawning one per stalled import forever.
            const ULONGLONG lastProgress = _importJob->lastProgressTick.load(std::memory_order_relaxed);
            if (GetTickCount64() - lastProgress < kImportStallTimeoutMs) return;
            if (!_importJob->cancelled.exchange(true) && _importThread) CancelSynchronousIo(_importThread);
            HANDLE* abandoned = FreeAbandonedImportSlot();
            if (!abandoned) return;
            DetachImportNotification(*_importJob);
            AppendLog(L"Wallpaper import: copy made no progress for 2 minutes; abandoning the job.");
            *abandoned = std::exchange(_importThread, nullptr);
            _importJob.reset();
            if (_trayHwnd) KillTimer(_trayHwnd, TIMER_IMPORT_COMPLETION);
            StartQueuedImport();
            return;
        }
        const auto job = std::move(_importJob);
        DetachImportNotification(*job);
        CloseHandle(std::exchange(_importThread, nullptr));
        KillTimer(_trayHwnd, TIMER_IMPORT_COMPLETION);
        if (job->succeeded) {
            if (!job->cancelled.load() && HasActiveWallpaper() && job->transcoded) {
                // The library now holds a lighter rendition than the file being played. Switch to it
                // so the saving applies right away; the source (confirmed once its first frame
                // showed) stays the fallback should the new file not play.
                AppendLog(L"Wallpaper import: stored a rendition sized for this desktop (at most " +
                          std::to_wstring(kWallpaperMaxFps) + L" fps).");
                SwitchPlaybackTo(job->destination);
            } else if (!job->cancelled.load() && HasActiveWallpaper()) {
                const bool knownPlayable = _player.HasPresentedFrame();
                _settings.activeWallpaper = ToPortablePath(job->destination);
                if (knownPlayable) {
                    _confirmedWallpaper = _settings.activeWallpaper;
                    QueuePreferenceSave();
                }
                _player.UpdateCurrentPath(job->destination.wstring());
            }
            SyncSettingsAll(true);
        } else if (!job->cancelled.load()) {
            AppendLog(L"Wallpaper import: unable to copy the selected file to the library.");
        }
        StartQueuedImport();
    }

    // Plays `path` in place of the current wallpaper without clearing a manual pause.
    void SwitchPlaybackTo(const fs::path& path, bool cancelImport = true) {
        ApplyWallpaperInternal(path, true, true, cancelImport);
    }

    // UI thread: take over the files the library worker has replaced so far.
    void ApplyOptimizedLibraryItems(bool syncUi = true) {
        if (!_libraryJob) return;
        std::vector<LibraryOptimizeJob::Replaced> items;
        {
            SrwLockGuard lock(_libraryJob->lock);
            items.swap(_libraryJob->replaced);
        }
        if (items.empty()) return;
        for (const auto& item : items) {
            const fs::path active = ResolvePortablePath(_settings.activeWallpaper);
            if (HasActiveWallpaper() && SamePath(active, item.oldPath)) {
                // Keep the archived original strictly as an in-session playback fallback while
                // keeping _confirmedWallpaper pointing to the library rendition so a paused save
                // never pins data/wallpapers/originals/... (or a moved non-.mp4 path) to disk.
                _fallbackWallpaper = ToPortablePath(item.original);
                if (SamePath(ResolvePortablePath(_confirmedWallpaper), item.oldPath)) {
                    const std::wstring newPortable = ToPortablePath(item.newPath);
                    if (_confirmedWallpaper != newPortable) {
                        _confirmedWallpaper = newPortable;
                        QueuePreferenceSave();
                    }
                }
                SwitchPlaybackTo(item.newPath, false);
            } else if (SamePath(ResolvePortablePath(_confirmedWallpaper), item.oldPath)) {
                _confirmedWallpaper = ToPortablePath(item.newPath);
                QueuePreferenceSave();
            }
        }
        if (syncUi) SyncSettingsAll(true);
    }

    void FinishLibraryOptimizeIfReady() {
        if (!_libraryJob) return;
        const bool done = _libraryJob->finished.load(std::memory_order_acquire);
        ApplyOptimizedLibraryItems(!done);
        if (!done) return;
        const auto job = std::move(_libraryJob);
        DetachLibraryNotification(*job);
        if (_libraryThread) CloseHandle(std::exchange(_libraryThread, nullptr));
        if (_trayHwnd) KillTimer(_trayHwnd, TIMER_LIBRARY_OPTIMIZE);
        std::wstring summary = L"Library optimization: " + std::to_wstring(job->optimized) + L" re-encoded, " +
                               std::to_wstring(job->alreadyFit) + L" already fit, " +
                               std::to_wstring(job->unsupported) + L" unsupported, " +
                               std::to_wstring(job->failed) + L" failed.";
        if (job->optimized > 0) summary += L" Originals are in data\\wallpapers\\originals.";
        AppendLog(summary);
        SyncSettingsAll(true);
    }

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
        if (!_canPersistSettings) return;
        // A pending source must not replace the last known wallpaper on disk.
        AppSettings snapshot = _settings;
        snapshot.activeWallpaper = _confirmedWallpaper;
        // Retry on the next edit or normal shutdown, not in a perpetual timer loop.
        _preferencesDirty = !SaveSettings(snapshot);
    }

    void ShowWallpaperError() {
        _wallpaperError = true;
        UpdateTrayIconAndTip();
        SyncHealthWatchdog();
        SyncSettingsStatus();
    }

    bool PreparePlayer() {
        if (!HasLiveHostWindow() && !CreateHostWindow()) return false;
        if (!_player.Initialize(_hostHwnd, _settings.mute, _settings.volume)) return false;
        _hostNeedsRebind = false;
        return true;
    }

    void EnsureSessionNotification() {
        if (!_sessionRegistered) {
            _sessionRegistered = WTSRegisterSessionNotification(_trayHwnd, NOTIFY_FOR_THIS_SESSION) != FALSE;
        }
    }

    void StartBackgroundServices() {
        // _shutdownDone guards the case where a queued WM_START_BACKGROUND is dispatched after
        // WM_ENDSESSION already ran Shutdown(): the shell has been restored and must not be
        // re-initialized by a late message.
        if (_backgroundStarted || _shutdownDone) return;
        _backgroundStarted = true;
        _taskbar.Initialize(_trayHwnd, WM_START_VISIBILITY, WM_TAP_ATTACHED, BuildTaskbarConfig(_settings));
        if (IsQuietState()) _taskbar.OnSessionLockChanged(true);
        SyncTaskbarKeepAliveTimer();

        CleanInterruptedImportsOnce();
        const auto active = ResolvePortablePath(_settings.activeWallpaper);
        if (!HasActiveWallpaper() && !active.empty()) {
            std::error_code ec;
            if (fs::is_regular_file(fs::path(NativePath(active)), ec)) {
                EvaluateAutoPause(false);
                _wallpaperLoaded = PreparePlayer() && _player.LoadFile(active.wstring(), true);
                if (_wallpaperLoaded) AttachWallpaperWithRetry(false);
            }
            if (!HasActiveWallpaper()) {
                // A failed synchronous open must not keep an idle D3D/media pipeline alive.
                _player.ClearSource();
                _wallpaperError = true;
                AppendLog(L"Startup: saved wallpaper unavailable or could not be loaded.");
                _settingsWnd->ShowOrActivate();
            }
        }
        if (!HasActiveWallpaper() || !_hostAttached || IsEffectivelyPaused()) RestoreSystemSlideshow();
        if (_canPersistSettings && !SyncAutoStartRegistry(_settings.autoStart)) {
            AppendLog(L"AutoStart: failed to synchronize the Windows Run key.");
        }
        _lastAutoPauseMask = CurrentAutoPauseMask();
        if (!HasActiveWallpaper() || IsQuietState()) ApplyPauseState();
        if (_settingsWnd->IsOpen()) _settingsWnd->SyncFromController(false);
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
        const bool interactive = !IsQuietState();
        const bool needAutoPause = interactive && HasActiveWallpaper() && !_manualPaused && !_pausedByBattery &&
                                   (_settings.pauseOnFullscreen || _settings.pauseOnMaximized);
        const bool needTbMax   = interactive && _taskbar.NeedsDynamicMaxHooks();
        const bool needTbStart = interactive && _taskbar.NeedsDynamicStartHooks();
        _autoPauseHooksActive  = needAutoPause;

        constexpr DWORD kFlags = WINEVENT_OUTOFCONTEXT | WINEVENT_SKIPOWNPROCESS;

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
        RemoveProgmanReorderHook();
        if (!IsRaisedDesktopLayout()) return;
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

    void RemoveProgmanReorderHook() {
        if (_progmanHook) UnhookWinEvent(std::exchange(_progmanHook, nullptr));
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
        RECT virtualRc{};
        if (!GetDesktopVirtualRect(virtualRc)) {
            virtualRc = RECT{ 0, 0, 1, 1 };
        }
        _hostHwnd = CreateWindowExW(
            WS_EX_NOREDIRECTIONBITMAP | WS_EX_TOOLWINDOW | WS_EX_NOACTIVATE | WS_EX_TRANSPARENT,
            L"LeapaperDesktopHostClass",
            L"LeapaperHost",
            WS_POPUP,
            virtualRc.left, virtualRc.top,
            virtualRc.right - virtualRc.left, virtualRc.bottom - virtualRc.top,
            nullptr, nullptr, _hInst, nullptr);
        _hostAttached = false;
        _hostNeedsRebind = _hostHwnd != nullptr;
        return _hostHwnd != nullptr;
    }

    bool EnsureHostAttached(bool recreateDCompTarget) {
        if (!HasLiveHostWindow() && !CreateHostWindow()) return false;

        _suppressSizeBind = true;
        const bool attached = AttachWindowToDesktop(_hostHwnd);
        _suppressSizeBind = false;
        _hostAttached = false;
        if (!attached) return false;

        // Keep this flag across failed attachment attempts. After Explorer restarts,
        // the HWND created on the first attempt is no longer "new" on the next one.
        if (_hostNeedsRebind) {
            if (!_player.RebindHost(_hostHwnd)) return false;
            _hostNeedsRebind = false;
        } else if (recreateDCompTarget) {
            if (!_player.RecreateDCompTarget()) return false;
        } else {
            _player.OnResize();
        }
        _hostAttached = true;
        if (!IsEffectivelyPaused() && _player.HasPresentedFrame()) SuspendSystemSlideshowIfActive();
        EnsureDesktopZOrder(_hostHwnd);
        InstallProgmanReorderHook();
        return true;
    }

    void AttachWallpaperWithRetry(bool recreateDCompTarget, bool retryTick = false) {
        if (!HasActiveWallpaper() || IsQuietState()) return;
        const bool wasAttached = _hostAttached;
        const bool attached = EnsureHostAttached(recreateDCompTarget || _reattachTimerActive);
        if (_player.IsSourceFailed()) {
            CheckSourceStatus();
            return;
        }
        if (attached) {
            StopHostRetry();
            _attachTimedOut = false;
            EvaluateAutoPause(false);
        } else {
            // SetParent or SetWindowPos can succeed even if composition retargeting fails.
            // Do not leave a visible empty host, or run a decoder for a frame no one can see.
            if (HasLiveHostWindow()) ShowWindow(_hostHwnd, SW_HIDE);
            RemoveProgmanReorderHook();
            if (wasAttached) {
                RestoreSystemSlideshow();
                RefreshDesktopAfterDetach();
            }
            if (retryTick && ++_reattachRetries >= 20) {
                StopHostRetry();
                ReportAttachFailure();
            } else if (!_reattachTimerActive) {
                _reattachTimerActive = SetTimer(_trayHwnd, TIMER_REATTACH_RETRY, 500, nullptr) != 0;
                if (!_reattachTimerActive) ReportAttachFailure();
            }
        }
        ApplyPauseState();
        SyncSettingsStatus();
    }

    void StopHostRetry() {
        if (_reattachTimerActive) {
            KillTimer(_trayHwnd, TIMER_REATTACH_RETRY);
            _reattachTimerActive = false;
            _reattachRetries = 0;
        }
    }

    void ReportAttachFailure() {
        if (!_attachTimedOut) AppendLog(L"Could not attach the wallpaper host; retrying in the background.");
        _attachTimedOut = true;
    }

    void CheckSourceStatus(bool allowFallback = true, bool preserveManualPause = false) {
        if (!_player.IsSourceFailed() || !HasActiveWallpaper()) return;
        AppendLog(L"Media Engine could not open the selected wallpaper or it contains no video track.");
        CancelImport();
        const std::wstring fallback = !_fallbackWallpaper.empty() ? _fallbackWallpaper : _confirmedWallpaper;
        _fallbackWallpaper.clear();
        if (allowFallback && !fallback.empty() && _settings.activeWallpaper != fallback) {
            if (ApplyWallpaperInternal(ResolvePortablePath(fallback), false, preserveManualPause, true) ||
                !HasActiveWallpaper()) {
                return;
            }
        }
        _wallpaperLoaded = false;
        _wallpaperError = true;
        // Do not erase a known playable preference just because the attempted replacement failed.
        if (_settings.activeWallpaper == _confirmedWallpaper) _confirmedWallpaper.clear();
        _settings.activeWallpaper.clear();
        SavePreferences();
        _player.ClearSource();
        _manualPaused = _autoPaused = _pausedByBattery = false;
        StopHostRetry();
        _attachTimedOut = false;
        RemoveProgmanReorderHook();
        if (_hostHwnd) ShowWindow(_hostHwnd, SW_HIDE);
        _hostAttached = false;
        RestoreSystemSlideshow();
        RefreshDesktopAfterDetach();
        ApplyPauseState();
        SyncSettingsAll(true);
    }

    void OnWallpaperFirstFrame(uint32_t eventGen = 0) {
        _player.OnFirstFrameReady(eventGen);
        if (!HasActiveWallpaper() || !_player.HasPresentedFrame()) return;
        _fallbackWallpaper.clear();
        if (_confirmedWallpaper != _settings.activeWallpaper) {
            _confirmedWallpaper = _settings.activeWallpaper;
            QueuePreferenceSave();
        }
        if (_hostAttached && !IsEffectivelyPaused()) SuspendSystemSlideshowIfActive();
        UpdateTrayIconAndTip();
        SyncHealthWatchdog();
        SyncSettingsStatus();
    }

    void UpdateTrayIconAndTip() {
        HICON desiredIcon = HasActiveWallpaper() && IsEffectivelyPaused() && _iconPaused ? _iconPaused : _iconActive;

        // Hover text names the app and its current state, so the tray icon alone answers "is the
        // wallpaper actually running?" without opening anything.
        const char* statusKey = HasWallpaperError() ? "StatusFailed" :
            !HasActiveWallpaper() ? "StatusIdle" :
            IsEffectivelyPaused() ? "StatusPaused" :
            IsWallpaperLoading() ? "StatusLoading" : "StatusRunning";
        std::wstring desiredTip = Tr("AppName", _settings.language);
        desiredTip += L" · ";
        desiredTip += Tr(statusKey, _settings.language);

        if (_trayIconAdded && desiredIcon == _nid.hIcon && desiredTip == _nid.szTip) return;

        wcsncpy_s(_nid.szTip, desiredTip.c_str(), _TRUNCATE);
        _nid.hIcon = desiredIcon;
        if (_trayIconAdded) _trayIconAdded = Shell_NotifyIconW(NIM_MODIFY, &_nid) != FALSE;
        if (!_trayIconAdded) {
            // A busy shell can time out NIM_ADD (ERROR_TIMEOUT) and still add the icon; every later
            // NIM_ADD then fails as a duplicate, so the icon would never be updated again and the
            // 5 s watchdog would keep retrying for ever. NIM_MODIFY succeeds only for an existing icon,
            // so try it after a quick (non-timeout) failure; skipping it after a timeout avoids a
            // second blocking round trip to a shell that is not answering.
            SetLastError(ERROR_SUCCESS);
            _trayIconAdded = Shell_NotifyIconW(NIM_ADD, &_nid) != FALSE;
            if (!_trayIconAdded && GetLastError() != ERROR_TIMEOUT) {
                _trayIconAdded = Shell_NotifyIconW(NIM_MODIFY, &_nid) != FALSE;
            }
        }
    }

    void ApplyPauseState(bool immediateTrim = false) {
        const bool paused = IsEffectivelyPaused() || !_hostAttached;
        // Let pause/resume go straight to Media Engine before optional shell maintenance.
        _player.SetPaused(paused || !HasActiveWallpaper());
        // If startup began paused (and therefore left Windows slideshow enabled), suspend it as
        // soon as active playback resumes with a presented frame.
        if (!paused && HasActiveWallpaper() && _player.HasPresentedFrame()) {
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
        } else if ((!paused || !HasActiveWallpaper()) && _idleTrimActive) {
            KillTimer(_trayHwnd, TIMER_IDLE_TRIM);
            _idleTrimActive = false;
        }
        _pauseApplied = paused;

        // The shell notifies us of Explorer restarts; the fallback only checks active wallpaper or a missing tray icon.
        UpdateTrayIconAndTip();
        SyncHealthWatchdog();
        const bool needWindowPoll = _settings.pauseOnFullscreen || _settings.pauseOnMaximized;
        const bool wantResumePoll = HasActiveWallpaper() && _autoPaused && !_pausedByBattery && !_manualPaused &&
                                    !IsQuietState() && needWindowPoll;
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
        // Use notifications normally; the slow fallback also watches unattached hosts while paused.
        const bool needHostWatchdog = HasActiveWallpaper() && (!_hostAttached || !IsEffectivelyPaused());
        const UINT interval = IsQuietState() ? 0u :
            (!_trayIconAdded || !_sessionRegistered) ? 5000u :
            needHostWatchdog ? 30000u : 0u;
        if (_watchdogInterval == interval) return;
        if (interval) _watchdogInterval = SetTimer(_trayHwnd, TIMER_WATCHDOG, interval, nullptr) ? interval : 0u;
        else {
            KillTimer(_trayHwnd, TIMER_WATCHDOG);
            _watchdogInterval = 0;
        }
    }

    void EnterQuietState() {
        StopHostRetry();
        _taskbar.OnSessionLockChanged(true);
        SyncTaskbarKeepAliveTimer();
        ApplyPauseState(true);
    }

    void LeaveQuietState() {
        _taskbar.OnSessionLockChanged(false);
        SyncTaskbarKeepAliveTimer();
        if (HasActiveWallpaper()) {
            AttachWallpaperWithRetry(true);
        } else {
            ApplyPauseState();
            SyncSettingsStatus();
        }
    }

    void ScheduleDebouncedEval() {
        if (_evalPending || !_trayHwnd || IsQuietState()) return;
        // Bound the wait from the first event, even when a window generates continuous location updates.
        _evalPending = SetTimer(_trayHwnd, TIMER_EVAL_DEBOUNCE, 140u, nullptr) != 0;
    }

    void EvaluateAutoPause(bool applyImmediately = true) {
        // No shell enumeration during manual pause, or on unrelated events in taskbar-only mode.
        if (IsQuietState() || (applyImmediately && (!HasActiveWallpaper() || _manualPaused))) return;
        HWND settingsHwnd = _settingsWnd ? _settingsWnd->Handle() : nullptr;
        const bool byBattery = _settings.pauseOnBattery && IsOnBatteryPower();
        const bool shouldPause = byBattery ||
            IsDesktopOccluded(_hostHwnd, settingsHwnd, _settings.pauseOnFullscreen, _settings.pauseOnMaximized);
        const bool batteryChanged = (byBattery != _pausedByBattery);
        _pausedByBattery = byBattery;
        if (shouldPause != _autoPaused || (shouldPause && batteryChanged)) {
            _autoPaused = shouldPause;
            if (applyImmediately) {
                ApplyPauseState();
                SyncSettingsStatus();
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
        AppendMenuW(menu, MF_STRING | (HasActiveWallpaper() ? MF_ENABLED : MF_GRAYED),
                    IDM_PAUSE, Tr(_manualPaused ? "TrayResume" : "TrayPause", lang));
        AppendMenuW(menu, MF_STRING, IDM_MUTE, Tr(_settings.mute ? "TrayUnmute" : "TrayMute", lang));

        if (HMENU tbMenu = CreatePopupMenu()) {
            const bool tbOn = _settings.taskbarEnabled;
            const int tbStyle = _settings.taskbarDesktopStyle;
            AppendMenuW(tbMenu, MF_STRING | (!tbOn ? MF_CHECKED : MF_UNCHECKED), IDM_TB_OFF, Tr("TrayTbOff", lang));
            AppendMenuW(tbMenu, MF_SEPARATOR, 0, nullptr);
            AppendMenuW(tbMenu, MF_STRING | (tbOn && tbStyle == 0 ? MF_CHECKED : MF_UNCHECKED), IDM_TB_DEFAULT, Tr("TbStyleNormal", lang));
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
        if (!g_instance || g_instance->IsQuietState()) return;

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
                if (!g_instance->_autoPaused) g_instance->ScheduleDebouncedEval();
            } else if (hwnd == GetForegroundWindow()) {
                if (g_instance->_autoPaused) {
                    g_instance->ScheduleDebouncedEval();
                } else if (g_instance->_settings.pauseOnFullscreen) {
                    // Only evaluate mid-drag/resize when the foreground window actually approaches
                    // monitor coverage; ordinary window drags are already caught on MOVESIZEEND.
                    RECT rc{};
                    if (GetWindowRect(hwnd, &rc)) {
                        HMONITOR mon = MonitorFromWindow(hwnd, MONITOR_DEFAULTTONEAREST);
                        MONITORINFO mi{};
                        mi.cbSize = sizeof(mi);
                        if (GetMonitorInfoW(mon, &mi)) {
                            const LONG mw = mi.rcMonitor.right - mi.rcMonitor.left;
                            const LONG mh = mi.rcMonitor.bottom - mi.rcMonitor.top;
                            if ((rc.right - rc.left) * 10 >= mw * 9 && (rc.bottom - rc.top) * 10 >= mh * 9) {
                                g_instance->ScheduleDebouncedEval();
                            }
                        }
                    }
                }
            }
        }
    }

    static void CALLBACK ProgmanReorderHookProc(HWINEVENTHOOK, DWORD, HWND hwnd, LONG, LONG, DWORD, DWORD) {
        if (!g_instance || g_instance->IsQuietState() || !g_instance->HasActiveWallpaper()) return;
        HWND progman = GetCachedProgman();
        if (progman && (hwnd == progman || GetParent(hwnd) == progman) && IsWindowVisible(g_instance->_hostHwnd)) {
            if (EnsureDesktopZOrder(g_instance->_hostHwnd)) g_instance->_player.CommitSurface();
        }
    }

    static LRESULT CALLBACK HostWndProc(HWND hwnd, UINT msg, WPARAM wParam, LPARAM lParam) {
        if (msg == WM_NCDESTROY) {
            // Explorer destroys the host window together with its parent on restart. Drop the handle
            // so a recycled HWND value can never be mistaken for ours (see HasLiveHostWindow()).
            if (g_instance && hwnd == g_instance->_hostHwnd) {
                g_instance->_hostHwnd = nullptr;
                g_instance->_hostAttached = false;
                g_instance->_hostNeedsRebind = true;
                // Finish HWND destruction before touching Media Foundation or trying a new host.
                PostMessageW(g_instance->_trayHwnd, WM_HOST_LOST, 0, 0);
            }
            return DefWindowProcW(hwnd, msg, wParam, lParam);
        }
        if (msg == WM_NCHITTEST) return HTTRANSPARENT;
        if (msg == WM_ERASEBKGND) return 1;
        if (msg == WM_PAINT) {
            ValidateRect(hwnd, nullptr);
            return 0;
        }
        if (g_instance) {
            switch (msg) {
            case WM_MF_META_READY:
                g_instance->_player.OnMetadataReady(static_cast<uint32_t>(lParam));
                g_instance->CheckSourceStatus();
                return 0;
            case WM_MF_BIND_SURFACE:
                if (wParam == 0) {
                    g_instance->OnWallpaperFirstFrame(static_cast<uint32_t>(lParam));
                } else {
                    g_instance->_player.BindDirectCompositionSurface(true, static_cast<uint32_t>(lParam));
                }
                return 0;
            case WM_MF_ENDED:
                g_instance->_player.OnPlaybackEnded(static_cast<uint32_t>(lParam));
                return 0;
            case WM_MF_LOOP_MARKER:
                g_instance->_player.OnLoopMarker(static_cast<uint32_t>(lParam));
                return 0;
            case WM_MF_SEEKED:
                g_instance->_player.OnSeekCompleted(static_cast<uint32_t>(lParam));
                return 0;
            case WM_MF_CROP_READY:
                g_instance->_player.OnCropReady(static_cast<uint32_t>(wParam));
                return 0;
            case WM_MF_ERROR:
                g_instance->_player.OnPlaybackError(static_cast<uint32_t>(lParam));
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
            g_instance->UpdateTrayIconAndTip();
            ResetDesktopHostCache();
            g_instance->_taskbar.OnTaskbarCreated();
            g_instance->SyncTaskbarKeepAliveTimer();
            g_instance->SyncHealthWatchdog();
            if (g_instance->HasActiveWallpaper() && !g_instance->IsQuietState()) {
                g_instance->AttachWallpaperWithRetry(true);
            }
            return 0;
        }
        if (!g_instance) return DefWindowProcW(hwnd, msg, wParam, lParam);

        switch (msg) {
        case WM_START_BACKGROUND:
            g_instance->StartBackgroundServices();
            return 0;
        case WM_HOST_LOST:
            if (g_instance->HasActiveWallpaper() && !g_instance->_hostAttached) {
                g_instance->ApplyPauseState();
                g_instance->AttachWallpaperWithRetry(true);
            }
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
                OpenSettings();
            }
            return 0;
        case WM_WAKE_SETTINGS:
            OpenSettings();
            return 0;
        case WM_START_VISIBILITY:
            g_instance->_taskbar.OnStartMenuVisibilityChanged(wParam != 0);
            return 0;
        case WM_TAP_ATTACHED:
            g_instance->_taskbar.OnTapAttached();
            g_instance->SyncTaskbarKeepAliveTimer();
            return 0;
        case WM_IMPORT_COPY_DONE:
            g_instance->FinishImportIfReady();
            return 0;
        case WM_LIBRARY_OPTIMIZE_UPDATE:
            g_instance->FinishLibraryOptimizeIfReady();
            return 0;
        case WM_SETTINGCHANGE:
            if (wParam == SPI_SETDESKWALLPAPER) {
                // The user may have just switched the desktop background to a slideshow; allow one
                // more check so it gets suspended instead of painting over the video wallpaper.
                RecheckSystemSlideshow();
                if (g_instance->_hostAttached && !g_instance->IsEffectivelyPaused()) {
                    if (g_instance->_player.HasPresentedFrame()) SuspendSystemSlideshowIfActive();
                    if (EnsureDesktopZOrder(g_instance->_hostHwnd)) g_instance->_player.CommitSurface();
                }
            }
            if (wParam == SPI_SETWORKAREA && g_instance->_autoPauseHooksActive) {
                g_instance->ScheduleDebouncedEval();
            }
            g_instance->_taskbar.OnSettingChange(static_cast<UINT>(wParam), lParam);
            return 0;
        case WM_DISPLAYCHANGE:
            if (!g_instance->IsQuietState()) {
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
            } else if (wParam == TIMER_IMPORT_COMPLETION) {
                g_instance->FinishImportIfReady();
            } else if (wParam == TIMER_LIBRARY_OPTIMIZE) {
                g_instance->FinishLibraryOptimizeIfReady();
            } else if (wParam == TIMER_EVAL_DEBOUNCE) {
                KillTimer(hwnd, TIMER_EVAL_DEBOUNCE);
                g_instance->_evalPending = false;
                g_instance->EvaluateAutoPause();
            } else if (wParam == TIMER_RESUME_POLL) {
                g_instance->EvaluateAutoPause();
            } else if (wParam == TIMER_IDLE_TRIM) {
                KillTimer(hwnd, TIMER_IDLE_TRIM);
                g_instance->_idleTrimActive = false;
                if (g_instance->IsEffectivelyPaused() || !g_instance->_hostAttached) g_instance->_player.TrimGpuMemory();
            } else if (wParam == TIMER_TASKBAR_KEEPALIVE) {
                g_instance->_taskbar.TickKeepAlive();
                g_instance->SyncTaskbarKeepAliveTimer();
            } else if (wParam == TIMER_REATTACH_RETRY) {
                if (g_instance->_reattachTimerActive) g_instance->AttachWallpaperWithRetry(true, true);
            } else if (wParam == TIMER_WATCHDOG) {
                g_instance->EnsureSessionNotification();
                if (!g_instance->_trayIconAdded) {
                    g_instance->UpdateTrayIconAndTip();
                }
                if (g_instance->HasActiveWallpaper() && !g_instance->IsQuietState()) {
                    if (!g_instance->_hostAttached || !IsWallpaperProperlyAttached(g_instance->_hostHwnd)) {
                        if (!g_instance->_reattachTimerActive) {
                            ResetDesktopHostCache();
                            g_instance->AttachWallpaperWithRetry(true);
                        }
                    } else if (!g_instance->IsEffectivelyPaused()) {
                        if (g_instance->_player.NeedsPipelineRecovery()) {
                            g_instance->AttachWallpaperWithRetry(true);
                        } else if (EnsureDesktopZOrder(g_instance->_hostHwnd)) {
                            g_instance->_player.CommitSurface();
                        }
                    }
                }
                g_instance->SyncHealthWatchdog();
            }
            return 0;
        case WM_POWERBROADCAST:
            if (wParam == PBT_APMPOWERSTATUSCHANGE) {
                // _pausedByBattery already folds in the pauseOnBattery switch, so compare against
                // the same expression; otherwise every AC/battery transition re-evaluates while
                // the feature is disabled.
                if (g_instance->HasActiveWallpaper() && !g_instance->_manualPaused &&
                    (g_instance->_settings.pauseOnBattery && IsOnBatteryPower()) != g_instance->_pausedByBattery) {
                    g_instance->EvaluateAutoPause();
                }
            } else if (wParam == PBT_APMSUSPEND) {
                const bool wasQuiet = g_instance->IsQuietState();
                g_instance->_systemSuspended = true;
                if (!wasQuiet) g_instance->EnterQuietState();
            } else if (wParam == PBT_APMRESUMEAUTOMATIC || wParam == PBT_APMRESUMESUSPEND) {
                // Windows can broadcast both resume messages for the same transition.
                if (g_instance->_systemSuspended) {
                    g_instance->_systemSuspended = false;
                    if (!g_instance->IsQuietState()) g_instance->LeaveQuietState();
                }
            } else if (wParam == PBT_POWERSETTINGCHANGE && lParam != 0) {
                const auto* pbs = reinterpret_cast<const POWERBROADCAST_SETTING*>(lParam);
                if (pbs->PowerSetting == kGuidConsoleDisplayState && pbs->DataLength >= sizeof(DWORD)) {
                    DWORD state = 1;
                    std::memcpy(&state, pbs->Data, sizeof(DWORD));
                    const bool nextOff = (state == 0);
                    if (nextOff != g_instance->_displayOff) {
                        const bool wasQuiet = g_instance->IsQuietState();
                        g_instance->_displayOff = nextOff;
                        if (nextOff) {
                            if (!wasQuiet) g_instance->EnterQuietState();
                        } else if (!g_instance->IsQuietState()) {
                            g_instance->LeaveQuietState();
                        }
                    }
                }
            }
            return TRUE;
        case WM_WTSSESSION_CHANGE:
            if (wParam == WTS_SESSION_LOCK || wParam == WTS_REMOTE_DISCONNECT || wParam == WTS_CONSOLE_DISCONNECT) {
                if (!g_instance->_sessionLocked) {
                    const bool wasQuiet = g_instance->IsQuietState();
                    g_instance->_sessionLocked = true;
                    if (!wasQuiet) g_instance->EnterQuietState();
                }
            } else if (wParam == WTS_SESSION_UNLOCK || wParam == WTS_REMOTE_CONNECT || wParam == WTS_CONSOLE_CONNECT) {
                if (g_instance->_sessionLocked) {
                    g_instance->_sessionLocked = false;
                    if (!g_instance->IsQuietState()) g_instance->LeaveQuietState();
                }
            }
            return 0;
        case WM_COMMAND:
            switch (LOWORD(wParam)) {
            case IDM_OPEN_SETTINGS: OpenSettings(); break;
            case IDM_PAUSE: g_instance->ToggleManualPause(); break;
            case IDM_MUTE:
                g_instance->_settings.mute = !g_instance->_settings.mute;
                g_instance->ApplySettingsChanged(false);
                if (g_instance->_settingsWnd && g_instance->_settingsWnd->IsOpen()) {
                    g_instance->_settingsWnd->SyncFromController(false);
                }
                break;
            case IDM_TB_OFF: g_instance->SetQuickTaskbarMode(false, 0); break;
            case IDM_TB_DEFAULT: g_instance->SetQuickTaskbarMode(true, 0); break;
            case IDM_TB_CLEAR: g_instance->SetQuickTaskbarMode(true, 1); break;
            case IDM_TB_BLUR: g_instance->SetQuickTaskbarMode(true, 2); break;
            case IDM_TB_ACRYLIC: g_instance->SetQuickTaskbarMode(true, 3); break;
            case IDM_AUTOSTART:
                g_instance->SetAutoStart(!g_instance->_settings.autoStart);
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

    // A stale HWND value can be recycled by another process while Explorer rebuilds the desktop.
    // IsWindow() alone would then return TRUE for a window that is not ours, and SetParent /
    // SetWindowLongPtr / SetWindowPos below are all valid across processes - so verify ownership.
    bool HasLiveHostWindow() const {
        if (!_hostHwnd || !IsWindow(_hostHwnd)) return false;
        DWORD ownerPid = 0;
        GetWindowThreadProcessId(_hostHwnd, &ownerPid);
        return ownerPid == GetCurrentProcessId();
    }

    // The tray window exists both before the settings window is constructed and after it was
    // frozen for exit, so every static callback must tolerate a missing/closed settings window.
    static bool SettingsOpen() {
        return g_instance && g_instance->_settingsWnd && g_instance->_settingsWnd->IsOpen();
    }
    static void SyncSettingsStatus() {
        if (SettingsOpen()) g_instance->_settingsWnd->SyncStatusOnly();
    }
    static void SyncSettingsAll(bool refreshLibrary) {
        if (SettingsOpen()) g_instance->_settingsWnd->SyncFromController(refreshLibrary);
    }
    static void OpenSettings() {
        if (g_instance && g_instance->_settingsWnd) g_instance->_settingsWnd->ShowOrActivate();
    }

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
    std::shared_ptr<ImportJob> _importJob;
    std::array<HANDLE, 2> _abandonedImports{};
    fs::path _queuedImportSource;
    HANDLE _importThread = nullptr;
    std::shared_ptr<LibraryOptimizeJob> _libraryJob;  // "Optimize library" in progress
    HANDLE _libraryThread = nullptr;
    std::wstring _confirmedWallpaper;
    std::wstring _fallbackWallpaper;  // in-session fallback (e.g. archived original) until first frame
    bool _hostAttached = false;
    bool _hostNeedsRebind = false;
    bool _suppressSizeBind = false;
    bool _reattachTimerActive = false;
    bool _manualPaused = false;
    bool _autoPaused = false;
    bool _pausedByBattery = false;
    bool _sessionLocked = false;
    bool _systemSuspended = false;
    bool _displayOff = false;
    HPOWERNOTIFY _displayPowerNotify = nullptr;
    bool _backgroundStarted = false;
    bool _importsCleaned = false;
    bool _sessionRegistered = false;
    bool _wallpaperLoaded = false;
    bool _wallpaperError = false;
    bool _attachTimedOut = false;
    bool _canPersistSettings = true;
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
        if (argc >= 2 && wcscmp(argv[1], L"--probe-crop") == 0) {
            if (argc != 3) {
                // Exact contract: "--probe-crop <video path>". Report misuse instead of silently
                // probing an empty path.
                LocalFree(argv);
                return 2;
            }
            std::wstring path(argv[2]);
            LocalFree(argv);
            return leapaper::RunBorderCropProbeSubprocess(path);
        }
        if (argc >= 2 && wcscmp(argv[1], L"--optimize-video") == 0) {
            const int rc = leapaper::RunVideoOptimizeSubprocess(argc, argv);
            LocalFree(argv);
            return rc;
        }
        if (argc >= 2 && wcscmp(argv[1], L"--pick-video") == 0) {
            HWND ownerHwnd = nullptr;
            if (argc != 4 || !leapaper::ParsePickerOwner(argv[2], ownerHwnd)) {
                LocalFree(argv);
                return 1;
            }
            std::wstring lang(argv[3]);
            LocalFree(argv);
            return leapaper::RunVideoFilePickerSubprocess(ownerHwnd, lang);
        }
        LocalFree(argv);
    }

    HANDLE hMutex = CreateMutexW(nullptr, TRUE, L"Local\\Leapaper.Native.SingleInstance");
    const DWORD mutexErr = GetLastError();
    if (mutexErr == ERROR_ALREADY_EXISTS || (!hMutex && mutexErr == ERROR_ACCESS_DENIED)) {
        // The first instance creates its tray window a few tens of milliseconds after taking the
        // mutex, so a second launch (double click, startup entry, scheduled task) must retry
        // briefly instead of dropping the wake request silently.
        HWND existing = nullptr;
        for (int attempt = 0; attempt < 30 && !existing; ++attempt) {
            existing = FindWindowW(L"LeapaperTrayOwnerClass", L"LeapaperTray");
            if (!existing) Sleep(100);
        }
        if (existing) {
            // This launch came from the user, so it holds the foreground right; the running
            // instance does not, and its SetForegroundWindow() would only flash the taskbar button.
            // Hand the right over before waking it (a no-op if this process cannot grant it).
            DWORD existingPid = 0;
            GetWindowThreadProcessId(existing, &existingPid);
            if (existingPid) AllowSetForegroundWindow(existingPid);
        }
        const bool delivered = existing && PostMessageW(existing, leapaper::WM_WAKE_SETTINGS, 0, 0);
        if (hMutex) CloseHandle(hMutex);
        // Distinguishable exit code for scripts/task schedulers: 0 = wake delivered.
        return delivered ? 0 : 2;
    }

    if (!hMutex) return 1;
    const HRESULT coHr = CoInitializeEx(nullptr, COINIT_APARTMENTTHREADED);
    if (FAILED(coHr)) {
        CloseHandle(hMutex);
        return 1;
    }

    int result = 1;
    {
        leapaper::LeapaperApp app(hInst);
        if (app.Initialize()) {
            MSG msg{};
            BOOL messageResult = 0;
            while ((messageResult = GetMessageW(&msg, nullptr, 0, 0)) > 0) {
                TranslateMessage(&msg);
                DispatchMessageW(&msg);
            }
            if (messageResult == 0) result = static_cast<int>(msg.wParam);
        }
        app.Shutdown();
    }

    CoUninitialize();
    CloseHandle(hMutex);
    return result;
}
