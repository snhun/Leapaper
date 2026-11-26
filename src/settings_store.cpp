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

static std::string TrimAsciiWhitespace(const std::string& s) {
    size_t start = 0;
    while (start < s.size() && (s[start] == ' ' || s[start] == '\t' || s[start] == '\r' || s[start] == '\n')) {
        ++start;
    }
    size_t end = s.size();
    while (end > start && (s[end - 1] == ' ' || s[end - 1] == '\t' || s[end - 1] == '\r' || s[end - 1] == '\n')) {
        --end;
    }
    return s.substr(start, end - start);
}

static int ParseIntOrDefault(const std::string& s, int fallback, int minVal, int maxVal) {
    if (s.empty()) return fallback;
    char* end = nullptr;
    long v = std::strtol(s.c_str(), &end, 10);
    if (end == s.c_str() || *end != '\0') return fallback;
    return std::clamp(static_cast<int>(v), minVal, maxVal);
}

static std::wstring GetCurrentExePath() {
    std::wstring buf(MAX_PATH, L'\0');
    while (buf.size() <= 32768) {
        DWORD n = GetModuleFileNameW(nullptr, buf.data(), static_cast<DWORD>(buf.size()));
        if (n == 0) return {};
        if (n < buf.size() - 1) {
            buf.resize(n);
            return buf;
        }
        buf.resize(buf.size() * 2);
    }
    return {};
}

std::string WideToUtf8(const std::wstring& w) {
    if (w.empty()) return {};
    int len = WideCharToMultiByte(CP_UTF8, 0, w.c_str(), static_cast<int>(w.size()), nullptr, 0, nullptr, nullptr);
    if (len <= 0) return {};
    std::string s(static_cast<size_t>(len), '\0');
    WideCharToMultiByte(CP_UTF8, 0, w.c_str(), static_cast<int>(w.size()), s.data(), len, nullptr, nullptr);
    return s;
}

std::wstring Utf8ToWide(const std::string& s) {
    if (s.empty()) return {};
    int len = MultiByteToWideChar(CP_UTF8, 0, s.c_str(), static_cast<int>(s.size()), nullptr, 0);
    if (len <= 0) return {};
    std::wstring w(static_cast<size_t>(len), L'\0');
    MultiByteToWideChar(CP_UTF8, 0, s.c_str(), static_cast<int>(s.size()), w.data(), len);
    return w;
}

