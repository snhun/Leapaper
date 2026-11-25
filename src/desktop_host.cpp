#include "desktop_host.h"
#include <dwmapi.h>
#include <psapi.h>
#include <shellapi.h>
#include <shobjidl.h>
#include <wrl/client.h>
#include <algorithm>
#include <cwchar>

namespace leapaper {

static HWND g_cachedProgman = nullptr;
static HWND g_cachedDefView = nullptr;
static HWND g_cachedWorkerW = nullptr;
static bool g_isRaisedDesktop = false;

struct EnumCtx {
    HWND defView = nullptr;
    HWND workerW = nullptr;
};

static BOOL CALLBACK EnumTopWindowsProc(HWND topHandle, LPARAM lParam) {
    auto* ctx = reinterpret_cast<EnumCtx*>(lParam);
    HWND shell = FindWindowExW(topHandle, nullptr, L"SHELLDLL_DefView", nullptr);
    if (shell != nullptr) {
        ctx->defView = shell;
        ctx->workerW = FindWindowExW(nullptr, topHandle, L"WorkerW", nullptr);
        return FALSE;
    }
    return TRUE;
}

static bool IsWindowCloaked(HWND hwnd) {
    DWORD cloaked = 0;
    return SUCCEEDED(DwmGetWindowAttribute(hwnd, DWMWA_CLOAKED, &cloaked, sizeof(cloaked))) && cloaked != 0;
}

static bool IsIgnoredOverlayOrShellProcess(HWND hwnd, const wchar_t* cls) {
    DWORD pid = 0;
    GetWindowThreadProcessId(hwnd, &pid);
    if (!pid) return false;
    HANDLE proc = OpenProcess(PROCESS_QUERY_LIMITED_INFORMATION, FALSE, pid);
    if (!proc) return false;
    wchar_t path[MAX_PATH]{};
    DWORD sz = MAX_PATH;
    bool ignored = false;
    if (QueryFullProcessImageNameW(proc, 0, path, &sz)) {
        const wchar_t* base = wcsrchr(path, L'\\');
        const wchar_t* name = base ? (base + 1) : path;
        if (_wcsicmp(name, L"explorer.exe") == 0) {
            ignored = (!cls || wcscmp(cls, L"CabinetWClass") != 0);
        } else if (_wcsicmp(name, L"StartMenuExperienceHost.exe") == 0 ||
                   _wcsicmp(name, L"SearchHost.exe") == 0 ||
                   _wcsicmp(name, L"ShellExperienceHost.exe") == 0 ||
                   _wcsicmp(name, L"TextInputHost.exe") == 0 ||
                   _wcsicmp(name, L"NVIDIA Overlay.exe") == 0 ||
                   _wcsicmp(name, L"NVIDIA Share.exe") == 0) {
            ignored = true;
        }
    }
    CloseHandle(proc);
    return ignored;
}

static bool IsShellOrDesktopWindow(HWND hwnd) {
    if (!hwnd) return true;
    if (hwnd == g_cachedProgman || hwnd == g_cachedWorkerW || hwnd == g_cachedDefView ||
        hwnd == GetShellWindow() || hwnd == GetDesktopWindow()) {
        return true;
    }
    wchar_t cls[64]{};
    if (GetClassNameW(hwnd, cls, 64) > 0) {
        if (wcscmp(cls, L"Progman") == 0 ||
            wcscmp(cls, L"WorkerW") == 0 ||
            wcscmp(cls, L"SHELLDLL_DefView") == 0 ||
            wcscmp(cls, L"SysListView32") == 0 ||
            wcscmp(cls, L"Shell_TrayWnd") == 0 ||
            wcscmp(cls, L"Shell_SecondaryTrayWnd") == 0 ||
            wcscmp(cls, L"Windows.UI.Core.CoreWindow") == 0 ||
            wcscmp(cls, L"XamlExplorerHostIslandWindow") == 0 ||
            wcscmp(cls, L"TopLevelWindowForOverflowXamlIsland") == 0 ||
            wcscmp(cls, L"ApplicationManager_DesktopShellWindow") == 0 ||
            wcscmp(cls, L"ForegroundStaging") == 0 ||
            wcscmp(cls, L"EdgeUiInputTopWndClass") == 0 ||
            wcscmp(cls, L"CEF-OSC-WIDGET") == 0) {
            return true;
        }
    }
    return false;
}

static RECT GetVisualWindowRect(HWND hwnd) {
    RECT rc{};
    if (FAILED(DwmGetWindowAttribute(hwnd, DWMWA_EXTENDED_FRAME_BOUNDS, &rc, sizeof(rc)))) {
        GetWindowRect(hwnd, &rc);
    }
    return rc;
}

static double ComputeOverlapRatio(const RECT& winRc, const RECT& refRc) {
    LONG interL = std::max(winRc.left, refRc.left);
    LONG interT = std::max(winRc.top, refRc.top);
    LONG interR = std::min(winRc.right, refRc.right);
    LONG interB = std::min(winRc.bottom, refRc.bottom);
    if (interR <= interL || interB <= interT) return 0.0;
    double interArea = (double)(interR - interL) * (double)(interB - interT);
    double refArea = (double)(refRc.right - refRc.left) * (double)(refRc.bottom - refRc.top);
    return refArea > 0.0 ? (interArea / refArea) : 0.0;
}

bool AttachWindowToDesktop(HWND wallpaperHwnd) {
    HWND progman = FindWindowW(L"Progman", nullptr);
    if (!progman) return false;
    g_cachedProgman = progman;

    bool progmanRaised = (GetWindowLongPtrW(progman, GWL_EXSTYLE) & WS_EX_NOREDIRECTIONBITMAP) != 0;

    EnumCtx ctx{};
    if (progmanRaised) {
        ctx.defView = FindWindowExW(progman, nullptr, L"SHELLDLL_DefView", nullptr);
        ctx.workerW = FindWindowExW(progman, nullptr, L"WorkerW", nullptr);
    }
    // Note: On a freshly restarted Win11 24H2/25H2 explorer.exe, Progman has SHELLDLL_DefView
    // but has NOT spawned its child WorkerW wallpaper layer yet until 0x052C is sent!
    if (!ctx.defView || !ctx.workerW) {
        DWORD_PTR result = 0;
        SendMessageTimeoutW(progman, 0x052C, 0xD, 0x1, SMTO_NORMAL, 1000, &result);
        progmanRaised = (GetWindowLongPtrW(progman, GWL_EXSTYLE) & WS_EX_NOREDIRECTIONBITMAP) != 0;
        if (progmanRaised) {
            ctx.defView = FindWindowExW(progman, nullptr, L"SHELLDLL_DefView", nullptr);
            ctx.workerW = FindWindowExW(progman, nullptr, L"WorkerW", nullptr);
        }
        if (!ctx.defView) {
            EnumWindows(EnumTopWindowsProc, reinterpret_cast<LPARAM>(&ctx));
            if (!ctx.workerW) {
                ctx.defView = FindWindowExW(progman, nullptr, L"SHELLDLL_DefView", nullptr);
                ctx.workerW = FindWindowExW(progman, nullptr, L"WorkerW", nullptr);
                progmanRaised = (ctx.defView != nullptr);
            }
        }
    }

    g_cachedDefView = ctx.defView;
    g_cachedWorkerW = ctx.workerW;
    g_isRaisedDesktop = progmanRaised && (ctx.defView != nullptr);

    int vw = GetSystemMetrics(SM_CXVIRTUALSCREEN);
    int vh = GetSystemMetrics(SM_CYVIRTUALSCREEN);

    LONG_PTR exStyle = GetWindowLongPtrW(wallpaperHwnd, GWL_EXSTYLE);
    exStyle = (exStyle & ~(WS_EX_LAYERED | WS_EX_APPWINDOW)) | WS_EX_NOREDIRECTIONBITMAP | WS_EX_TOOLWINDOW | WS_EX_NOACTIVATE | WS_EX_TRANSPARENT;
    SetWindowLongPtrW(wallpaperHwnd, GWL_EXSTYLE, exStyle);

    LONG_PTR style = GetWindowLongPtrW(wallpaperHwnd, GWL_STYLE);
    SetWindowLongPtrW(wallpaperHwnd, GWL_STYLE,
        (style & ~WS_POPUP) | WS_CHILD | WS_VISIBLE | WS_CLIPSIBLINGS | WS_CLIPCHILDREN);

    if (g_isRaisedDesktop) {
        SetParent(wallpaperHwnd, progman);
        SetWindowPos(wallpaperHwnd, ctx.defView, 0, 0, vw, vh, SWP_NOACTIVATE | SWP_SHOWWINDOW | SWP_FRAMECHANGED);
        return true;
    }

    if (ctx.workerW) {
        SetParent(wallpaperHwnd, ctx.workerW);
        SetWindowPos(wallpaperHwnd, nullptr, 0, 0, vw, vh, SWP_NOACTIVATE | SWP_SHOWWINDOW | SWP_FRAMECHANGED);
        return true;
    }

    SetParent(wallpaperHwnd, progman);
    SetWindowPos(wallpaperHwnd, nullptr, 0, 0, vw, vh, SWP_NOACTIVATE | SWP_SHOWWINDOW | SWP_FRAMECHANGED);
    return true;
}

bool EnsureDesktopZOrder(HWND wallpaperHwnd) {
    if (!g_isRaisedDesktop || !wallpaperHwnd || !IsWindow(wallpaperHwnd)) return false;
    if (!g_cachedProgman || !IsWindow(g_cachedProgman)) return false;

    HWND defView = (g_cachedDefView && IsWindow(g_cachedDefView))
        ? g_cachedDefView
        : FindWindowExW(g_cachedProgman, nullptr, L"SHELLDLL_DefView", nullptr);
    if (!defView) return false;
    g_cachedDefView = defView;

    if (GetWindow(defView, GW_HWNDNEXT) != wallpaperHwnd) {
        SetWindowPos(wallpaperHwnd, defView, 0, 0, 0, 0,
            SWP_NOMOVE | SWP_NOSIZE | SWP_NOACTIVATE | SWP_NOSENDCHANGING);
        return true;
    }
    return false;
}

static bool g_slideshowSuspended = false;

HWND GetCachedProgman() {
    return g_cachedProgman;
}

void SuspendSystemSlideshowIfActive() {
    if (g_slideshowSuspended) return;
    Microsoft::WRL::ComPtr<IDesktopWallpaper> dw;
    if (FAILED(CoCreateInstance(CLSID_DesktopWallpaper, nullptr, CLSCTX_ALL, IID_PPV_ARGS(&dw))) || !dw) {
        return;
    }
    DESKTOP_SLIDESHOW_STATE state{};
    if (SUCCEEDED(dw->GetStatus(&state)) && (state & DSS_ENABLED) && (state & DSS_SLIDESHOW)) {
        if (SUCCEEDED(dw->Enable(FALSE))) {
            g_slideshowSuspended = true;
        }
    }
}

void RestoreSystemSlideshow() {
    if (!g_slideshowSuspended) return;
    g_slideshowSuspended = false;
    Microsoft::WRL::ComPtr<IDesktopWallpaper> dw;
    if (SUCCEEDED(CoCreateInstance(CLSID_DesktopWallpaper, nullptr, CLSCTX_ALL, IID_PPV_ARGS(&dw))) && dw) {
        dw->Enable(TRUE);
    }
}

void RefreshDesktopAfterDetach() {
    if (g_cachedProgman && IsWindow(g_cachedProgman)) {
        RedrawWindow(g_cachedProgman, nullptr, nullptr, RDW_INVALIDATE | RDW_UPDATENOW | RDW_ALLCHILDREN);
    }
    if (g_cachedWorkerW && IsWindow(g_cachedWorkerW)) {
        RedrawWindow(g_cachedWorkerW, nullptr, nullptr, RDW_INVALIDATE | RDW_UPDATENOW | RDW_ALLCHILDREN);
    }
}

void ResetDesktopHostCache() {
    g_cachedProgman = nullptr;
    g_cachedDefView = nullptr;
    g_cachedWorkerW = nullptr;
    g_isRaisedDesktop = false;
    g_slideshowSuspended = false;
}

bool IsOnBatteryPower() {
    SYSTEM_POWER_STATUS st{};
    return GetSystemPowerStatus(&st) && st.ACLineStatus == 0;
}

bool IsFullscreenAppRunning(HWND hostHwnd, HWND settingsHwnd) {
    HWND fg = GetForegroundWindow();
    if (!fg || fg == hostHwnd || fg == settingsHwnd) return false;

    HWND rootFg = GetAncestor(fg, GA_ROOT);
    if (!rootFg) rootFg = fg;
    if (rootFg == hostHwnd || rootFg == settingsHwnd) return false;
    if (IsShellOrDesktopWindow(fg) || IsShellOrDesktopWindow(rootFg)) return false;
    if (!IsWindowVisible(rootFg) || IsIconic(rootFg)) return false;

    LONG_PTR fgEx = GetWindowLongPtrW(rootFg, GWL_EXSTYLE);
    if (fgEx & (WS_EX_TOOLWINDOW | WS_EX_TRANSPARENT)) return false;
    if ((fgEx & WS_EX_NOACTIVATE) != 0 && (fgEx & WS_EX_APPWINDOW) == 0) return false;
    if (fgEx & WS_EX_LAYERED) {
        BYTE alpha = 255;
        DWORD flags = 0;
        if (GetLayeredWindowAttributes(rootFg, nullptr, &alpha, &flags) && (flags & LWA_ALPHA) && alpha == 0) {
            return false;
        }
    }
    if (IsWindowCloaked(rootFg)) return false;

    HMONITOR mon = MonitorFromWindow(rootFg, MONITOR_DEFAULTTONEAREST);
    MONITORINFO mi{ sizeof(mi) };
    if (!GetMonitorInfoW(mon, &mi)) return false;

    RECT winRc = GetVisualWindowRect(rootFg);
    bool isFullscreen = ComputeOverlapRatio(winRc, mi.rcMonitor) >= 0.98;
    if (!isFullscreen) {
        QUERY_USER_NOTIFICATION_STATE state{};
        isFullscreen = SUCCEEDED(SHQueryUserNotificationState(&state)) &&
            (state == QUNS_RUNNING_D3D_FULL_SCREEN || state == QUNS_PRESENTATION_MODE);
    }
    if (!isFullscreen) return false;

    wchar_t cls[64]{};
    GetClassNameW(rootFg, cls, 64);
    return !IsIgnoredOverlayOrShellProcess(rootFg, cls);
}

struct OcclusionCtx {
    HWND hostHwnd;
    HWND settingsHwnd;
    bool covered = false;
};

static bool IsZeroAlphaLayered(HWND hwnd, LONG_PTR exStyle) {
    if ((exStyle & WS_EX_LAYERED) == 0) return false;
    BYTE alpha = 255;
    DWORD flags = 0;
    return GetLayeredWindowAttributes(hwnd, nullptr, &alpha, &flags) && (flags & LWA_ALPHA) && alpha == 0;
}

static BOOL CALLBACK EnumOcclusionProc(HWND hwnd, LPARAM lParam) {
    auto* ctx = reinterpret_cast<OcclusionCtx*>(lParam);
    if (hwnd == ctx->hostHwnd || hwnd == ctx->settingsHwnd) return TRUE;
    if (!IsWindowVisible(hwnd) || IsIconic(hwnd)) return TRUE;

    LONG_PTR ex = GetWindowLongPtrW(hwnd, GWL_EXSTYLE);
    if (ex & (WS_EX_TOOLWINDOW | WS_EX_TRANSPARENT)) return TRUE;
    if ((ex & WS_EX_NOACTIVATE) != 0 && (ex & WS_EX_APPWINDOW) == 0) return TRUE;
    if (IsZeroAlphaLayered(hwnd, ex)) return TRUE;

    // Fast local checks BEFORE any monitor or DWM IPC
    if (IsZoomed(hwnd) != FALSE) {
        if (IsShellOrDesktopWindow(hwnd) || IsWindowCloaked(hwnd)) return TRUE;
        wchar_t cls[64]{};
        GetClassNameW(hwnd, cls, 64);
        if (IsIgnoredOverlayOrShellProcess(hwnd, cls)) return TRUE;
        ctx->covered = true;
        return FALSE;
    }

    RECT rawRc{};
    if (!GetWindowRect(hwnd, &rawRc) || (rawRc.right - rawRc.left) < 400 || (rawRc.bottom - rawRc.top) < 300) return TRUE;
    HMONITOR mon = MonitorFromWindow(hwnd, MONITOR_DEFAULTTONEAREST);
    MONITORINFO mi{ sizeof(mi) };
    if (!GetMonitorInfoW(mon, &mi) || ComputeOverlapRatio(rawRc, mi.rcWork) < 0.90) return TRUE;

    if (IsShellOrDesktopWindow(hwnd) || IsWindowCloaked(hwnd)) return TRUE;

    RECT winRc = GetVisualWindowRect(hwnd);
    if (ComputeOverlapRatio(winRc, mi.rcWork) >= 0.95) {
        wchar_t cls[64]{};
        GetClassNameW(hwnd, cls, 64);
        if (IsIgnoredOverlayOrShellProcess(hwnd, cls)) return TRUE;
        ctx->covered = true;
        return FALSE;
    }
    return TRUE;
}

bool IsMaximizedWindowCoveringDesktop(HWND hostHwnd, HWND settingsHwnd) {
    OcclusionCtx ctx{ hostHwnd, settingsHwnd, false };
    EnumWindows(EnumOcclusionProc, reinterpret_cast<LPARAM>(&ctx));
    return ctx.covered;
}

void TrimWorkingSet() {
    HeapCompact(GetProcessHeap(), 0);
    EmptyWorkingSet(GetCurrentProcess());
}

void TrimWorkingSetIfAboveMb(size_t thresholdMb) {
    PROCESS_MEMORY_COUNTERS pmc{};
    pmc.cb = sizeof(pmc);
    if (GetProcessMemoryInfo(GetCurrentProcess(), &pmc, sizeof(pmc))) {
        if (pmc.WorkingSetSize > thresholdMb * 1024u * 1024u) {
            TrimWorkingSet();
        }
    }
}

bool IsWindowsDarkTheme() {
    DWORD val = 1, sz = sizeof(val);
    if (RegGetValueW(HKEY_CURRENT_USER,
            L"Software\\Microsoft\\Windows\\CurrentVersion\\Themes\\Personalize",
            L"AppsUseLightTheme", RRF_RT_REG_DWORD, nullptr, &val, &sz) == ERROR_SUCCESS) {
        return val == 0;
    }
    return false;
}

} // namespace leapaper
