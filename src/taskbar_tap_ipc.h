#pragma once
#include <windows.h>
#include <cstdint>
#include <cstdio>

namespace leapaper {

// {9D8A2F41-6B7E-4C19-9A42-5E1C8D3B7F10}
static constexpr CLSID CLSID_LeapaperTaskbarTAP = {
    0x9d8a2f41, 0x6b7e, 0x4c19, { 0x9a, 0x42, 0x5e, 0x1c, 0x8d, 0x3b, 0x7f, 0x10 }
};

static constexpr const wchar_t* kTapIpcMapName      = L"Local\\Leapaper_TaskbarTAP_IPC_v18";
static constexpr const wchar_t* kTapUpdateEvtName   = L"Local\\Leapaper_TaskbarTAP_Update_v18";
static constexpr const wchar_t* kTapReadyEvtPrefix  = L"Local\\Leapaper_TaskbarTAP_Ready_v18_";
static constexpr const wchar_t* kTapRestoredEvtName = L"Local\\Leapaper_TaskbarTAP_Restored_v18";
static constexpr uint32_t kTapIpcVersion            = 18;
static constexpr uint32_t kMaxTapMonitors           = 16;

enum TapBrushStyle : uint32_t {
    TAP_STYLE_NORMAL  = 0,
    TAP_STYLE_CLEAR   = 1,
    TAP_STYLE_BLUR    = 2,
    TAP_STYLE_ACRYLIC = 3
};

enum TapIconStyle : uint32_t {
    TAP_ICON_AUTO  = 0, // Follow system theme (ClearValue RequestedTheme)
    TAP_ICON_LIGHT = 1, // Light (white) icons -> ElementTheme_Dark
    TAP_ICON_DARK  = 2  // Dark (black) icons  -> ElementTheme_Light
};

struct TapMonitorEntry {
    uint64_t taskbarHwnd; // Shell_TrayWnd / Shell_SecondaryTrayWnd exact HWND
    uint64_t monitorId;   // static_cast<uint64_t>(reinterpret_cast<uintptr_t>(HMONITOR)) fallback
    uint32_t style;       // TapBrushStyle
    uint32_t showBorder;  // 1 = show, 0 = hide
};

struct TapSharedState {
    uint32_t version;
    uint32_t hostPid;
    uint64_t hostHwnd;    // Cross-integrity liveness fallback (IsWindow) when OpenProcess returns ACCESS_DENIED
    uint64_t sessionId;
    uint64_t expectedTapHash; // FNV-1a 64-bit hash of the active LeapaperTaskbarTAP.dll bytes
    uint32_t generation;
    uint32_t forceNonce;
    uint32_t enabled;
    uint32_t isDarkTheme; // 1 = dark taskbar theme, 0 = light taskbar theme (for Acrylic tint)
    uint32_t iconStyle;   // TapIconStyle: 0 = Auto, 1 = Light, 2 = Dark
    uint32_t style;       // Global fallback TapBrushStyle
    uint32_t showBorder;  // Global fallback: 1 = show top border line, 0 = hide
    uint32_t restoreAll;  // 1 = restore stock appearance immediately
    uint32_t hostExiting; // 1 = host is exiting; restore and close IPC mapping cleanly
    uint32_t monitorCount;
    TapMonitorEntry monitors[kMaxTapMonitors];
};

inline uint64_t ComputeFileFnv64(const wchar_t* filePath) {
    if (!filePath || !*filePath) return 0;
    HANDLE h = CreateFileW(
        filePath, GENERIC_READ,
        FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE,
        nullptr, OPEN_EXISTING, FILE_ATTRIBUTE_NORMAL | FILE_FLAG_SEQUENTIAL_SCAN, nullptr);
    if (h == INVALID_HANDLE_VALUE) return 0;

    uint64_t hash = 14695981039346656037ULL;
    uint8_t buf[16384];
    DWORD bytesRead = 0;
    for (;;) {
        if (!ReadFile(h, buf, sizeof(buf), &bytesRead, nullptr)) {
            CloseHandle(h);
            return 0;
        }
        if (!bytesRead) break;
        for (DWORD i = 0; i < bytesRead; ++i) {
            hash ^= static_cast<uint64_t>(buf[i]);
            hash *= 1099511628211ULL;
        }
    }
    CloseHandle(h);
    return hash == 0 ? 1ULL : hash;
}

// Keep the v18 mapping for upgrading from an already-loaded DLL. Updates to the
// live build travel on a separate auto-reset event so old watchers cannot steal them.
inline void FormatTapUpdateEventName(uint64_t dllHash, wchar_t* outBuf, size_t outCap) {
    if (!outBuf || outCap == 0) return;
    swprintf_s(outBuf, outCap, L"Local\\Leapaper_TaskbarTAP_Update_%016llx",
               static_cast<unsigned long long>(dllHash));
}

inline void FormatTapSessionRestoredEventName(uint64_t session, wchar_t* outBuf, size_t outCap) {
    if (!outBuf || outCap == 0) return;
    swprintf_s(outBuf, outCap, L"Local\\Leapaper_TaskbarTAP_Restore_%016llx",
               static_cast<unsigned long long>(session));
}

inline void FormatTapReadyEventName(uint64_t dllHash, DWORD explorerPid, wchar_t* outBuf, size_t outCap) {
    if (!outBuf || outCap == 0) return;
    swprintf_s(
        outBuf, outCap, L"%ls%016llx_%lu",
        kTapReadyEvtPrefix,
        static_cast<unsigned long long>(dllHash),
        static_cast<unsigned long>(explorerPid));
}

} // namespace leapaper
