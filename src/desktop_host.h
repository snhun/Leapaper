#pragma once
#include <windows.h>

namespace leapaper {

bool AttachWindowToDesktop(HWND wallpaperHwnd);
bool IsWallpaperProperlyAttached(HWND wallpaperHwnd);
bool EnsureDesktopZOrder(HWND wallpaperHwnd);
HWND GetCachedProgman();
void SuspendSystemSlideshowIfActive();
void RestoreSystemSlideshow();
void RecoverSuspendedSlideshowIfNeeded(bool restoreImmediately);
void RefreshDesktopAfterDetach();
void ResetDesktopHostCache();
bool IsOnBatteryPower();
bool IsDesktopOccluded(HWND hostHwnd, HWND settingsHwnd, bool checkFullscreen, bool checkMaximized);
bool IsFullscreenAppRunning(HWND hostHwnd, HWND settingsHwnd);
bool IsMaximizedWindowCoveringDesktop(HWND hostHwnd, HWND settingsHwnd);
void TrimWorkingSet();
void TrimWorkingSetIfAboveMb(size_t thresholdMb);
bool IsWindowsDarkTheme();

} // namespace leapaper
