#pragma once
#include <windows.h>
#include <atomic>
#include <cstdint>
#include <filesystem>
#include <memory>
#include <unordered_map>
#include <unordered_set>
#include <utility>
#include <vector>

struct IAppVisibility;

namespace leapaper { struct TapMonitorEntry; }

namespace leapaper {

enum class TaskbarStyle : int {
    Normal = 0,
    Clear = 1,
    Blur = 2,
    Acrylic = 3,
    Opaque = 4
};

enum class TaskbarIconStyle : int {
    Auto = 0,
    Light = 1,
    Dark = 2
};

struct TaskbarConfig {
    bool enabled = true;
    TaskbarStyle desktopStyle = TaskbarStyle::Blur;
    bool dynamicMaximized = false;
    TaskbarStyle maximizedStyle = TaskbarStyle::Acrylic;
    bool dynamicStart = false;
    TaskbarStyle startStyle = TaskbarStyle::Acrylic;
    TaskbarIconStyle iconStyle = TaskbarIconStyle::Auto;
    bool hideTaskbarLine = true;
    bool operator==(const TaskbarConfig&) const = default;
};

class TaskbarManager {
public:
    TaskbarManager() = default;
    ~TaskbarManager();

    TaskbarManager(const TaskbarManager&) = delete;
    TaskbarManager& operator=(const TaskbarManager&) = delete;

    bool Initialize(HWND ownerHwnd, HWND ignoreWallpaperHwnd, UINT startVisibilityMsg, UINT tapAttachedMsg, const TaskbarConfig& config);
    void Shutdown();

    bool NeedsDynamicMaxHooks() const { return _initialized && _config.enabled && _config.dynamicMaximized; }
    bool NeedsDynamicStartHooks() const { return _initialized && _config.enabled && _config.dynamicStart; }
    void HandleWinEvent(DWORD event, HWND hwnd, LONG idObject, LONG idChild);

    void ApplyConfig(const TaskbarConfig& config);
    void OnTaskbarCreated();
    void OnTapAttached();
    void OnDisplayChange();
    void OnSettingChange(UINT uiAction, LPARAM lParam);
    void OnSessionLockChanged(bool locked);
    void OnStartMenuVisibilityChanged(bool visible);
    void CheckExplorerAlive();
    void TickKeepAlive();
    bool NeedsKeepAliveTimer() const;
    UINT KeepAliveIntervalMs() const;

private:
    enum class TaskbarType {
        Unknown,
        Classic,
        Mixed,
        XAML
    };

    struct TaskbarInfo {
        HWND taskbarWindow = nullptr;
        HWND workerWWindow = nullptr;
        HWND innerXamlContent = nullptr;
        HWND peekWindow = nullptr;
    };

    struct MonitorInfo {
        TaskbarInfo taskbar;
        std::unordered_set<HWND> maximizedWindows;
    };

    struct Appearance {
        TaskbarStyle style = TaskbarStyle::Normal;
        bool showLine = true;
    };

    enum ACCENT_STATE : int {
        ACCENT_DISABLED = 0,
        ACCENT_ENABLE_GRADIENT = 1,
        ACCENT_ENABLE_TRANSPARENTGRADIENT = 2,
        ACCENT_ENABLE_BLURBEHIND = 3,
        ACCENT_ENABLE_ACRYLICBLURBEHIND = 4,
        ACCENT_ENABLE_HOSTBACKDROP = 5,
        ACCENT_INVALID_STATE = 6
    };

    struct ACCENT_POLICY {
        ACCENT_STATE AccentState;
        UINT AccentFlags;
        DWORD GradientColor; // 0xAABBGGRR
        LONG AnimationId;
    };

    struct WINDOWCOMPOSITIONATTRIBDATA {
        DWORD Attrib; // WCA_ACCENT_POLICY = 19
        PVOID pvData;
        SIZE_T cbData;
    };

    using PFN_SetWindowCompositionAttribute = BOOL(WINAPI*)(HWND, const WINDOWCOMPOSITIONATTRIBDATA*);

    class StartVisibilitySink;
    struct TapAttachContext;
    struct TapAttachWorkerArg;

    void ResetState();
    void ReturnToStock(bool hostExiting = false);
    void RefreshAllAttributes(bool force = false);
    void RefreshAttribute(HMONITOR mon, MonitorInfo& info, bool force);
    Appearance ResolveAppearance(HMONITOR mon, const MonitorInfo& info) const;
    void ApplyAccentToTaskbar(HWND taskbarHwnd, const Appearance& app, bool force);
    void ApplyTaskbarLineVisibility(const TaskbarInfo& info, bool show);
    void ApplyAeroPeekVisibility(const TaskbarInfo& info, bool show);

