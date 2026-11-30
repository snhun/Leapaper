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

// Filled by GetDataRoot() when one of the data directories cannot be created. The report has to
// be deferred: the log directory is one of the directories created there, so it can only be told
// once initialization has finished (see ReportDataRootProblemOnce).
static std::error_code g_dataRootError;
static std::wstring g_dataRootErrorPath;
static bool g_dataRootErrorReported = false;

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
    // The temporary carries the process and thread id: a file left behind by a crashed run is
    // unique to that run, so a later write never resumes another writer's partial file and the
    // startup sweep can recognise the name (`<name>.<pid>.<tid>.tmp`) without guessing.
    fs::path tmp = dst;
    tmp += L".";
    tmp += std::to_wstring(GetCurrentProcessId());
    tmp += L'.';
    tmp += std::to_wstring(GetCurrentThreadId());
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
        // A read-only or virtualized install directory makes every later write fail; keep the first
        // failure instead of discarding it, so the cause can be reported once instead of silently
        // degrading to "settings are not saved".
        const fs::path dirs[] = { dataDir / L"config", dataDir / L"wallpapers", dataDir / L"logs" };
        for (const auto& dir : dirs) {
            std::error_code ec;
            fs::create_directories(dir, ec);
            if (ec && !g_dataRootError) {
                g_dataRootError = ec;
                g_dataRootErrorPath = dir.wstring();
            }
        }
        return dataDir;
    }();
    return kData;
}

fs::path GetConfigFile() { return GetDataRoot() / L"config" / L"settings.ini"; }
fs::path GetWallpapersDir() { return GetDataRoot() / L"wallpapers"; }
fs::path GetLogsDir() { return GetDataRoot() / L"logs"; }

// Logs the deferred data-directory failure exactly once. Must not be called while GetDataRoot() is
// still initializing: AppendLog() resolves GetLogsDir() itself.
static void ReportDataRootProblemOnce() {
    if (!g_dataRootError || g_dataRootErrorReported) return;
    g_dataRootErrorReported = true;
    AppendLog(L"SettingsStore: cannot create data directory " + g_dataRootErrorPath + L" (error " +
              std::to_wstring(g_dataRootError.value()) + L"); settings and logs cannot be saved.");
}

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

// A settings.ini written by PowerShell's ">" redirection or by Notepad's "Unicode" save option is
// UTF-16. Parsing those bytes as they are matches no key at all while still looking like a
// successful load, and the next save would then overwrite the user's file with defaults.
enum class IniEncoding { Utf8, Utf16Le, Utf16Be };

static IniEncoding DetectIniEncoding(std::string_view bytes) {
    const auto byteAt = [&](size_t i) { return static_cast<unsigned char>(bytes[i]); };
    if (bytes.size() >= 2) {
        if (byteAt(0) == 0xFF && byteAt(1) == 0xFE) return IniEncoding::Utf16Le;
        if (byteAt(0) == 0xFE && byteAt(1) == 0xFF) return IniEncoding::Utf16Be;
    }
    // Without a byte-order mark: an ASCII/UTF-8 INI holds no NUL byte at all, while a UTF-16LE one
    // puts one on every second byte, so a high NUL ratio in the head of the file identifies it.
    // Sampling the head keeps a large file cheap.
    const size_t sample = std::min<size_t>(bytes.size(), 512);
    if (sample >= 4) {
        size_t zeros = 0;
        for (size_t i = 0; i < sample; ++i) {
            if (byteAt(i) == 0x00) ++zeros;
        }
        if (zeros * 4 >= sample) return IniEncoding::Utf16Le;
    }
    return IniEncoding::Utf8;
}

// Decodes UTF-16 code units with a source encoding this file can name, without relying on the
// host's endianness. Returns false when the text cannot be converted to valid UTF-8.
static bool DecodeUtf16Ini(std::string_view bytes, bool bigEndian, std::string& outUtf8) {
    std::wstring wide(bytes.size() / 2, L'\0');
    for (size_t i = 0; i < wide.size(); ++i) {
        const unsigned char first = static_cast<unsigned char>(bytes[2 * i]);
        const unsigned char second = static_cast<unsigned char>(bytes[2 * i + 1]);
        const unsigned lo = bigEndian ? second : first;
        const unsigned hi = bigEndian ? first : second;
        wide[i] = static_cast<wchar_t>(lo | (hi << 8));
    }
    if (wide.empty()) {  // a file that holds nothing but a byte-order mark
        outUtf8.clear();
        return true;
    }
    outUtf8 = WideToUtf8(wide);
    return !outUtf8.empty();
}

