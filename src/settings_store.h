#pragma once
#include <windows.h>
#include <filesystem>
#include <string>
#include <string_view>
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
    int taskbarDesktopStyle = 2;      // 0=Normal, 1=Clear, 2=Blur, 3=Acrylic
    int taskbarMaximizedStyle = 3;    // 0=Normal, 1=Clear, 2=Blur, 3=Acrylic
    int taskbarStartStyle = 3;        // 0=Normal, 1=Clear, 2=Blur, 3=Acrylic
    int taskbarIconStyle = 1;         // 0=Auto, 1=Light(default), 2=Dark
    bool taskbarDynamicMaximized = false;
    bool taskbarDynamicStart = false;
    bool taskbarHideLine = true;
};

std::string WideToUtf8(std::wstring_view w);
std::wstring Utf8ToWide(std::string_view s);
bool ReadSmallTextFile(const std::filesystem::path& path, std::string& out, int retries = 0, bool* outMissing = nullptr);
bool WriteAtomicTextFile(const std::filesystem::path& dst, std::string_view bytes, bool flushToDisk = false);

struct HelperProcessPipe {
    HANDLE hProcess = nullptr;
    HANDLE hThread = nullptr;
    HANDLE hStdoutRead = nullptr;
    DWORD processId = 0;
};

const std::wstring& GetCurrentExePath();
bool SpawnSelfWithStdoutPipe(std::wstring_view args, DWORD creationFlags, DWORD pipeBufferSize, HelperProcessPipe& out);

// Single source of truth for the supported containers: the OPENFILENAME filter and the library
// scan are both generated from it, so they can never drift apart.
const wchar_t* VideoFileDialogFilter();
bool IsSupportedVideoExtension(std::wstring_view extensionWithDotLowercase);

const std::filesystem::path& GetAppRoot();
const std::filesystem::path& GetDataRoot();
std::filesystem::path GetConfigFile();
std::filesystem::path GetWallpapersDir();
std::filesystem::path GetLogsDir();

std::wstring ToPortablePath(const std::filesystem::path& fullPath);
std::filesystem::path ResolvePortablePath(const std::wstring& storedPath);
std::vector<std::filesystem::path> ListLocalWallpapers();

// A missing configuration is normal; an unreadable one must not be overwritten with defaults.
bool LoadSettings(AppSettings& settings);
bool SaveSettings(const AppSettings& s);
void CleanInterruptedImports();
bool SyncAutoStartRegistry(bool enabled);
void AppendLog(const std::wstring& msg);

} // namespace leapaper