    // Windows 11 XAML TAP IPC & async attachment
    bool InitTapIpc();
    void ShutdownTapIpc();
    void EnsureTapReadyEventForPid(DWORD explorerPid);
    bool SyncExplorerTapState(bool throttled);
    bool EnsureXamlTapAttached(DWORD explorerPid);
    void PushTapState(const Appearance& app, bool restoreAll, bool force = false, bool hostExiting = false,
                      const std::vector<TapMonitorEntry>* monitorEntries = nullptr);
    static DWORD WINAPI TapAttachThreadProc(LPVOID param);

    void InsertTaskbar(HMONITOR mon, HWND hwnd);
    void InsertWindow(HWND hwnd, bool refresh);
    void RemoveWindowFromAll(HWND hwnd, bool refresh);
    void ScanMaximizedWindows();
    void PruneInvalidMaximizedWindows();
    size_t TotalMaximizedCount() const;
    bool IsTrackedMaximized(HWND hwnd) const;
    bool IsTrackedUserWindow(HWND hwnd) const;
    HMONITOR GetTaskbarMonitor(HWND taskbarHwnd) const;
    TaskbarType DetectTaskbarType(HWND taskbarHwnd) const;
    HMONITOR QueryStartMenuMonitor() const;

    void SyncDynamicSubscriptions();
    bool QueryAppVisibilityLauncherOpen(bool& outVisible) const;
    bool IsDesktopShellWindow(HWND hwnd) const;
    bool IsStartMenuHwndStillVisible() const;
    bool IsStartOrShellTransientWindow(HWND hwnd) const;
    bool IsStartMenuWindow(HWND hwnd, bool requireOnScreen = false);
    bool IsStartMenuVisibleNow() const;
    void SetStartMenuOpenState(bool open, HMONITOR mon, HWND startHwnd, bool refresh);
    void StartStartMenuGuardTimer();
    void StopStartMenuGuardTimer();
    void ScheduleTransitionReassert();
    void CancelTransitionReassert();
    void InitAppVisibility();
    void ShutdownAppVisibility();

    static void CALLBACK StartMenuGuardTimerProc(HWND hwnd, UINT msg, UINT_PTR idEvent, DWORD time);
    static void CALLBACK TransitionReassertTimerProc(HWND hwnd, UINT msg, UINT_PTR idEvent, DWORD time);

    static inline TaskbarManager* s_instance = nullptr;

    PFN_SetWindowCompositionAttribute _setWCA = nullptr;
    HWND _ownerHwnd = nullptr;
    HWND _ignoreWallpaperHwnd = nullptr;
    UINT _startVisibilityMsg = 0;
    UINT _tapAttachedMsg = 0;
    TaskbarConfig _config{};

    bool _initialized = false;
    bool _sessionLocked = false;
    bool _peekActive = false;
    bool _startMenuOpen = false;
    bool _resetting = false;
    bool _isWindows11 = false;
    bool _isWin11XamlBuild = false;
    bool _isTaskbarDark = true;
    std::shared_ptr<TapAttachContext> _tapCtx;
    std::filesystem::path _tapSrcDllPath;
    uint64_t _tapSessionId = 0;
    uint64_t _tapDllHash = 0;
    uint32_t _tapGeneration = 0;
    uint32_t _tapForceNonce = 0;
    DWORD _tapReadyEvtPid = 0;
    bool _tapIpcExisted = false;
    ULONGLONG _nextTapRetryTick = 0;
    TaskbarType _taskbarType = TaskbarType::Unknown;

    HANDLE _tapMap = nullptr;
    void* _tapView = nullptr;
    HANDLE _tapUpdateEvt = nullptr;
    HANDLE _tapReadyEvt = nullptr;
    HANDLE _tapRestoredEvt = nullptr;
    HANDLE _tapStopEvt = nullptr;
    HANDLE _tapAttachThread = nullptr;

    HMONITOR _startMonitor = nullptr;
    HWND _startMenuHwnd = nullptr;
    ULONGLONG _startOpenedTick = 0;
    uint8_t _startStaleTicks = 0;
    bool _startGuardTimerActive = false;
    bool _reassertTimerActive = false;

    std::unordered_map<HMONITOR, MonitorInfo> _taskbars;
    std::unordered_set<HWND> _normalTaskbars;
    std::unordered_map<HWND, std::pair<ACCENT_STATE, DWORD>> _lastAccentPolicy;
    IAppVisibility* _appVisibility = nullptr;
    DWORD _appVisibilityCookie = 0;
};

} // namespace leapaper
