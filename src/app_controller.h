#pragma once
#include "settings_store.h"
#include <filesystem>

namespace leapaper {

class IAppController {
public:
    virtual ~IAppController() = default;
    virtual AppSettings& Settings() = 0;
    virtual void ImportWallpaper(const std::filesystem::path& source) = 0;
    virtual bool IsEffectivelyPaused() const = 0;
    virtual bool HasActiveWallpaper() const = 0;
    virtual bool IsWallpaperLoading() const = 0;
    virtual bool HasWallpaperError() const = 0;
    virtual bool ApplyWallpaper(const std::filesystem::path& fullPath) = 0;
    virtual void ToggleManualPause() = 0;
    virtual void SetAutoStart(bool enabled) = 0;
    virtual void SetVolumeLive(int volume, bool persist) = 0;
    virtual void ApplySettingsChanged(bool languageChanged = false) = 0;
    // Re-encode library videos that exceed the desktop size or the wallpaper frame-rate cap
    // (originals are kept in data/wallpapers/originals). Runs in the background.
    virtual void OptimizeLibrary() = 0;
    virtual bool IsOptimizingLibrary() const = 0;
};

} // namespace leapaper
