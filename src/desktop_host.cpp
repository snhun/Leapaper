#include "desktop_host.h"
#include "win_utils.h"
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

static bool IsIgnoredOverlayOrShellProcess(HWND hwnd, const wchar_t* cls) {
    DWORD pid = 0;
    GetWindowThreadProcessId(hwnd, &pid);
    wchar_t name[128]{};
    if (!QueryProcessImageBaseName(pid, name, 128)) return false;
    if (_wcsicmp(name, L"explorer.exe") == 0) {
        return (!cls || wcscmp(cls, L"CabinetWClass") != 0);
    }
    return _wcsicmp(name, L"StartMenuExperienceHost.exe") == 0 ||
           _wcsicmp(name, L"SearchHost.exe") == 0 ||
           _wcsicmp(name, L"ShellExperienceHost.exe") == 0 ||
           _wcsicmp(name, L"TextInputHost.exe") == 0 ||
           _wcsicmp(name, L"NVIDIA Overlay.exe") == 0 ||
           _wcsicmp(name, L"NVIDIA Share.exe") == 0;
}

static bool IsShellOrDesktopClass(const wchar_t* cls) {
    if (!cls || !*cls) return false;
    return wcscmp(cls, L"Progman") == 0 ||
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
           wcscmp(cls, L"CEF-OSC-WIDGET") == 0;
}

static bool IsShellOrDesktopWindow(HWND hwnd, wchar_t* outCls = nullptr, int outClsCap = 0) {
    if (!hwnd) return true;
    if (hwnd == g_cachedProgman || hwnd == g_cachedWorkerW || hwnd == g_cachedDefView ||
        hwnd == GetShellWindow() || hwnd == GetDesktopWindow()) {
        return true;
    }
    wchar_t localBuf[64]{};
    wchar_t* buf = (outCls && outClsCap > 0) ? outCls : localBuf;
    int cap = (outCls && outClsCap > 0) ? outClsCap : 64;
    if (GetClassNameW(hwnd, buf, cap) > 0) {
        return IsShellOrDesktopClass(buf);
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
    if (!wallpaperHwnd || !IsWindow(wallpaperHwnd)) return false;

    HWND progman = FindWindowW(L"Progman", nullptr);
    if (!progman) return false;
    g_cachedProgman = progman;

    bool progmanRaised = (GetWindowLongPtrW(progman, GWL_EXSTYLE) & WS_EX_NOREDIRECTIONBITMAP) != 0;

    EnumCtx ctx{};
    if (progmanRaised) {
        ctx.defView = FindWindowExW(progman, nullptr, L"SHELLDLL_DefView", nullptr);
        ctx.workerW = FindWindowExW(progman, nullptr, L"WorkerW", nullptr);
    }
    // On a freshly restarted Win11 24H2/25H2 explorer.exe, Progman may not have spawned its
    // child WorkerW wallpaper layer yet until 0x052C is sent.
    if (!ctx.defView || !ctx.workerW) {
        DWORD_PTR result = 0;
        SendMessageTimeoutW(progman, 0x052C, 0xD, 0x1, SMTO_NORMAL | SMTO_ABORTIFHUNG, 1000, &result);
        progmanRaised = (GetWindowLongPtrW(progman, GWL_EXSTYLE) & WS_EX_NOREDIRECTIONBITMAP) != 0;
        if (progmanRaised) {
            ctx.defView = FindWindowExW(progman, nullptr, L"SHELLDLL_DefView", nullptr);
            ctx.workerW = FindWindowExW(progman, nullptr, L"WorkerW", nullptr);
        }
        if (!ctx.defView) {
            EnumWindows(EnumTopWindowsProc, reinterpret_cast<LPARAM>(&ctx));
            if (!ctx.workerW) {
                HWND childDefView = FindWindowExW(progman, nullptr, L"SHELLDLL_DefView", nullptr);
                HWND childWorkerW = FindWindowExW(progman, nullptr, L"WorkerW", nullptr);
                if (childDefView && childWorkerW) {
                    ctx.defView = childDefView;
                    ctx.workerW = childWorkerW;
                    progmanRaised = true;
                }
            }
        }
    }

    const bool canAttachRaised = progmanRaised && (ctx.defView != nullptr);
    const bool canAttachClassic = !canAttachRaised && (ctx.workerW != nullptr);
    if (!canAttachRaised && !canAttachClassic) {
        // Explorer is still initializing Progman/SHELLDLL_DefView/WorkerW; let caller retry shortly.
        return false;
    }

    g_cachedDefView = ctx.defView;
    g_cachedWorkerW = ctx.workerW;
    g_isRaisedDesktop = canAttachRaised;

    int vw = GetSystemMetrics(SM_CXVIRTUALSCREEN);
    int vh = GetSystemMetrics(SM_CYVIRTUALSCREEN);

    // Configure child style and reparent only when changed so WM_DISPLAYCHANGE avoids redundant style churn.
    LONG_PTR curEx = GetWindowLongPtrW(wallpaperHwnd, GWL_EXSTYLE);
    LONG_PTR nextEx = (curEx & ~(WS_EX_LAYERED | WS_EX_APPWINDOW)) | WS_EX_NOREDIRECTIONBITMAP | WS_EX_TOOLWINDOW | WS_EX_NOACTIVATE | WS_EX_TRANSPARENT;
    bool styleChanged = false;
    if (nextEx != curEx) {
        SetWindowLongPtrW(wallpaperHwnd, GWL_EXSTYLE, nextEx);
        styleChanged = true;
    }

    LONG_PTR curStyle = GetWindowLongPtrW(wallpaperHwnd, GWL_STYLE);
    LONG_PTR nextStyle = (curStyle & ~WS_POPUP) | WS_CHILD | WS_CLIPSIBLINGS | WS_CLIPCHILDREN;
    if (nextStyle != curStyle) {
        SetWindowLongPtrW(wallpaperHwnd, GWL_STYLE, nextStyle);
        styleChanged = true;
    }

    HWND targetParent = g_isRaisedDesktop ? progman : ctx.workerW;
    if (GetParent(wallpaperHwnd) != targetParent) {
        SetParent(wallpaperHwnd, targetParent);
        styleChanged = true;
    }
    UINT swpFlags = SWP_NOACTIVATE | SWP_SHOWWINDOW | (styleChanged ? SWP_FRAMECHANGED : 0u);
    SetWindowPos(wallpaperHwnd, g_isRaisedDesktop ? ctx.defView : nullptr, 0, 0, vw, vh, swpFlags);
    return GetParent(wallpaperHwnd) == targetParent;
}

bool IsWallpaperProperlyAttached(HWND wallpaperHwnd) {
    if (!wallpaperHwnd || !IsWindow(wallpaperHwnd) || !IsWindowVisible(wallpaperHwnd)) return false;
    if (!g_cachedProgman || !IsWindow(g_cachedProgman)) return false;
    if (g_isRaisedDesktop) {
        return g_cachedDefView && IsWindow(g_cachedDefView) && GetParent(wallpaperHwnd) == g_cachedProgman;
    }
    return g_cachedWorkerW && IsWindow(g_cachedWorkerW) && GetParent(wallpaperHwnd) == g_cachedWorkerW;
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
static bool g_needRestoreSlideshow = false;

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
            g_needRestoreSlideshow = true;
        }
    }
}