const fs::path& GetAppRoot() {
    static const fs::path kRoot = []() {
        return fs::path(GetCurrentExePath()).parent_path();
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

static bool IsRelativeInsideRoot(const fs::path& rel) {
    if (rel.empty() || rel == L".") return false;
    const auto first = *rel.begin();
    return first != L"..";
}

std::wstring ToPortablePath(const fs::path& fullPath) {
    if (fullPath.empty()) return {};
    // Fast lexical check avoids disk I/O for standard paths directly under GetAppRoot()
    auto lexRel = fullPath.lexically_relative(GetAppRoot());
    if (IsRelativeInsideRoot(lexRel)) {
        auto s = lexRel.wstring();
        std::replace(s.begin(), s.end(), L'\\', L'/');
        return s;
    }
    static const fs::path kCanonicalRoot = []() {
        std::error_code rootEc;
        auto r = fs::weakly_canonical(GetAppRoot(), rootEc);
        return rootEc ? GetAppRoot() : r;
    }();
    std::error_code ec;
    auto target = fs::weakly_canonical(fullPath, ec);
    if (ec) return fullPath.wstring();
    auto rel = fs::relative(target, kCanonicalRoot, ec);
    if (!ec && IsRelativeInsideRoot(rel)) {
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
    if (!fs::exists(dir, ec) || ec) return {};
    for (const auto& entry : fs::directory_iterator(dir, ec)) {
        std::error_code fileEc;
        if (!entry.is_regular_file(fileEc) || fileEc) continue;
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
    const fs::path cfgPath = GetConfigFile();
    std::ifstream in(cfgPath, std::ios::binary);
    if (!in.is_open()) {
        std::error_code ec;
        const bool exists = fs::exists(cfgPath, ec);
        if (!exists && !ec) {
            SaveSettings(s);
            return s;
        }
        // File exists (or status uncertain, e.g. transiently locked by AV/sync tool): retry briefly without overwriting
        for (int attempt = 0; attempt < 3 && !in.is_open(); ++attempt) {
            Sleep(30);
            in.clear();
            in.open(cfgPath, std::ios::binary);
        }
        if (!in.is_open()) {
            AppendLog(L"SettingsStore: settings.ini exists but could not be opened; using in-memory defaults without overwriting.");
            return s;
        }
    }
    std::string line;
    bool firstLine = true;
    while (std::getline(in, line)) {
        if (firstLine) {
            firstLine = false;
            if (line.size() >= 3 &&
                static_cast<unsigned char>(line[0]) == 0xEF &&
                static_cast<unsigned char>(line[1]) == 0xBB &&
                static_cast<unsigned char>(line[2]) == 0xBF) {
                line.erase(0, 3);
            }
        }
        if (!line.empty() && line.back() == '\r') line.pop_back();
        auto eq = line.find('=');
        if (eq == std::string::npos) continue;
        std::string k = TrimAsciiWhitespace(line.substr(0, eq));
        std::string v = TrimAsciiWhitespace(line.substr(eq + 1));
        if (k.empty()) continue;
        if (k == "language") {
            std::wstring lang = Utf8ToWide(v);
            if (lang == L"zh-CN" || lang == L"en-US" || lang == L"system") {
                s.language = std::move(lang);
            }
        }
        else if (k == "autoStart") s.autoStart = (v == "1" || v == "true");
        else if (k == "mute") s.mute = (v == "1" || v == "true");
        else if (k == "volume") s.volume = ParseIntOrDefault(v, s.volume, 0, 100);
        else if (k == "pauseOnFullscreen") s.pauseOnFullscreen = (v == "1" || v == "true");
        else if (k == "pauseOnMaximized") s.pauseOnMaximized = (v == "1" || v == "true");
        else if (k == "pauseOnBattery") s.pauseOnBattery = (v == "1" || v == "true");
        else if (k == "activeWallpaper") s.activeWallpaper = Utf8ToWide(v);
        else if (k == "taskbarEnabled") s.taskbarEnabled = (v == "1" || v == "true");
        else if (k == "taskbarDesktopStyle") s.taskbarDesktopStyle = ParseIntOrDefault(v, s.taskbarDesktopStyle, 0, 3);
        else if (k == "taskbarMaximizedStyle") s.taskbarMaximizedStyle = ParseIntOrDefault(v, s.taskbarMaximizedStyle, 0, 3);
        else if (k == "taskbarStartStyle") s.taskbarStartStyle = ParseIntOrDefault(v, s.taskbarStartStyle, 0, 3);
        else if (k == "taskbarIconStyle") s.taskbarIconStyle = ParseIntOrDefault(v, s.taskbarIconStyle, 0, 2);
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
        out << "taskbarIconStyle=" << std::clamp(s.taskbarIconStyle, 0, 2) << "\n";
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
    bool moved = false;
    for (int attempt = 0; attempt < 3; ++attempt) {
        if (MoveFileExW(tmp.c_str(), dst.c_str(), MOVEFILE_REPLACE_EXISTING)) {
            moved = true;
            break;
        }
        Sleep(20);
    }
    if (!moved) {
        AppendLog(L"SettingsStore: MoveFileExW failed to commit settings.ini after retries.");
        std::error_code ec;
        fs::remove(tmp, ec);
    }
}

void SyncAutoStartRegistry(bool enabled) {
    HKEY hKey = nullptr;
    if (RegOpenKeyExW(HKEY_CURRENT_USER, L"Software\\Microsoft\\Windows\\CurrentVersion\\Run", 0, KEY_SET_VALUE | KEY_QUERY_VALUE, &hKey) != ERROR_SUCCESS)
        return;

    DWORD curBytes = 0;
    DWORD curType = 0;
    bool exists = false;
    std::wstring curVal;
    if (RegQueryValueExW(hKey, L"Leapaper", nullptr, &curType, nullptr, &curBytes) == ERROR_SUCCESS &&
        curType == REG_SZ && curBytes >= sizeof(wchar_t)) {
        curVal.resize(curBytes / sizeof(wchar_t), L'\0');
        if (RegQueryValueExW(hKey, L"Leapaper", nullptr, &curType,
                             reinterpret_cast<LPBYTE>(curVal.data()), &curBytes) == ERROR_SUCCESS) {
            while (!curVal.empty() && curVal.back() == L'\0') curVal.pop_back();
            exists = true;
        }
    }

    if (enabled) {
        std::wstring exePath = GetCurrentExePath();
        if (!exePath.empty()) {
            std::wstring cmd = L"\"" + exePath + L"\"";
            if (!exists || _wcsicmp(curVal.c_str(), cmd.c_str()) != 0) {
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
    std::error_code ecExists, ecSize;
    if (fs::exists(logPath, ecExists) && !ecExists && fs::file_size(logPath, ecSize) > 262144 && !ecSize) {
        auto oldLog = GetLogsDir() / L"leapaper.log.old";
        MoveFileExW(logPath.c_str(), oldLog.c_str(), MOVEFILE_REPLACE_EXISTING);
    }
    std::ofstream out(logPath, std::ios::binary | std::ios::app);
    if (!out.is_open()) return;
    SYSTEMTIME st{};
    GetLocalTime(&st);
    char ts[32];
    std::snprintf(ts, sizeof(ts), "[%04d-%02d-%02d %02d:%02d:%02d] ", st.wYear, st.wMonth, st.wDay, st.wHour, st.wMinute, st.wSecond);
    out << ts << WideToUtf8(msg) << "\n";
}

} // namespace leapaper
