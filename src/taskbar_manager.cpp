#include "taskbar_manager.h"
#include "taskbar_tap_ipc.h"
#include "settings_store.h"
#include "win_utils.h"
#include <dwmapi.h>
#include <sddl.h>
#include <shellapi.h>
#include <shobjidl.h>
#include <algorithm>
#include <array>
#include <atomic>
#include <cwchar>
#include <filesystem>
#include <new>

namespace fs = std::filesystem;

namespace leapaper {

namespace {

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

static bool IsExplorerWindow(HWND hwnd);

// Locate Explorer's real primary taskbar window, ignoring decoy Shell_TrayWnd windows created by
// third-party shells or docks.
static HWND FindExplorerMainTaskbar(DWORD* outPid = nullptr) {
    HWND bar = nullptr;
    while ((bar = FindWindowExW(nullptr, bar, L"Shell_TrayWnd", nullptr)) != nullptr) {
        if (IsExplorerWindow(bar)) {
            DWORD pid = 0;
            GetWindowThreadProcessId(bar, &pid);
            if (outPid) *outPid = pid;
            return bar;
        }
    }
    if (outPid) *outPid = 0;
    return nullptr;
}

static bool IsExplorerWindow(HWND hwnd) {
    DWORD pid = 0;
    GetWindowThreadProcessId(hwnd, &pid);
    return IsProcessImageName(pid, L"explorer.exe");
}

static bool ContainsHwnd(const std::vector<HWND>& vec, HWND hwnd) {
    return std::find(vec.begin(), vec.end(), hwnd) != vec.end();
}

static bool InsertHwnd(std::vector<HWND>& vec, HWND hwnd) {
    if (ContainsHwnd(vec, hwnd)) return false;
    vec.push_back(hwnd);
    return true;
}

static bool EraseHwnd(std::vector<HWND>& vec, HWND hwnd) {
    auto it = std::find(vec.begin(), vec.end(), hwnd);
    if (it == vec.end()) return false;
    vec.erase(it);
    return true;
}

struct AutoHideBarMapCtx {
    std::vector<std::pair<HWND, HMONITOR>> bars;
};

static BOOL CALLBACK EnumMonitorAutoHideBarsProc(HMONITOR hMon, HDC, LPRECT lprcMon, LPARAM lParam) {
    auto* ctx = reinterpret_cast<AutoHideBarMapCtx*>(lParam);
    constexpr UINT kEdges[4] = { ABE_BOTTOM, ABE_TOP, ABE_LEFT, ABE_RIGHT };
    for (UINT edge : kEdges) {
        APPBARDATA abd{};
        abd.cbSize = sizeof(abd);
        abd.uEdge = edge;
        abd.rc = *lprcMon;
        if (HWND bar = reinterpret_cast<HWND>(SHAppBarMessage(ABM_GETAUTOHIDEBAREX, &abd))) {
            ctx->bars.emplace_back(bar, hMon);
        }
    }
    return TRUE;
}

// Builds a SECURITY_ATTRIBUTES granting Full Access to the current user and SYSTEM with a
// Medium-integrity SACL (NW) so Medium-integrity explorer.exe can open/signal TAP IPC objects
// even when Leapaper.exe is launched elevated. Falls back to nullptr (default descriptor) on error.
struct TapIpcSecurity {
    PSECURITY_DESCRIPTOR sd = nullptr;
    SECURITY_ATTRIBUTES sa{};

    TapIpcSecurity() {
        HANDLE token = nullptr;
        if (!OpenProcessToken(GetCurrentProcess(), TOKEN_QUERY, &token)) return;
        DWORD needed = 0;
        GetTokenInformation(token, TokenUser, nullptr, 0, &needed);
        std::vector<BYTE> buf(needed);
        LPWSTR sidStr = nullptr;
        if (needed > 0 && GetTokenInformation(token, TokenUser, buf.data(), needed, &needed)) {
            const auto* user = reinterpret_cast<const TOKEN_USER*>(buf.data());
            ConvertSidToStringSidW(user->User.Sid, &sidStr);
        }
        CloseHandle(token);
        if (!sidStr) return;

        std::wstring sddl = L"D:(A;;GA;;;";
        sddl += sidStr;
        sddl += L")(A;;GA;;;SY)S:(ML;;NW;;;ME)";
        LocalFree(sidStr);

        if (ConvertStringSecurityDescriptorToSecurityDescriptorW(
                sddl.c_str(), SDDL_REVISION_1, &sd, nullptr) && sd) {
            sa.nLength = sizeof(sa);
            sa.lpSecurityDescriptor = sd;
            sa.bInheritHandle = FALSE;
        }
    }
    ~TapIpcSecurity() {
        if (sd) LocalFree(sd);
    }
    TapIpcSecurity(const TapIpcSecurity&) = delete;
    TapIpcSecurity& operator=(const TapIpcSecurity&) = delete;

