#pragma once
#include <windows.h>

namespace leapaper {

bool AttachWindowToDesktop(HWND wallpaperHwnd);
bool EnsureDesktopZOrder(HWND wallpaperHwnd);
HWND GetCachedProgman();
void SuspendSystemSlideshowIfActive();
void RestoreSystemSlideshow();
bool IsOnBatteryPower();
bool IsFullscreenAppRunning(HWND hostHwnd, HWND settingsHwnd);
bool IsMaximizedWindowCoveringDesktop(HWND hostHwnd, HWND settingsHwnd);
void TrimWorkingSet();
bool IsWindowsDarkTheme();

} // namespace leapaper