// Keeps a settings.ini this build could not trust: the next save must not erase the only copy, so
// the file is left untouched and a `.bad` copy is kept next to it for inspection.
static void PreserveUntrustedConfig(const fs::path& cfgPath, const wchar_t* reason) {
    fs::path badPath = cfgPath;
    badPath += L".bad";
    std::error_code copyEc;
    fs::copy_file(cfgPath, badPath, fs::copy_options::overwrite_existing, copyEc);
    std::wstring line = L"SettingsStore: ";
    line += reason;
    if (copyEc) {
        line += L" The file was left untouched (copying it to settings.ini.bad failed).";
    } else {
        line += L" The file was left untouched and copied to settings.ini.bad.";
    }
    AppendLog(line);
}

bool LoadSettings(AppSettings& s) {
    s = AppSettings{};
    const fs::path cfgPath = GetConfigFile();
    ReportDataRootProblemOnce();

    std::string content;
    bool missing = false;
    if (!ReadSmallTextFile(cfgPath, content, 3, &missing)) {
        if (!missing) {
            AppendLog(L"SettingsStore: settings.ini exists but could not be opened; using in-memory defaults without overwriting.");
        }
        return missing;
    }

    std::string_view rest(content);
    std::string decodedUtf8;  // keeps the decoded text of a UTF-16 file alive for `rest`
    const IniEncoding encoding = DetectIniEncoding(rest);
    if (encoding != IniEncoding::Utf8) {
        // A byte-order mark describes the encoding, it is not part of the text.
        const bool hasBom = rest.size() >= 2 &&
            ((static_cast<unsigned char>(rest[0]) == 0xFF && static_cast<unsigned char>(rest[1]) == 0xFE) ||
             (static_cast<unsigned char>(rest[0]) == 0xFE && static_cast<unsigned char>(rest[1]) == 0xFF));
        if (hasBom) rest.remove_prefix(2);
        if (!DecodeUtf16Ini(rest, encoding == IniEncoding::Utf16Be, decodedUtf8)) {
            PreserveUntrustedConfig(cfgPath, L"settings.ini is UTF-16 encoded but could not be decoded.");
            return false;
        }
        rest = decodedUtf8;
    }
    if (rest.size() >= 3 &&
        static_cast<unsigned char>(rest[0]) == 0xEF &&
        static_cast<unsigned char>(rest[1]) == 0xBB &&
        static_cast<unsigned char>(rest[2]) == 0xBF) {
        rest.remove_prefix(3);
    }

    const bool hasPayload = rest.find_first_not_of(" \t\r\n") != std::string_view::npos;
    size_t recognized = 0;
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

        bool known = true;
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
        else known = false;
        if (known) ++recognized;
    }
    // Not a single known key: the file is truncated, in an encoding this build does not understand
    // or was written by a different version. Reporting success would let the caller overwrite it
    // with defaults, so treat it like an unreadable file and keep the bytes for inspection.
    if (recognized == 0 && hasPayload) {
        PreserveUntrustedConfig(cfgPath, L"settings.ini has no key this build recognises.");
        return false;
    }
    if (encoding != IniEncoding::Utf8) {
        AppendLog(L"SettingsStore: settings.ini was UTF-16 encoded; it was decoded and will be saved as UTF-8.");
    }
    return true;
}

