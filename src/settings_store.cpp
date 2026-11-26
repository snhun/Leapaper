#include "settings_store.h"
#include <windows.h>
#include <algorithm>
#include <cstdio>
#include <cstdlib>
#include <fstream>
#include <mutex>

namespace fs = std::filesystem;

namespace leapaper {

static std::mutex g_logMtx;

static std::string WideToUtf8(const std::wstring& w) {
    if (w.empty()) return {};
    int len = WideCharToMultiByte(CP_UTF8, 0, w.c_str(), (int)w.size(), nullptr, 0, nullptr, nullptr);
    std::string s(len, '\0');
    WideCharToMultiByte(CP_UTF8, 0, w.c_str(), (int)w.size(), s.data(), len, nullptr, nullptr);
    return s;
}

static std::wstring Utf8ToWide(const std::string& s) {
    if (s.empty()) return {};
    int len = MultiByteToWideChar(CP_UTF8, 0, s.c_str(), (int)s.size(), nullptr, 0);
    std::wstring w(len, L'\0');
    MultiByteToWideChar(CP_UTF8, 0, s.c_str(), (int)s.size(), w.data(), len);
    return w;
}

const fs::path& GetAppRoot() {
    static const fs::path kRoot = []() {
        wchar_t buf[1024]{};
        GetModuleFileNameW(nullptr, buf, 1024);
        return fs::path(buf).parent_path();
    }();
    return kRoot;
}

const fs::path& GetDataRoot() {
    static const fs::path kData = []() {
        auto dataDir = GetAppRoot() / L"data";
        std::error_code ec;
        fs::create_directories(dataDir / L"config", ec);
        fs::create_directories(dataDir / L"wallpapers", ec);
        fs::create_directories(dataDir / L"logs", ec);
        return dataDir;
    }();
    return kData;
}

fs::path GetConfigFile() { return GetDataRoot() / L"config" / L"settings.ini"; }
fs::path GetWallpapersDir() { return GetDataRoot() / L"wallpapers"; }
fs::path GetLogsDir() { return GetDataRoot() / L"logs"; }

std::wstring ToPortablePath(const fs::path& fullPath) {
    std::error_code ec;
    auto root = fs::weakly_canonical(GetAppRoot(), ec);
    if (ec) return fullPath.wstring();
    auto target = fs::weakly_canonical(fullPath, ec);
    if (ec) return fullPath.wstring();
    auto rel = fs::relative(target, root, ec);
    if (!ec && !rel.empty() && rel.wstring().rfind(L"..", 0) != 0) {
        auto s = rel.wstring();
        std::replace(s.begin(), s.end(), L'\\', L'/');
        return s;
    }
    return fullPath.wstring();
}

fs::path ResolvePortablePath(const std::wstring& storedPath) {
    if (storedPath.empty()) return {};
    fs::path p(storedPath);
    return p.is_absolute() ? p : (GetAppRoot() / p);
}

std::vector<fs::path> ListLocalWallpapers() {
    std::vector<std::pair<fs::path, fs::file_time_type>> items;
    std::error_code ec;
    auto dir = GetWallpapersDir();
    if (!fs::exists(dir, ec)) return {};
    for (const auto& entry : fs::directory_iterator(dir, ec)) {
        if (!entry.is_regular_file(ec)) continue;
        auto ext = entry.path().extension().wstring();
        std::transform(ext.begin(), ext.end(), ext.begin(), ::towlower);
        if (ext == L".mp4" || ext == L".mkv" || ext == L".webm" || ext == L".mov" || ext == L".wmv") {
            std::error_code timeEc;
            auto mtime = entry.last_write_time(timeEc);
            items.emplace_back(entry.path(), timeEc ? fs::file_time_type::min() : mtime);
        }
    }
    std::sort(items.begin(), items.end(), [](const auto& a, const auto& b) {
        return a.second > b.second;
    });
    std::vector<fs::path> out;
    out.reserve(items.size());
    for (auto& [p, t] : items) {
        out.push_back(std::move(p));
    }
    return out;
}

AppSettings LoadSettings() {
    AppSettings s;
    std::ifstream in(GetConfigFile(), std::ios::binary);
    if (!in.is_open()) {
        SaveSettings(s);
        return s;
    }
    std::string line;
    while (std::getline(in, line)) {
        if (!line.empty() && line.back() == '\r') line.pop_back();
        auto eq = line.find('=');
        if (eq == std::string::npos) continue;
        std::string k = line.substr(0, eq);
        std::string v = line.substr(eq + 1);
        if (k == "language") {
            std::wstring lang = Utf8ToWide(v);
            if (lang == L"zh-CN" || lang == L"en-US" || lang == L"system") {
                s.language = std::move(lang);
            }
        }
        else if (k == "autoStart") s.autoStart = (v == "1" || v == "true");
        else if (k == "mute") s.mute = (v == "1" || v == "true");
        else if (k == "volume") s.volume = std::clamp(std::atoi(v.c_str()), 0, 100);
        else if (k == "pauseOnFullscreen") s.pauseOnFullscreen = (v == "1" || v == "true");
        else if (k == "pauseOnMaximized") s.pauseOnMaximized = (v == "1" || v == "true");
        else if (k == "pauseOnBattery") s.pauseOnBattery = (v == "1" || v == "true");
        else if (k == "activeWallpaper") s.activeWallpaper = Utf8ToWide(v);
        else if (k == "taskbarEnabled") s.taskbarEnabled = (v == "1" || v == "true");
        else if (k == "taskbarDesktopStyle") s.taskbarDesktopStyle = std::clamp(std::atoi(v.c_str()), 0, 4);
        else if (k == "taskbarMaximizedStyle") s.taskbarMaximizedStyle = std::clamp(std::atoi(v.c_str()), 0, 4);
        else if (k == "taskbarStartStyle") s.taskbarStartStyle = std::clamp(std::atoi(v.c_str()), 0, 4);
        else if (k == "taskbarDynamicMaximized") s.taskbarDynamicMaximized = (v == "1" || v == "true");
        else if (k == "taskbarDynamicStart") s.taskbarDynamicStart = (v == "1" || v == "true");
        else if (k == "taskbarHideLine") s.taskbarHideLine = (v == "1" || v == "true");
    }
    return s;
}

void SaveSettings(const AppSettings& s) {
    const fs::path dst = GetConfigFile();
    fs::path tmp = dst;
    tmp += L".tmp";
    {
        std::ofstream out(tmp, std::ios::binary | std::ios::trunc);
        if (!out.is_open()) return;
        out << "language=" << WideToUtf8(s.language) << "\n";
        out << "autoStart=" << (s.autoStart ? "1" : "0") << "\n";
        out << "mute=" << (s.mute ? "1" : "0") << "\n";
        out << "volume=" << s.volume << "\n";
        out << "pauseOnFullscreen=" << (s.pauseOnFullscreen ? "1" : "0") << "\n";
        out << "pauseOnMaximized=" << (s.pauseOnMaximized ? "1" : "0") << "\n";
        out << "pauseOnBattery=" << (s.pauseOnBattery ? "1" : "0") << "\n";
        out << "activeWallpaper=" << WideToUtf8(s.activeWallpaper) << "\n";
        out << "taskbarEnabled=" << (s.taskbarEnabled ? "1" : "0") << "\n";
        out << "taskbarDesktopStyle=" << s.taskbarDesktopStyle << "\n";
        out << "taskbarMaximizedStyle=" << s.taskbarMaximizedStyle << "\n";
        out << "taskbarStartStyle=" << s.taskbarStartStyle << "\n";
        out << "taskbarDynamicMaximized=" << (s.taskbarDynamicMaximized ? "1" : "0") << "\n";
        out << "taskbarDynamicStart=" << (s.taskbarDynamicStart ? "1" : "0") << "\n";
        out << "taskbarHideLine=" << (s.taskbarHideLine ? "1" : "0") << "\n";
        out.flush();
        if (!out.good()) {
            out.close();
            std::error_code ec;
            fs::remove(tmp, ec);
            return;
        }
    }
    if (!MoveFileExW(tmp.c_str(), dst.c_str(), MOVEFILE_REPLACE_EXISTING)) {
        std::error_code ec;
        fs::remove(tmp, ec);
    }
}

void SyncAutoStartRegistry(bool enabled) {
    HKEY hKey = nullptr;
    if (RegOpenKeyExW(HKEY_CURRENT_USER, L"Software\\Microsoft\\Windows\\CurrentVersion\\Run", 0, KEY_SET_VALUE | KEY_QUERY_VALUE, &hKey) != ERROR_SUCCESS)
        return;

    wchar_t curVal[1024]{};
    DWORD curBytes = sizeof(curVal);
    DWORD curType = 0;
    const bool exists = (RegQueryValueExW(hKey, L"Leapaper", nullptr, &curType,
                                          reinterpret_cast<LPBYTE>(curVal), &curBytes) == ERROR_SUCCESS &&
                         curType == REG_SZ);

    if (enabled) {
        wchar_t exePath[1024]{};
        DWORD len = GetModuleFileNameW(nullptr, exePath, 1024);
        if (len > 0 && len < 1024) {
            std::wstring cmd = std::wstring(L"\"") + exePath + L"\"";
            if (!exists || _wcsicmp(curVal, cmd.c_str()) != 0) {
                RegSetValueExW(hKey, L"Leapaper", 0, REG_SZ, reinterpret_cast<const BYTE*>(cmd.c_str()),
                               static_cast<DWORD>((cmd.size() + 1) * sizeof(wchar_t)));
            }
        }
    } else if (exists) {
        RegDeleteValueW(hKey, L"Leapaper");
    }
    RegCloseKey(hKey);
}

void AppendLog(const std::wstring& msg) {
    std::lock_guard<std::mutex> lock(g_logMtx);
    auto logPath = GetLogsDir() / L"leapaper.log";
    std::error_code ec;
    auto mode = std::ios::binary | std::ios::app;
    if (fs::exists(logPath, ec) && fs::file_size(logPath, ec) > 262144) {
        mode = std::ios::binary | std::ios::trunc;
    }
    std::ofstream out(logPath, mode);
    if (!out.is_open()) return;
    SYSTEMTIME st{};
    GetLocalTime(&st);
    char ts[32];
    std::snprintf(ts, sizeof(ts), "[%04d-%02d-%02d %02d:%02d:%02d] ", st.wYear, st.wMonth, st.wDay, st.wHour, st.wMinute, st.wSecond);
    out << ts << WideToUtf8(msg) << "\n";
}

} // namespace leapaper
