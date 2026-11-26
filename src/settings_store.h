#pragma once
#include <filesystem>
#include <string>
#include <vector>

namespace leapaper {

struct AppSettings {
    std::wstring language = L"zh-CN";
    bool autoStart = false;
    bool mute = true;
    int volume = 35;
    bool pauseOnFullscreen = true;
    bool pauseOnMaximized = true;
    bool pauseOnBattery = true;
    std::wstring activeWallpaper;

    // Taskbar transparency & icon settings
    bool taskbarEnabled = true;
    int taskbarDesktopStyle = 2;      // 0=Normal, 1=Clear, 2=Blur, 3=Acrylic, 4=Opaque
    int taskbarMaximizedStyle = 3;    // 0=Normal, 1=Clear, 2=Blur, 3=Acrylic, 4=Opaque
    int taskbarStartStyle = 3;        // 0=Normal, 1=Clear, 2=Blur, 3=Acrylic, 4=Opaque
    int taskbarIconStyle = 0;         // 0=Auto, 1=Light(White), 2=Dark(Black)
    bool taskbarDynamicMaximized = false;
    bool taskbarDynamicStart = false;
    bool taskbarHideLine = true;
};

std::string WideToUtf8(const std::wstring& w);
std::wstring Utf8ToWide(const std::string& s);

const std::filesystem::path& GetAppRoot();
const std::filesystem::path& GetDataRoot();
std::filesystem::path GetConfigFile();
std::filesystem::path GetWallpapersDir();
std::filesystem::path GetLogsDir();

std::wstring ToPortablePath(const std::filesystem::path& fullPath);
std::filesystem::path ResolvePortablePath(const std::wstring& storedPath);
std::vector<std::filesystem::path> ListLocalWallpapers();

AppSettings LoadSettings();
void SaveSettings(const AppSettings& s);
void SyncAutoStartRegistry(bool enabled);
void AppendLog(const std::wstring& msg);

} // namespace leapaper
