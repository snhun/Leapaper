#include "taskbar_manager.h"
#include "taskbar_tap_ipc.h"
#include "settings_store.h"
#include "win_utils.h"
#include <dwmapi.h>
#include <shellapi.h>
#include <shlobj.h>
#include <shobjidl.h>
#include <algorithm>
#include <atomic>
#include <cmath>
#include <cwchar>
#include <filesystem>

namespace fs = std::filesystem;

namespace leapaper {

namespace {

constexpr DWORD kWcaAccentPolicy = 19;
constexpr DWORD kEventSystemPeekStart = 0x0021;
constexpr DWORD kEventSystemPeekEnd = 0x0022;
constexpr UINT_PTR kStartMenuGuardTimerId = 0x5442u;
constexpr UINT_PTR kTransitionReassertTimerId = 0x5443u;

static bool IsTaskbarDarkTheme() {
    return ReadPersonalizeIsDark(L"SystemUsesLightTheme", true);
}

static bool ClassNameEquals(HWND hwnd, const wchar_t* target) {
    wchar_t buf[64]{};
    int n = GetClassNameW(hwnd, buf, 64);
    return n > 0 && wcscmp(buf, target) == 0;
}

static bool IsExplorerWindow(HWND hwnd) {
    DWORD pid = 0;
    GetWindowThreadProcessId(hwnd, &pid);
    return IsProcessImageName(pid, L"explorer.exe");
}

struct AutoHideMonitorCtx {
    HWND target = nullptr;
    HMONITOR found = nullptr;
};

static BOOL CALLBACK EnumMonitorAutoHideProc(HMONITOR hMon, HDC, LPRECT lprcMon, LPARAM lParam) {
    auto* ctx = reinterpret_cast<AutoHideMonitorCtx*>(lParam);
    constexpr UINT kEdges[4] = { ABE_BOTTOM, ABE_TOP, ABE_LEFT, ABE_RIGHT };
    for (UINT edge : kEdges) {
        APPBARDATA abd{};
        abd.cbSize = sizeof(abd);
        abd.uEdge = edge;
        abd.rc = *lprcMon;
        HWND bar = reinterpret_cast<HWND>(SHAppBarMessage(ABM_GETAUTOHIDEBAREX, &abd));
        if (bar == ctx->target) {
            ctx->found = hMon;
            return FALSE;
        }
    }
    return TRUE;
}

static BOOL CALLBACK CountXamlIslandsProc(HWND hwnd, LPARAM lParam) {
    if (ClassNameEquals(hwnd, L"Windows.UI.Composition.DesktopWindowContentBridge")) {
        wchar_t title[64]{};
        if (GetWindowTextW(hwnd, title, 64) > 0 && wcscmp(title, L"DesktopWindowXamlSource") == 0) {
            auto* count = reinterpret_cast<uint32_t*>(lParam);
            ++(*count);
        }
    }
    return TRUE;
}

static BOOL CALLBACK CollectTopWindowsProc(HWND hwnd, LPARAM lParam) {
    auto* list = reinterpret_cast<std::vector<HWND>*>(lParam);
    list->push_back(hwnd);
    return TRUE;
}

static DWORD ArgbToAbgr(uint32_t argb) {
    uint32_t a = (argb >> 24) & 0xFFu;
    uint32_t r = (argb >> 16) & 0xFFu;
    uint32_t g = (argb >> 8) & 0xFFu;
    uint32_t b = argb & 0xFFu;
    return (a << 24) | (b << 16) | (g << 8) | r;
}

} // namespace

class TaskbarManager::StartVisibilitySink final : public IAppVisibilityEvents {
public:
    StartVisibilitySink(HWND targetHwnd, UINT msgId) : _targetHwnd(targetHwnd), _msgId(msgId) {}

    HRESULT STDMETHODCALLTYPE QueryInterface(REFIID riid, void** ppvObject) override {
        if (!ppvObject) return E_POINTER;
        if (riid == IID_IUnknown || riid == __uuidof(IAppVisibilityEvents)) {
            *ppvObject = static_cast<IAppVisibilityEvents*>(this);
            AddRef();
            return S_OK;
        }
        *ppvObject = nullptr;
        return E_NOINTERFACE;
    }

    ULONG STDMETHODCALLTYPE AddRef() override { return ++_refCount; }
    ULONG STDMETHODCALLTYPE Release() override {
        ULONG c = --_refCount;
        if (c == 0) delete this;
        return c;
    }

    HRESULT STDMETHODCALLTYPE AppVisibilityOnMonitorChanged(HMONITOR, MONITOR_APP_VISIBILITY, MONITOR_APP_VISIBILITY) override {
        return S_OK;
    }

    HRESULT STDMETHODCALLTYPE LauncherVisibilityChange(BOOL currentVisibleState) override {
        if (_targetHwnd && _msgId) {
            PostMessageW(_targetHwnd, _msgId, currentVisibleState ? 1 : 0, 0);
        }
        return S_OK;
    }

private:
    std::atomic<ULONG> _refCount{ 1 };
    HWND _targetHwnd = nullptr;
    UINT _msgId = 0;
};

TaskbarManager::~TaskbarManager() {
    Shutdown();
}

void TaskbarManager::EnsureTapReadyEventForPid(DWORD explorerPid) {
    if (!explorerPid) return;
    if (_tapReadyEvt && _tapReadyEvtPid == explorerPid) return;
    if (_tapReadyEvt) {
        CloseHandle(_tapReadyEvt);
        _tapReadyEvt = nullptr;
    }
    wchar_t readyEvtName[128]{};
    FormatTapReadyEventName(_tapDllHash, explorerPid, readyEvtName, 128);
    _tapReadyEvt = CreateEventW(nullptr, TRUE, FALSE, readyEvtName);
    _tapReadyEvtPid = _tapReadyEvt ? explorerPid : 0;
}

bool TaskbarManager::InitTapIpc() {
    if (_tapMap) return true;
    _tapSrcDllPath = GetAppRoot() / L"LeapaperTaskbarTAP.dll";
    _tapDllHash = ComputeFileFnv64(_tapSrcDllPath.c_str());
    _tapMap = CreateFileMappingW(INVALID_HANDLE_VALUE, nullptr, PAGE_READWRITE, 0, sizeof(TapSharedState), kTapIpcMapName);
    if (!_tapMap) return false;
    _tapIpcExisted = (GetLastError() == ERROR_ALREADY_EXISTS);
    _tapView = MapViewOfFile(_tapMap, FILE_MAP_ALL_ACCESS, 0, 0, sizeof(TapSharedState));
    if (!_tapView) {
        CloseHandle(_tapMap);
        _tapMap = nullptr;
        return false;
    }
    _tapUpdateEvt   = CreateEventW(nullptr, FALSE, FALSE, kTapUpdateEvtName);
    _tapRestoredEvt = CreateEventW(nullptr, TRUE, FALSE, kTapRestoredEvtName);
    _tapStopEvt     = CreateEventW(nullptr, TRUE, FALSE, nullptr);

    auto* st = reinterpret_cast<volatile TapSharedState*>(_tapView);
    if (_tapIpcExisted && st->version == kTapIpcVersion) {
        _tapGeneration = (st->generation + 1u) & ~1u; // align to even Seqlock generation
    } else {
        _tapGeneration = 0;
    }
    _tapSessionId = (static_cast<uint64_t>(GetCurrentProcessId()) << 32) | (GetTickCount64() & 0xFFFFFFFFull);
    if (_tapSessionId == 0) _tapSessionId = 1;

    // Defer actual shared-memory writes to PushTapState() so every update uses the Seqlock protocol.
    return true;
}

struct TaskbarManager::TapAttachContext {
    std::atomic<bool> xamlTapActive{ false };
    std::atomic<uint64_t> activeAttachToken{ 0 };
    std::atomic<uint64_t> nextAttachToken{ 0 };
    std::atomic<bool> shuttingDown{ false };
    std::atomic<DWORD> tapExplorerPid{ 0 };
    std::atomic<DWORD> targetExplorerPid{ 0 };
    std::atomic<uint32_t> consecutiveFailures{ 0 };
    HWND ownerHwnd = nullptr;
    UINT tapAttachedMsg = 0;

    bool IsAttachInProgress() const {
        return activeAttachToken.load(std::memory_order_acquire) != 0;
    }
};

void TaskbarManager::ShutdownTapIpc() {
    if (_tapCtx) {
        _tapCtx->shuttingDown.store(true);
    }
    if (_tapStopEvt) SetEvent(_tapStopEvt);
    if (_tapAttachThread) {
        WaitForSingleObject(_tapAttachThread, 3000);
        CloseHandle(_tapAttachThread);
        _tapAttachThread = nullptr;
    }
    if (_tapView) { UnmapViewOfFile(_tapView); _tapView = nullptr; }
    if (_tapMap) { CloseHandle(_tapMap); _tapMap = nullptr; }
    if (_tapUpdateEvt) { CloseHandle(_tapUpdateEvt); _tapUpdateEvt = nullptr; }
    if (_tapReadyEvt) { CloseHandle(_tapReadyEvt); _tapReadyEvt = nullptr; }
    _tapReadyEvtPid = 0;
    if (_tapRestoredEvt) { CloseHandle(_tapRestoredEvt); _tapRestoredEvt = nullptr; }
    if (_tapStopEvt) { CloseHandle(_tapStopEvt); _tapStopEvt = nullptr; }
    if (_tapCtx) {
        _tapCtx->xamlTapActive.store(false);
        _tapCtx->activeAttachToken.store(0);
        _tapCtx->tapExplorerPid.store(0);
    }
}

struct TaskbarManager::TapAttachWorkerArg {
    std::shared_ptr<TaskbarManager::TapAttachContext> ctx;
    fs::path srcDllPath;
    DWORD explorerPid = 0;
    uint64_t dllHash = 0;
    uint64_t attachToken = 0;
    bool waitOldRetire = false;
    HANDLE dupStopEvt = nullptr;
    HANDLE dupReadyEvt = nullptr;
    HANDLE dupRestoredEvt = nullptr;

