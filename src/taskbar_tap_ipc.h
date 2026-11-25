#pragma once
#include <windows.h>
#include <cstdint>

namespace leapaper {

// {9D8A2F41-6B7E-4C19-9A42-5E1C8D3B7F10}
static constexpr CLSID CLSID_LeapaperTaskbarTAP = {
    0x9d8a2f41, 0x6b7e, 0x4c19, { 0x9a, 0x42, 0x5e, 0x1c, 0x8d, 0x3b, 0x7f, 0x10 }
};

static constexpr const wchar_t* kTapIpcMapName      = L"Local\\Leapaper_TaskbarTAP_IPC_v2";
static constexpr const wchar_t* kTapUpdateEvtName   = L"Local\\Leapaper_TaskbarTAP_Update_v2";
static constexpr const wchar_t* kTapReadyEvtName    = L"Local\\Leapaper_TaskbarTAP_Ready_v2";
static constexpr const wchar_t* kTapRestoredEvtName = L"Local\\Leapaper_TaskbarTAP_Restored_v2";
static constexpr uint32_t kTapIpcVersion            = 2;

enum TapBrushStyle : uint32_t {
    TAP_STYLE_NORMAL  = 0,
    TAP_STYLE_CLEAR   = 1,
    TAP_STYLE_BLUR    = 2,
    TAP_STYLE_ACRYLIC = 3,
    TAP_STYLE_OPAQUE  = 4
};

struct TapSharedState {
    uint32_t version;
    uint32_t hostPid;
    uint64_t sessionId;
    uint32_t generation;
    uint32_t enabled;
    uint32_t style;       // TapBrushStyle
    uint32_t showBorder;  // 1 = show top border line, 0 = hide
    uint32_t restoreAll;  // 1 = restore stock brushes immediately
    uint32_t hostExiting; // 1 = host is exiting; restore and close IPC mapping cleanly
};

} // namespace leapaper
