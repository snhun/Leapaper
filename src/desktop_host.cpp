#include "desktop_host.h"
#include "settings_store.h"
#include "win_utils.h"
#include <dwmapi.h>
#include <shellapi.h>
#include <shobjidl.h>
#include <wrl/client.h>
#include <algorithm>
#include <cwchar>
#include <filesystem>

namespace fs = std::filesystem;

namespace leapaper {

static HWND g_cachedProgman = nullptr;
static HWND g_cachedDefView = nullptr;
static HWND g_cachedWorkerW = nullptr;
static bool g_isRaisedDesktop = false;
// Geometry that AttachWindowToDesktop last applied successfully. IsWallpaperProperlyAttached()
// compares it with the live virtual-screen layout (monitor added/removed/resized/rearranged):
// Explorer never resizes a foreign child window, so a host left at an old physical layout surfaces
// here to get repaired by the existing watchdog.
static RECT g_appliedVirtualRect{};
static HWND g_appliedParent = nullptr;
static bool g_geometryApplied = false;
// Layout probe bookkeeping for the 0x052C handshake (see AttachWindowToDesktop).
static HWND g_layoutProbedProgman = nullptr;
static constexpr int kMaxLayoutProbeAttempts = 3;
static int g_layoutProbeAttempts = 0;

struct EnumCtx {
    HWND defView = nullptr;
    HWND workerW = nullptr;
    DWORD shellPid = 0; // Zero when only looking for the desktop's top-level window.
};

static BOOL CALLBACK EnumTopWindowsProc(HWND topHandle, LPARAM lParam) {
    auto* ctx = reinterpret_cast<EnumCtx*>(lParam);
    HWND shell = FindWindowExW(topHandle, nullptr, L"SHELLDLL_DefView", nullptr);
    if (shell == nullptr) return TRUE;
    if (!ctx->shellPid) {
        ctx->defView = shell;
        return FALSE;
    }
    DWORD owner = 0;
    GetWindowThreadProcessId(shell, &owner);
    if (owner != ctx->shellPid) return TRUE;
    if (!ctx->defView) ctx->defView = shell;
    // On a classic desktop (Win10 / Win11 <= 23H2) before 0x052C splits Progman, SHELLDLL_DefView
    // is still a child of Progman (not a WorkerW). Do not grab an unrelated hidden utility WorkerW
    // behind Progman; wait for 0x052C to create the real visible wallpaper WorkerW sibling.
    wchar_t topCls[32]{};
    if (GetClassNameW(topHandle, topCls, ARRAYSIZE(topCls)) <= 0 || wcscmp(topCls, L"WorkerW") != 0) {
        return TRUE;
    }
    // Look for the visible sibling wallpaper layer owned by the same shell.
    for (HWND candidate = topHandle; (candidate = FindWindowExW(nullptr, candidate, L"WorkerW", nullptr));) {
        owner = 0;
        GetWindowThreadProcessId(candidate, &owner);
        if (owner == ctx->shellPid && IsWindowVisible(candidate) &&
            FindWindowExW(candidate, nullptr, L"SHELLDLL_DefView", nullptr) == nullptr) {
            ctx->defView = shell;
            ctx->workerW = candidate;
            return FALSE;
        }
    }
    return TRUE;
}

// Fills outCls with the window class whenever it returns false; the caller reuses it.
static bool IsShellOrDesktopWindow(HWND hwnd, wchar_t* outCls, int outClsCap) {
    if (!hwnd) return true;
    if (hwnd == g_cachedProgman || hwnd == g_cachedWorkerW || hwnd == g_cachedDefView ||
        hwnd == GetShellWindow() || hwnd == GetDesktopWindow()) {
        return true;
    }
    if (GetClassNameW(hwnd, outCls, outClsCap) <= 0) {
        return true;
    }
    return IsShellOrOverlayClassName(outCls);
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

struct MonitorUnionCtx {
    RECT rc{};
    bool hasRc = false;
};

static BOOL CALLBACK EnumMonitorUnionProc(HMONITOR, HDC, LPRECT monitorRc, LPARAM lParam) {
    auto* ctx = reinterpret_cast<MonitorUnionCtx*>(lParam);
    if (monitorRc == nullptr) return TRUE;
    if (!ctx->hasRc) {
        ctx->rc = *monitorRc;
        ctx->hasRc = true;
        return TRUE;
    }
    ctx->rc.left = std::min(ctx->rc.left, monitorRc->left);
    ctx->rc.top = std::min(ctx->rc.top, monitorRc->top);
    ctx->rc.right = std::max(ctx->rc.right, monitorRc->right);
    ctx->rc.bottom = std::max(ctx->rc.bottom, monitorRc->bottom);
    return TRUE;
}

// Bounding box of every display, in physical pixels.
// GetSystemMetrics is documented as not DPI aware and "should not be used if the calling thread is
// per-monitor DPI aware" (this process ships a PerMonitorV2 manifest), so its virtual-screen metrics
// are not a dependable source for window geometry on mixed-DPI multi-monitor layouts. Enumerate the
// monitors instead and fall back to the system metrics only when enumeration yields nothing usable.
bool GetDesktopVirtualRect(RECT& out) {
    MonitorUnionCtx ctx;
    EnumDisplayMonitors(nullptr, nullptr, EnumMonitorUnionProc, reinterpret_cast<LPARAM>(&ctx));
    if (ctx.hasRc && ctx.rc.right > ctx.rc.left && ctx.rc.bottom > ctx.rc.top) {
        out = ctx.rc;
        return true;
    }
    const int x = GetSystemMetrics(SM_XVIRTUALSCREEN);
    const int y = GetSystemMetrics(SM_YVIRTUALSCREEN);
    const int w = GetSystemMetrics(SM_CXVIRTUALSCREEN);
    const int h = GetSystemMetrics(SM_CYVIRTUALSCREEN);
    if (w <= 0 || h <= 0) return false;
    out = RECT{ x, y, x + w, y + h };
    return true;
}

bool AttachWindowToDesktop(HWND wallpaperHwnd) {
    if (!wallpaperHwnd || !IsWindow(wallpaperHwnd)) return false;
    // A recycled HWND value can point at another process's window once Explorer rebuilds the
    // desktop; SetWindowLongPtr/SetParent/SetWindowPos below would then rewrite that window.
    DWORD ownerPid = 0;
    GetWindowThreadProcessId(wallpaperHwnd, &ownerPid);
    if (ownerPid != GetCurrentProcessId()) {
        g_geometryApplied = false;
        g_appliedParent = nullptr;
        return false;
    }

    HWND progman = FindWindowW(L"Progman", nullptr);
    if (!progman) return false;
    g_cachedProgman = progman;

    bool progmanRaised = (GetWindowLongPtrW(progman, GWL_EXSTYLE) & WS_EX_NOREDIRECTIONBITMAP) != 0;

    EnumCtx ctx{};
    GetWindowThreadProcessId(progman, &ctx.shellPid);
    if (!ctx.shellPid) return false;
    if (progmanRaised) {
        ctx.defView = FindWindowExW(progman, nullptr, L"SHELLDLL_DefView", nullptr);
        ctx.workerW = FindWindowExW(progman, nullptr, L"WorkerW", nullptr);
    } else {
        // On the classic WorkerW layout (Windows 10 / 11 <= 23H2) the wallpaper layer may already
        // exist; locate it before sending 0x052C so display/unlock reattaches avoid a blocking
        // cross-process round trip on every attach.
        EnumWindows(EnumTopWindowsProc, reinterpret_cast<LPARAM>(&ctx));
    }
    // On a freshly restarted Win11 24H2/25H2 explorer.exe, Progman may not have spawned its
    // child WorkerW wallpaper layer yet until 0x052C is sent.
    if (!ctx.defView || !ctx.workerW) {
        // 0x052C makes Explorer rebuild its wallpaper layer: one cross-process round trip that also
        // blocks this thread while it runs (SMTO_BLOCK) and re-enters through our Progman reorder
        // hook. AttachWindowToDesktop is called from every retry/watchdog tick, so bound it to a
        // few attempts per Progman instead of re-sending it on each attempt.
        if (g_layoutProbedProgman != progman) {
            g_layoutProbedProgman = progman;
            g_layoutProbeAttempts = 0;
        }
        if (g_layoutProbeAttempts < kMaxLayoutProbeAttempts) {
            ++g_layoutProbeAttempts;
            DWORD_PTR result = 0;
            SendMessageTimeoutW(progman, 0x052C, 0xD, 0x1, SMTO_BLOCK | SMTO_ABORTIFHUNG, 150, &result);
            progmanRaised = (GetWindowLongPtrW(progman, GWL_EXSTYLE) & WS_EX_NOREDIRECTIONBITMAP) != 0;
            if (progmanRaised) {
                ctx.defView = FindWindowExW(progman, nullptr, L"SHELLDLL_DefView", nullptr);
                ctx.workerW = FindWindowExW(progman, nullptr, L"WorkerW", nullptr);
            }
        }
        if (!ctx.defView || (!progmanRaised && !ctx.workerW)) {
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

    // The raised layout parents the wallpaper to Progman and anchors it at SHELLDLL_DefView, so that
    // anchor must be a sibling of the window being positioned. A DefView found by the EnumWindows
    // fallback above can belong to a WorkerW of the classic layout instead; using it as an anchor
    // inside Progman violates the z-order contract and leaves the wallpaper stacked against the
    // wrong window (typically behind the icons or invisible). Treat that state as classic.
    const bool defViewIsProgmanChild = ctx.defView != nullptr && GetParent(ctx.defView) == progman;
    const bool canAttachRaised = progmanRaised && defViewIsProgmanChild;
    const bool canAttachClassic = !canAttachRaised && (ctx.workerW != nullptr);
    if (!canAttachRaised && !canAttachClassic) {
        // Explorer is still initializing Progman/SHELLDLL_DefView/WorkerW; let caller retry shortly.
        return false;
    }

    g_cachedDefView = ctx.defView;
    g_cachedWorkerW = ctx.workerW;
    g_isRaisedDesktop = canAttachRaised;

    RECT virtualRc{};
    if (!GetDesktopVirtualRect(virtualRc)) return false;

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
    if (GetParent(wallpaperHwnd) != targetParent) {
        // Reparent refused (a dying Explorer layer): nothing was positioned, so nothing is recorded.
        g_geometryApplied = false;
        g_appliedParent = nullptr;
        return false;
    }

    // Child windows are positioned in their parent's client coordinates, and Explorer's wallpaper
    // layer does not necessarily have its client origin at the virtual-screen corner (mixed-DPI
    // layouts and restarted Explorer sessions both shift it). Map the desktop rect instead of
    // assuming (0,0), which used to leave the wallpaper offset by the virtual-screen origin.
    RECT target = virtualRc;
    MapWindowPoints(HWND_DESKTOP, targetParent, reinterpret_cast<POINT*>(&target), 2);

    UINT swpFlags = SWP_NOACTIVATE | SWP_SHOWWINDOW | (styleChanged ? SWP_FRAMECHANGED : 0u);
    if (!SetWindowPos(wallpaperHwnd, g_isRaisedDesktop ? ctx.defView : nullptr, target.left, target.top,
                      target.right - target.left, target.bottom - target.top, swpFlags)) {
        g_geometryApplied = false;
        g_appliedParent = nullptr;
        return false;
    }
    // Record what was applied, not what the window reports back: a cross-process child can be
    // rescaled by DPI virtualization, and comparing the request with the live layout keeps the
    // detection below free of false positives.
    g_appliedVirtualRect = virtualRc;
    g_appliedParent = targetParent;
    g_geometryApplied = true;
    // The probe budget only exists to stop retry/watchdog loops from re-sending 0x052C while the
    // layout is not ready. Once an attach succeeded, give the next attach (unlock, display change,
    // host lost) its own budget: on the classic layout each attach consumes one probe, so after
    // three successful attaches Explorer could otherwise never be asked to rebuild a lost wallpaper
    // WorkerW again until the watchdog reset the whole cache.
    g_layoutProbeAttempts = 0;
    return true;
}

bool IsWallpaperProperlyAttached(HWND wallpaperHwnd) {
    if (!wallpaperHwnd || !IsWindow(wallpaperHwnd) || !IsWindowVisible(wallpaperHwnd)) return false;
    if (!g_cachedProgman || !IsWindow(g_cachedProgman)) return false;
    HWND expectedParent = g_isRaisedDesktop ? g_cachedProgman : g_cachedWorkerW;
    if (!expectedParent || !IsWindow(expectedParent)) return false;
    if (g_isRaisedDesktop && (!g_cachedDefView || !IsWindow(g_cachedDefView))) return false;
    if (GetParent(wallpaperHwnd) != expectedParent) return false;
    // Attached but sized for a desktop that no longer exists (monitor added/removed/rescaled) counts
    // as not properly attached: the caller's retry path re-runs AttachWindowToDesktop, which
    // recomputes the geometry. The check compares only what was requested with the live layout, so
    // it cannot oscillate when Windows rescales the cross-process child.
    if (!g_geometryApplied || g_appliedParent != expectedParent) return false;
    RECT liveRc{};
    if (!GetDesktopVirtualRect(liveRc)) return false;
    return liveRc.left == g_appliedVirtualRect.left && liveRc.top == g_appliedVirtualRect.top &&
           liveRc.right == g_appliedVirtualRect.right && liveRc.bottom == g_appliedVirtualRect.bottom;
}

bool EnsureDesktopZOrder(HWND wallpaperHwnd) {
    if (!g_isRaisedDesktop || !wallpaperHwnd || !IsWindow(wallpaperHwnd)) return false;
    if (!g_cachedProgman || !IsWindow(g_cachedProgman) || GetParent(wallpaperHwnd) != g_cachedProgman) return false;

    HWND defView = (g_cachedDefView && GetParent(g_cachedDefView) == g_cachedProgman)
        ? g_cachedDefView
        : FindWindowExW(g_cachedProgman, nullptr, L"SHELLDLL_DefView", nullptr);
    if (!defView) return false;
    g_cachedDefView = defView;

    if (GetWindow(defView, GW_HWNDNEXT) != wallpaperHwnd) {
        return SetWindowPos(wallpaperHwnd, defView, 0, 0, 0, 0,
            SWP_NOMOVE | SWP_NOSIZE | SWP_NOACTIVATE | SWP_NOSENDCHANGING) != FALSE;
    }
    return false;
}

static bool g_slideshowChecked = false;
static bool g_slideshowSuspended = false;

static fs::path GetSlideshowMarkerPath() {
    return GetDataRoot() / L"config" / L".slideshow_suspended";
}

bool IsRaisedDesktopLayout() {
    return g_isRaisedDesktop;
}

HWND GetCachedProgman() {
    return g_cachedProgman;
}

// Record our intent on disk before touching a per-user Explorer setting. If the
// portable folder is read-only, leave the slideshow alone rather than risk
// making a change we couldn't discover after a crash or power loss.
static bool WriteSlideshowMarker(const std::wstring& nativePath) {
    HANDLE file = CreateFileW(nativePath.c_str(), GENERIC_WRITE, FILE_SHARE_READ, nullptr, CREATE_ALWAYS,
                              FILE_ATTRIBUTE_NORMAL | FILE_FLAG_WRITE_THROUGH, nullptr);
    if (file == INVALID_HANDLE_VALUE) return false;
    constexpr char marker[] = "1\n";
    DWORD written = 0;
    const bool committed = WriteFile(file, marker, sizeof(marker) - 1, &written, nullptr) &&
                           written == sizeof(marker) - 1 && FlushFileBuffers(file);
    CloseHandle(file);
    if (!committed) DeleteFileW(nativePath.c_str());
    return committed;
}

void SuspendSystemSlideshowIfActive() {
    if (g_slideshowSuspended || g_slideshowChecked) return;
    Microsoft::WRL::ComPtr<IDesktopWallpaper> dw;
    if (FAILED(CoCreateInstance(CLSID_DesktopWallpaper, nullptr, CLSCTX_ALL, IID_PPV_ARGS(&dw)))) return;
    DESKTOP_SLIDESHOW_STATE state{};
    if (FAILED(dw->GetStatus(&state))) return;
    g_slideshowChecked = true;
    const auto marker = NativePath(GetSlideshowMarkerPath());
    if (!(state & DSS_ENABLED) || !(state & DSS_SLIDESHOW)) {
        // A previous run may have suspended this same slideshow.
        g_slideshowSuspended = (state & DSS_SLIDESHOW) &&
            GetFileAttributesW(marker.c_str()) != INVALID_FILE_ATTRIBUTES;
        return;
    }
    if (!WriteSlideshowMarker(marker)) {
        AppendLog(L"Slideshow: could not persist recovery marker; leaving system wallpaper unchanged.");
        return;
    }
    // If Explorer reports an error without guaranteeing no side effect, retain the marker for recovery.
    g_slideshowSuspended = SUCCEEDED(dw->Enable(FALSE));
}

// The "checked" latch above remembers a single look at the slideshow state. That is enough to keep
// the periodic paths cheap, but the user can turn a slideshow on at any time afterwards, and until
// this is cleared the new slideshow is never suspended. Re-check on the events that mean "the
// desktop wallpaper changed", without touching the already-suspended decision.
void RecheckSystemSlideshow() {
    if (g_slideshowSuspended) return;
    g_slideshowChecked = false;
}

void RestoreSystemSlideshow() {
    g_slideshowSuspended = false;
    g_slideshowChecked = false;
    // Same extended form the marker was written with: on a deep portable folder a plain path is
    // longer than MAX_PATH, the marker would look absent and the slideshow would stay disabled.
    const auto marker = NativePath(GetSlideshowMarkerPath());
    if (GetFileAttributesW(marker.c_str()) == INVALID_FILE_ATTRIBUTES) return;
    Microsoft::WRL::ComPtr<IDesktopWallpaper> dw;
    if (FAILED(CoCreateInstance(CLSID_DesktopWallpaper, nullptr, CLSCTX_ALL, IID_PPV_ARGS(&dw)))) return;
    DESKTOP_SLIDESHOW_STATE state{};
    if (FAILED(dw->GetStatus(&state))) return;
    // Do not change a newer system preference if the user switched away from slideshow.
    if (!(state & DSS_SLIDESHOW) || (state & DSS_ENABLED) || SUCCEEDED(dw->Enable(TRUE))) {
        if (!DeleteFileW(marker.c_str()) && GetLastError() != ERROR_FILE_NOT_FOUND) {
            AppendLog(L"Slideshow: could not remove recovery marker.");
        }
    }
}

void RefreshDesktopAfterDetach() {
    if (g_cachedProgman && IsWindow(g_cachedProgman)) {
        RedrawWindow(g_cachedProgman, nullptr, nullptr, RDW_INVALIDATE | RDW_ALLCHILDREN);
    }
    if (g_cachedWorkerW && IsWindow(g_cachedWorkerW)) {
        RedrawWindow(g_cachedWorkerW, nullptr, nullptr, RDW_INVALIDATE | RDW_ALLCHILDREN);
    }
}

void ResetDesktopHostCache() {
    g_cachedProgman = nullptr;
    g_cachedDefView = nullptr;
    g_cachedWorkerW = nullptr;
    g_isRaisedDesktop = false;
    g_appliedVirtualRect = RECT{};
    g_appliedParent = nullptr;
    g_geometryApplied = false;
    // A new Explorer session needs a fresh layout probe.
    g_layoutProbedProgman = nullptr;
    g_layoutProbeAttempts = 0;
    // Explorer may have re-enabled the slideshow; recheck on next attachment.
    g_slideshowSuspended = false;
    g_slideshowChecked = false;
}

bool IsOnBatteryPower() {
    SYSTEM_POWER_STATUS st{};
    return GetSystemPowerStatus(&st) && st.ACLineStatus == 0;
}

// Read-only view of the desktop's top-level window. It deliberately does not refresh the attach
// caches: this runs from the periodic occlusion check, and overwriting g_cachedDefView /
// g_cachedWorkerW from here could hand IsWallpaperProperlyAttached() and EnsureDesktopZOrder()
// handles from a layout they were not attached to.
static HWND GetDesktopTopLevelWindow() {
    if (g_cachedDefView && IsWindow(g_cachedDefView)) {
        if (HWND top = GetAncestor(g_cachedDefView, GA_ROOT)) return top;
    }
    if (g_cachedProgman && IsWindow(g_cachedProgman)) {
        if (FindWindowExW(g_cachedProgman, nullptr, L"SHELLDLL_DefView", nullptr)) return g_cachedProgman;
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
    HWND shellWnd = GetShellWindow();
    if (hwnd == shellWnd || root == shellWnd ||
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

static bool IsValidOccludingCandidate(HWND hwnd, wchar_t* outCls, int outClsCap) {
    if (IsShellOrDesktopWindow(hwnd, outCls, outClsCap)) return false;
    if (wcscmp(outCls, L"ApplicationFrameWindow") == 0 && GetWindowTextLengthW(hwnd) == 0) return false;
    // Check DWM cloaking before OpenProcess/QueryFullProcessImageNameW so cloaked UWP or
    // other-virtual-desktop windows are rejected cheaply without process-name lookups.
    if (IsWindowCloakedAttr(hwnd)) return false;
    if (IsIgnoredOverlayProcess(hwnd, outCls)) return false;
    return true;
}

struct CombinedOcclusionCtx {
    HWND hostHwnd;
    HWND settingsHwnd;
    HWND desktopTop;
    bool checkFullscreen;
    bool checkMaximized;
    bool occluded = false;
};

static bool IsWindowOccludingDesktop(HWND hwnd, const CombinedOcclusionCtx& ctx) {
    if (!hwnd || hwnd == ctx.hostHwnd || hwnd == ctx.settingsHwnd) return false;
    if (!IsWindowVisible(hwnd) || IsIconic(hwnd)) return false;

    LONG_PTR ex = GetWindowLongPtrW(hwnd, GWL_EXSTYLE);
    if (ex & (WS_EX_TOOLWINDOW | WS_EX_TRANSPARENT)) return false;
    if ((ex & WS_EX_NOACTIVATE) != 0 && (ex & WS_EX_APPWINDOW) == 0) return false;
    if (IsZeroAlphaLayeredWindow(hwnd, ex)) return false;

    // Fast path for maximized windows before monitor/DWM IPC
    if (ctx.checkMaximized && IsZoomed(hwnd) != FALSE) {
        RECT zRc{};
        if (GetWindowRect(hwnd, &zRc) && (zRc.right - zRc.left) >= 200 && (zRc.bottom - zRc.top) >= 150) {
            wchar_t cls[64]{};
            if (IsValidOccludingCandidate(hwnd, cls, 64)) return true;
        }
        return false;
    }

    RECT rawRc{};
    if (!GetWindowRect(hwnd, &rawRc) || (rawRc.right - rawRc.left) < 400 || (rawRc.bottom - rawRc.top) < 300) {
        return false;
    }

    HMONITOR mon = MonitorFromWindow(hwnd, MONITOR_DEFAULTTONEAREST);
    MONITORINFO mi = {};
    mi.cbSize = sizeof(mi);
    if (!GetMonitorInfoW(mon, &mi)) return false;

    const bool maybeFs  = ctx.checkFullscreen && (ComputeOverlapRatio(rawRc, mi.rcMonitor) >= 0.95);
    const bool maybeMax = ctx.checkMaximized  && (ComputeOverlapRatio(rawRc, mi.rcWork) >= 0.90);
    if (!maybeFs && !maybeMax) return false;

    wchar_t cls[64]{};
    if (!IsValidOccludingCandidate(hwnd, cls, 64)) return false;

    RECT winRc = GetVisualWindowRect(hwnd);
    return (maybeFs  && ComputeOverlapRatio(winRc, mi.rcMonitor) >= 0.98) ||
           (maybeMax && ComputeOverlapRatio(winRc, mi.rcWork) >= 0.95);
}

static BOOL CALLBACK EnumCombinedOcclusionProc(HWND hwnd, LPARAM lParam) {
    auto* ctx = reinterpret_cast<CombinedOcclusionCtx*>(lParam);
    // EnumWindows walks top-to-bottom Z-order: anything behind desktopTop (e.g. during Show Desktop)
    // is obscured by the Desktop itself and cannot cover the wallpaper.
    if (ctx->desktopTop && hwnd == ctx->desktopTop) return FALSE;
    if (IsWindowOccludingDesktop(hwnd, *ctx)) {
        ctx->occluded = true;
        return FALSE;
    }
    return TRUE;
}

bool IsDesktopOccluded(HWND hostHwnd, HWND settingsHwnd, bool checkFullscreen, bool checkMaximized) {
    if (!checkFullscreen && !checkMaximized) return false;

    HWND desktopTop = GetDesktopTopLevelWindow();
    HWND fg = GetForegroundWindow();
    const bool desktopFocused = (fg && IsDesktopFocusWindow(fg, desktopTop));

    // When the user explicitly switches view to the Desktop (e.g. Win+D / Show Desktop),
    // exempt fullscreen detection so wallpaper plays even if a borderless game stays behind Desktop.
    const bool effCheckFs = checkFullscreen && !desktopFocused;
    if (!effCheckFs && !checkMaximized) return false;

    // Check exclusive D3D / presentation state FIRST (single cheap Shell call, avoids short-circuiting BUG-10).
    if (effCheckFs) {
        QUERY_USER_NOTIFICATION_STATE quns{};
        if (SUCCEEDED(SHQueryUserNotificationState(&quns)) &&
            (quns == QUNS_RUNNING_D3D_FULL_SCREEN || quns == QUNS_PRESENTATION_MODE)) {
            return true;
        }
    }

    CombinedOcclusionCtx ctx{ hostHwnd, settingsHwnd, desktopTop, effCheckFs, checkMaximized, false };
    // O(1) fast path: when a non-desktop app is in the foreground, test its top-level root first
    // before enumerating all 100-300+ top-level windows via EnumWindows.
    if (fg && !desktopFocused) {
        HWND fgRoot = GetAncestor(fg, GA_ROOT);
        if (!fgRoot) fgRoot = fg;
        if (IsWindowOccludingDesktop(fgRoot, ctx)) return true;
    }
    EnumWindows(EnumCombinedOcclusionProc, reinterpret_cast<LPARAM>(&ctx));
    return ctx.occluded;
}

bool IsWindowsDarkTheme() {
    return ReadPersonalizeIsDark(L"AppsUseLightTheme", false);
}

} // namespace leapaper