    ~TapAttachWorkerArg() {
        if (dupStopEvt) CloseHandle(dupStopEvt);
        if (dupReadyEvt) CloseHandle(dupReadyEvt);
        if (dupRestoredEvt) CloseHandle(dupRestoredEvt);
    }
};

DWORD WINAPI TaskbarManager::TapAttachThreadProc(LPVOID param) {
    std::unique_ptr<TapAttachWorkerArg> arg(reinterpret_cast<TapAttachWorkerArg*>(param));
    if (arg && arg->ctx) {
        auto finishToken = [&arg]() {
            uint64_t expected = arg->attachToken;
            arg->ctx->activeAttachToken.compare_exchange_strong(expected, 0, std::memory_order_acq_rel);
        };
        auto isStale = [&arg]() {
            return arg->ctx->shuttingDown.load() ||
                   arg->ctx->targetExplorerPid.load() != arg->explorerPid ||
                   arg->ctx->activeAttachToken.load(std::memory_order_acquire) != arg->attachToken;
        };
        const fs::path& srcDll = arg->srcDllPath;
        std::error_code ec;
        if (srcDll.empty() || !fs::exists(srcDll, ec)) {
            arg->ctx->consecutiveFailures.fetch_add(1, std::memory_order_acq_rel);
            AppendLog(L"TaskbarManager: LeapaperTaskbarTAP.dll not found next to Leapaper.exe.");
            finishToken();
            return 0;
        }

        const auto srcSize = fs::file_size(srcDll, ec);
        fs::path stageDll = srcDll;

        wchar_t tempDir[MAX_PATH]{};
        DWORD tempLen = GetTempPathW(MAX_PATH, tempDir);
        if (tempLen > 0 && tempLen < MAX_PATH) {
            fs::path stageDir = fs::path(tempDir) / L"Leapaper";
            fs::create_directories(stageDir, ec);

            wchar_t hexHash[24]{};
            swprintf_s(hexHash, L"%016llx", static_cast<unsigned long long>(arg->dllHash));
            const std::wstring stagedName = std::wstring(L"LeapaperTaskbarTAP_") + hexHash + L".dll";
            fs::path candidate = stageDir / stagedName;

            for (const auto& entry : fs::directory_iterator(stageDir, ec)) {
                std::error_code fEc;
                if (!entry.is_regular_file(fEc) || fEc) continue;
                const std::wstring fn = entry.path().filename().wstring();
                if (fn.rfind(L"LeapaperTaskbarTAP", 0) == 0 && entry.path().extension() == L".dll" && fn != stagedName) {
                    std::error_code rmEc;
                    fs::remove(entry.path(), rmEc);
                }
            }

            ec.clear();
            if (fs::exists(candidate, ec) && fs::file_size(candidate, ec) == srcSize &&
                ComputeFileFnv64(candidate.c_str()) == arg->dllHash) {
                stageDll = candidate;
            } else {
                ec.clear();
                if (fs::copy_file(srcDll, candidate, fs::copy_options::overwrite_existing, ec)) {
                    stageDll = candidate;
                }
            }
        }

        if (arg->waitOldRetire && arg->dupRestoredEvt && arg->dupStopEvt && !isStale()) {
            // Give any retiring older TAP DLL build a brief window to restore & unadvise before hot-swapping.
            HANDLE retireHandles[2]{ arg->dupStopEvt, arg->dupRestoredEvt };
            if (WaitForMultipleObjects(2, retireHandles, FALSE, 250) == WAIT_OBJECT_0 || isStale()) {
                finishToken();
                return 0;
            }
        }

        HWND mainBar = FindWindowW(L"Shell_TrayWnd", nullptr);
        DWORD barPid = 0;
        DWORD barTid = mainBar ? GetWindowThreadProcessId(mainBar, &barPid) : 0;
        if (!barTid || barPid != arg->explorerPid || isStale()) {
            finishToken();
            return 0;
        }

        HMODULE hTap = LoadLibraryW(stageDll.c_str());
        if (!hTap) {
            arg->ctx->consecutiveFailures.fetch_add(1, std::memory_order_acq_rel);
            AppendLog(L"TaskbarManager: Failed to load " + stageDll.wstring() + L", err=" + std::to_wstring(GetLastError()));
            finishToken();
            return 0;
        }
        auto hookProc = reinterpret_cast<HOOKPROC>(GetProcAddress(hTap, "LeapaperTapHookProc"));
        if (!hookProc) {
            FreeLibrary(hTap);
            arg->ctx->consecutiveFailures.fetch_add(1, std::memory_order_acq_rel);
            AppendLog(L"TaskbarManager: LeapaperTapHookProc export missing in " + stageDll.wstring() +
                      L" (size=" + std::to_wstring(srcSize) + L").");
            finishToken();
            return 0;
        }

        HHOOK hHook = SetWindowsHookExW(WH_CALLWNDPROC, hookProc, hTap, barTid);
        if (!hHook) {
            FreeLibrary(hTap);
            arg->ctx->consecutiveFailures.fetch_add(1, std::memory_order_acq_rel);
            AppendLog(L"TaskbarManager: SetWindowsHookExW failed, err=" + std::to_wstring(GetLastError()));
            finishToken();
            return 0;
        }

        DWORD_PTR msgRes = 0;
        SendMessageTimeoutW(mainBar, WM_NULL, 0, 0, SMTO_ABORTIFHUNG, 250, &msgRes);
        SendMessageTimeoutW(mainBar, WM_GETTEXTLENGTH, 0, 0, SMTO_ABORTIFHUNG, 250, &msgRes);

        bool ready = false;
        HANDLE waitHandles[2]{ arg->dupStopEvt, arg->dupReadyEvt };
        const DWORD waitCount = (arg->dupStopEvt && arg->dupReadyEvt) ? 2u : 0u;
        const DWORD phaseTimeouts[3] = { 500u, 1500u, 10000u };
        for (int phase = 0; phase < 3 && waitCount == 2u && !isStale(); ++phase) {
            if (phase > 0) {
                SendMessageTimeoutW(mainBar, WM_NULL, 0, 0, SMTO_ABORTIFHUNG, 250, &msgRes);
                SendMessageTimeoutW(mainBar, WM_GETTEXTLENGTH, 0, 0, SMTO_ABORTIFHUNG, 250, &msgRes);
            }
            DWORD res = WaitForMultipleObjects(waitCount, waitHandles, FALSE, phaseTimeouts[phase]);
            if (res == WAIT_OBJECT_0 || isStale()) {
                break;
            }
            if (res == WAIT_OBJECT_0 + 1) {
                ready = true;
                break;
            }
        }

        UnhookWindowsHookEx(hHook);
        FreeLibrary(hTap);

        if (ready && !isStale()) {
            arg->ctx->consecutiveFailures.store(0, std::memory_order_release);
            arg->ctx->tapExplorerPid.store(arg->explorerPid);
            arg->ctx->xamlTapActive.store(true);
            if (arg->ctx->ownerHwnd && arg->ctx->tapAttachedMsg && IsWindow(arg->ctx->ownerHwnd)) {
                PostMessageW(arg->ctx->ownerHwnd, arg->ctx->tapAttachedMsg, 0, 0);
            }
            AppendLog(L"TaskbarManager: LeapaperTaskbarTAP attached cleanly.");
        } else if (!isStale()) {
            arg->ctx->consecutiveFailures.fetch_add(1, std::memory_order_acq_rel);
            AppendLog(L"TaskbarManager: Timed out waiting for LeapaperTaskbarTAP ready signal.");
        }
        finishToken();
    }
    return 0;
}

bool TaskbarManager::EnsureXamlTapAttached(DWORD explorerPid) {
    if (!explorerPid || !InitTapIpc() || !_tapCtx) return false;
    if (_tapCtx->xamlTapActive.load() && _tapCtx->tapExplorerPid.load() == explorerPid) return true;

    // Bind Ready event to this specific explorerPid so restarted Explorer never inherits a stale ready signal (BUG-03)
    EnsureTapReadyEventForPid(explorerPid);
    const bool alreadyReady = (_tapReadyEvt && WaitForSingleObject(_tapReadyEvt, 0) == WAIT_OBJECT_0);
    if (!alreadyReady && _tapRestoredEvt) {
        ResetEvent(_tapRestoredEvt);
    }

    if (!_resetting) {
        Appearance initial{ _config.desktopStyle, !_config.hideTaskbarLine };
        PushTapState(initial, !_config.enabled, true);
    }

    if (alreadyReady) {
        _tapCtx->tapExplorerPid.store(explorerPid);
        _tapCtx->xamlTapActive.store(true);
        return true;
    }

    const uint64_t newToken = _tapCtx->nextAttachToken.fetch_add(1, std::memory_order_relaxed) + 1;
    uint64_t expectedZero = 0;
    if (!_tapCtx->activeAttachToken.compare_exchange_strong(expectedZero, newToken, std::memory_order_acq_rel)) {
        return false;
    }

    if (_tapAttachThread) {
        CloseHandle(_tapAttachThread);
        _tapAttachThread = nullptr;
    }
    if (_tapStopEvt) ResetEvent(_tapStopEvt);
    _tapCtx->targetExplorerPid.store(explorerPid);

    auto arg = std::make_unique<TapAttachWorkerArg>();
    arg->ctx = _tapCtx;
    arg->srcDllPath = _tapSrcDllPath;
    arg->explorerPid = explorerPid;
    arg->dllHash = _tapDllHash;
    arg->attachToken = newToken;
    arg->waitOldRetire = _tapIpcExisted;
    _tapIpcExisted = false;
    HANDLE curProc = GetCurrentProcess();
    if (_tapStopEvt) DuplicateHandle(curProc, _tapStopEvt, curProc, &arg->dupStopEvt, 0, FALSE, DUPLICATE_SAME_ACCESS);
    if (_tapReadyEvt) DuplicateHandle(curProc, _tapReadyEvt, curProc, &arg->dupReadyEvt, 0, FALSE, DUPLICATE_SAME_ACCESS);
    if (_tapRestoredEvt) DuplicateHandle(curProc, _tapRestoredEvt, curProc, &arg->dupRestoredEvt, 0, FALSE, DUPLICATE_SAME_ACCESS);

    TapAttachWorkerArg* rawArg = arg.release();
    _tapAttachThread = CreateThread(nullptr, 0, TapAttachThreadProc, rawArg, 0, nullptr);
    if (!_tapAttachThread) {
        delete rawArg;
        uint64_t expected = newToken;
        _tapCtx->activeAttachToken.compare_exchange_strong(expected, 0, std::memory_order_acq_rel);
    }
    return false;
}

void TaskbarManager::PushTapState(const Appearance& app, bool restoreAll, bool force, bool hostExiting,
                                  const std::vector<TapMonitorEntry>* monitorEntries) {
    if (!_tapView) return;
    const uint32_t nextEnabled   = (_config.enabled && !restoreAll && !hostExiting) ? 1u : 0u;
    const uint32_t nextIsDark    = _isTaskbarDark ? 1u : 0u;
    const uint32_t nextIconStyle = nextEnabled ? static_cast<uint32_t>(_config.iconStyle) : static_cast<uint32_t>(TAP_ICON_AUTO);
    const uint32_t nextStyle     = static_cast<uint32_t>(app.style);
    const uint32_t nextBorder  = (restoreAll || hostExiting || app.showLine) ? 1u : 0u;
    const uint32_t nextRestore = (restoreAll || hostExiting) ? 1u : 0u;
    const uint32_t nextExiting = hostExiting ? 1u : 0u;
    const uint32_t nextMonCount = (!restoreAll && !hostExiting && monitorEntries)
        ? static_cast<uint32_t>(std::min<size_t>(monitorEntries->size(), kMaxTapMonitors))
        : 0u;

    auto* st = reinterpret_cast<volatile TapSharedState*>(_tapView);
    bool monitorsMatch = (st->monitorCount == nextMonCount);
    if (monitorsMatch && nextMonCount > 0) {
        for (uint32_t i = 0; i < nextMonCount; ++i) {
            const auto& m = (*monitorEntries)[i];
            if (st->monitors[i].taskbarHwnd != m.taskbarHwnd ||
                st->monitors[i].monitorId != m.monitorId ||
                st->monitors[i].style != m.style ||
                st->monitors[i].showBorder != m.showBorder) {
                monitorsMatch = false;
                break;
            }
        }
    }

    if (!force &&
        st->version == kTapIpcVersion &&
        st->hostPid == GetCurrentProcessId() &&
        st->sessionId == _tapSessionId &&
        st->expectedTapHash == _tapDllHash &&
        st->enabled == nextEnabled &&
        st->isDarkTheme == nextIsDark &&
        st->iconStyle == nextIconStyle &&
        st->style == nextStyle &&
        st->showBorder == nextBorder &&
        st->restoreAll == nextRestore &&
        st->hostExiting == nextExiting &&
        monitorsMatch &&
        _tapGeneration > 0) {
        return;
    }

    if (force) {
        ++_tapForceNonce;
        if (_tapForceNonce == 0) _tapForceNonce = 1;
    }

    // Odd/even Seqlock with full MemoryBarrier() for ARM64 weak memory model (P0-3)
    const uint32_t nextEven = (_tapGeneration + 2u) & ~1u;
    InterlockedExchange(reinterpret_cast<volatile LONG*>(&st->generation), static_cast<LONG>(nextEven - 1u));
    MemoryBarrier();
    st->version         = kTapIpcVersion;
    st->hostPid         = GetCurrentProcessId();
    st->hostHwnd        = static_cast<uint64_t>(reinterpret_cast<uintptr_t>(_ownerHwnd));
    st->sessionId       = _tapSessionId;
    st->expectedTapHash = _tapDllHash;
    st->forceNonce      = _tapForceNonce;
    st->enabled         = nextEnabled;
    st->isDarkTheme     = nextIsDark;
    st->iconStyle       = nextIconStyle;
    st->style           = nextStyle;
    st->showBorder      = nextBorder;
    st->restoreAll      = nextRestore;
    st->hostExiting     = nextExiting;
    st->monitorCount    = nextMonCount;
    for (uint32_t i = 0; i < nextMonCount; ++i) {
        const auto& m = (*monitorEntries)[i];
        st->monitors[i].taskbarHwnd = m.taskbarHwnd;
        st->monitors[i].monitorId   = m.monitorId;
        st->monitors[i].style       = m.style;
        st->monitors[i].showBorder  = m.showBorder;
    }
    MemoryBarrier();
    InterlockedExchange(reinterpret_cast<volatile LONG*>(&st->generation), static_cast<LONG>(nextEven));
    _tapGeneration  = nextEven;
    if (_tapUpdateEvt) SetEvent(_tapUpdateEvt);
}

bool TaskbarManager::Initialize(HWND ownerHwnd, HWND ignoreWallpaperHwnd, UINT startVisibilityMsg, UINT tapAttachedMsg, const TaskbarConfig& config) {
    if (_initialized) return true;

    HMODULE user32 = GetModuleHandleW(L"user32.dll");
    if (user32) {
        _setWCA = reinterpret_cast<PFN_SetWindowCompositionAttribute>(
            GetProcAddress(user32, "SetWindowCompositionAttribute"));
    }

    _ownerHwnd = ownerHwnd;
    _ignoreWallpaperHwnd = ignoreWallpaperHwnd;
    _startVisibilityMsg = startVisibilityMsg;
    _tapAttachedMsg = tapAttachedMsg;
    _config = config;
    const uint32_t winBuild = GetWindowsBuildNumber();
    _isWindows11 = (winBuild >= 22000u);
    _isWin11XamlBuild = (winBuild >= 22621u);
    _isTaskbarDark = IsTaskbarDarkTheme();
    _tapCtx = std::make_shared<TapAttachContext>();
    _tapCtx->ownerHwnd = ownerHwnd;
    _tapCtx->tapAttachedMsg = tapAttachedMsg;
    s_instance = this;
    _initialized = true;

    SyncDynamicSubscriptions();
    ResetState();
    return true;
}

void TaskbarManager::Shutdown() {
    if (!_initialized) return;

    StopStartMenuGuardTimer();
    CancelTransitionReassert();
    ShutdownAppVisibility();

    if (_tapRestoredEvt) ResetEvent(_tapRestoredEvt);
    ReturnToStock(true);
    if (_tapView && _tapCtx && _tapCtx->xamlTapActive.load() && _tapRestoredEvt) {
        WaitForSingleObject(_tapRestoredEvt, 250);
    }
    ShutdownTapIpc();
    _taskbars.clear();
    _normalTaskbars.clear();
    _lastAccentPolicy.clear();
    _initialized = false;
    if (s_instance == this) s_instance = nullptr;
}

bool TaskbarManager::NeedsKeepAliveTimer() const {
    if (!_initialized || !_config.enabled || _sessionLocked) return false;
    // On Windows 11 XAML, once TAP is attached, maximized windows and Explorer restarts
    // are tracked 100% event-driven (WinEvents + TaskbarCreated), so zero polling is needed.
    if (_taskbarType == TaskbarType::XAML && _tapCtx && _tapCtx->xamlTapActive.load()) {
        return false;
    }
    return true;
}

UINT TaskbarManager::KeepAliveIntervalMs() const {
    return 2500u;
}

void TaskbarManager::ApplyConfig(const TaskbarConfig& config) {
    if (_initialized && config == _config) return;
    const bool wasEnabled = _config.enabled;
    _config = config;
    if (!_initialized) return;

    if (_tapCtx) _tapCtx->consecutiveFailures.store(0, std::memory_order_release);
    _nextTapRetryTick = 0;
    SyncDynamicSubscriptions();

    if (!_config.enabled) {
        CancelTransitionReassert();
        if (wasEnabled || _taskbarType == TaskbarType::XAML) ReturnToStock(false);
        return;
    }

    if (_taskbars.empty()) {
        ResetState();
        return;
    }
    if (_startMenuOpen && !IsStartMenuVisibleNow()) {
        SetStartMenuOpenState(false, nullptr, nullptr, false);
    }
    if (_config.dynamicMaximized) {
        ScanMaximizedWindows();
    }

    if (SyncExplorerTapState(false)) {
        return;
    }
    RefreshAllAttributes(true);
    ScheduleTransitionReassert();
}

void TaskbarManager::OnTaskbarCreated() {
    if (!_initialized) return;
    CancelTransitionReassert();
    ShutdownAppVisibility();
    if (_tapCtx) {
        // Invalidate any in-flight worker before signaling stop so a timed-out worker cannot block or clobber new attaches (BUG-04)
        _tapCtx->targetExplorerPid.store(0);
        _tapCtx->activeAttachToken.store(0, std::memory_order_release);
        _tapCtx->xamlTapActive.store(false);
        _tapCtx->tapExplorerPid.store(0);
        _tapCtx->consecutiveFailures.store(0, std::memory_order_release);
    }
    _nextTapRetryTick = 0;
    if (_tapAttachThread) {
        if (_tapStopEvt) SetEvent(_tapStopEvt);
        WaitForSingleObject(_tapAttachThread, 1500);
        CloseHandle(_tapAttachThread);
        _tapAttachThread = nullptr;
    }
    if (_tapReadyEvt) {
        CloseHandle(_tapReadyEvt);
        _tapReadyEvt = nullptr;
        _tapReadyEvtPid = 0;
    }
    SyncDynamicSubscriptions();
    ResetState();
}

void TaskbarManager::OnTapAttached() {
    if (!_initialized) return;
    _lastAccentPolicy.clear();
    if (_config.enabled) {
        RefreshAllAttributes(true);
    } else {
        ReturnToStock(false);
    }
}

void TaskbarManager::OnDisplayChange() {
    if (!_initialized) return;
    if (_tapCtx) _tapCtx->consecutiveFailures.store(0, std::memory_order_release);
    _nextTapRetryTick = 0;
    ResetState();
}

void TaskbarManager::OnSettingChange(UINT uiAction, LPARAM lParam) {
    if (!_initialized) return;
    if (uiAction == SPI_SETWORKAREA) {
        ResetState();
    } else if (uiAction == 0 && _config.enabled && lParam != 0) {
        const wchar_t* section = reinterpret_cast<const wchar_t*>(lParam);
        if (_wcsicmp(section, L"ImmersiveColorSet") == 0) {
            _isTaskbarDark = IsTaskbarDarkTheme();
            RefreshAllAttributes(true);
        }
    }
}

void TaskbarManager::OnSessionLockChanged(bool locked) {
    _sessionLocked = locked;
    if (!_initialized) return;
    if (locked) {
        StopStartMenuGuardTimer();
        CancelTransitionReassert();
    } else if (_config.enabled) {
        ResetState();
    }
}

void TaskbarManager::StartStartMenuGuardTimer() {
    if (_startGuardTimerActive || !_ownerHwnd) return;
    // 150ms fallback hysteresis timer (2 ticks = 300ms max revert latency if IAppVisibility lags)
    if (SetTimer(_ownerHwnd, kStartMenuGuardTimerId, 150u, StartMenuGuardTimerProc) != 0) {
        _startGuardTimerActive = true;
    }
}

void TaskbarManager::StopStartMenuGuardTimer() {
    if (!_startGuardTimerActive) return;
    if (_ownerHwnd) KillTimer(_ownerHwnd, kStartMenuGuardTimerId);
    _startGuardTimerActive = false;
}

void TaskbarManager::ScheduleTransitionReassert() {
    if (!_ownerHwnd || _taskbarType != TaskbarType::XAML || _sessionLocked) return;
    if (SetTimer(_ownerHwnd, kTransitionReassertTimerId, 220u, TransitionReassertTimerProc) != 0) {
        _reassertTimerActive = true;
    }
}

void TaskbarManager::CancelTransitionReassert() {
    if (!_reassertTimerActive) return;
    if (_ownerHwnd) KillTimer(_ownerHwnd, kTransitionReassertTimerId);
    _reassertTimerActive = false;
}

void CALLBACK TaskbarManager::TransitionReassertTimerProc(HWND hwnd, UINT, UINT_PTR idEvent, DWORD) {
    KillTimer(hwnd, idEvent);
    TaskbarManager* self = s_instance;
    if (!self) return;
    self->_reassertTimerActive = false;
    if (self->_initialized && self->_config.enabled && !self->_sessionLocked) {
        if (self->_config.dynamicMaximized) {
            self->PruneInvalidMaximizedWindows();
        }
        self->RefreshAllAttributes(true);
    }
}

bool TaskbarManager::QueryAppVisibilityLauncherOpen(bool& outVisible) const {
    if (!_appVisibility) return false;
    BOOL vis = FALSE;
    if (SUCCEEDED(_appVisibility->IsLauncherVisible(&vis))) {
        outVisible = (vis != FALSE);
        return true;
    }
    return false;
}

bool TaskbarManager::IsDesktopShellWindow(HWND hwnd) const {
    if (!hwnd || !IsWindow(hwnd)) return false;
    wchar_t cls[64]{};
    if (GetClassNameW(hwnd, cls, 64) <= 0) return false;
    return wcscmp(cls, L"Progman") == 0 ||
           wcscmp(cls, L"WorkerW") == 0;
}

bool TaskbarManager::IsStartMenuHwndStillVisible() const {
    if (!_startMenuHwnd || !IsWindow(_startMenuHwnd)) return false;
    if (!IsWindowVisible(_startMenuHwnd) || IsWindowCloakedAttr(_startMenuHwnd)) return false;
    RECT rc{};
    if (FAILED(DwmGetWindowAttribute(_startMenuHwnd, DWMWA_EXTENDED_FRAME_BOUNDS, &rc, sizeof(rc)))) {
        if (!GetWindowRect(_startMenuHwnd, &rc)) return false;
    }
    return (rc.right - rc.left) >= 160 && (rc.bottom - rc.top) >= 160;
}

bool TaskbarManager::IsStartOrShellTransientWindow(HWND hwnd) const {
    if (!hwnd || !IsWindow(hwnd)) return false;
    if (!IsWindowVisible(hwnd) || IsWindowCloakedAttr(hwnd)) return false;
    wchar_t cls[64]{};
    if (GetClassNameW(hwnd, cls, 64) > 0) {
        if (wcscmp(cls, L"Xaml_WindowedPopupClass") == 0 ||
            wcscmp(cls, L"PopupHost") == 0 ||
            wcscmp(cls, L"Windows.UI.Input.InputSite.WindowClass") == 0 ||
            wcscmp(cls, L"TaskListThumbnailWnd") == 0) {
            return true;
        }
    }
    DWORD pid = 0;
    GetWindowThreadProcessId(hwnd, &pid);
    if (!pid) return false;
    return IsProcessImageName(pid, L"StartMenuExperienceHost.exe") ||
           IsProcessImageName(pid, L"SearchHost.exe") ||
           IsProcessImageName(pid, L"ShellExperienceHost.exe") ||
           IsProcessImageName(pid, L"ShellHost.exe") ||
           IsProcessImageName(pid, L"TextInputHost.exe");
}

void TaskbarManager::PruneInvalidMaximizedWindows() {
    for (auto& [mon, info] : _taskbars) {
        for (auto it = info.maximizedWindows.begin(); it != info.maximizedWindows.end(); ) {
            HWND w = *it;
            if (!IsWindow(w) || IsIconic(w) != FALSE || IsZoomed(w) == FALSE || !IsTrackedUserWindow(w)) {
                it = info.maximizedWindows.erase(it);
            } else {
                ++it;
            }
        }
    }
}

size_t TaskbarManager::TotalMaximizedCount() const {
    size_t total = 0;
    for (const auto& [mon, info] : _taskbars) {
        total += info.maximizedWindows.size();
    }
    return total;
}

void TaskbarManager::SetStartMenuOpenState(bool open, HMONITOR mon, HWND startHwnd, bool refresh) {
    const HMONITOR nextMon = open ? (_taskbars.size() <= 1 ? nullptr : (mon ? mon : QueryStartMenuMonitor())) : nullptr;
    if (open) {
        if (!_startMenuOpen) {
            _startOpenedTick = GetTickCount64();
        }
        if (startHwnd) _startMenuHwnd = startHwnd;
        _startStaleTicks = 0;
        StartStartMenuGuardTimer();
    } else {
        _startMenuHwnd = nullptr;
        _startStaleTicks = 0;
        StopStartMenuGuardTimer();
    }

    const bool stateChanged = (_startMenuOpen != open);
    const bool monChanged = (open && _startMonitor != nextMon);
    if (!stateChanged && !monChanged) return;

    _startMenuOpen = open;
    _startMonitor = nextMon;

    if (refresh && _config.enabled) {
        if (!open && _config.dynamicMaximized) {
            PruneInvalidMaximizedWindows();
        }
        // Force refresh on both open and close, plus one-shot reassert for Win11 XAML transition tail frames
        RefreshAllAttributes(true);
        ScheduleTransitionReassert();
    }
}

void CALLBACK TaskbarManager::StartMenuGuardTimerProc(HWND, UINT, UINT_PTR, DWORD) {
    TaskbarManager* self = s_instance;
    if (!self || !self->_initialized || !self->_startMenuOpen || !self->_config.enabled || !self->_config.dynamicStart) {
        if (self) self->StopStartMenuGuardTimer();
        return;
    }

    HWND fg = GetForegroundWindow();
    if (!self->_startMenuHwnd && fg && self->IsStartMenuWindow(fg, true)) {
        self->_startMenuHwnd = fg;
    }

    const bool inGracePeriod = (GetTickCount64() - self->_startOpenedTick) < 350u;

    bool launcherVis = false;
    const bool known = self->QueryAppVisibilityLauncherOpen(launcherVis);
    if (known && !launcherVis) {
        self->SetStartMenuOpenState(false, nullptr, nullptr, true);
        return;
    }

    if (self->_startMenuHwnd && !self->IsStartMenuHwndStillVisible()) {
        if (!inGracePeriod) {
            self->SetStartMenuOpenState(false, nullptr, nullptr, true);
            return;
        }
    }

    if (inGracePeriod) return;

    const bool fgIsTransient = fg && self->IsStartOrShellTransientWindow(fg);
    if (!fgIsTransient && !self->IsStartMenuHwndStillVisible()) {
        if (++self->_startStaleTicks >= 2) {
            self->SetStartMenuOpenState(false, nullptr, nullptr, true);
        }
    } else {
        self->_startStaleTicks = 0;
    }
}

void TaskbarManager::OnStartMenuVisibilityChanged(bool visible) {
    if (!_initialized || !_config.enabled || !_config.dynamicStart) return;
    HWND startHwnd = nullptr;
    if (visible) {
        if (HWND fg = GetForegroundWindow(); fg && IsStartMenuWindow(fg, false)) {
            startHwnd = fg;
        }
    }
    SetStartMenuOpenState(visible, visible ? QueryStartMenuMonitor() : nullptr, startHwnd, true);
}

bool TaskbarManager::SyncExplorerTapState(bool throttled) {
    if (_taskbarType != TaskbarType::XAML || !_tapCtx) return false;
    HWND liveMainBar = FindWindowW(L"Shell_TrayWnd", nullptr);
    DWORD livePid = 0;
    if (liveMainBar) GetWindowThreadProcessId(liveMainBar, &livePid);
    if (livePid == 0) return false;

    const DWORD trackedPid = _tapCtx->tapExplorerPid.load();
    if (trackedPid != 0 && livePid != trackedPid) {
        OnTaskbarCreated();
        return true;
    }
    if (!_tapCtx->xamlTapActive.load() && !_tapCtx->IsAttachInProgress()) {
        const uint32_t fails = _tapCtx->consecutiveFailures.load(std::memory_order_acquire);
        if (throttled) {
            // Stop auto-retrying after 5 consecutive failures until Explorer restarts or user updates settings (OPT-3)
            if (fails >= 5u) return false;
            const ULONGLONG now = GetTickCount64();
            if (now < _nextTapRetryTick) return false;
            static constexpr ULONGLONG kBackoffMs[5] = { 2000u, 5000u, 15000u, 60000u, 60000u };
            _nextTapRetryTick = now + kBackoffMs[std::min<uint32_t>(fails, 4u)];
        }
        EnsureXamlTapAttached(livePid);
    }
    return false;
}

void TaskbarManager::CheckExplorerAlive() {
    if (!_initialized || !_config.enabled || _sessionLocked) return;
    if (SyncExplorerTapState(false)) return;
    if (_taskbars.empty() && FindWindowW(L"Shell_TrayWnd", nullptr)) {
        ResetState();
    }
}

void TaskbarManager::TickKeepAlive() {
    if (!NeedsKeepAliveTimer()) return;
    if (SyncExplorerTapState(true)) return;

    bool missingTaskbar = _taskbars.empty();
    for (auto& [mon, info] : _taskbars) {
        if (!IsWindow(info.taskbar.taskbarWindow)) {
            missingTaskbar = true;
            break;
        }
        if (_taskbarType != TaskbarType::XAML) {
            Appearance app = ResolveAppearance(mon, info);
            if (app.style != TaskbarStyle::Normal) {
                ApplyAccentToTaskbar(info.taskbar.taskbarWindow, app, true);
            }
        }
    }
    if (missingTaskbar) {
        ResetState();
        return;
    }
}

void TaskbarManager::SyncDynamicSubscriptions() {
    const bool needMaxHooks = _config.enabled && _config.dynamicMaximized;
    const bool needStart = _config.enabled && _config.dynamicStart;

    if (!needMaxHooks) {
        for (auto& [mon, info] : _taskbars) {
            info.maximizedWindows.clear();
        }
    }

    if (needStart) {
        if (!_appVisibility) InitAppVisibility();
    } else {
        ShutdownAppVisibility();
        StopStartMenuGuardTimer();
        _startMenuOpen = false;
        _startMenuHwnd = nullptr;
        _startMonitor = nullptr;
    }
}

bool TaskbarManager::IsStartMenuWindow(HWND hwnd, bool requireOnScreen) {
    if (!hwnd || !IsWindow(hwnd)) return false;
    if (!ClassNameEquals(hwnd, L"Windows.UI.Core.CoreWindow")) return false;

    DWORD pid = 0;
    GetWindowThreadProcessId(hwnd, &pid);
    if (!pid) return false;

    if (!IsProcessImageName(pid, L"StartMenuExperienceHost.exe")) return false;

    if (requireOnScreen) {
        if (!IsWindowVisible(hwnd) || IsWindowCloakedAttr(hwnd)) return false;
        RECT rc{};
        if (FAILED(DwmGetWindowAttribute(hwnd, DWMWA_EXTENDED_FRAME_BOUNDS, &rc, sizeof(rc)))) {
            if (!GetWindowRect(hwnd, &rc)) return false;
        }
        if ((rc.right - rc.left) < 160 || (rc.bottom - rc.top) < 160) return false;
        if (!MonitorFromRect(&rc, MONITOR_DEFAULTTONULL)) return false;
    }
    return true;
}

bool TaskbarManager::IsStartMenuVisibleNow() const {
    bool launcherVis = false;
    if (QueryAppVisibilityLauncherOpen(launcherVis)) {
        if (!launcherVis) return false;
        if (_startMenuHwnd && !IsStartMenuHwndStillVisible()) {
            return false;
        }
        HWND fg = GetForegroundWindow();
        if (fg && IsStartOrShellTransientWindow(fg)) {
            return true;
        }
        if (IsStartMenuHwndStillVisible()) {
            return true;
        }
        return false;
    }

    HWND candidate = nullptr;
    HWND fg = GetForegroundWindow();
    if (fg && ClassNameEquals(fg, L"Windows.UI.Core.CoreWindow")) {
        candidate = fg;
    } else if (_startMenuHwnd && IsWindow(_startMenuHwnd)) {
        candidate = _startMenuHwnd;
    }
    if (!candidate) return false;

    DWORD pid = 0;
    GetWindowThreadProcessId(candidate, &pid);
    if (!pid) return false;
    if (IsProcessImageName(pid, L"StartMenuExperienceHost.exe")) {
        if (!IsWindowVisible(candidate) || IsWindowCloakedAttr(candidate)) return false;
        RECT rc{};
        if (FAILED(DwmGetWindowAttribute(candidate, DWMWA_EXTENDED_FRAME_BOUNDS, &rc, sizeof(rc)))) {
            if (!GetWindowRect(candidate, &rc)) return false;
        }
        return (rc.right - rc.left) >= 160 && (rc.bottom - rc.top) >= 160;
    }
    return false;
}

void TaskbarManager::InitAppVisibility() {
    if (!_ownerHwnd || !_startVisibilityMsg) return;
    IAppVisibility* av = nullptr;
    if (SUCCEEDED(CoCreateInstance(__uuidof(AppVisibility), nullptr, CLSCTX_ALL, __uuidof(IAppVisibility), reinterpret_cast<void**>(&av))) && av) {
        auto* sink = new StartVisibilitySink(_ownerHwnd, _startVisibilityMsg);
        DWORD cookie = 0;
        if (SUCCEEDED(av->Advise(sink, &cookie))) {
            _appVisibility = av;
            _appVisibilityCookie = cookie;
        } else {
            av->Release();
        }
        sink->Release();
    }
}

void TaskbarManager::ShutdownAppVisibility() {
    if (_appVisibility) {
        if (_appVisibilityCookie != 0) {
            _appVisibility->Unadvise(_appVisibilityCookie);
            _appVisibilityCookie = 0;
        }
        _appVisibility->Release();
        _appVisibility = nullptr;
    }
}

HMONITOR TaskbarManager::QueryStartMenuMonitor() const {
    if (_taskbars.size() <= 1) return nullptr;
    if (_startMenuHwnd && IsWindow(_startMenuHwnd) &&
        IsWindowVisible(_startMenuHwnd) && !IsWindowCloakedAttr(_startMenuHwnd)) {
        return MonitorFromWindow(_startMenuHwnd, MONITOR_DEFAULTTONEAREST);
    }
    if (HWND fg = GetForegroundWindow()) {
        DWORD pid = 0;
        GetWindowThreadProcessId(fg, &pid);
        if (pid && IsProcessImageName(pid, L"StartMenuExperienceHost.exe")) {
            return MonitorFromWindow(fg, MONITOR_DEFAULTTONEAREST);
        }
    }
    POINT pt{};
    if (GetCursorPos(&pt)) {
        return MonitorFromPoint(pt, MONITOR_DEFAULTTOPRIMARY);
    }
    return MonitorFromPoint(POINT{ 0, 0 }, MONITOR_DEFAULTTOPRIMARY);
}

HMONITOR TaskbarManager::GetTaskbarMonitor(HWND taskbarHwnd) const {
    APPBARDATA stateData{};
    stateData.cbSize = sizeof(stateData);
    if ((SHAppBarMessage(ABM_GETSTATE, &stateData) & ABS_AUTOHIDE) != 0) {
        AutoHideMonitorCtx ctx{ taskbarHwnd, nullptr };
        // EnumDisplayMonitors returns FALSE when the callback stops early after finding a match;
        // check ctx.found directly instead of the EnumDisplayMonitors return value.
        EnumDisplayMonitors(nullptr, nullptr, EnumMonitorAutoHideProc, reinterpret_cast<LPARAM>(&ctx));
        if (ctx.found) {
            return ctx.found;
        }
    }
    return MonitorFromWindow(taskbarHwnd, MONITOR_DEFAULTTONEAREST);
}

TaskbarManager::TaskbarType TaskbarManager::DetectTaskbarType(HWND taskbarHwnd) const {
    // On Windows 11 22H2+ (build >= 22621), Shell_TrayWnd retains a hidden legacy ReBarWindow32
    // child for Win32 compatibility, while rendering the actual taskbar via DesktopWindowXamlSource
    // (1 or more islands). Therefore, any DesktopWindowXamlSource on build >= 22621 is XAML.
    uint32_t islands = 0;
    EnumChildWindows(taskbarHwnd, CountXamlIslandsProc, reinterpret_cast<LPARAM>(&islands));
    if (islands >= 1) {
        return _isWin11XamlBuild ? TaskbarType::XAML : TaskbarType::Mixed;
    }

    if (HWND rebar = FindWindowExW(taskbarHwnd, nullptr, L"ReBarWindow32", nullptr)) {
        RECT rc{};
        if (IsWindowVisible(rebar) && GetWindowRect(rebar, &rc) &&
            (rc.right - rc.left) > 10 && (rc.bottom - rc.top) > 10) {
            return TaskbarType::Classic;
        }
    }
    return _isWin11XamlBuild ? TaskbarType::XAML : TaskbarType::Classic;
}

void TaskbarManager::InsertTaskbar(HMONITOR mon, HWND hwnd) {
    TaskbarInfo info{};
    info.taskbarWindow = hwnd;
    if (_taskbarType == TaskbarType::Mixed) {
        info.workerWWindow = FindWindowExW(hwnd, nullptr, L"WorkerW", nullptr);
        info.innerXamlContent = FindWindowExW(hwnd, nullptr, L"Windows.UI.Composition.DesktopWindowContentBridge", L"DesktopWindowXamlSource");
    } else if (_taskbarType == TaskbarType::Classic || _taskbarType == TaskbarType::XAML) {
        if (HWND trayNotify = FindWindowExW(hwnd, nullptr, L"TrayNotifyWnd", nullptr)) {
            info.peekWindow = FindWindowExW(trayNotify, nullptr, L"TrayShowDesktopButtonWClass", nullptr);
        }
    }
    _normalTaskbars.insert(hwnd);
    _taskbars[mon] = MonitorInfo{ info, {} };
}

void TaskbarManager::ResetState() {
    if (_resetting) return;
    _resetting = true;

    _taskbars.clear();
    _normalTaskbars.clear();
    _lastAccentPolicy.clear();
    _peekActive = false;
    StopStartMenuGuardTimer();
    CancelTransitionReassert();
    _startMenuOpen = false;
    _startMenuHwnd = nullptr;
    _startMonitor = nullptr;
    _startStaleTicks = 0;
    _isTaskbarDark = IsTaskbarDarkTheme();
    _taskbarType = TaskbarType::Unknown;

    DWORD xamlExplorerPid = 0;
    HWND mainBar = nullptr;
    while ((mainBar = FindWindowExW(nullptr, mainBar, L"Shell_TrayWnd", nullptr)) != nullptr) {
        if (IsExplorerWindow(mainBar)) {
            _taskbarType = DetectTaskbarType(mainBar);
            if (_taskbarType == TaskbarType::XAML && _config.enabled) {
                GetWindowThreadProcessId(mainBar, &xamlExplorerPid);
            }
            InsertTaskbar(GetTaskbarMonitor(mainBar), mainBar);
            break;
        }
    }

    HWND secBar = nullptr;
    while ((secBar = FindWindowExW(nullptr, secBar, L"Shell_SecondaryTrayWnd", nullptr)) != nullptr) {
        if (IsExplorerWindow(secBar)) {
            InsertTaskbar(GetTaskbarMonitor(secBar), secBar);
        }
    }

    if (_appVisibility) {
        BOOL visible = FALSE;
        if (SUCCEEDED(_appVisibility->IsLauncherVisible(&visible)) && visible) {
            SetStartMenuOpenState(true, QueryStartMenuMonitor(), nullptr, false);
        }
    }

    if (_config.dynamicMaximized) {
        ScanMaximizedWindows();
    }

    if (xamlExplorerPid != 0 && _config.enabled) {
        EnsureXamlTapAttached(xamlExplorerPid);
    }

    _resetting = false;

    if (_config.enabled) {
        RefreshAllAttributes(true);
    }
}

bool TaskbarManager::IsTrackedMaximized(HWND hwnd) const {
    for (const auto& [mon, info] : _taskbars) {
        if (info.maximizedWindows.count(hwnd) != 0) return true;
    }
    return false;
}

void TaskbarManager::ScanMaximizedWindows() {
    for (auto& [mon, info] : _taskbars) {
        info.maximizedWindows.clear();
    }
    std::vector<HWND> windows;
    windows.reserve(64);
    EnumWindows(CollectTopWindowsProc, reinterpret_cast<LPARAM>(&windows));
    for (HWND w : windows) {
        if (IsDesktopShellWindow(w) && FindWindowExW(w, nullptr, L"SHELLDLL_DefView", nullptr) != nullptr) {
            break; // Windows behind Desktop (e.g., during Win+D Show Desktop) are occluded by Desktop
        }
        if (IsZoomed(w) != FALSE && IsIconic(w) == FALSE) {
            InsertWindow(w, false);
        }
    }
}

bool TaskbarManager::IsTrackedUserWindow(HWND hwnd) const {
    if (!hwnd || hwnd == _ignoreWallpaperHwnd || !IsWindow(hwnd) ||
        !IsWindowVisible(hwnd) || IsIconic(hwnd) != FALSE) {
        return false;
    }

    LONG_PTR exStyle = GetWindowLongPtrW(hwnd, GWL_EXSTYLE);
    if ((exStyle & (WS_EX_TOOLWINDOW | WS_EX_TRANSPARENT)) != 0) return false;
    if ((exStyle & WS_EX_NOACTIVATE) != 0 && (exStyle & WS_EX_APPWINDOW) == 0) return false;
    if (IsZeroAlphaLayeredWindow(hwnd, exStyle)) return false;

    RECT rc{};
    if (!GetWindowRect(hwnd, &rc) || (rc.right - rc.left) < 200 || (rc.bottom - rc.top) < 150) {
        return false;
    }

    wchar_t cls[64]{};
    int n = GetClassNameW(hwnd, cls, 64);
    if (n <= 0 || IsShellOrOverlayClassName(cls)) return false;
    if (wcscmp(cls, L"ApplicationFrameWindow") == 0 && GetWindowTextLengthW(hwnd) == 0) return false;
    if (IsIgnoredOverlayProcess(hwnd, cls)) return false;

    // DWM IPC check last so non-user windows are rejected locally first
    return !IsWindowCloakedAttr(hwnd);
}

void TaskbarManager::InsertWindow(HWND hwnd, bool refresh) {
    if (!hwnd || _taskbars.empty()) return;

    const bool maximized = (IsZoomed(hwnd) != FALSE) && (IsIconic(hwnd) == FALSE) && IsTrackedUserWindow(hwnd);
    const HMONITOR mon = maximized ? MonitorFromWindow(hwnd, MONITOR_DEFAULTTONEAREST) : nullptr;

    bool anyXamlTransition = false;
    for (auto& [tbMon, info] : _taskbars) {
        const bool wasEmpty = info.maximizedWindows.empty();
        bool changed = false;
        if (maximized && tbMon == mon) {
            changed = info.maximizedWindows.insert(hwnd).second;
        } else {
            changed = (info.maximizedWindows.erase(hwnd) > 0);
        }

        // Only push taskbar update when empty <-> non-empty state actually transitions
        if (changed && refresh && _config.enabled && (wasEmpty != info.maximizedWindows.empty())) {
            if (_taskbarType == TaskbarType::XAML) {
                anyXamlTransition = true;
            } else {
                RefreshAttribute(tbMon, info, false);
            }
        }
    }
    // Coalesce cross-monitor drag transitions into a single IPC write + event wakeup
    if (anyXamlTransition) {
        RefreshAllAttributes(false);
    }
}

void TaskbarManager::RemoveWindowFromAll(HWND hwnd, bool refresh) {
    if (!hwnd) return;
    for (auto& [tbMon, info] : _taskbars) {
        if (info.maximizedWindows.erase(hwnd) > 0) {
            if (refresh && _config.enabled && info.maximizedWindows.empty()) {
                RefreshAttribute(tbMon, info, false);
            }
        }
    }
}

TaskbarManager::Appearance TaskbarManager::ResolveAppearance(HMONITOR mon, const MonitorInfo& info) const {
    const bool showLine = !_config.hideTaskbarLine;

    if (!_config.enabled) {
        return { TaskbarStyle::Normal, true };
    }
    if (_peekActive) {
        return { _config.desktopStyle, showLine };
    }
    if (_config.dynamicStart && _startMenuOpen) {
        if (!_startMonitor || _startMonitor == mon) {
            return { _config.startStyle, _config.startStyle == TaskbarStyle::Normal ? true : showLine };
        }
    }
    if (_config.dynamicMaximized && !info.maximizedWindows.empty()) {
        return { _config.maximizedStyle, _config.maximizedStyle == TaskbarStyle::Normal ? true : showLine };
    }
    return { _config.desktopStyle, _config.desktopStyle == TaskbarStyle::Normal ? true : showLine };
}

void TaskbarManager::ApplyAccentToTaskbar(HWND taskbarHwnd, const Appearance& app, bool force) {
    if (!_setWCA || !taskbarHwnd || !IsWindow(taskbarHwnd)) return;

    // On Windows 11 XAML, Normal and Opaque are rendered natively by XAML BackgroundFill; disable WCA backdrop.
    const bool disableWca = (app.style == TaskbarStyle::Normal) ||
                            (_taskbarType == TaskbarType::XAML && app.style == TaskbarStyle::Opaque);
    if (disableWca) {
        _lastAccentPolicy.erase(taskbarHwnd);
        auto [it, inserted] = _normalTaskbars.insert(taskbarHwnd);
        if (inserted || force) {
            ACCENT_POLICY off{};
            off.AccentState = ACCENT_DISABLED;
            WINDOWCOMPOSITIONATTRIBDATA data{ kWcaAccentPolicy, &off, sizeof(off) };
            _setWCA(taskbarHwnd, &data);
            if (_taskbarType != TaskbarType::XAML) {
                DWORD_PTR res = 0;
                SendMessageTimeoutW(taskbarHwnd, WM_DWMCOMPOSITIONCHANGED, 1, 0, SMTO_ABORTIFHUNG, 200, &res);
            }
        }
        return;
    }

    _normalTaskbars.erase(taskbarHwnd);

    const uint32_t neutralRgb = _isTaskbarDark ? 0x001C1C1Cu : 0x00F3F3F3u;
    ACCENT_STATE state = ACCENT_ENABLE_TRANSPARENTGRADIENT;
    uint32_t argb = 0;

    switch (app.style) {
    case TaskbarStyle::Clear:
        state = ACCENT_ENABLE_TRANSPARENTGRADIENT;
        argb = 0u;
        break;
    case TaskbarStyle::Blur:
        if (_isWindows11) {
            state = ACCENT_ENABLE_ACRYLICBLURBEHIND;
            argb = 0x1A000000u | neutralRgb;
        } else {
            state = ACCENT_ENABLE_BLURBEHIND;
            argb = neutralRgb;
        }
        break;
    case TaskbarStyle::Acrylic:
        state = ACCENT_ENABLE_ACRYLICBLURBEHIND;
        argb = 0x78000000u | neutralRgb;
        break;
    case TaskbarStyle::Opaque:
        state = ACCENT_ENABLE_GRADIENT;
        argb = 0xFF000000u | neutralRgb;
        break;
    case TaskbarStyle::Normal:
    default:
        return;
    }

    const DWORD gradColor = ArgbToAbgr(argb);
    auto itPrev = _lastAccentPolicy.find(taskbarHwnd);
    const bool hadBlur = (itPrev != _lastAccentPolicy.end() &&
                          (itPrev->second.first == ACCENT_ENABLE_ACRYLICBLURBEHIND ||
                           itPrev->second.first == ACCENT_ENABLE_BLURBEHIND));
    const bool policyChanged = (itPrev == _lastAccentPolicy.end() ||
                                itPrev->second.first != state ||
                                itPrev->second.second != gradColor);

    if (!force && !policyChanged) {
        return;
    }

    if (policyChanged) {
        if (state == ACCENT_ENABLE_TRANSPARENTGRADIENT && hadBlur) {
            // Clear DWM blur/acrylic backdrop cache when reverting to Clear on Classic/Mixed taskbars
            ACCENT_POLICY off{};
            off.AccentState = ACCENT_DISABLED;
            WINDOWCOMPOSITIONATTRIBDATA offData{ kWcaAccentPolicy, &off, sizeof(off) };
            _setWCA(taskbarHwnd, &offData);
        } else if (state != ACCENT_ENABLE_TRANSPARENTGRADIENT) {
            ACCENT_POLICY flush{};
            flush.AccentState = ACCENT_ENABLE_TRANSPARENTGRADIENT;
            flush.AccentFlags = 2u;
            flush.GradientColor = 0;
            WINDOWCOMPOSITIONATTRIBDATA flushData{ kWcaAccentPolicy, &flush, sizeof(flush) };
            _setWCA(taskbarHwnd, &flushData);
        }
    }

    ACCENT_POLICY policy{};
    policy.AccentState = state;
    policy.AccentFlags = 2u;
    policy.GradientColor = gradColor;
    policy.AnimationId = 0;

    WINDOWCOMPOSITIONATTRIBDATA data{ kWcaAccentPolicy, &policy, sizeof(policy) };
    _setWCA(taskbarHwnd, &data);

    _lastAccentPolicy[taskbarHwnd] = { state, gradColor };
}

void TaskbarManager::ApplyTaskbarLineVisibility(const TaskbarInfo& info, bool show) {
    if (info.workerWWindow && IsWindow(info.workerWWindow)) {
        ShowWindow(info.workerWWindow, show ? SW_SHOWNA : SW_HIDE);
    } else if (info.innerXamlContent && IsWindow(info.innerXamlContent)) {
        if (!show) {
            RECT rc{};
            if (GetClientRect(info.innerXamlContent, &rc)) {
                UINT dpi = GetDpiForWindow(info.innerXamlContent);
                if (dpi < 96) dpi = 96;
                float scale = static_cast<float>(dpi) / 96.0f;
                rc.top += static_cast<LONG>(std::lround(1.0f * scale));
                if (HRGN rgn = CreateRectRgnIndirect(&rc)) {
                    if (!SetWindowRgn(info.innerXamlContent, rgn, TRUE)) {
                        DeleteObject(rgn);
                    }
                }
            }
        } else {
            SetWindowRgn(info.innerXamlContent, nullptr, TRUE);
        }
    }
}

void TaskbarManager::ApplyAeroPeekVisibility(const TaskbarInfo& info, bool show) {
    if (!info.peekWindow || !IsWindow(info.peekWindow)) return;
    LONG_PTR style = GetWindowLongPtrW(info.peekWindow, GWL_EXSTYLE);
    LONG_PTR nextStyle = show ? (style & ~WS_EX_LAYERED) : (style | WS_EX_LAYERED);
    if (nextStyle != style) {
        SetWindowLongPtrW(info.peekWindow, GWL_EXSTYLE, nextStyle);
    }
    if (!show) {
        SetLayeredWindowAttributes(info.peekWindow, 0, 1, LWA_ALPHA);
    }
}

void TaskbarManager::RefreshAttribute(HMONITOR mon, MonitorInfo& info, bool force) {
    if (_taskbarType == TaskbarType::XAML) {
        // Aggregate maximized/start-menu state across all monitors before pushing global XAML TAP state.
        RefreshAllAttributes(force);
        return;
    }

    const TaskbarInfo tbCopy = info.taskbar;
    const Appearance app = ResolveAppearance(mon, info);

    ApplyAccentToTaskbar(tbCopy.taskbarWindow, app, force);
    if (_taskbarType == TaskbarType::Mixed && (tbCopy.workerWWindow || tbCopy.innerXamlContent)) {
        ApplyTaskbarLineVisibility(tbCopy, app.showLine);
    } else if (_taskbarType == TaskbarType::Classic && tbCopy.peekWindow && !_peekActive) {
        ApplyAeroPeekVisibility(tbCopy, app.showLine);
    }
}

void TaskbarManager::RefreshAllAttributes(bool force) {
    if (_taskbarType == TaskbarType::XAML) {
        if (!_taskbars.empty()) {
            HMONITOR primary = MonitorFromPoint(POINT{ 0, 0 }, MONITOR_DEFAULTTOPRIMARY);
            auto fallbackIt = _taskbars.find(primary);
            if (fallbackIt == _taskbars.end()) fallbackIt = _taskbars.begin();
            const Appearance fallbackApp = ResolveAppearance(fallbackIt->first, fallbackIt->second);

            std::vector<TapMonitorEntry> monEntries;
            monEntries.reserve(_taskbars.size());
            for (const auto& [mon, info] : _taskbars) {
                const Appearance app = ResolveAppearance(mon, info);
                // Dual-layer Win11 architecture: host WCA drives real DWM Clear/Blur/Acrylic compositing
                // while TAP hides XAML BackgroundFill and manages BorderStroke & ThemeRoot icon theme.
                ApplyAccentToTaskbar(info.taskbar.taskbarWindow, app, force);
                if (info.taskbar.peekWindow && !_peekActive) {
                    const bool showPeek = !(_config.enabled && app.style == TaskbarStyle::Clear);
                    ApplyAeroPeekVisibility(info.taskbar, showPeek);
                }
                if (monEntries.size() < kMaxTapMonitors) {
                    TapMonitorEntry entry{};
                    entry.taskbarHwnd = static_cast<uint64_t>(reinterpret_cast<uintptr_t>(info.taskbar.taskbarWindow));
                    entry.monitorId   = static_cast<uint64_t>(reinterpret_cast<uintptr_t>(mon));
                    entry.style       = static_cast<uint32_t>(app.style);
                    entry.showBorder  = app.showLine ? 1u : 0u;
                    monEntries.push_back(entry);
                }
            }
            if (_tapView) {
                PushTapState(fallbackApp, false, force, false, &monEntries);
            }
        }
        return;
    }
    for (auto& [mon, info] : _taskbars) {
        RefreshAttribute(mon, info, force);
    }
}

void TaskbarManager::ReturnToStock(bool hostExiting) {
    if (_taskbarType == TaskbarType::XAML) {
        Appearance normal{ TaskbarStyle::Normal, true };
        for (const auto& [mon, info] : _taskbars) {
            ApplyAccentToTaskbar(info.taskbar.taskbarWindow, normal, true);
            if (info.taskbar.peekWindow) {
                ApplyAeroPeekVisibility(info.taskbar, true);
            }
        }
        if (_tapView) {
            PushTapState(normal, true, true, hostExiting);
        }
        return;
    }

    std::vector<TaskbarInfo> copies;
    copies.reserve(_taskbars.size());
    for (auto& [mon, info] : _taskbars) {
        Appearance normal{ TaskbarStyle::Normal, true };
        ApplyAccentToTaskbar(info.taskbar.taskbarWindow, normal, true);
        copies.push_back(info.taskbar);
    }
    for (const auto& tb : copies) {
        if (_taskbarType == TaskbarType::Mixed && (tb.workerWWindow || tb.innerXamlContent)) {
            ApplyTaskbarLineVisibility(tb, true);
        } else if (_taskbarType == TaskbarType::Classic && tb.peekWindow) {
            ApplyAeroPeekVisibility(tb, true);
        }
    }
}

void TaskbarManager::HandleWinEvent(DWORD event, HWND hwnd, LONG idObject, LONG idChild) {
    if (!_initialized || _sessionLocked) return;

    if (event == kEventSystemPeekStart || event == kEventSystemPeekEnd) {
        _peekActive = (event == kEventSystemPeekStart);
        if (_config.enabled) RefreshAllAttributes(true);
        return;
    }

    if (!_config.enabled) return;

    HWND rootHwnd = (hwnd && IsWindow(hwnd)) ? GetAncestor(hwnd, GA_ROOT) : hwnd;
    if (!rootHwnd) rootHwnd = hwnd;

    if (event == EVENT_SYSTEM_FOREGROUND) {
        if (_config.dynamicStart) {
            if (hwnd && IsStartMenuWindow(hwnd, false)) {
                HMONITOR startMon = (_taskbars.size() <= 1) ? nullptr : MonitorFromWindow(hwnd, MONITOR_DEFAULTTONEAREST);
                SetStartMenuOpenState(true, startMon, hwnd, true);
            } else if (_startMenuOpen && (!hwnd || !IsStartOrShellTransientWindow(hwnd))) {
                const bool inGrace = (GetTickCount64() - _startOpenedTick) < 250u;
                if (!inGrace) {
                    bool launcherVis = false;
                    const bool known = QueryAppVisibilityLauncherOpen(launcherVis);
                    if ((known && !launcherVis) || (!known && !IsStartMenuVisibleNow()) ||
                        (_startMenuHwnd && !IsStartMenuHwndStillVisible())) {
                        SetStartMenuOpenState(false, nullptr, nullptr, true);
                    }
                }
            }
        }
        if (_config.dynamicMaximized) {
            if (rootHwnd && IsDesktopShellWindow(rootHwnd)) {
                ScanMaximizedWindows();
                RefreshAllAttributes(true);
                ScheduleTransitionReassert();
            } else {
                const size_t beforeCount = TotalMaximizedCount();
                PruneInvalidMaximizedWindows();
                if (rootHwnd) InsertWindow(rootHwnd, false);
                if (beforeCount != TotalMaximizedCount()) {
                    RefreshAllAttributes(true);
                    ScheduleTransitionReassert();
                }
            }
        }
        return;
    }

    if (idObject != OBJID_WINDOW || idChild != CHILDID_SELF || !hwnd) return;

    if (_config.dynamicStart) {
        if (event == EVENT_OBJECT_HIDE || event == EVENT_OBJECT_CLOAKED || event == EVENT_OBJECT_DESTROY) {
            const bool matchesTracked = (_startMenuHwnd && hwnd == _startMenuHwnd);
            if (matchesTracked || (!_startMenuHwnd && IsStartMenuWindow(hwnd, false))) {
                const bool physicallyGone = (event == EVENT_OBJECT_DESTROY) ||
                                            !IsWindow(hwnd) ||
                                            !IsWindowVisible(hwnd) ||
                                            IsWindowCloakedAttr(hwnd);
                if (physicallyGone) {
                    SetStartMenuOpenState(false, nullptr, nullptr, true);
                } else {
                    bool launcherVis = false;
                    const bool known = QueryAppVisibilityLauncherOpen(launcherVis);
                    if (!known || !launcherVis) {
                        SetStartMenuOpenState(false, nullptr, nullptr, true);
                    }
                }
                return;
            }
        } else if (event == EVENT_OBJECT_SHOW || event == EVENT_OBJECT_UNCLOAKED) {
            if (IsStartMenuWindow(hwnd, true)) {
                bool launcherVis = false;
                const bool known = QueryAppVisibilityLauncherOpen(launcherVis);
                const bool allowOpen = known ? launcherVis : (GetForegroundWindow() == hwnd);
                if (allowOpen) {
                    HMONITOR startMon = (_taskbars.size() <= 1) ? nullptr : MonitorFromWindow(hwnd, MONITOR_DEFAULTTONEAREST);
                    SetStartMenuOpenState(true, startMon, hwnd, true);
                }
                return;
            }
        }
    }

    if (!_config.dynamicMaximized) return;

    switch (event) {
    case EVENT_OBJECT_HIDE:
    case EVENT_OBJECT_DESTROY:
    case EVENT_OBJECT_CLOAKED:
    case EVENT_SYSTEM_MINIMIZESTART:
        if (IsTrackedMaximized(rootHwnd)) {
            RemoveWindowFromAll(rootHwnd, true);
            ScheduleTransitionReassert();
        }
        break;
    case EVENT_OBJECT_SHOW:
    case EVENT_OBJECT_UNCLOAKED:
    case EVENT_SYSTEM_MINIMIZEEND:
    case EVENT_SYSTEM_MOVESIZEEND:
        if (IsZoomed(rootHwnd) != FALSE || IsTrackedMaximized(rootHwnd)) {
            InsertWindow(rootHwnd, true);
            ScheduleTransitionReassert();
        }
        break;
    case EVENT_OBJECT_LOCATIONCHANGE: {
        const bool wasMax = IsTrackedMaximized(rootHwnd);
        const bool nowActiveMax = (IsZoomed(rootHwnd) != FALSE) &&
                                  (IsIconic(rootHwnd) == FALSE) &&
                                  (IsWindowVisible(rootHwnd) != FALSE);
        if (!wasMax && !nowActiveMax) return;
        if (wasMax && nowActiveMax) {
            if (_taskbars.size() <= 1) return;
            HMONITOR curMon = MonitorFromWindow(rootHwnd, MONITOR_DEFAULTTONEAREST);
            auto itMon = _taskbars.find(curMon);
            if (itMon != _taskbars.end() && itMon->second.maximizedWindows.count(rootHwnd) != 0) {
                return; // Still maximized on the same monitor; skip DWM IPC
            }
        }
        InsertWindow(rootHwnd, true);
        if (wasMax != nowActiveMax) {
            ScheduleTransitionReassert();
        }
        break;
    }
    default:
        break;
    }
}

} // namespace leapaper