void RestoreSystemSlideshow() {
    if (!g_needRestoreSlideshow) return;
    g_needRestoreSlideshow = false;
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
    // Clear g_slideshowSuspended so Explorer restart re-checks slideshow, while preserving g_needRestoreSlideshow for exit.
    g_slideshowSuspended = false;
}

bool IsOnBatteryPower() {
    SYSTEM_POWER_STATUS st{};
    return GetSystemPowerStatus(&st) && st.ACLineStatus == 0;
}

static bool IsZeroAlphaLayered(HWND hwnd, LONG_PTR exStyle) {
    if ((exStyle & WS_EX_LAYERED) == 0) return false;
    BYTE alpha = 255;
    DWORD flags = 0;
    return GetLayeredWindowAttributes(hwnd, nullptr, &alpha, &flags) && (flags & LWA_ALPHA) && alpha == 0;
}

static HWND GetDesktopTopLevelWindow() {
    if (g_cachedDefView && IsWindow(g_cachedDefView)) {
        if (HWND top = GetAncestor(g_cachedDefView, GA_ROOT)) return top;
    }
    if (g_cachedProgman && IsWindow(g_cachedProgman)) {
        if (FindWindowExW(g_cachedProgman, nullptr, L"SHELLDLL_DefView", nullptr)) {
            return g_cachedProgman;
        }
    }
    EnumCtx ctx{};
    EnumWindows(EnumTopWindowsProc, reinterpret_cast<LPARAM>(&ctx));
    if (ctx.defView && IsWindow(ctx.defView)) {
        if (HWND top = GetAncestor(ctx.defView, GA_ROOT)) return top;
    }
    return GetShellWindow();
}

static bool IsDesktopFocusWindow(HWND hwnd, HWND desktopTop) {
    if (!hwnd) return false;
    HWND root = GetAncestor(hwnd, GA_ROOT);
    if (!root) root = hwnd;
    if (desktopTop && (hwnd == desktopTop || root == desktopTop)) return true;
    if (hwnd == GetShellWindow() || root == GetShellWindow() ||
        hwnd == g_cachedProgman || root == g_cachedProgman ||
        hwnd == g_cachedDefView || hwnd == g_cachedWorkerW) {
        return true;
    }
    wchar_t cls[64]{};
    if (GetClassNameW(root, cls, 64) > 0) {
        if (wcscmp(cls, L"Progman") == 0 ||
            wcscmp(cls, L"SHELLDLL_DefView") == 0 ||
            wcscmp(cls, L"SysListView32") == 0) {
            return true;
        }
        if (wcscmp(cls, L"WorkerW") == 0 &&
            FindWindowExW(root, nullptr, L"SHELLDLL_DefView", nullptr) != nullptr) {
            return true;
        }
    }
    return false;
}

