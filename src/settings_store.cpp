#include "settings_store.h"
#include "srw_lock.h"
#include <windows.h>
#include <algorithm>
#include <charconv>
#include <cstdint>
#include <cstdio>
#include <limits>
#include <cwctype>
#include <string_view>
#include <utility>

namespace fs = std::filesystem;

namespace leapaper {

static SrwLock g_logMtx;

static std::string_view TrimAsciiWhitespace(std::string_view s) {
    while (!s.empty() && (s.front() == ' ' || s.front() == '\t' || s.front() == '\r' || s.front() == '\n')) {
        s.remove_prefix(1);
    }
    while (!s.empty() && (s.back() == ' ' || s.back() == '\t' || s.back() == '\r' || s.back() == '\n')) {
        s.remove_suffix(1);
    }
    return s;
}

static int ParseIntOrDefault(std::string_view s, int fallback, int minVal, int maxVal) {
    if (s.empty()) return fallback;
    int v = 0;
    const char* begin = s.data();
    const char* end = begin + s.size();
    const auto res = std::from_chars(begin, end, v);
    if (res.ec != std::errc() || res.ptr != end) return fallback;
    return std::clamp(v, minVal, maxVal);
}

static bool ParseBoolOrDefault(std::string_view value, bool fallback) {
    if (value == "1" || value == "true") return true;
    if (value == "0" || value == "false") return false;
    return fallback;
}

// Supported containers, in the order they appear in the picker filter. Adding a format here is
// enough: both the OPENFILENAME filter and the library scan are derived from this table.
static constexpr const wchar_t* kSupportedVideoExtensions[] = {
    L".mp4", L".mov", L".mkv", L".webm", L".wmv"
};

bool IsSupportedVideoExtension(std::wstring_view extensionWithDotLowercase) {
    if (extensionWithDotLowercase.empty()) return false;
    for (const wchar_t* ext : kSupportedVideoExtensions) {
        if (extensionWithDotLowercase == ext) return true;
    }
    return false;
}

const wchar_t* VideoFileDialogFilter() {
    static const std::wstring kFilter = []() -> std::wstring {
        std::wstring patterns;
        for (const wchar_t* ext : kSupportedVideoExtensions) {
            if (!patterns.empty()) patterns.push_back(L';');
            patterns.push_back(L'*');
            patterns.append(ext);
        }
        // OPENFILENAME expects "label\0pattern\0label\0pattern\0\0".
        std::wstring filter = L"Video Files (" + patterns + L")";
        filter.push_back(L'\0');
        filter.append(patterns);
        filter.push_back(L'\0');
        filter.append(L"All Files (*.*)");
        filter.push_back(L'\0');
        filter.append(L"*.*");
        filter.push_back(L'\0');
        return filter;
    }();
    return kFilter.c_str();
}

const std::wstring& GetCurrentExePath() {
    static const std::wstring kExePath = []() -> std::wstring {
        std::wstring buf(MAX_PATH, L'\0');
        while (buf.size() <= 32768) {
            DWORD n = GetModuleFileNameW(nullptr, buf.data(), static_cast<DWORD>(buf.size()));
            if (n == 0) return {};
            if (n < buf.size()) {
                buf.resize(n);
                return buf;
            }
            if (buf.size() == 32768) break;
            buf.resize(std::min<size_t>(buf.size() * 2, 32768));
        }
        return {};
    }();
    return kExePath;
}

bool SpawnSelfWithStdoutPipe(std::wstring_view args, DWORD creationFlags, DWORD pipeBufferSize, HelperProcessPipe& out) {
    out = {};
    const std::wstring& exePath = GetCurrentExePath();
    if (exePath.empty()) return false;

    std::wstring cmdLine;
    cmdLine.reserve(exePath.size() + args.size() + 4);
    cmdLine.push_back(L'"');
    cmdLine.append(exePath);
    cmdLine.push_back(L'"');
    if (!args.empty()) {
        cmdLine.push_back(L' ');
        cmdLine.append(args);
    }

    // Never fall back to broad handle inheritance: a second helper retaining the write
    // end of this pipe could keep the reader blocked after its own child has exited.
    SIZE_T attrSize = 0;
    InitializeProcThreadAttributeList(nullptr, 1, 0, &attrSize);
    if (attrSize == 0) return false;
    std::vector<uintptr_t> attrBuf((attrSize + sizeof(uintptr_t) - 1) / sizeof(uintptr_t));
    auto* attrList = reinterpret_cast<LPPROC_THREAD_ATTRIBUTE_LIST>(attrBuf.data());
    if (!InitializeProcThreadAttributeList(attrList, 1, 0, &attrSize)) return false;

    HANDLE hRead = nullptr;
    HANDLE hWrite = nullptr;
    SECURITY_ATTRIBUTES sa{ sizeof(sa), nullptr, TRUE };
    PROCESS_INFORMATION pi{};
    BOOL created = FALSE;
    if (CreatePipe(&hRead, &hWrite, &sa, pipeBufferSize) &&
        SetHandleInformation(hRead, HANDLE_FLAG_INHERIT, 0) &&
        UpdateProcThreadAttribute(attrList, 0, PROC_THREAD_ATTRIBUTE_HANDLE_LIST,
                                  &hWrite, sizeof(HANDLE), nullptr, nullptr)) {
        STARTUPINFOEXW siEx{};
        siEx.StartupInfo.cb = sizeof(siEx);
        siEx.StartupInfo.dwFlags = STARTF_USESTDHANDLES;
        siEx.StartupInfo.hStdOutput = hWrite;
        siEx.lpAttributeList = attrList;
        created = CreateProcessW(exePath.c_str(), cmdLine.data(), nullptr, nullptr, TRUE,
                                 creationFlags | EXTENDED_STARTUPINFO_PRESENT,
                                 nullptr, nullptr, &siEx.StartupInfo, &pi);
    }
    DeleteProcThreadAttributeList(attrList);
    if (hWrite) CloseHandle(hWrite);
    if (!created) {
        if (hRead) CloseHandle(hRead);
        return false;
    }

    out.hProcess = pi.hProcess;
    out.hThread = pi.hThread;
    out.hStdoutRead = hRead;
    out.processId = pi.dwProcessId;
    return true;
}

std::string WideToUtf8(std::wstring_view w) {
    if (w.empty() || w.size() > std::numeric_limits<int>::max()) return {};
    int len = WideCharToMultiByte(CP_UTF8, WC_ERR_INVALID_CHARS, w.data(), static_cast<int>(w.size()), nullptr, 0, nullptr, nullptr);
    if (len <= 0) return {};
    std::string s(static_cast<size_t>(len), '\0');
    if (!WideCharToMultiByte(CP_UTF8, WC_ERR_INVALID_CHARS, w.data(), static_cast<int>(w.size()), s.data(), len, nullptr, nullptr)) return {};
    return s;
}

std::wstring Utf8ToWide(std::string_view s) {
    if (s.empty() || s.size() > std::numeric_limits<int>::max()) return {};
    int len = MultiByteToWideChar(CP_UTF8, MB_ERR_INVALID_CHARS, s.data(), static_cast<int>(s.size()), nullptr, 0);
    if (len <= 0) return {};
    std::wstring w(static_cast<size_t>(len), L'\0');
    if (!MultiByteToWideChar(CP_UTF8, MB_ERR_INVALID_CHARS, s.data(), static_cast<int>(s.size()), w.data(), len)) return {};
    return w;
}

bool ReadSmallTextFile(const fs::path& path, std::string& out, int retries, bool* outMissing) {
    out.clear();
    if (outMissing) *outMissing = false;
    HANDLE file = INVALID_HANDLE_VALUE;
    for (int attempt = 0; ; ++attempt) {
        file = CreateFileW(
            path.c_str(), GENERIC_READ,
            FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE,
            nullptr, OPEN_EXISTING, FILE_ATTRIBUTE_NORMAL | FILE_FLAG_SEQUENTIAL_SCAN, nullptr);
        if (file != INVALID_HANDLE_VALUE) break;
        const DWORD err = GetLastError();
        if (err == ERROR_FILE_NOT_FOUND || err == ERROR_PATH_NOT_FOUND) {
            if (outMissing) *outMissing = true;
            return false;
        }
        if (attempt >= retries || (err != ERROR_SHARING_VIOLATION && err != ERROR_LOCK_VIOLATION)) return false;
        Sleep(30);
    }

    LARGE_INTEGER fileSize{};
    constexpr LONGLONG kMaxTextBytes = 2LL * 1024LL * 1024LL;
    if (!GetFileSizeEx(file, &fileSize) || fileSize.QuadPart < 0 || fileSize.QuadPart > kMaxTextBytes) {
        CloseHandle(file);
        return false;
    }

    const auto total = static_cast<size_t>(fileSize.QuadPart);
    out.resize(total);
    size_t offset = 0;
    while (offset < total) {
        DWORD chunk = 0;
        const DWORD want = static_cast<DWORD>(std::min<size_t>(total - offset, 65536u));
        if (!ReadFile(file, out.data() + offset, want, &chunk, nullptr)) {
            CloseHandle(file);
            out.clear();
            return false;
        }
        if (chunk == 0) break;
        offset += chunk;
    }
    CloseHandle(file);
    if (offset != total) {
        out.clear();
        return false;
    }
    return true;
}

bool WriteAtomicTextFile(const fs::path& dst, std::string_view bytes, bool flushToDisk) {
    fs::path tmp = dst;
    tmp += L".tmp";
    HANDLE file = CreateFileW(tmp.c_str(), GENERIC_WRITE, 0, nullptr, CREATE_ALWAYS, FILE_ATTRIBUTE_NORMAL, nullptr);
    if (file == INVALID_HANDLE_VALUE && GetLastError() == ERROR_PATH_NOT_FOUND) {
        std::error_code dirEc;
        fs::create_directories(dst.parent_path(), dirEc);
        file = CreateFileW(tmp.c_str(), GENERIC_WRITE, 0, nullptr, CREATE_ALWAYS, FILE_ATTRIBUTE_NORMAL, nullptr);
    }
    if (file == INVALID_HANDLE_VALUE) return false;

    size_t offset = 0;
    bool ok = true;
    while (offset < bytes.size()) {
        DWORD written = 0;
        const DWORD chunk = static_cast<DWORD>(std::min<size_t>(bytes.size() - offset, 65536u));
        if (!WriteFile(file, bytes.data() + offset, chunk, &written, nullptr) || written != chunk) {
            ok = false;
            break;
        }
        offset += written;
    }
    if (ok && flushToDisk && !FlushFileBuffers(file)) ok = false;
    CloseHandle(file);
    if (!ok) {
        DeleteFileW(tmp.c_str());
        return false;
    }

    const DWORD moveFlags = MOVEFILE_REPLACE_EXISTING | (flushToDisk ? MOVEFILE_WRITE_THROUGH : 0u);
    for (int attempt = 0; attempt < 3; ++attempt) {
        if (MoveFileExW(tmp.c_str(), dst.c_str(), moveFlags)) return true;
        if (attempt < 2) Sleep(20);
    }
    DeleteFileW(tmp.c_str());
    return false;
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
    return (p.is_absolute() ? p : (GetAppRoot() / p)).lexically_normal();
}

std::vector<fs::path> ListLocalWallpapers() {
    std::vector<std::pair<fs::path, fs::file_time_type>> items;
    std::error_code ec;
    for (fs::directory_iterator it(GetWallpapersDir(), ec), end; !ec && it != end; it.increment(ec)) {
        const auto& entry = *it;
        auto ext = entry.path().extension().wstring();
        std::transform(ext.begin(), ext.end(), ext.begin(), ::towlower);
        if (!IsSupportedVideoExtension(ext)) continue;
        std::error_code fileEc;
        if (!entry.is_regular_file(fileEc) || fileEc) continue;
        const auto mtime = entry.last_write_time(fileEc);
        items.emplace_back(entry.path(), fileEc ? fs::file_time_type::min() : mtime);
    }
    std::sort(items.begin(), items.end(), [](const auto& a, const auto& b) {
        if (a.second != b.second) return a.second > b.second;
        return a.first < b.first;
    });
    std::vector<fs::path> out;
    out.reserve(items.size());
    for (auto& [p, t] : items) {
        out.push_back(std::move(p));
    }
    return out;
}

bool LoadSettings(AppSettings& s) {
    s = AppSettings{};
    const fs::path cfgPath = GetConfigFile();
    std::string content;
    bool missing = false;
    if (!ReadSmallTextFile(cfgPath, content, 3, &missing)) {
        if (!missing) {
            AppendLog(L"SettingsStore: settings.ini exists but could not be opened; using in-memory defaults without overwriting.");
        }
        return missing;
    }

    std::string_view rest(content);
    if (rest.size() >= 3 &&
        static_cast<unsigned char>(rest[0]) == 0xEF &&
        static_cast<unsigned char>(rest[1]) == 0xBB &&
        static_cast<unsigned char>(rest[2]) == 0xBF) {
        rest.remove_prefix(3);
    }

    while (!rest.empty()) {
        const size_t nl = rest.find('\n');
        std::string_view line = (nl == std::string_view::npos) ? rest : rest.substr(0, nl);
        if (nl == std::string_view::npos) rest = {};
        else rest.remove_prefix(nl + 1);

        if (!line.empty() && line.back() == '\r') line.remove_suffix(1);
        const size_t eq = line.find('=');
        if (eq == std::string_view::npos) continue;
        const std::string_view k = TrimAsciiWhitespace(line.substr(0, eq));
        const std::string_view v = TrimAsciiWhitespace(line.substr(eq + 1));
        if (k.empty()) continue;

        if (k == "language") {
            if (v == "zh-CN") s.language = L"zh-CN";
            else if (v == "en-US") s.language = L"en-US";
            else if (v == "system") s.language = L"system";
        }
        else if (k == "autoStart") s.autoStart = ParseBoolOrDefault(v, s.autoStart);
        else if (k == "mute") s.mute = ParseBoolOrDefault(v, s.mute);
        else if (k == "volume") s.volume = ParseIntOrDefault(v, s.volume, 0, 100);
        else if (k == "pauseOnFullscreen") s.pauseOnFullscreen = ParseBoolOrDefault(v, s.pauseOnFullscreen);
        else if (k == "pauseOnMaximized") s.pauseOnMaximized = ParseBoolOrDefault(v, s.pauseOnMaximized);
        else if (k == "pauseOnBattery") s.pauseOnBattery = ParseBoolOrDefault(v, s.pauseOnBattery);
        else if (k == "activeWallpaper") {
            if (v.empty()) s.activeWallpaper.clear();
            else if (auto path = Utf8ToWide(v); !path.empty() && path.find(L'\0') == std::wstring::npos) {
                s.activeWallpaper = std::move(path);
            }
        }
        else if (k == "taskbarEnabled") s.taskbarEnabled = ParseBoolOrDefault(v, s.taskbarEnabled);
        else if (k == "taskbarDesktopStyle") s.taskbarDesktopStyle = ParseIntOrDefault(v, s.taskbarDesktopStyle, 0, 3);
        else if (k == "taskbarMaximizedStyle") s.taskbarMaximizedStyle = ParseIntOrDefault(v, s.taskbarMaximizedStyle, 0, 3);
        else if (k == "taskbarStartStyle") s.taskbarStartStyle = ParseIntOrDefault(v, s.taskbarStartStyle, 0, 3);
        else if (k == "taskbarIconStyle") s.taskbarIconStyle = ParseIntOrDefault(v, s.taskbarIconStyle, 0, 2);
        else if (k == "taskbarDynamicMaximized") s.taskbarDynamicMaximized = ParseBoolOrDefault(v, s.taskbarDynamicMaximized);
        else if (k == "taskbarDynamicStart") s.taskbarDynamicStart = ParseBoolOrDefault(v, s.taskbarDynamicStart);
        else if (k == "taskbarHideLine") s.taskbarHideLine = ParseBoolOrDefault(v, s.taskbarHideLine);
    }
    return true;
}

bool SaveSettings(const AppSettings& s) {
    std::string out;
    out.reserve(512);
    auto appendStr = [&](std::string_view k, std::string_view v) {
        out.append(k);
        out.push_back('=');
        out.append(v);
        out.push_back('\n');
    };
    auto appendBool = [&](std::string_view k, bool v) {
        appendStr(k, v ? "1" : "0");
    };
    auto appendInt = [&](std::string_view k, int v) {
        char num[16];
        const auto res = std::to_chars(num, num + sizeof(num), v);
        if (res.ec == std::errc()) {
            appendStr(k, std::string_view(num, static_cast<size_t>(res.ptr - num)));
        }
    };

    appendStr("language", WideToUtf8(s.language));
    appendBool("autoStart", s.autoStart);
    appendBool("mute", s.mute);
    appendInt("volume", std::clamp(s.volume, 0, 100));
    appendBool("pauseOnFullscreen", s.pauseOnFullscreen);
    appendBool("pauseOnMaximized", s.pauseOnMaximized);
    appendBool("pauseOnBattery", s.pauseOnBattery);
    appendStr("activeWallpaper", WideToUtf8(s.activeWallpaper));
    appendBool("taskbarEnabled", s.taskbarEnabled);
    appendInt("taskbarDesktopStyle", std::clamp(s.taskbarDesktopStyle, 0, 3));
    appendInt("taskbarMaximizedStyle", std::clamp(s.taskbarMaximizedStyle, 0, 3));
    appendInt("taskbarStartStyle", std::clamp(s.taskbarStartStyle, 0, 3));
    appendInt("taskbarIconStyle", std::clamp(s.taskbarIconStyle, 0, 2));
    appendBool("taskbarDynamicMaximized", s.taskbarDynamicMaximized);
    appendBool("taskbarDynamicStart", s.taskbarDynamicStart);
    appendBool("taskbarHideLine", s.taskbarHideLine);

    if (WriteAtomicTextFile(GetConfigFile(), out, true)) return true;
    AppendLog(L"SettingsStore: failed to commit settings.ini; kept the previous file.");
    return false;
}

void CleanInterruptedImports() {
    std::error_code ec;
    constexpr std::wstring_view prefix = L".leapaper-import-";
    constexpr std::wstring_view suffix = L".tmp";
    const auto isNumber = [](std::wstring_view part) {
        return !part.empty() && part.size() <= 10 &&
            std::all_of(part.begin(), part.end(), [](wchar_t c) { return c >= L'0' && c <= L'9'; });
    };
    for (fs::directory_iterator it(GetWallpapersDir(), ec), end; !ec && it != end; it.increment(ec)) {
        const auto name = it->path().filename().wstring();
        if (!name.starts_with(prefix) || !name.ends_with(suffix) || name.size() <= prefix.size() + suffix.size()) continue;
        const auto ids = std::wstring_view(name).substr(prefix.size(), name.size() - prefix.size() - suffix.size());
        const auto split = ids.find(L'-');
        if (split == std::wstring_view::npos || !isNumber(ids.substr(0, split)) || !isNumber(ids.substr(split + 1))) continue;
        const auto attr = GetFileAttributesW(it->path().c_str());
        if (attr != INVALID_FILE_ATTRIBUTES && !(attr & (FILE_ATTRIBUTE_DIRECTORY | FILE_ATTRIBUTE_REPARSE_POINT))) {
            DeleteFileW(it->path().c_str());
        }
    }
}

bool SyncAutoStartRegistry(bool enabled) {
    constexpr wchar_t runKey[] = L"Software\\Microsoft\\Windows\\CurrentVersion\\Run";
    constexpr wchar_t valueName[] = L"Leapaper";
    HKEY key = nullptr;
    if (!enabled) {
        const LSTATUS opened = RegOpenKeyExW(HKEY_CURRENT_USER, runKey, 0, KEY_SET_VALUE, &key);
        if (opened == ERROR_FILE_NOT_FOUND || opened == ERROR_PATH_NOT_FOUND) return true;
        if (opened != ERROR_SUCCESS) return false;
        const LSTATUS removed = RegDeleteValueW(key, valueName);
        RegCloseKey(key);
        return removed == ERROR_SUCCESS || removed == ERROR_FILE_NOT_FOUND;
    }

    const auto& exePath = GetCurrentExePath();
    if (exePath.empty()) return false;
    const std::wstring command = L"\"" + exePath + L"\"";
    // Windows documents a 260-character maximum command line for Run/RunOnce.
    if (command.size() > MAX_PATH) return false;
    if (RegCreateKeyExW(HKEY_CURRENT_USER, runKey, 0, nullptr, 0, KEY_QUERY_VALUE | KEY_SET_VALUE,
                        nullptr, &key, nullptr) != ERROR_SUCCESS) return false;
    wchar_t current[MAX_PATH + 1]{};
    DWORD bytes = sizeof(current);
    const DWORD commandBytes = static_cast<DWORD>((command.size() + 1) * sizeof(wchar_t));
    const bool unchanged = RegGetValueW(key, nullptr, valueName, RRF_RT_REG_SZ, nullptr, current, &bytes) == ERROR_SUCCESS &&
                           bytes == commandBytes && _wcsicmp(current, command.c_str()) == 0;
    const bool ok = unchanged || RegSetValueExW(key, valueName, 0, REG_SZ,
                                               reinterpret_cast<const BYTE*>(command.c_str()), commandBytes) == ERROR_SUCCESS;
    RegCloseKey(key);
    return ok;
}

void AppendLog(const std::wstring& msg) {
    SrwLockGuard lock(g_logMtx);
    auto logPath = GetLogsDir() / L"leapaper.log";
    std::error_code ecSize;
    const auto logSize = fs::file_size(logPath, ecSize);
    if (!ecSize && logSize > 262144) {
        auto oldLog = GetLogsDir() / L"leapaper.log.old";
        MoveFileExW(logPath.c_str(), oldLog.c_str(), MOVEFILE_REPLACE_EXISTING);
    }
    HANDLE file = CreateFileW(
        logPath.c_str(), FILE_APPEND_DATA,
        FILE_SHARE_READ | FILE_SHARE_WRITE,
        nullptr, OPEN_ALWAYS, FILE_ATTRIBUTE_NORMAL, nullptr);
    if (file == INVALID_HANDLE_VALUE && GetLastError() == ERROR_PATH_NOT_FOUND) {
        std::error_code dirEc;
        fs::create_directories(logPath.parent_path(), dirEc);
        file = CreateFileW(
            logPath.c_str(), FILE_APPEND_DATA,
            FILE_SHARE_READ | FILE_SHARE_WRITE,
            nullptr, OPEN_ALWAYS, FILE_ATTRIBUTE_NORMAL, nullptr);
    }
    if (file == INVALID_HANDLE_VALUE) return;
    SYSTEMTIME st{};
    GetLocalTime(&st);
    char ts[32];
    const int tsLen = std::snprintf(
        ts, sizeof(ts), "[%04d-%02d-%02d %02d:%02d:%02d] ",
        st.wYear, st.wMonth, st.wDay, st.wHour, st.wMinute, st.wSecond);
    std::string line;
    const std::string body = WideToUtf8(msg);
    line.reserve(static_cast<size_t>(tsLen > 0 ? tsLen : 0) + body.size() + 1);
    if (tsLen > 0) line.append(ts, static_cast<size_t>(tsLen));
    line.append(body);
    line.push_back('\n');
    DWORD written = 0;
    WriteFile(file, line.data(), static_cast<DWORD>(line.size()), &written, nullptr);
    CloseHandle(file);
}

} // namespace leapaper
