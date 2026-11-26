#pragma once
#include <windows.h>
#include <dwmapi.h>
#include <cwchar>

namespace leapaper {

inline bool IsWindowCloakedAttr(HWND hwnd) {
    DWORD cloaked = 0;
    return SUCCEEDED(DwmGetWindowAttribute(hwnd, DWMWA_CLOAKED, &cloaked, sizeof(cloaked))) && cloaked != 0;
}

inline bool QueryProcessImageBaseName(DWORD pid, wchar_t* outName, size_t outCap) {
    if (!pid || !outName || outCap == 0) return false;
    HANDLE proc = OpenProcess(PROCESS_QUERY_LIMITED_INFORMATION, FALSE, pid);
    if (!proc) return false;
    wchar_t path[512]{};
    DWORD sz = 512;
    bool ok = false;
    if (QueryFullProcessImageNameW(proc, 0, path, &sz)) {
        const wchar_t* base = wcsrchr(path, L'\\');
        const wchar_t* name = base ? (base + 1) : path;
        ok = (wcsncpy_s(outName, outCap, name, _TRUNCATE) == 0);
    }
    CloseHandle(proc);
    return ok;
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