struct FullscreenAboveDesktopCtx {
    HWND hostHwnd;
    HWND settingsHwnd;
    HWND desktopTop;
    bool desktopReachedFirst = false;
    bool foundFullscreen = false;
};

static BOOL CALLBACK EnumFullscreenAboveDesktopProc(HWND hwnd, LPARAM lParam) {
    auto* ctx = reinterpret_cast<FullscreenAboveDesktopCtx*>(lParam);
    if (ctx->desktopTop && hwnd == ctx->desktopTop) {
        // Reached the Desktop in top-to-bottom Z-order before any fullscreen window (Show Desktop active).
        ctx->desktopReachedFirst = true;
        return FALSE;
    }
    if (hwnd == ctx->hostHwnd || hwnd == ctx->settingsHwnd) return TRUE;
    if (!IsWindowVisible(hwnd) || IsIconic(hwnd)) return TRUE;

    LONG_PTR ex = GetWindowLongPtrW(hwnd, GWL_EXSTYLE);
    if (ex & (WS_EX_TOOLWINDOW | WS_EX_TRANSPARENT)) return TRUE;
    if ((ex & WS_EX_NOACTIVATE) != 0 && (ex & WS_EX_APPWINDOW) == 0) return TRUE;
    if (IsZeroAlphaLayered(hwnd, ex)) return TRUE;

    RECT rawRc{};
    if (!GetWindowRect(hwnd, &rawRc) || (rawRc.right - rawRc.left) < 400 || (rawRc.bottom - rawRc.top) < 300) return TRUE;
    HMONITOR mon = MonitorFromWindow(hwnd, MONITOR_DEFAULTTONEAREST);
    MONITORINFO mi{ sizeof(mi) };
    if (!GetMonitorInfoW(mon, &mi) || ComputeOverlapRatio(rawRc, mi.rcMonitor) < 0.95) return TRUE;

    wchar_t cls[64]{};
    if (IsShellOrDesktopWindow(hwnd, cls, 64)) return TRUE;
    if (wcscmp(cls, L"ApplicationFrameWindow") == 0 && GetWindowTextLengthW(hwnd) == 0) return TRUE;
    if (IsWindowCloakedAttr(hwnd)) return TRUE;

    RECT winRc = GetVisualWindowRect(hwnd);
    if (ComputeOverlapRatio(winRc, mi.rcMonitor) >= 0.98 && !IsIgnoredOverlayOrShellProcess(hwnd, cls)) {
        // Found a real fullscreen/borderless app ABOVE the Desktop.
        ctx->foundFullscreen = true;
        return FALSE;
    }
    return TRUE;
}

bool IsFullscreenAppRunning(HWND hostHwnd, HWND settingsHwnd) {
    HWND desktopTop = GetDesktopTopLevelWindow();
    HWND fg = GetForegroundWindow();
    // When the user explicitly switches view to the Desktop (e.g. Win+D / Show Desktop),
    // allow the wallpaper to play even if a borderless fullscreen game remains unminimized behind it.
    if (fg && IsDesktopFocusWindow(fg, desktopTop)) return false;

    if (desktopTop) {
        FullscreenAboveDesktopCtx fsCtx{ hostHwnd, settingsHwnd, desktopTop, false, false };
        EnumWindows(EnumFullscreenAboveDesktopProc, reinterpret_cast<LPARAM>(&fsCtx));
        if (fsCtx.foundFullscreen) return true;
        if (fsCtx.desktopReachedFirst) return false;
    }

    // Check exclusive D3D / presentation state so overlays (e.g. NVIDIA Overlay) cannot short-circuit it.
    QUERY_USER_NOTIFICATION_STATE quns{};
    if (SUCCEEDED(SHQueryUserNotificationState(&quns)) &&
        (quns == QUNS_RUNNING_D3D_FULL_SCREEN || quns == QUNS_PRESENTATION_MODE)) {
        return true;
    }

    if (!fg || fg == hostHwnd || fg == settingsHwnd) return false;

    HWND rootFg = GetAncestor(fg, GA_ROOT);
    if (!rootFg) rootFg = fg;
    if (rootFg == hostHwnd || rootFg == settingsHwnd) return false;

    wchar_t rootCls[64]{};
    if (IsShellOrDesktopWindow(fg) || IsShellOrDesktopWindow(rootFg, rootCls, 64)) return false;
    if (!IsWindowVisible(rootFg) || IsIconic(rootFg)) return false;

    LONG_PTR fgEx = GetWindowLongPtrW(rootFg, GWL_EXSTYLE);
    if (fgEx & (WS_EX_TOOLWINDOW | WS_EX_TRANSPARENT)) return false;
    if ((fgEx & WS_EX_NOACTIVATE) != 0 && (fgEx & WS_EX_APPWINDOW) == 0) return false;
    if (IsZeroAlphaLayered(rootFg, fgEx)) return false;
    if (IsWindowCloakedAttr(rootFg)) return false;

    HMONITOR mon = MonitorFromWindow(rootFg, MONITOR_DEFAULTTONEAREST);
    MONITORINFO mi{ sizeof(mi) };
    if (!GetMonitorInfoW(mon, &mi)) return false;

    RECT winRc = GetVisualWindowRect(rootFg);
    if (ComputeOverlapRatio(winRc, mi.rcMonitor) < 0.98) return false;

    return !IsIgnoredOverlayOrShellProcess(rootFg, rootCls);
}