// Copies the on-disk settings.ini once per process, right before the first overwrite: a ruined
// write can then be rolled back by one version. At most one flag test is added to later saves.
static void BackupConfigBeforeFirstSave(const fs::path& cfgPath) {
    static bool done = false;
    if (done) return;
    done = true;
    std::error_code existsEc;
    if (!fs::exists(cfgPath, existsEc) || existsEc) return;  // first run: nothing to keep yet
    fs::path bakPath = cfgPath;
    bakPath += L".bak";
    std::error_code copyEc;
    fs::copy_file(cfgPath, bakPath, fs::copy_options::overwrite_existing, copyEc);
    if (copyEc) {
        AppendLog(L"SettingsStore: could not back up settings.ini before saving it (settings.ini.bak).");
    }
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

    const fs::path cfgPath = GetConfigFile();
    BackupConfigBeforeFirstSave(cfgPath);
    if (WriteAtomicTextFile(cfgPath, out, true)) return true;
    if (g_dataRootError) {
        AppendLog(L"SettingsStore: data directory " + g_dataRootErrorPath + L" is unavailable (error " +
                  std::to_wstring(g_dataRootError.value()) + L"); settings.ini was not written.");
    } else {
        AppendLog(L"SettingsStore: failed to commit settings.ini; kept the previous file.");
    }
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

    // WriteAtomicTextFile() names its temporary `<file>.<pid>.<tid>.tmp`; a crash leaves that file
    // behind and nothing else removes it. Only names of that exact shape (plus the two fixed names
    // older builds used) are deleted, so a *.tmp file a user put there is never touched.
    const auto isAtomicTempName = [&](std::wstring_view name) {
        if (name == L"settings.ini.tmp" || name == L"crop_cache.ini.tmp") return true;
        if (!name.ends_with(suffix)) return false;
        const auto stem = name.substr(0, name.size() - suffix.size());
        const auto tidDot = stem.rfind(L'.');
        if (tidDot == std::wstring_view::npos || tidDot == 0 || tidDot + 1 >= stem.size()) return false;
        const auto pidPart = stem.substr(0, tidDot);
        const auto pidDot = pidPart.rfind(L'.');
        if (pidDot == std::wstring_view::npos || pidDot == 0 || pidDot + 1 >= pidPart.size()) return false;
        return isNumber(pidPart.substr(pidDot + 1)) && isNumber(stem.substr(tidDot + 1));
    };
    std::error_code cfgEc;
    for (fs::directory_iterator it(GetConfigFile().parent_path(), cfgEc), end; !cfgEc && it != end; it.increment(cfgEc)) {
        const auto name = it->path().filename().wstring();
        if (!isAtomicTempName(name)) continue;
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

// Rotate at 256 KiB. The check compares the cached byte count, so the real file size is queried at
// most once per 256 KiB written instead of once per line.
static constexpr std::uintmax_t kLogRotateBytes = 262144;

// AppendLog() state, guarded by g_logMtx: how many bytes this process has written (so a stat per
// line is unnecessary) and the one-shot rotation warning.
struct LogFileState {
    std::uintmax_t bytes = 0;
    bool bytesKnown = false;
    bool rotateFailureReported = false;
};
static LogFileState g_logState;

void AppendLog(const std::wstring& msg) {
    SrwLockGuard lock(g_logMtx);
    auto logPath = GetLogsDir() / L"leapaper.log";
    // The real size is read once at startup and again only when the cached count passes the limit.
    if (!g_logState.bytesKnown) {
        std::error_code ecSize;
        const auto logSize = fs::file_size(logPath, ecSize);
        g_logState.bytes = ecSize ? 0 : logSize;
        g_logState.bytesKnown = true;
    }
    DWORD rotateError = 0;  // non-zero: rotation failed (reported once, see below)
    if (g_logState.bytes > kLogRotateBytes) {
        std::error_code ecSize;
        const auto logSize = fs::file_size(logPath, ecSize);
        if (ecSize) {
            g_logState.bytes = 0;  // rotated or removed elsewhere; start counting from scratch
        } else {
            g_logState.bytes = logSize;
            if (g_logState.bytes > kLogRotateBytes) {
                auto oldLog = GetLogsDir() / L"leapaper.log.old";
                if (!MoveFileExW(logPath.c_str(), oldLog.c_str(), MOVEFILE_REPLACE_EXISTING) &&
                    !g_logState.rotateFailureReported) {
                    // Reported once only: calling AppendLog() here would recurse into this same
                    // lock and file, so the diagnostic is appended to the line being written.
                    g_logState.rotateFailureReported = true;
                    rotateError = GetLastError();
                }
                // Count from zero again either way: after a failure the counter restart backs the
                // attempt off by another 256 KiB, so a log held open elsewhere (a rename that keeps
                // failing) cannot turn into one failed rename - and one stat - per line.
                g_logState.bytes = 0;
            }
        }
    }
    HANDLE file = CreateFileW(
        logPath.c_str(), FILE_APPEND_DATA,
        FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE,
        nullptr, OPEN_ALWAYS, FILE_ATTRIBUTE_NORMAL, nullptr);
    if (file == INVALID_HANDLE_VALUE && GetLastError() == ERROR_PATH_NOT_FOUND) {
        std::error_code dirEc;
        fs::create_directories(logPath.parent_path(), dirEc);
        file = CreateFileW(
            logPath.c_str(), FILE_APPEND_DATA,
            FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE,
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
    if (rotateError != 0) {
        if (tsLen > 0) line.append(ts, static_cast<size_t>(tsLen));
        line.append("AppendLog: log rotation failed (error ");
        line.append(std::to_string(rotateError));
        line.append("); the log file keeps growing.\n");
    }
    DWORD written = 0;
    if (!WriteFile(file, line.data(), static_cast<DWORD>(line.size()), &written, nullptr) ||
        written != static_cast<DWORD>(line.size())) {
        g_logState.bytesKnown = false;  // partial/failed write: re-read the real size next line
    } else {
        g_logState.bytes += written;
    }
    CloseHandle(file);
}

} // namespace leapaper
