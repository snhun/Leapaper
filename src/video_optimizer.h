#pragma once
#include <windows.h>
#include <atomic>
#include <filesystem>

namespace leapaper {

// Wallpaper playback memory scales with decoded pixels x frame rate (measured on Arc B580, 4K60
// H.264: ~440 MB commit; 1440p30: ~150 MB). A wallpaper never needs more than the desktop it
// covers, so imports are re-encoded down to that size and to at most this frame rate.
inline constexpr UINT32 kWallpaperMaxFps = 30;

struct VideoTarget {
    UINT32 width = 0;    // physical pixels the wallpaper host covers (virtual desktop)
    UINT32 height = 0;
    UINT32 maxFps = kWallpaperMaxFps;
};

// Size of the area the wallpaper is stretched over, in physical pixels. UI thread only (reads the
// current display layout); the result is copied into worker jobs.
VideoTarget CurrentWallpaperTarget();

enum class OptimizeOutcome {
    Written,      // dst holds a smaller H.264/MP4 rendition of src
    NotNeeded,    // src already fits the target size and frame rate
    Unsupported,  // HDR, rotated, anamorphic or otherwise unsafe to re-encode: keep src as is
    Failed,       // helper failed, crashed or stalled: keep src as is
    Cancelled,
};

// Runs the transcode in a short-lived `--optimize-video` child (mfreadwrite and the encoder never
// load into the resident process). Blocks the calling worker thread; polls `cancel` every 100 ms
// and refreshes `progressTick` whenever the child reports progress. dst is removed unless Written.
OptimizeOutcome OptimizeVideoViaHelper(const std::filesystem::path& src, const std::filesystem::path& dst,
                                       const VideoTarget& target, const std::atomic<bool>& cancel,
                                       std::atomic<ULONGLONG>* progressTick);

// Child entry point: `--optimize-video <src> <dst> <maxWidth> <maxHeight> <maxFps>`.
// Exit codes: 0 written, 10 not needed, 11 unsupported, 1 failed, 2 usage.
int RunVideoOptimizeSubprocess(int argc, wchar_t** argv);

} // namespace leapaper
