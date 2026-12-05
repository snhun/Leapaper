#pragma once
#include <windows.h>
#include <atomic>
#include <cstdint>
#include <filesystem>
#include <memory>
#include <span>
#include <vector>

struct IAppVisibility;

namespace leapaper { struct TapMonitorEntry; }

namespace leapaper {

enum class TaskbarStyle : int {
    Normal = 0,
    Clear = 1,
    Blur = 2,
    Acrylic = 3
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
    TaskbarIconStyle iconStyle = TaskbarIconStyle::Light;
    bool hideTaskbarLine = true;
    bool operator==(const TaskbarConfig&) const = default;
};

class TaskbarManager {
public:
    TaskbarManager() = default;
    ~TaskbarManager();

    TaskbarManager(const TaskbarManager&) = delete;
    TaskbarManager& operator=(const TaskbarManager&) = delete;

    bool Initialize(HWND ownerHwnd, UINT startVisibilityMsg, UINT tapAttachedMsg, const TaskbarConfig& config);
    void Shutdown(bool endingSession = false);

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
    void TickKeepAlive();
    bool NeedsKeepAliveTimer() const;
    UINT KeepAliveIntervalMs() const;

private:
    struct MonitorInfo {
        HMONITOR monitor = nullptr;
        HWND taskbarWindow = nullptr;
        std::vector<HWND> maximizedWindows;
    };

    struct Appearance {
        TaskbarStyle style = TaskbarStyle::Normal;
        bool showLine = true;
    };

    class StartVisibilitySink;
    struct TapAttachContext;
    struct TapAttachWorkerArg;

    void ResetState(bool attach = true);
    void ReturnToStock(bool hostExiting = false);
    void RefreshAllAttributes(bool force = false);
    Appearance ResolveAppearance(HMONITOR mon, const MonitorInfo& info) const;

    // Windows 11 XAML TAP IPC & async attachment
    bool InitTapIpc();
    void ShutdownTapIpc();
    void ReapAttachThreads();
    // Bounded wait for in-flight attach workers, then close their handles. Returns false when the
    // budget expired with a worker still running: the caller proceeds anyway, because workers own
    // duplicated handles and never dereference this manager.
    bool WaitForAttachWorkers(DWORD budgetMs);
    void EnsureTapReadyEventForPid(DWORD explorerPid);
    bool IsTapAttachedFor(DWORD explorerPid) const;
    // Whether a call pushes the current style into the shared state before the attach attempt.
    // The old publishState/publishBeforeAttach bool pair meant "not really a bool" and was easy
    // to flip by mistake, so both parameters are now one named policy.
    // Always: publish even when a generation was already published by the caller.
    // OnFirstPush: publish only while nothing has been published yet (_tapGeneration == 0).
    enum class PublishPolicy { Always, OnFirstPush };

    bool SyncExplorerTapState(bool throttled, PublishPolicy publish = PublishPolicy::Always);
    bool EnsureXamlTapAttached(DWORD explorerPid, PublishPolicy publish = PublishPolicy::Always);
    void PushTapState(const Appearance& app, bool restoreAll, bool force = false, bool hostExiting = false,
                      std::span<const TapMonitorEntry> monitorEntries = {});
    static DWORD WINAPI TapAttachThreadProc(LPVOID param);

    MonitorInfo* FindTaskbar(HMONITOR mon);
    const MonitorInfo* FindTaskbar(HMONITOR mon) const;
    void InsertTaskbar(HMONITOR mon, HWND hwnd);
    bool InsertWindow(HWND hwnd, bool refresh);
    bool RemoveWindowFromAll(HWND hwnd, bool refresh);
    static BOOL CALLBACK EnumMaximizedWindowsProc(HWND hwnd, LPARAM lParam);
    void ScanMaximizedWindows();
    bool PruneInvalidMaximizedWindows();
    bool IsTrackedMaximized(HWND hwnd) const;
    bool IsTrackedUserWindow(HWND hwnd) const;
    HMONITOR GetTaskbarMonitor(HWND taskbarHwnd, bool autoHide) const;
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

    HWND _ownerHwnd = nullptr;
    UINT _startVisibilityMsg = 0;
    TaskbarConfig _config{};

    bool _initialized = false;
    bool _sessionLocked = false;
    bool _peekActive = false;
    bool _startMenuOpen = false;
    bool _showingDesktop = false;
    bool _resetting = false;
    bool _isTaskbarDark = true;
    std::shared_ptr<TapAttachContext> _tapCtx;
    std::filesystem::path _tapSrcDllPath;
    uint64_t _tapSessionId = 0;
    uint64_t _tapDllHash = 0;
    uint32_t _tapGeneration = 0;
    uint32_t _tapForceNonce = 0;
    DWORD _tapReadyEvtPid = 0;
    bool _tapIpcExisted = false;
    bool _tapIpcFailureLogged = false;
    ULONGLONG _nextTapRetryTick = 0;

    HANDLE _tapMap = nullptr;
    void* _tapView = nullptr;
    HANDLE _tapUpdateEvt = nullptr;
    HANDLE _tapLegacyUpdateEvt = nullptr;
    HANDLE _tapPreviousUpdateEvt = nullptr;
    bool _tapPreviousNotified = false;
    HANDLE _tapReadyEvt = nullptr;
    HANDLE _tapRestoredEvt = nullptr;
    HANDLE _tapSessionRestoredEvt = nullptr;
    HANDLE _tapStopEvt = nullptr;
    std::vector<HANDLE> _tapAttachThreads;

    HMONITOR _startMonitor = nullptr;
    HWND _startMenuHwnd = nullptr;
    ULONGLONG _startOpenedTick = 0;
    uint8_t _startStaleTicks = 0;
    bool _startGuardTimerActive = false;
    bool _reassertTimerActive = false;

    std::vector<MonitorInfo> _taskbars;
    IAppVisibility* _appVisibility = nullptr;
    DWORD _appVisibilityCookie = 0;
};

} // namespace leapaper