struct OcclusionCtx {
    HWND hostHwnd;
    HWND settingsHwnd;
    HWND desktopTop;
    bool covered = false;
};

static BOOL CALLBACK EnumOcclusionProc(HWND hwnd, LPARAM lParam) {
    auto* ctx = reinterpret_cast<OcclusionCtx*>(lParam);
    // EnumWindows walks top-to-bottom Z-order: anything behind desktopTop (e.g. during Show Desktop)
    // is obscured by the Desktop itself and cannot cover the wallpaper.
    if (ctx->desktopTop && hwnd == ctx->desktopTop) return FALSE;
    if (hwnd == ctx->hostHwnd || hwnd == ctx->settingsHwnd) return TRUE;
    if (!IsWindowVisible(hwnd) || IsIconic(hwnd)) return TRUE;

    LONG_PTR ex = GetWindowLongPtrW(hwnd, GWL_EXSTYLE);
    if (ex & (WS_EX_TOOLWINDOW | WS_EX_TRANSPARENT)) return TRUE;
    if ((ex & WS_EX_NOACTIVATE) != 0 && (ex & WS_EX_APPWINDOW) == 0) return TRUE;
    if (IsZeroAlphaLayered(hwnd, ex)) return TRUE;

    // Fast local checks BEFORE any monitor or DWM IPC
    if (IsZoomed(hwnd) != FALSE) {
        RECT zRc{};
        if (!GetWindowRect(hwnd, &zRc) || (zRc.right - zRc.left) < 200 || (zRc.bottom - zRc.top) < 150) return TRUE;
        wchar_t cls[64]{};
        if (IsShellOrDesktopWindow(hwnd, cls, 64)) return TRUE;
        if (wcscmp(cls, L"ApplicationFrameWindow") == 0 && GetWindowTextLengthW(hwnd) == 0) return TRUE;
        if (IsWindowCloakedAttr(hwnd) || IsIgnoredOverlayOrShellProcess(hwnd, cls)) return TRUE;
        ctx->covered = true;
        return FALSE;
    }

    RECT rawRc{};
    if (!GetWindowRect(hwnd, &rawRc) || (rawRc.right - rawRc.left) < 400 || (rawRc.bottom - rawRc.top) < 300) return TRUE;
    HMONITOR mon = MonitorFromWindow(hwnd, MONITOR_DEFAULTTONEAREST);
    MONITORINFO mi{ sizeof(mi) };
    if (!GetMonitorInfoW(mon, &mi) || ComputeOverlapRatio(rawRc, mi.rcWork) < 0.90) return TRUE;

    wchar_t cls[64]{};
    if (IsShellOrDesktopWindow(hwnd, cls, 64)) return TRUE;
    if (wcscmp(cls, L"ApplicationFrameWindow") == 0 && GetWindowTextLengthW(hwnd) == 0) return TRUE;
    if (IsWindowCloakedAttr(hwnd)) return TRUE;

    RECT winRc = GetVisualWindowRect(hwnd);
    if (ComputeOverlapRatio(winRc, mi.rcWork) >= 0.95) {
        if (IsIgnoredOverlayOrShellProcess(hwnd, cls)) return TRUE;
        ctx->covered = true;
        return FALSE;
    }
    return TRUE;
}

bool IsMaximizedWindowCoveringDesktop(HWND hostHwnd, HWND settingsHwnd) {
    HWND desktopTop = GetDesktopTopLevelWindow();
    OcclusionCtx ctx{ hostHwnd, settingsHwnd, desktopTop, false };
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
    return ReadPersonalizeIsDark(L"AppsUseLightTheme", false);
}

} // namespace leapaper
