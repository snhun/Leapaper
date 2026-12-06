#pragma once
#include <windows.h>

namespace leapaper {

bool GetDesktopVirtualRect(RECT& out);
bool AttachWindowToDesktop(HWND wallpaperHwnd);
bool IsWallpaperProperlyAttached(HWND wallpaperHwnd);
bool EnsureDesktopZOrder(HWND wallpaperHwnd);
bool IsRaisedDesktopLayout();
HWND GetCachedProgman();
void SuspendSystemSlideshowIfActive();
void RecheckSystemSlideshow();
void RestoreSystemSlideshow();
void RefreshDesktopAfterDetach();
void ResetDesktopHostCache();
bool IsOnBatteryPower();
bool IsDesktopOccluded(HWND hostHwnd, HWND settingsHwnd, bool checkFullscreen, bool checkMaximized);
bool IsWindowsDarkTheme();

} // namespace leapaper
