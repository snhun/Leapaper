#pragma once
#include <windows.h>
#include <dwmapi.h>
#include <cerrno>
#include <cwchar>

namespace leapaper {

// Shell "peek" (Aero Peek start/end) WinEvent constants shared by main.cpp and TaskbarManager.
inline constexpr DWORD kEventSystemPeekStart = 0x0021;
inline constexpr DWORD kEventSystemPeekEnd   = 0x0022;

inline bool IsWindowCloakedAttr(HWND hwnd) {
    DWORD cloaked = 0;
    return SUCCEEDED(DwmGetWindowAttribute(hwnd, DWMWA_CLOAKED, &cloaked, sizeof(cloaked))) && cloaked != 0;
}

inline bool QueryProcessImageBaseName(DWORD pid, wchar_t* outName, size_t outCap) {
    if (!pid || !outName || outCap == 0) return false;

    // Lock-free per-thread 32-entry PID -> base name cache (5s TTL to avoid stale PID reuse)
    struct PidCacheEntry {
        DWORD pid = 0;
        ULONGLONG expireTick = 0;
        bool valid = false;
        wchar_t name[64]{};
    };
    static constexpr size_t kCacheSize = 32;
    static constexpr ULONGLONG kCacheTtlMs = 5000u;
    thread_local PidCacheEntry cache[kCacheSize]{};
    thread_local size_t nextEvict = 0;

    const ULONGLONG now = GetTickCount64();
    size_t slot = kCacheSize;
    size_t freeOrExpiredSlot = kCacheSize;
    for (size_t i = 0; i < kCacheSize; ++i) {
        if (cache[i].pid == pid) {
            if (now < cache[i].expireTick) {
                if (!cache[i].valid) return false;
                const errno_t err = wcsncpy_s(outName, outCap, cache[i].name, _TRUNCATE);
                return err == 0;
            }
            slot = i;
            break;
        }
        if (freeOrExpiredSlot == kCacheSize && (cache[i].pid == 0 || now >= cache[i].expireTick)) {
            freeOrExpiredSlot = i;
        }
    }

    HANDLE proc = OpenProcess(PROCESS_QUERY_LIMITED_INFORMATION, FALSE, pid);
    bool ok = false;
    wchar_t baseBuf[64]{};
    if (proc) {
        wchar_t path[1024]{};
        DWORD sz = ARRAYSIZE(path);
        if (QueryFullProcessImageNameW(proc, 0, path, &sz)) {
            const wchar_t* base = wcsrchr(path, L'\\');
            const wchar_t* name = base ? (base + 1) : path;
            const errno_t err = wcsncpy_s(baseBuf, 64, name, _TRUNCATE);
            // A truncated base name must not be cached as a usable identity: comparing it with
            // _wcsicmp could match an unrelated process whose name happens to share the prefix.
            ok = (err == 0);
        }
        CloseHandle(proc);
    }

    if (slot == kCacheSize) {
        if (freeOrExpiredSlot != kCacheSize) {
            slot = freeOrExpiredSlot;
        } else {
            slot = nextEvict;
            nextEvict = (nextEvict + 1) % kCacheSize;
        }
    }
    cache[slot].pid = pid;
    cache[slot].expireTick = now + kCacheTtlMs;
    cache[slot].valid = ok;
    if (ok) {
        wcsncpy_s(cache[slot].name, 64, baseBuf, _TRUNCATE);
        const errno_t err = wcsncpy_s(outName, outCap, baseBuf, _TRUNCATE);
        return err == 0;
    }
    cache[slot].name[0] = L'\0';
    return false;
}

inline bool IsProcessImageName(DWORD pid, const wchar_t* targetExe) {
    if (!pid || !targetExe) return false;
    wchar_t name[64]{};
    return QueryProcessImageBaseName(pid, name, 64) && (_wcsicmp(name, targetExe) == 0);
}

inline bool IsZeroAlphaLayeredWindow(HWND hwnd, LONG_PTR exStyle) {
    if ((exStyle & WS_EX_LAYERED) == 0) return false;
    BYTE alpha = 255;
    DWORD flags = 0;
    return GetLayeredWindowAttributes(hwnd, nullptr, &alpha, &flags) &&
           (flags & LWA_ALPHA) != 0 && alpha == 0;
}

inline bool IsShellOrOverlayClassName(const wchar_t* cls) {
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

inline bool IsShellHostProcessName(const wchar_t* name) {
    if (!name || !*name) return false;
    return _wcsicmp(name, L"StartMenuExperienceHost.exe") == 0 ||
           _wcsicmp(name, L"SearchHost.exe") == 0 ||
           _wcsicmp(name, L"ShellExperienceHost.exe") == 0 ||
           _wcsicmp(name, L"ShellHost.exe") == 0 ||
           _wcsicmp(name, L"TextInputHost.exe") == 0;
}

inline bool IsIgnoredOverlayProcess(HWND hwnd, const wchar_t* cls) {
    DWORD pid = 0;
    GetWindowThreadProcessId(hwnd, &pid);
    if (!pid) return false;
    wchar_t name[64]{};
    if (!QueryProcessImageBaseName(pid, name, 64)) return false;
    if (_wcsicmp(name, L"explorer.exe") == 0) {
        return (!cls || wcscmp(cls, L"CabinetWClass") != 0);
    }
    return IsShellHostProcessName(name) ||
           _wcsicmp(name, L"NVIDIA Overlay.exe") == 0 ||
           _wcsicmp(name, L"NVIDIA Share.exe") == 0;
}

inline bool ReadPersonalizeIsDark(const wchar_t* valueName, bool defaultVal) {
    DWORD light = 0;
    DWORD sz = sizeof(light);
    if (RegGetValueW(
            HKEY_CURRENT_USER,
            L"Software\\Microsoft\\Windows\\CurrentVersion\\Themes\\Personalize",
            valueName,
            RRF_RT_REG_DWORD,
            nullptr,
            &light,
            &sz) == ERROR_SUCCESS) {
        return light == 0;
    }
    return defaultVal;
}

} // namespace leapaper
