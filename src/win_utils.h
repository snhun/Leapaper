#pragma once
#include <windows.h>
#include <dwmapi.h>
#include <cerrno>
#include <cstdint>
#include <cwchar>

namespace leapaper {

inline bool IsWindowCloakedAttr(HWND hwnd) {
    DWORD cloaked = 0;
    return SUCCEEDED(DwmGetWindowAttribute(hwnd, DWMWA_CLOAKED, &cloaked, sizeof(cloaked))) && cloaked != 0;
}

inline bool QueryProcessImageBaseName(DWORD pid, wchar_t* outName, size_t outCap) {
    if (!pid || !outName || outCap == 0) return false;

    // Lock-free per-thread 64-entry PID -> base name cache (5s TTL to avoid stale PID reuse)
    struct PidCacheEntry {
        DWORD pid = 0;
        ULONGLONG expireTick = 0;
        bool valid = false;
        wchar_t name[128]{};
    };
    static constexpr size_t kCacheSize = 64;
    static constexpr ULONGLONG kCacheTtlMs = 5000u;
    thread_local PidCacheEntry cache[kCacheSize]{};
    thread_local size_t nextEvict = 0;

    const ULONGLONG now = GetTickCount64();
    for (size_t i = 0; i < kCacheSize; ++i) {
        if (cache[i].pid == pid && now < cache[i].expireTick) {
            if (!cache[i].valid) return false;
            const errno_t err = wcsncpy_s(outName, outCap, cache[i].name, _TRUNCATE);
            return err == 0 || err == STRUNCATE;
        }
    }

    HANDLE proc = OpenProcess(PROCESS_QUERY_LIMITED_INFORMATION, FALSE, pid);
    bool ok = false;
    wchar_t baseBuf[128]{};
    if (proc) {
        wchar_t path[512]{};
        DWORD sz = 512;
        if (QueryFullProcessImageNameW(proc, 0, path, &sz)) {
            const wchar_t* base = wcsrchr(path, L'\\');
            const wchar_t* name = base ? (base + 1) : path;
            const errno_t err = wcsncpy_s(baseBuf, 128, name, _TRUNCATE);
            ok = (err == 0 || err == STRUNCATE);
        }
        CloseHandle(proc);
    }

    size_t slot = nextEvict;
    for (size_t i = 0; i < kCacheSize; ++i) {
        if (cache[i].pid == 0 || cache[i].pid == pid || now >= cache[i].expireTick) {
            slot = i;
            break;
        }
    }
    if (slot == nextEvict) {
        nextEvict = (nextEvict + 1) % kCacheSize;
    }
    cache[slot].pid = pid;
    cache[slot].expireTick = now + kCacheTtlMs;
    cache[slot].valid = ok;
    if (ok) {
        wcsncpy_s(cache[slot].name, 128, baseBuf, _TRUNCATE);
        const errno_t err = wcsncpy_s(outName, outCap, baseBuf, _TRUNCATE);
        return err == 0 || err == STRUNCATE;
    }
    cache[slot].name[0] = L'\0';
    return false;
}

inline bool IsProcessImageName(DWORD pid, const wchar_t* targetExe) {
    if (!pid || !targetExe) return false;
    wchar_t name[128]{};
    return QueryProcessImageBaseName(pid, name, 128) && (_wcsicmp(name, targetExe) == 0);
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