    SECURITY_ATTRIBUTES* Ptr() { return sd ? &sa : nullptr; }
};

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
    TapIpcSecurity sec;
    _tapReadyEvt = CreateEventW(sec.Ptr(), TRUE, FALSE, readyEvtName);
    _tapReadyEvtPid = _tapReadyEvt ? explorerPid : 0;
}

bool TaskbarManager::InitTapIpc() {
    if (_tapMap) return true;
    _tapSrcDllPath = GetAppRoot() / L"LeapaperTaskbarTAP.dll";
    _tapDllHash = ComputeFileFnv64(NativePath(_tapSrcDllPath).c_str());
    if (_tapDllHash == 0) {
        // Every ResetState() and every keep-alive retry lands here while the DLL is missing, so an
        // unguarded log line repeated for the rest of the session. Report it once, like the IPC
        // failures below; a later successful InitTapIpc() re-arms the report.
        if (!_tapIpcFailureLogged) {
            _tapIpcFailureLogged = true;
            AppendLog(L"TaskbarManager: could not read the adjacent LeapaperTaskbarTAP.dll.");
        }
        return false;
    }
    // Everything the TAP needs travels through this mapping and its events, so a failure here means
    // "no taskbar styling for the rest of the session" rather than "feature turned off". Leaving it
    // silent made the failure indistinguishable from a user preference, so report it once.
    auto logIpcFailure = [this](const std::wstring& api, DWORD err) {
        if (_tapIpcFailureLogged) return;
        _tapIpcFailureLogged = true;
        AppendLog(std::wstring(L"TaskbarManager: TAP IPC unavailable (") + api + L" failed, err=" +
                  std::to_wstring(err) + L"); taskbar styling cannot attach.");
    };
    TapIpcSecurity sec;
    _tapMap = CreateFileMappingW(INVALID_HANDLE_VALUE, sec.Ptr(), PAGE_READWRITE, 0, sizeof(TapSharedState), kTapIpcMapName);
    if (!_tapMap) {
        logIpcFailure(L"CreateFileMappingW", GetLastError());
        return false;
    }
    _tapIpcExisted = (GetLastError() == ERROR_ALREADY_EXISTS);
    _tapView = MapViewOfFile(_tapMap, FILE_MAP_ALL_ACCESS, 0, 0, sizeof(TapSharedState));
    if (!_tapView) {
        // An older host may have created the section with a different (smaller) size; the view
        // request then fails even though the mapping handle itself was valid.
        const DWORD viewErr = GetLastError();
        CloseHandle(_tapMap);
        _tapMap = nullptr;
        logIpcFailure(L"MapViewOfFile", viewErr);
        return false;
    }
    wchar_t updateName[128]{};
    FormatTapUpdateEventName(_tapDllHash, updateName, ARRAYSIZE(updateName));
    const wchar_t* firstFailedEvent = nullptr;
    DWORD firstEventError = ERROR_SUCCESS;
    const auto createEvent = [&](const wchar_t* label, BOOL manualReset, const wchar_t* name) {
        HANDLE event = CreateEventW(name ? sec.Ptr() : nullptr, manualReset, FALSE, name);
        if (!event && !firstFailedEvent) {
            firstEventError = GetLastError();
            firstFailedEvent = label;
        }
        return event;
    };
    _tapUpdateEvt = createEvent(L"update", FALSE, updateName);
    _tapLegacyUpdateEvt = OpenEventW(EVENT_MODIFY_STATE, FALSE, kTapUpdateEvtName);
    _tapPreviousNotified = false;
    _tapRestoredEvt = createEvent(L"restored", TRUE, kTapRestoredEvtName);
    if (_tapRestoredEvt) ResetEvent(_tapRestoredEvt);
    static std::atomic<uint32_t> s_sessionSeq{ 0 };
    const uint32_t seq = s_sessionSeq.fetch_add(1, std::memory_order_relaxed) + 1u;
    _tapSessionId = (static_cast<uint64_t>(GetCurrentProcessId()) << 32) |
                    ((static_cast<uint64_t>(GetTickCount64()) ^ seq) & 0xFFFFFFFFull);
    wchar_t restoredName[96]{};
    FormatTapSessionRestoredEventName(_tapSessionId, restoredName, ARRAYSIZE(restoredName));
    _tapSessionRestoredEvt = createEvent(L"sessionRestored", TRUE, restoredName);
    _tapStopEvt = createEvent(L"stop", TRUE, nullptr);
    if (firstFailedEvent) {
        // No worker exists until all IPC handles have been acquired.
        UnmapViewOfFile(_tapView);
        CloseHandle(_tapMap);
        if (_tapUpdateEvt) CloseHandle(_tapUpdateEvt);
        if (_tapLegacyUpdateEvt) { CloseHandle(_tapLegacyUpdateEvt); _tapLegacyUpdateEvt = nullptr; }
        if (_tapRestoredEvt) CloseHandle(_tapRestoredEvt);
        if (_tapSessionRestoredEvt) { CloseHandle(_tapSessionRestoredEvt); _tapSessionRestoredEvt = nullptr; }
        if (_tapStopEvt) CloseHandle(_tapStopEvt);
        _tapMap = _tapUpdateEvt = _tapRestoredEvt = _tapStopEvt = nullptr;
        _tapView = nullptr;
        logIpcFailure(std::wstring(L"CreateEventW(") + firstFailedEvent + L")", firstEventError);
        return false;
    }

    auto* st = reinterpret_cast<volatile TapSharedState*>(_tapView);
    if (_tapIpcExisted && st->version == kTapIpcVersion) {
        const auto previousHash = st->expectedTapHash;
        if (previousHash && previousHash != _tapDllHash) {
            FormatTapUpdateEventName(previousHash, updateName, ARRAYSIZE(updateName));
            _tapPreviousUpdateEvt = OpenEventW(EVENT_MODIFY_STATE, FALSE, updateName);
        }
        _tapGeneration = (st->generation + 1u) & ~1u; // align to even Seqlock generation
    } else {
        _tapGeneration = 0;
    }
    _tapPublishedThisSession = false;
    // A recovered IPC layer must be able to report a later failure again.
    _tapIpcFailureLogged = false;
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

// A healthy attach means the TAP living in the given explorer.exe still owns its XAML
// diagnostics site. The TAP resets its Ready event when that site is torn down via
// SetSite(nullptr) *without* an Explorer restart, so the event doubles as a liveness flag.
// Without this check the manager would keep publishing into a listener that no longer
// exists (xamlTapActive stays true forever, which also disables the keep-alive retries).
bool TaskbarManager::IsTapAttachedFor(DWORD explorerPid) const {
    if (!_tapCtx || explorerPid == 0) return false;
    if (!_tapCtx->xamlTapActive.load(std::memory_order_acquire)) return false;
    if (_tapCtx->tapExplorerPid.load(std::memory_order_acquire) != explorerPid) return false;
    if (!_tapReadyEvt || _tapReadyEvtPid != explorerPid) return false;
    return WaitForSingleObject(_tapReadyEvt, 0) == WAIT_OBJECT_0;
}

void TaskbarManager::ReapAttachThreads() {
    for (auto it = _tapAttachThreads.begin(); it != _tapAttachThreads.end(); ) {
        if (!*it || WaitForSingleObject(*it, 0) == WAIT_OBJECT_0) {
            if (*it) CloseHandle(*it);
            it = _tapAttachThreads.erase(it);
        } else {
            ++it;
        }
    }
}

bool TaskbarManager::WaitForAttachWorkers(DWORD budgetMs) {
    if (_tapAttachThreads.empty()) return true;
    const ULONGLONG deadline = GetTickCount64() + budgetMs;
    bool allExited = true;
    for (HANDLE h : _tapAttachThreads) {
        if (!h) continue;
        const ULONGLONG now = GetTickCount64();
        const DWORD remaining = (now < deadline)
            ? static_cast<DWORD>(std::min<ULONGLONG>(deadline - now, 0xFFFFFFFFull))
            : 0u;
        if (WaitForSingleObject(h, remaining) != WAIT_OBJECT_0) allExited = false;
        CloseHandle(h);
    }
    _tapAttachThreads.clear();
    return allExited;
}

void TaskbarManager::ShutdownTapIpc() {
    if (_tapCtx) {
        _tapCtx->shuttingDown.store(true);
    }
    if (_tapStopEvt) SetEvent(_tapStopEvt);
    // Workers own duplicated handles and never dereference this manager.
    for (HANDLE h : _tapAttachThreads) {
        if (h) CloseHandle(h);
    }
    _tapAttachThreads.clear();
    if (_tapView) { UnmapViewOfFile(_tapView); _tapView = nullptr; }
    if (_tapMap) { CloseHandle(_tapMap); _tapMap = nullptr; }
    _tapPublishedThisSession = false;
    if (_tapUpdateEvt) { CloseHandle(_tapUpdateEvt); _tapUpdateEvt = nullptr; }
    if (_tapLegacyUpdateEvt) { CloseHandle(_tapLegacyUpdateEvt); _tapLegacyUpdateEvt = nullptr; }
    if (_tapPreviousUpdateEvt) { CloseHandle(_tapPreviousUpdateEvt); _tapPreviousUpdateEvt = nullptr; }
    if (_tapReadyEvt) { CloseHandle(_tapReadyEvt); _tapReadyEvt = nullptr; }
    _tapReadyEvtPid = 0;
    _tapGeneration = 0;
    if (_tapRestoredEvt) { CloseHandle(_tapRestoredEvt); _tapRestoredEvt = nullptr; }
    if (_tapSessionRestoredEvt) { CloseHandle(_tapSessionRestoredEvt); _tapSessionRestoredEvt = nullptr; }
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
        const fs::path nativeSrcDll = srcDll.empty() ? fs::path{} : fs::path(NativePath(srcDll));
        try {
        std::error_code ec;
        if (srcDll.empty() || !fs::exists(nativeSrcDll, ec)) {
            arg->ctx->consecutiveFailures.fetch_add(1, std::memory_order_acq_rel);
            AppendLog(L"TaskbarManager: LeapaperTaskbarTAP.dll not found next to Leapaper.exe.");
            finishToken();
            return 0;
        }

        ec.clear();
        const auto srcSize = fs::file_size(nativeSrcDll, ec);
        const bool hasSrcSize = !ec;
        fs::path stageDll = srcDll;

        wchar_t tempDir[MAX_PATH]{};
        DWORD tempLen = GetTempPathW(MAX_PATH, tempDir);
        if (tempLen > 0 && tempLen < MAX_PATH) {
            fs::path stageDir = fs::path(tempDir) / L"Leapaper";
            fs::create_directories(fs::path(NativePath(stageDir)), ec);

            wchar_t hexHash[24]{};
            swprintf_s(hexHash, L"%016llx", static_cast<unsigned long long>(arg->dllHash));
            const std::wstring stagedName = std::wstring(L"LeapaperTaskbarTAP_") + hexHash + L".dll";
            fs::path candidate = stageDir / stagedName;
            const fs::path nativeCandidate(NativePath(candidate));

            const std::wstring selfTmpPrefix = std::wstring(L"LeapaperTaskbarTAP_") + hexHash + L".dll." +
                                               std::to_wstring(GetCurrentProcessId()) + L".";
            for (fs::directory_iterator it(fs::path(NativePath(stageDir)), ec), end; !ec && it != end; it.increment(ec)) {
                const auto& entry = *it;
                std::error_code fEc;
                if (!entry.is_regular_file(fEc) || fEc) continue;
                const std::wstring fn = entry.path().filename().wstring();
                const auto ext = entry.path().extension();
                const bool staleDll = (fn.rfind(L"LeapaperTaskbarTAP", 0) == 0 && ext == L".dll" && fn != stagedName);
                const bool staleTmp = (fn.rfind(L"LeapaperTaskbarTAP", 0) == 0 && ext == L".tmp" &&
                                       fn.rfind(selfTmpPrefix, 0) != 0);
                if (staleDll || staleTmp) {
                    std::error_code rmEc;
                    fs::remove(fs::path(NativePath(entry.path())), rmEc);
                    if (rmEc && staleDll) {
                        // Expected while an older Explorer still maps the file, but silent failure
                        // left a directory that never gets reclaimed and no trace at all.
                        AppendLog(L"TaskbarManager: could not remove stale staged DLL " + fn +
                                  L", err=" + std::to_wstring(rmEc.value()));
                    }
                }
            }

            ec.clear();
            if (hasSrcSize && fs::exists(nativeCandidate, ec) && !ec &&
                fs::file_size(nativeCandidate, ec) == srcSize && !ec &&
                ComputeFileFnv64(nativeCandidate.c_str()) == arg->dllHash) {
                stageDll = candidate;
            } else if (!isStale()) {
                ec.clear();
                wchar_t tmpSuffix[64]{};
                swprintf_s(tmpSuffix, L".%lu.%lu.%llu.tmp",
                           static_cast<unsigned long>(GetCurrentProcessId()),
                           static_cast<unsigned long>(GetCurrentThreadId()),
                           static_cast<unsigned long long>(arg->attachToken));
                fs::path tmpPath = candidate;
                tmpPath += tmpSuffix;
                const fs::path nativeTmp(NativePath(tmpPath));
                if (fs::copy_file(nativeSrcDll, nativeTmp, fs::copy_options::overwrite_existing, ec)) {
                    if (MoveFileExW(nativeTmp.c_str(), nativeCandidate.c_str(), MOVEFILE_REPLACE_EXISTING)) {
                        stageDll = candidate;
                    } else {
                        DeleteFileW(nativeTmp.c_str());
                        ec.clear();
                        if (hasSrcSize && fs::exists(nativeCandidate, ec) && !ec &&
                            fs::file_size(nativeCandidate, ec) == srcSize && !ec &&
                            ComputeFileFnv64(nativeCandidate.c_str()) == arg->dllHash) {
                            stageDll = candidate;
                        }
                    }
                } else {
                    DeleteFileW(nativeTmp.c_str());
                }
            }
        }

        if (arg->waitOldRetire && arg->dupRestoredEvt && arg->dupStopEvt && !isStale()) {
            // Do not reset the restored event here: InitTapIpc() cleared it before the one-shot
            // wake-up in PushTapState(), which has already gone out by now, so a signaled state
            // means the older build finished its retire while the DLL was being staged. Resetting
            // it dropped exactly that acknowledgement and forced the full timeout. Only the retire
            // paths of a TAP signal this session-less event, and the wait is one-shot per IPC
            // session (see EnsureXamlTapAttached), so a stale signal cannot leak into later waits.
            // Give any retiring older TAP DLL build time to restore & unadvise before hot-swapping.
            HANDLE retireHandles[2]{ arg->dupStopEvt, arg->dupRestoredEvt };
            if (WaitForMultipleObjects(2, retireHandles, FALSE, 1000) == WAIT_OBJECT_0 || isStale()) {
                finishToken();
                return 0;
            }
        }

        DWORD barPid = 0;
        HWND mainBar = FindExplorerMainTaskbar(&barPid);
        DWORD barTid = mainBar ? GetWindowThreadProcessId(mainBar, &barPid) : 0;
        if (!barTid || barPid != arg->explorerPid || isStale()) {
            finishToken();
            return 0;
        }

        // Plain full-path load: the TAP lives in %TEMP%\Leapaper, so restricting the search to
        // System32 would make the loader look for it in system32 instead of at stageDll.
        HMODULE hTap = LoadLibraryW(stageDll.c_str());
        if (!hTap) {
            arg->ctx->consecutiveFailures.fetch_add(1, std::memory_order_acq_rel);
            AppendLog(L"TaskbarManager: Failed to load " + stageDll.wstring() + L", err=" + std::to_wstring(GetLastError()));
            finishToken();
            return 0;
        }
        auto hookProc = reinterpret_cast<HOOKPROC>(reinterpret_cast<void*>(GetProcAddress(hTap, "LeapaperTapHookProc")));
        if (!hookProc) {
            FreeLibrary(hTap);
            arg->ctx->consecutiveFailures.fetch_add(1, std::memory_order_acq_rel);
            AppendLog(L"TaskbarManager: LeapaperTapHookProc export missing in " + stageDll.wstring() +
                      L" (size=" + (hasSrcSize ? std::to_wstring(srcSize) : std::wstring(L"unknown")) + L").");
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

        bool ready = false;
        HANDLE waitHandles[2]{ arg->dupStopEvt, arg->dupReadyEvt };
        const DWORD waitCount = (arg->dupStopEvt && arg->dupReadyEvt) ? 2u : 0u;
        const DWORD phaseTimeouts[3] = { 500u, 1500u, 10000u };
        for (int phase = 0; phase < 3 && waitCount == 2u && !isStale(); ++phase) {
            if (phase > 0) {
                SendMessageTimeoutW(mainBar, WM_NULL, 0, 0, SMTO_ABORTIFHUNG, 250, &msgRes);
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
        } else if (!isStale() && WaitForSingleObject(arg->dupStopEvt, 0) != WAIT_OBJECT_0) {
            arg->ctx->consecutiveFailures.fetch_add(1, std::memory_order_acq_rel);
            AppendLog(L"TaskbarManager: Timed out waiting for LeapaperTaskbarTAP ready signal.");
        }
        } catch (...) {
            // Never unwind a C++ exception across a Win32 thread entry point.
            arg->ctx->consecutiveFailures.fetch_add(1, std::memory_order_acq_rel);
        }
        finishToken();
    }
    return 0;
}

bool TaskbarManager::EnsureXamlTapAttached(DWORD explorerPid, PublishPolicy publish) {
    if (!explorerPid || !_tapCtx || _sessionLocked) return false;
    ReapAttachThreads();
    if (_tapCtx->IsAttachInProgress()) return false;
    if (!InitTapIpc()) {
        _tapCtx->consecutiveFailures.fetch_add(1);
        return false;
    }
    if (IsTapAttachedFor(explorerPid)) return true;
    if (_tapCtx->xamlTapActive.load()) {
        // Still flagged as attached but the TAP no longer signals Ready, i.e. its XAML
        // diagnostics site was released inside the same Explorer process. Re-attach
        // instead of reporting success to a caller that would then push into the void.
        _tapCtx->xamlTapActive.store(false, std::memory_order_release);
    }

    // Bind Ready event to this specific explorerPid so restarted Explorer never inherits a stale ready signal (BUG-03)
    EnsureTapReadyEventForPid(explorerPid);
    if (!_tapReadyEvt) {
        _tapCtx->consecutiveFailures.fetch_add(1);
        return false;
    }
    const bool alreadyReady = WaitForSingleObject(_tapReadyEvt, 0) == WAIT_OBJECT_0;

    // Publish actual monitor styles before the Explorer UI starts the TAP, including on a retry.
    if (publish == PublishPolicy::Always || !_tapPublishedThisSession) {
        if (!_taskbars.empty()) RefreshAllAttributes();
        else if (!_tapPublishedThisSession) PushTapState({ _config.desktopStyle, !_config.hideTaskbarLine }, false);
    }

    if (alreadyReady) {
        _tapIpcExisted = false;
        if (_tapPreviousNotified) {
            if (_tapLegacyUpdateEvt) { CloseHandle(_tapLegacyUpdateEvt); _tapLegacyUpdateEvt = nullptr; }
            if (_tapPreviousUpdateEvt) { CloseHandle(_tapPreviousUpdateEvt); _tapPreviousUpdateEvt = nullptr; }
        }
        _tapCtx->consecutiveFailures.store(0, std::memory_order_release);
        _nextTapRetryTick = 0;
        _tapCtx->tapExplorerPid.store(explorerPid);
        _tapCtx->xamlTapActive.store(true);
        return true;
    }

    const uint64_t newToken = _tapCtx->nextAttachToken.fetch_add(1, std::memory_order_relaxed) + 1;
    uint64_t expectedZero = 0;
    if (!_tapCtx->activeAttachToken.compare_exchange_strong(expectedZero, newToken, std::memory_order_acq_rel)) {
        return false;
    }

    if (!_tapStopEvt) {
        _tapStopEvt = CreateEventW(nullptr, TRUE, FALSE, nullptr);
    } else {
        ResetEvent(_tapStopEvt);
    }
    _tapCtx->targetExplorerPid.store(explorerPid);

    auto arg = std::make_unique<TapAttachWorkerArg>();
    arg->ctx = _tapCtx;
    arg->srcDllPath = _tapSrcDllPath;
    arg->explorerPid = explorerPid;
    arg->dllHash = _tapDllHash;
    arg->attachToken = newToken;
    arg->waitOldRetire = _tapIpcExisted || _tapLegacyUpdateEvt != nullptr || _tapPreviousUpdateEvt != nullptr;
    _tapIpcExisted = false;
    if (_tapPreviousNotified) {
        // The older build is woken exactly once per IPC session (PushTapState), and this worker is
        // the one that waits for its retire. Keeping the handles only made every later attach
        // (Explorer restart, lost site, keep-alive retries) sit out the full 1 s retire timeout
        // for a TAP that no longer exists: our own TAP creates the legacy event too, so it is
        // present whenever the host started next to a live TAP.
        if (_tapLegacyUpdateEvt) { CloseHandle(_tapLegacyUpdateEvt); _tapLegacyUpdateEvt = nullptr; }
        if (_tapPreviousUpdateEvt) { CloseHandle(_tapPreviousUpdateEvt); _tapPreviousUpdateEvt = nullptr; }
    }
    HANDLE curProc = GetCurrentProcess();
    if (_tapStopEvt) DuplicateHandle(curProc, _tapStopEvt, curProc, &arg->dupStopEvt, 0, FALSE, DUPLICATE_SAME_ACCESS);
    if (_tapReadyEvt) DuplicateHandle(curProc, _tapReadyEvt, curProc, &arg->dupReadyEvt, 0, FALSE, DUPLICATE_SAME_ACCESS);
    if (_tapRestoredEvt) DuplicateHandle(curProc, _tapRestoredEvt, curProc, &arg->dupRestoredEvt, 0, FALSE, DUPLICATE_SAME_ACCESS);

    if (!arg->dupStopEvt || !arg->dupReadyEvt) {
        _tapCtx->activeAttachToken.store(0, std::memory_order_release);
        _tapCtx->consecutiveFailures.fetch_add(1);
        return false;
    }
    TapAttachWorkerArg* rawArg = arg.release();
    HANDLE hThread = CreateThread(nullptr, 0, TapAttachThreadProc, rawArg, 0, nullptr);
    if (hThread) {
        _tapAttachThreads.push_back(hThread);
    } else {
        delete rawArg;
        _tapCtx->consecutiveFailures.fetch_add(1);
        uint64_t expected = newToken;
        _tapCtx->activeAttachToken.compare_exchange_strong(expected, 0, std::memory_order_acq_rel);
    }
    return false;
}

void TaskbarManager::PushTapState(const Appearance& app, bool restoreAll, bool force, bool hostExiting,
                                  std::span<const TapMonitorEntry> monitorEntries) {
    if (!_tapView) return;
    const uint32_t nextEnabled   = (_config.enabled && !restoreAll && !hostExiting) ? 1u : 0u;
    const uint32_t nextIsDark    = _isTaskbarDark ? 1u : 0u;
    const uint32_t nextIconStyle = nextEnabled ? static_cast<uint32_t>(_config.iconStyle) : static_cast<uint32_t>(TAP_ICON_AUTO);
    const uint32_t nextStyle     = static_cast<uint32_t>(app.style);
    const uint32_t nextBorder  = (restoreAll || hostExiting || app.showLine) ? 1u : 0u;
    const uint32_t nextRestore = (restoreAll || hostExiting) ? 1u : 0u;
    const uint32_t nextExiting = hostExiting ? 1u : 0u;
    const uint32_t nextMonCount = (!restoreAll && !hostExiting)
        ? static_cast<uint32_t>(std::min<size_t>(monitorEntries.size(), kMaxTapMonitors))
        : 0u;

    auto* st = reinterpret_cast<volatile TapSharedState*>(_tapView);
    bool monitorsMatch = (st->monitorCount == nextMonCount);
    if (monitorsMatch && nextMonCount > 0) {
        for (uint32_t i = 0; i < nextMonCount; ++i) {
            const auto& m = monitorEntries[i];
            if (st->monitors[i].taskbarHwnd != m.taskbarHwnd ||
                st->monitors[i].monitorId != m.monitorId ||
                st->monitors[i].style != m.style ||
                st->monitors[i].showBorder != m.showBorder) {
                monitorsMatch = false;
                break;
            }
        }
    }

    const DWORD selfPid = GetCurrentProcessId();
    if (!force &&
        st->version == kTapIpcVersion &&
        st->hostPid == selfPid &&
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
        _tapPublishedThisSession) {
        return;
    }

    if (force) {
        ++_tapForceNonce;
        if (_tapForceNonce == 0) _tapForceNonce = 1;
    }

    // Odd/even Seqlock with full MemoryBarrier() for ARM64 weak memory model (P0-3)
    uint32_t nextEven = (_tapGeneration + 2u) & ~1u;
    if (nextEven == 0) nextEven = 2u;
    InterlockedExchange(reinterpret_cast<volatile LONG*>(&st->generation), static_cast<LONG>(nextEven - 1u));
    MemoryBarrier();
    st->version         = kTapIpcVersion;
    st->hostPid         = selfPid;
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
        const auto& m = monitorEntries[i];
        st->monitors[i].taskbarHwnd = m.taskbarHwnd;
        st->monitors[i].monitorId   = m.monitorId;
        st->monitors[i].style       = m.style;
        st->monitors[i].showBorder  = m.showBorder;
    }
    MemoryBarrier();
    InterlockedExchange(reinterpret_cast<volatile LONG*>(&st->generation), static_cast<LONG>(nextEven));
    _tapGeneration  = nextEven;
    _tapPublishedThisSession = true;
    if (_tapUpdateEvt) SetEvent(_tapUpdateEvt);
    // Wake a previous version once to let it retire (even when its IPC view was
    // closed during normal exit). It must not receive each live style update.
    if (!_tapPreviousNotified) {
        if (_tapLegacyUpdateEvt) SetEvent(_tapLegacyUpdateEvt);
        if (_tapPreviousUpdateEvt) SetEvent(_tapPreviousUpdateEvt);
        _tapPreviousNotified = true;
    }
}

bool TaskbarManager::Initialize(HWND ownerHwnd, UINT startVisibilityMsg, UINT tapAttachedMsg, const TaskbarConfig& config) {
    if (_initialized) return true;

    _ownerHwnd = ownerHwnd;
    _startVisibilityMsg = startVisibilityMsg;
    _config = config;
    _tapCtx = std::make_shared<TapAttachContext>();
    _tapCtx->ownerHwnd = ownerHwnd;
    _tapCtx->tapAttachedMsg = tapAttachedMsg;
    s_instance = this;
    _initialized = true;

    SyncDynamicSubscriptions();
    if (_config.enabled) ResetState();
    return true;
}

void TaskbarManager::Shutdown(bool endingSession) {
    if (!_initialized) return;

    StopStartMenuGuardTimer();
    CancelTransitionReassert();
    ShutdownAppVisibility();

    if (_tapCtx) _tapCtx->shuttingDown.store(true);
    if (_tapStopEvt) SetEvent(_tapStopEvt);
    // Quiesce the attach workers before the restore publish: a worker that is still installing its
    // hook into Explorer could otherwise post a late "TAP attached" notification, or flip the attach
    // flag back to true after ShutdownTapIpc() cleared it below. The wait is bounded because Explorer
    // can be hung (the worker would then sit in SendMessageTimeoutW) and logoff has its own deadline.
    if (!WaitForAttachWorkers(endingSession ? 250u : 1500u)) {
        AppendLog(L"TaskbarManager: attach worker still running at shutdown; continuing without it.");
    }
    ReturnToStock(true);
    if (!endingSession && _tapView && _tapSessionRestoredEvt && _tapReadyEvt &&
        WaitForSingleObject(_tapReadyEvt, 0) == WAIT_OBJECT_0) {
        if (WaitForSingleObject(_tapSessionRestoredEvt, 750) == WAIT_TIMEOUT) {
            AppendLog(L"TaskbarManager: Explorer restore acknowledgment timed out; leaving the restore request active.");
        }
    }
    ShutdownTapIpc();
    _taskbars.clear();
    _initialized = false;
    if (s_instance == this) s_instance = nullptr;
}

bool TaskbarManager::NeedsKeepAliveTimer() const {
    if (!_initialized || !_config.enabled || _sessionLocked || !_tapCtx) return false;
    // Never surrender the timer. A healthy attach keeps a slow liveness watch (so a TAP that
    // releases its XAML diagnostics site is noticed and re-attached), and an unhealthy one must
    // keep a slow recovery poll: killing the timer after five failures left the rest of the
    // session with no periodic recovery path at all, which boot-time races hit immediately.
    // KeepAliveIntervalMs() slows the cadence down instead of dropping the timer.
    return true;
}

UINT TaskbarManager::KeepAliveIntervalMs() const {
    if (_tapCtx && IsTapAttachedFor(_tapCtx->tapExplorerPid.load(std::memory_order_acquire))) {
        return 60000u; // Liveness poll only; attach/retry cadence is handled below.
    }
    if (_tapCtx && _tapCtx->consecutiveFailures.load(std::memory_order_acquire) >= 5u) {
        return 60000u; // Retry budget exhausted: keep polling slowly instead of giving up for good.
    }
    const auto now = GetTickCount64();
    if (_nextTapRetryTick <= now) return 2500u;
    // Quantize to 500 ms so SyncTaskbarKeepAliveTimer() does not reset SetTimer() for minor jitter.
    const ULONGLONG remaining = std::clamp(_nextTapRetryTick - now, 2500ull, 60000ull);
    const ULONGLONG quantized = ((remaining + 250ull) / 500ull) * 500ull;
    return static_cast<UINT>(std::clamp(quantized, 2500ull, 60000ull));
}

void TaskbarManager::ApplyConfig(const TaskbarConfig& config) {
    if (_initialized && config == _config) return;
    const TaskbarConfig previous = _config;
    _config = config;
    if (!_initialized) return;

    if (_tapCtx) _tapCtx->consecutiveFailures.store(0, std::memory_order_release);
    _nextTapRetryTick = 0;
    SyncDynamicSubscriptions();

    if (!_config.enabled) {
        CancelTransitionReassert();
        if (previous.enabled || _tapView) {
            ReturnToStock(false);
            ScheduleTransitionReassert();
        }
        _taskbars.clear();
        return;
    }

    if (!previous.enabled || _taskbars.empty()) {
        ResetState();
        return;
    }
    if (_startMenuOpen && !IsStartMenuVisibleNow()) {
        SetStartMenuOpenState(false, nullptr, nullptr, false);
    }
    if (_config.dynamicMaximized && !previous.dynamicMaximized) ScanMaximizedWindows();
    if (_config.dynamicStart && !previous.dynamicStart) {
        bool visible = false;
        if (QueryAppVisibilityLauncherOpen(visible) && visible) {
            SetStartMenuOpenState(true, QueryStartMenuMonitor(), nullptr, false);
        }
    }

    // Applying a user setting must reassert the XAML properties: Explorer can
    // rebuild the visual tree during a theme transition without changing HWNDs.
    // Publish first when Explorer is unchanged, or let SyncExplorerTapState reset on PID swap.
    RefreshAllAttributes(true);
    if (SyncExplorerTapState(false, PublishPolicy::OnFirstPush)) {
        return;
    }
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
    // Signal and replace _tapStopEvt so retiring workers keep a permanently-signaled stop handle
    // while a freshly spawned attach worker for the new Explorer gets an unsignaled event.
    if (_tapStopEvt) {
        SetEvent(_tapStopEvt);
        CloseHandle(_tapStopEvt);
        _tapStopEvt = _tapMap ? CreateEventW(nullptr, TRUE, FALSE, nullptr) : nullptr;
    }
    ReapAttachThreads();
    if (_tapReadyEvt) {
        CloseHandle(_tapReadyEvt);
        _tapReadyEvt = nullptr;
        _tapReadyEvtPid = 0;
    }
    // The previous Explorer process is gone, so no old TAP instance remains to retire-wait on.
    _tapIpcExisted = false;
    _tapPreviousNotified = true;
    if (_tapLegacyUpdateEvt) { CloseHandle(_tapLegacyUpdateEvt); _tapLegacyUpdateEvt = nullptr; }
    if (_tapPreviousUpdateEvt) { CloseHandle(_tapPreviousUpdateEvt); _tapPreviousUpdateEvt = nullptr; }
    SyncDynamicSubscriptions();
    if (_config.enabled && !_sessionLocked) ResetState();
}

void TaskbarManager::OnTapAttached() {
    if (!_initialized) return;
    ReapAttachThreads();
    if (_config.enabled && !_sessionLocked) RefreshAllAttributes(true);
    else if (!_config.enabled) ReturnToStock(false);
}

void TaskbarManager::OnDisplayChange() {
    if (!_initialized || !_config.enabled || _sessionLocked) return;
    if (_tapCtx) _tapCtx->consecutiveFailures.store(0, std::memory_order_release);
    _nextTapRetryTick = 0;
    ResetState();
}

void TaskbarManager::OnSettingChange(UINT uiAction, LPARAM lParam) {
    if (!_initialized || !_config.enabled || _sessionLocked) return;
    if (uiAction == SPI_SETWORKAREA) {
        ResetState();
    } else if (uiAction == 0 && lParam != 0) {
        const wchar_t* section = reinterpret_cast<const wchar_t*>(lParam);
        if (_wcsicmp(section, L"ImmersiveColorSet") == 0) {
            // Accent color and Transparency Effects changes also broadcast ImmersiveColorSet
            // without flipping dark/light polarity, and Explorer can reset taskbar brushes on them.
            _isTaskbarDark = IsTaskbarDarkTheme();
            RefreshAllAttributes(true);
            ScheduleTransitionReassert();
        }
    }
}

void TaskbarManager::OnSessionLockChanged(bool locked) {
    _sessionLocked = locked;
    if (!_initialized) return;
    if (locked) {
        // The Peek hook is suspended while locked; its matching end event may be lost.
        _peekActive = false;
        ShutdownAppVisibility();
        StopStartMenuGuardTimer();
        CancelTransitionReassert();
    } else if (_config.enabled) {
        // A lock/suspend cycle is an environment change, not another failed attempt: Explorer may
        // have restarted and rebuilt its XAML tree while we were quiet, so a retry budget spent
        // before the lock says nothing about whether attaching can work now. Re-arm it so the
        // resume path retries on its normal cadence instead of being held at the 60s slow poll
        // (which a spent budget leaves behind) for the rest of the session.
        if (_tapCtx) _tapCtx->consecutiveFailures.store(0, std::memory_order_release);
        _nextTapRetryTick = 0;
        SyncDynamicSubscriptions();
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
    if (!_ownerHwnd || _sessionLocked) return;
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
    if (self->_initialized && !self->_sessionLocked) {
        if (!self->_config.enabled) {
            self->ReturnToStock(false);
            return;
        }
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

static bool IsOnScreenStartSurface(HWND hwnd, RECT* outRc = nullptr) {
    if (!hwnd || !IsWindow(hwnd)) return false;
    if (!IsWindowVisible(hwnd) || IsWindowCloakedAttr(hwnd)) return false;
    RECT rc{};
    if (FAILED(DwmGetWindowAttribute(hwnd, DWMWA_EXTENDED_FRAME_BOUNDS, &rc, sizeof(rc)))) {
        if (!GetWindowRect(hwnd, &rc)) return false;
    }
    if ((rc.right - rc.left) < 160 || (rc.bottom - rc.top) < 160) return false;
    if (outRc) *outRc = rc;
    return true;
}

bool TaskbarManager::IsStartMenuHwndStillVisible() const {
    return IsOnScreenStartSurface(_startMenuHwnd);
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
    wchar_t name[64]{};
    return QueryProcessImageBaseName(pid, name, 64) && IsShellHostProcessName(name);
}

bool TaskbarManager::PruneInvalidMaximizedWindows() {
    bool anyBecameEmpty = false;
    for (auto& info : _taskbars) {
        const bool wasNonEmpty = !info.maximizedWindows.empty();
        for (auto it = info.maximizedWindows.begin(); it != info.maximizedWindows.end(); ) {
            HWND w = *it;
            if (!IsWindow(w) || IsIconic(w) != FALSE || IsZoomed(w) == FALSE || !IsTrackedUserWindow(w)) {
                it = info.maximizedWindows.erase(it);
            } else {
                ++it;
            }
        }
        if (wasNonEmpty && info.maximizedWindows.empty()) {
            anyBecameEmpty = true;
        }
    }
    return anyBecameEmpty;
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
        HMONITOR startMon = (self->_taskbars.size() <= 1) ? nullptr : MonitorFromWindow(fg, MONITOR_DEFAULTTONEAREST);
        self->SetStartMenuOpenState(true, startMon, fg, true);
    }

    const bool inGracePeriod = (GetTickCount64() - self->_startOpenedTick) < 350u;
    if (inGracePeriod) return;

    bool launcherVis = false;
    const bool known = self->QueryAppVisibilityLauncherOpen(launcherVis);
    if (known && !launcherVis) {
        self->SetStartMenuOpenState(false, nullptr, nullptr, true);
        return;
    }

    const bool hwndVisible = self->_startMenuHwnd && self->IsStartMenuHwndStillVisible();
    if (self->_startMenuHwnd && !hwndVisible) {
        self->SetStartMenuOpenState(false, nullptr, nullptr, true);
        return;
    }

    const bool fgIsTransient = fg && self->IsStartOrShellTransientWindow(fg);
    if (!fgIsTransient && !hwndVisible) {
        if (++self->_startStaleTicks >= 2) {
            self->SetStartMenuOpenState(false, nullptr, nullptr, true);
        }
    } else {
        self->_startStaleTicks = 0;
    }
}

void TaskbarManager::OnStartMenuVisibilityChanged(bool visible) {
    if (!_initialized || !_config.enabled || !_config.dynamicStart || _sessionLocked) return;
    HWND startHwnd = nullptr;
    if (visible) {
        if (HWND fg = GetForegroundWindow(); fg && IsStartMenuWindow(fg, false)) {
            startHwnd = fg;
        }
    }
    SetStartMenuOpenState(visible, visible ? QueryStartMenuMonitor() : nullptr, startHwnd, true);
}

bool TaskbarManager::SyncExplorerTapState(bool throttled, PublishPolicy publish) {
    if (!_tapCtx) return false;
    DWORD livePid = 0;
    FindExplorerMainTaskbar(&livePid);
    if (livePid == 0) {
        if (throttled) {
            _tapCtx->consecutiveFailures.fetch_add(1);
            _nextTapRetryTick = GetTickCount64() + 2500u;
        }
        return false;
    }

    const DWORD trackedPid = _tapCtx->tapExplorerPid.load();
    if (trackedPid != 0 && livePid != trackedPid) {
        OnTaskbarCreated();
        return true;
    }
    // Healthy attach: nothing to do. Otherwise drop a stale "attached" flag (same Explorer
    // process, but the TAP released its XAML diagnostics site) so the retry path below runs.
    if (IsTapAttachedFor(livePid)) return false;
    if (_tapCtx->xamlTapActive.load()) {
        _tapCtx->xamlTapActive.store(false, std::memory_order_release);
    }
    if (!_tapCtx->IsAttachInProgress()) {
        const uint32_t fails = _tapCtx->consecutiveFailures.load(std::memory_order_acquire);
        if (throttled) {
            // Stop auto-retrying after 5 consecutive failures until Explorer restarts or user updates settings (OPT-3)
            if (fails >= 5u) return false;
            const ULONGLONG now = GetTickCount64();
            if (now < _nextTapRetryTick) return false;
            static constexpr ULONGLONG kBackoffMs[5] = { 2000u, 5000u, 15000u, 60000u, 60000u };
            _nextTapRetryTick = now + kBackoffMs[std::min<uint32_t>(fails, 4u)];
        }
        EnsureXamlTapAttached(livePid, publish);
    }
    return false;
}

void TaskbarManager::TickKeepAlive() {
    if (!NeedsKeepAliveTimer()) return;
    // A slow tick is the only recovery chance left once the retry budget is exhausted, so relax
    // it by one step here to let SyncExplorerTapState() attempt an attach again.
    if (!IsTapAttachedFor(_tapCtx->tapExplorerPid.load(std::memory_order_acquire))) {
        // An attach worker started from a non-throttled path (ResetState) can store 0 between the
        // test and the update; a plain fetch_sub would then wrap the counter to 0xFFFFFFFF, which
        // SyncExplorerTapState() treats as "budget spent" forever. Only decrement what we saw.
        auto& failures = _tapCtx->consecutiveFailures;
        uint32_t observed = failures.load(std::memory_order_acquire);
        if (observed >= 5u) {
            // Reset to 4 so every 60 s slow tick guarantees one recovery attempt even if failures
            // accumulated past 5 (e.g., from multiple transient errors).
            failures.compare_exchange_strong(observed, 4u, std::memory_order_acq_rel);
        }
    }
    if (SyncExplorerTapState(true)) return;

    bool missingTaskbar = _taskbars.empty();
    for (const auto& info : _taskbars) {
        if (!IsWindow(info.taskbarWindow)) {
            missingTaskbar = true;
            break;
        }
    }
    if (missingTaskbar && FindExplorerMainTaskbar()) {
        ResetState(false);
        return;
    }
}

void TaskbarManager::SyncDynamicSubscriptions() {
    const bool needMaxHooks = _config.enabled && _config.dynamicMaximized;
    const bool needStart = _config.enabled && _config.dynamicStart && !_sessionLocked;

    // The peek hook is only registered while a dynamic style needs it. When it is not,
    // no PeekEnd can ever arrive, so a latched peek would silently pin every taskbar to
    // the desktop style for the rest of the session.
    if (!needMaxHooks && !needStart) {
        _peekActive = false;
    }

    if (!needMaxHooks) {
        for (auto& info : _taskbars) {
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
        RECT rc{};
        if (!IsOnScreenStartSurface(hwnd, &rc)) return false;
        if (!MonitorFromRect(&rc, MONITOR_DEFAULTTONULL)) return false;
    }
    return true;
}

bool TaskbarManager::IsStartMenuVisibleNow() const {
    bool launcherVis = false;
    if (QueryAppVisibilityLauncherOpen(launcherVis)) {
        if (!launcherVis) return false;
        if (!_startMenuHwnd) return true;
        if (!IsStartMenuHwndStillVisible()) return false;
        return true;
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
    return IsProcessImageName(pid, L"StartMenuExperienceHost.exe") && IsOnScreenStartSurface(candidate);
}

void TaskbarManager::InitAppVisibility() {
    if (!_ownerHwnd || !_startVisibilityMsg) return;
    IAppVisibility* av = nullptr;
    if (SUCCEEDED(CoCreateInstance(__uuidof(AppVisibility), nullptr, CLSCTX_ALL, __uuidof(IAppVisibility), reinterpret_cast<void**>(&av))) && av) {
        auto* sink = new (std::nothrow) StartVisibilitySink(_ownerHwnd, _startVisibilityMsg);
        if (!sink) {
            av->Release();
            return;
        }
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

TaskbarManager::MonitorInfo* TaskbarManager::FindTaskbar(HMONITOR mon) {
    for (auto& info : _taskbars) {
        if (info.monitor == mon) return &info;
    }
    return nullptr;
}

const TaskbarManager::MonitorInfo* TaskbarManager::FindTaskbar(HMONITOR mon) const {
    for (const auto& info : _taskbars) {
        if (info.monitor == mon) return &info;
    }
    return nullptr;
}

void TaskbarManager::InsertTaskbar(HMONITOR mon, HWND hwnd) {
    if (auto* existing = FindTaskbar(mon)) {
        // Never let a secondary taskbar (e.g., hidden auto-hide fallback) clobber Shell_TrayWnd.
        if (existing->taskbarWindow != hwnd &&
            ClassNameEquals(existing->taskbarWindow, L"Shell_TrayWnd") &&
            ClassNameEquals(hwnd, L"Shell_SecondaryTrayWnd")) {
            return;
        }
        existing->taskbarWindow = hwnd;
        existing->maximizedWindows.clear();
        return;
    }
    _taskbars.push_back(MonitorInfo{ mon, hwnd, {} });
}

void TaskbarManager::ResetState(bool attach) {
    if (_resetting || !_config.enabled || _sessionLocked) return;
    _resetting = true;

    _taskbars.clear();
    _peekActive = false;
    _showingDesktop = false;
    StopStartMenuGuardTimer();
    CancelTransitionReassert();
    _startMenuOpen = false;
    _startMenuHwnd = nullptr;
    _startMonitor = nullptr;
    _startStaleTicks = 0;
    _isTaskbarDark = IsTaskbarDarkTheme();

    APPBARDATA stateData{};
    stateData.cbSize = sizeof(stateData);
    const bool autoHide = (SHAppBarMessage(ABM_GETSTATE, &stateData) & ABS_AUTOHIDE) != 0;

    // Collect auto-hide taskbar -> HMONITOR bindings once per ResetState() instead of repeating
    // EnumDisplayMonitors x 4 ABM_GETAUTOHIDEBAREX RPCs for every taskbar window.
    AutoHideBarMapCtx autoHideBars;
    if (autoHide) {
        EnumDisplayMonitors(nullptr, nullptr, EnumMonitorAutoHideBarsProc, reinterpret_cast<LPARAM>(&autoHideBars));
    }
    auto resolveBarMonitor = [&](HWND bar) -> HMONITOR {
        for (const auto& [ahBar, ahMon] : autoHideBars.bars) {
            if (ahBar == bar) return ahMon;
        }
        return MonitorFromWindow(bar, MONITOR_DEFAULTTONEAREST);
    };

    DWORD xamlExplorerPid = 0;
    if (HWND mainBar = FindExplorerMainTaskbar(&xamlExplorerPid)) {
        InsertTaskbar(resolveBarMonitor(mainBar), mainBar);
    }

    HWND secBar = nullptr;
    while ((secBar = FindWindowExW(nullptr, secBar, L"Shell_SecondaryTrayWnd", nullptr)) != nullptr) {
        DWORD secPid = 0;
        GetWindowThreadProcessId(secBar, &secPid);
        if ((xamlExplorerPid != 0 && secPid == xamlExplorerPid) || IsExplorerWindow(secBar)) {
            InsertTaskbar(resolveBarMonitor(secBar), secBar);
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

    _resetting = false;

    const bool ipcReady = InitTapIpc();
    RefreshAllAttributes(true);
    if (attach && ipcReady && xamlExplorerPid != 0) {
        EnsureXamlTapAttached(xamlExplorerPid, PublishPolicy::OnFirstPush);
    }
}

bool TaskbarManager::IsTrackedMaximized(HWND hwnd) const {
    for (const auto& info : _taskbars) {
        if (ContainsHwnd(info.maximizedWindows, hwnd)) return true;
    }
    return false;
}

namespace {
struct MaxScanContext {
    TaskbarManager* self = nullptr;
    bool passedDesktop = false;
};
} // namespace

BOOL CALLBACK TaskbarManager::EnumMaximizedWindowsProc(HWND hwnd, LPARAM lParam) {
    auto* ctx = reinterpret_cast<MaxScanContext*>(lParam);
    auto* self = ctx->self;
    if (!ctx->passedDesktop) {
        if (self->IsDesktopShellWindow(hwnd) && FindWindowExW(hwnd, nullptr, L"SHELLDLL_DefView", nullptr) != nullptr) {
            ctx->passedDesktop = true;
            return TRUE; // Keep scanning briefly to check whether visible maximized windows lie behind Desktop (Win+D)
        }
        if (IsZoomed(hwnd) != FALSE && IsIconic(hwnd) == FALSE) {
            self->InsertWindow(hwnd, false);
        }
        return TRUE;
    }
    // Behind Desktop in Z-order: only set _showingDesktop if a real visible maximized user window is occluded by it.
    if (IsZoomed(hwnd) != FALSE && IsIconic(hwnd) == FALSE && self->IsTrackedUserWindow(hwnd)) {
        self->_showingDesktop = true;
        return FALSE;
    }
    return TRUE;
}

bool TaskbarManager::ScanMaximizedWindows() {
    std::vector<bool> prevHasMax;
    prevHasMax.reserve(_taskbars.size());
    for (auto& info : _taskbars) {
        prevHasMax.push_back(!info.maximizedWindows.empty());
        info.maximizedWindows.clear();
    }
    const bool prevShowingDesktop = _showingDesktop;
    _showingDesktop = false;
    MaxScanContext ctx{ this, false };
    EnumWindows(EnumMaximizedWindowsProc, reinterpret_cast<LPARAM>(&ctx));
    bool changed = (_showingDesktop != prevShowingDesktop);
    for (size_t i = 0; !changed && i < _taskbars.size(); ++i) {
        if ((!_taskbars[i].maximizedWindows.empty()) != prevHasMax[i]) changed = true;
    }
    return changed;
}

bool TaskbarManager::IsTrackedUserWindow(HWND hwnd) const {
    if (!hwnd || !IsWindow(hwnd) ||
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

bool TaskbarManager::InsertWindow(HWND hwnd, bool refresh) {
    if (!hwnd || _taskbars.empty()) return false;

    const bool maximized = (IsZoomed(hwnd) != FALSE) && (IsIconic(hwnd) == FALSE) && IsTrackedUserWindow(hwnd);
    const HMONITOR mon = maximized ? MonitorFromWindow(hwnd, MONITOR_DEFAULTTONEAREST) : nullptr;

    bool anyTransition = false;
    for (auto& info : _taskbars) {
        const bool wasEmpty = info.maximizedWindows.empty();
        bool changed = false;
        if (maximized && info.monitor == mon) {
            changed = InsertHwnd(info.maximizedWindows, hwnd);
        } else {
            changed = EraseHwnd(info.maximizedWindows, hwnd);
        }

        // Only push taskbar update when empty <-> non-empty state actually transitions
        if (changed && (wasEmpty != info.maximizedWindows.empty())) {
            anyTransition = true;
        }
    }
    // Coalesce cross-monitor drag transitions into a single IPC write + event wakeup
    if (anyTransition && refresh && _config.enabled) {
        RefreshAllAttributes(false);
    }
    return anyTransition;
}

bool TaskbarManager::RemoveWindowFromAll(HWND hwnd, bool refresh) {
    if (!hwnd) return false;
    bool anyBecameEmpty = false;
    for (auto& info : _taskbars) {
        if (EraseHwnd(info.maximizedWindows, hwnd) && info.maximizedWindows.empty()) {
            anyBecameEmpty = true;
        }
    }
    if (anyBecameEmpty && refresh && _config.enabled) {
        RefreshAllAttributes(false);
    }
    return anyBecameEmpty;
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
            return { _config.startStyle, showLine };
        }
    }
    if (_config.dynamicMaximized && !info.maximizedWindows.empty()) {
        return { _config.maximizedStyle, showLine };
    }
    return { _config.desktopStyle, showLine };
}

void TaskbarManager::RefreshAllAttributes(bool force) {
    if (_taskbars.empty() || !_tapView) return;

    HMONITOR primary = MonitorFromPoint(POINT{ 0, 0 }, MONITOR_DEFAULTTOPRIMARY);
    const MonitorInfo* fallbackInfo = FindTaskbar(primary);
    if (!fallbackInfo) fallbackInfo = &_taskbars.front();
    const Appearance fallbackApp = ResolveAppearance(fallbackInfo->monitor, *fallbackInfo);

    std::array<TapMonitorEntry, kMaxTapMonitors> monEntries{};
    size_t count = 0;
    for (const auto& info : _taskbars) {
        const Appearance app = ResolveAppearance(info.monitor, info);
        if (count < monEntries.size()) {
            TapMonitorEntry entry{};
            entry.taskbarHwnd = static_cast<uint64_t>(reinterpret_cast<uintptr_t>(info.taskbarWindow));
            entry.monitorId   = static_cast<uint64_t>(reinterpret_cast<uintptr_t>(info.monitor));
            entry.style       = static_cast<uint32_t>(app.style);
            entry.showBorder  = app.showLine ? 1u : 0u;
            monEntries[count++] = entry;
        }
    }
    std::sort(monEntries.begin(), monEntries.begin() + count,
              [](const TapMonitorEntry& a, const TapMonitorEntry& b) { return a.taskbarHwnd < b.taskbarHwnd; });
    PushTapState(fallbackApp, false, force, false, std::span(monEntries).first(count));
}

void TaskbarManager::ReturnToStock(bool hostExiting) {
    Appearance normal{ TaskbarStyle::Normal, true };
    if (_tapView) {
        PushTapState(normal, true, true, hostExiting);
    }
}

void TaskbarManager::HandleWinEvent(DWORD event, HWND hwnd, LONG idObject, LONG idChild) {
    if (!_initialized || _sessionLocked) return;

    if (!_config.enabled) return;
    if (event == kEventSystemPeekStart || event == kEventSystemPeekEnd) {
        const bool peek = (event == kEventSystemPeekStart);
        if (peek != _peekActive) {
            _peekActive = peek;
            // Peek only changes the selection when a dynamic style is active.
            if (_config.dynamicMaximized || _config.dynamicStart) RefreshAllAttributes(true);
        }
        return;
    }
    if (!_config.dynamicMaximized && !_config.dynamicStart) return;

    // Only the maximized-window tracking needs the root window. Avoid GetAncestor() on already
    // top-level windows (main.cpp already filters WS_CHILD on non-FOREGROUND/DESTROY events).
    const auto resolveRoot = [hwnd]() {
        if (!hwnd || !IsWindow(hwnd)) return hwnd;
        if ((GetWindowLongPtrW(hwnd, GWL_STYLE) & WS_CHILD) == 0) return hwnd;
        HWND root = GetAncestor(hwnd, GA_ROOT);
        return root ? root : hwnd;
    };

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
            const HWND rootHwnd = resolveRoot();
            if (rootHwnd && IsDesktopShellWindow(rootHwnd)) {
                if (ScanMaximizedWindows()) {
                    RefreshAllAttributes(true);
                    ScheduleTransitionReassert();
                }
            } else if (_showingDesktop) {
                if (ScanMaximizedWindows()) {
                    RefreshAllAttributes();
                }
            } else {
                bool changed = PruneInvalidMaximizedWindows();
                if (rootHwnd && InsertWindow(rootHwnd, false)) {
                    changed = true;
                }
                if (changed) {
                    RefreshAllAttributes();
                }
            }
        }
        return;
    }

    if (idObject != OBJID_WINDOW || idChild != CHILDID_SELF || !hwnd) return;

    if (_config.dynamicStart) {
        if (_startMenuOpen && (event == EVENT_OBJECT_HIDE || event == EVENT_OBJECT_CLOAKED || event == EVENT_OBJECT_DESTROY)) {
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
    const HWND rootHwnd = resolveRoot();

    switch (event) {
    case EVENT_OBJECT_HIDE:
    case EVENT_OBJECT_DESTROY:
    case EVENT_OBJECT_CLOAKED:
    case EVENT_SYSTEM_MINIMIZESTART:
        if (IsTrackedMaximized(rootHwnd) && RemoveWindowFromAll(rootHwnd, true)) {
            ScheduleTransitionReassert();
        }
        break;
    case EVENT_OBJECT_SHOW:
    case EVENT_OBJECT_UNCLOAKED:
    case EVENT_SYSTEM_MINIMIZEEND:
    case EVENT_SYSTEM_MOVESIZEEND:
        if ((IsZoomed(rootHwnd) != FALSE || IsTrackedMaximized(rootHwnd)) &&
            InsertWindow(rootHwnd, true)) {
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
            if (const auto* info = FindTaskbar(curMon); info && ContainsHwnd(info->maximizedWindows, rootHwnd)) {
                return; // Still maximized on the same monitor; skip DWM IPC
            }
        }
        if (InsertWindow(rootHwnd, true)) {
            ScheduleTransitionReassert();
        }
        break;
    }
    default:
        break;
    }
}

} // namespace leapaper
