#pragma once
#include "settings_store.h"
#include <windows.h>
#include <filesystem>
#include <memory>

namespace leapaper {

static constexpr UINT WM_IMPORT_COPY_DONE = WM_APP + 40;

struct ImportCopyDonePayload {
    std::filesystem::path src;
    std::filesystem::path dest;
    bool succeeded = false;
};

class IAppController {
public:
    virtual ~IAppController() = default;
    virtual AppSettings& Settings() = 0;
    virtual HWND TrayHandle() const = 0;
    virtual std::shared_ptr<BOOL> BeginNewImportCancelFlag(const std::filesystem::path& src) = 0;
    virtual bool IsImportDestPending(const std::filesystem::path& dest) const = 0;
    virtual void ReserveImportDest(const std::filesystem::path& dest) = 0;
    virtual void ReleaseImportDest(const std::filesystem::path& dest) = 0;
    virtual void TrackImportThread(HANDLE hThread) = 0;
    virtual bool IsEffectivelyPaused() const = 0;
    virtual bool HasActiveWallpaper() const = 0;
    virtual bool IsWallpaperLoading() const = 0;
    virtual bool HasWallpaperError() const = 0;
    virtual bool ApplyWallpaper(const std::filesystem::path& fullPath) = 0;
    virtual void ToggleManualPause() = 0;
    virtual void SetAutoStart(bool enabled) = 0;
    virtual void SetVolumeLive(int volume, bool persist) = 0;
    virtual void ApplySettingsChanged(bool languageChanged = false) = 0;
};

} // namespace leapaper
