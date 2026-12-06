#include "settings_store.h"
#include "srw_lock.h"
#include <algorithm>
#include <charconv>
#include <cstdint>
#include <cstdio>
#include <limits>
#include <cwctype>
#include <string_view>
#include <utility>
#if defined(LEAPAPER_SETTINGS_SELFTEST)
#include <exception>
#endif

namespace fs = std::filesystem;

namespace leapaper {

static SrwLock g_logMtx;

// Filled by GetDataRoot() when one of the data directories cannot be created. The report has to
// be deferred: the log directory is one of the directories created there, so it can only be told
// once initialization has finished (see ReportDataRootProblemOnce).
static std::error_code g_dataRootError;
static std::wstring g_dataRootErrorPath;
static bool g_dataRootErrorReported = false;
#if defined(LEAPAPER_SETTINGS_SELFTEST)
static fs::path g_selfTestRoot;
#endif

// Win32 file APIs stop at MAX_PATH (260) and directory APIs stop at MAX_PATH - 12 (248) unless
// LongPathsEnabled is enabled in the registry; the manifest alone is not enough, and MSVC's
// std::filesystem does not auto-prefix `\\?\` either. Extend absolute paths above 248 chars.
std::wstring NativePath(const fs::path& path) {
    std::wstring native = path.native();
    if (native.size() < MAX_PATH - 12) return native;
    if (native.starts_with(L"\\\\?\\") || native.starts_with(L"\\\\.\\")) return native;
    if (!path.is_absolute()) return native;
    // Extended paths bypass Win32 separator normalization, so they must use backslashes only.
    native = path.lexically_normal().make_preferred().native();
    if (native.starts_with(L"\\\\")) return L"\\\\?\\UNC\\" + native.substr(2);
    if (native.size() >= 3 && native[1] == L':' && native[2] == L'\\') return L"\\\\?\\" + native;
    return native;  // a relative path cannot be extended; keep the previous behaviour
}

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

static bool EqualsAsciiIgnoreCase(std::string_view a, std::string_view b) {
    if (a.size() != b.size()) return false;
    for (size_t i = 0; i < a.size(); ++i) {
        char left = a[i];
        char right = b[i];
        if (left >= 'A' && left <= 'Z') left = static_cast<char>(left - 'A' + 'a');
        if (right >= 'A' && right <= 'Z') right = static_cast<char>(right - 'A' + 'a');
        if (left != right) return false;
    }
    return true;
}

// A hand-edited INI is not guaranteed to use this build's lowercase spelling; "True" and "FALSE"
// are common in files written by other tools, and treating them as malformed would keep a stale
// default (mute defaults to true, so "mute=False" would otherwise stay muted).
static bool ParseBoolOrDefault(std::string_view value, bool fallback) {
    if (value == "1" || EqualsAsciiIgnoreCase(value, "true")) return true;
    if (value == "0" || EqualsAsciiIgnoreCase(value, "false")) return false;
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
    // Immortal allocation so detachable background workers cannot touch a destroyed static during exit().
    static const std::wstring* kExePath = new std::wstring([]() -> std::wstring {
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
    }());
    return *kExePath;
}

bool SpawnSelfWithStdoutPipe(std::wstring_view args, DWORD creationFlags, DWORD pipeBufferSize, HelperProcessPipe& out) {
    out = {};
    const std::wstring& exePath = GetCurrentExePath();
    if (exePath.empty()) return false;
    const std::wstring nativeExe = NativePath(fs::path(exePath));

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
    SECURITY_ATTRIBUTES sa{ sizeof(sa), nullptr, FALSE };
    PROCESS_INFORMATION pi{};
    BOOL created = FALSE;
    if (CreatePipe(&hRead, &hWrite, &sa, pipeBufferSize) &&
        SetHandleInformation(hWrite, HANDLE_FLAG_INHERIT, HANDLE_FLAG_INHERIT) &&
        UpdateProcThreadAttribute(attrList, 0, PROC_THREAD_ATTRIBUTE_HANDLE_LIST,
                                  &hWrite, sizeof(HANDLE), nullptr, nullptr)) {
        STARTUPINFOEXW siEx{};
        siEx.StartupInfo.cb = sizeof(siEx);
        siEx.StartupInfo.dwFlags = STARTF_USESTDHANDLES;
        siEx.StartupInfo.hStdOutput = hWrite;
        siEx.lpAttributeList = attrList;
        created = CreateProcessW(nativeExe.c_str(), cmdLine.data(), nullptr, nullptr, TRUE,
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

HANDLE AttachProcessToKillOnCloseJob(HANDLE hProcess) {
    if (!hProcess) return nullptr;
    HANDLE job = CreateJobObjectW(nullptr, nullptr);
    if (!job) return nullptr;
    JOBOBJECT_EXTENDED_LIMIT_INFORMATION limits{};
    limits.BasicLimitInformation.LimitFlags = JOB_OBJECT_LIMIT_KILL_ON_JOB_CLOSE;
    if (!SetInformationJobObject(job, JobObjectExtendedLimitInformation, &limits, sizeof(limits)) ||
        !AssignProcessToJobObject(job, hProcess)) {
        CloseHandle(job);
        return nullptr;
    }
    return job;
}

std::string WideToUtf8(std::wstring_view w) {
    if (w.empty() || w.size() > static_cast<size_t>(std::numeric_limits<int>::max())) return {};
    int len = WideCharToMultiByte(CP_UTF8, WC_ERR_INVALID_CHARS, w.data(), static_cast<int>(w.size()), nullptr, 0, nullptr, nullptr);
    if (len <= 0) return {};
    std::string s(static_cast<size_t>(len), '\0');
    if (!WideCharToMultiByte(CP_UTF8, WC_ERR_INVALID_CHARS, w.data(), static_cast<int>(w.size()), s.data(), len, nullptr, nullptr)) return {};
    return s;
}

std::wstring Utf8ToWide(std::string_view s) {
    if (s.empty() || s.size() > static_cast<size_t>(std::numeric_limits<int>::max())) return {};
    int len = MultiByteToWideChar(CP_UTF8, MB_ERR_INVALID_CHARS, s.data(), static_cast<int>(s.size()), nullptr, 0);
    if (len <= 0) return {};
    std::wstring w(static_cast<size_t>(len), L'\0');
    if (!MultiByteToWideChar(CP_UTF8, MB_ERR_INVALID_CHARS, s.data(), static_cast<int>(s.size()), w.data(), len)) return {};
    return w;
}

bool ReadSmallTextFile(const fs::path& path, std::string& out, int retries, bool* outMissing) {
    out.clear();
    if (outMissing) *outMissing = false;
    const std::wstring nativePath = NativePath(path);
    HANDLE file = INVALID_HANDLE_VALUE;
    for (int attempt = 0; ; ++attempt) {
        file = CreateFileW(
            nativePath.c_str(), GENERIC_READ,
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
    const std::wstring nativeTmp = NativePath(tmp);
    const std::wstring nativeDst = NativePath(dst);
    HANDLE file = CreateFileW(nativeTmp.c_str(), GENERIC_WRITE, 0, nullptr, CREATE_ALWAYS, FILE_ATTRIBUTE_NORMAL, nullptr);
    if (file == INVALID_HANDLE_VALUE && GetLastError() == ERROR_PATH_NOT_FOUND) {
        std::error_code dirEc;
        fs::create_directories(fs::path(NativePath(dst.parent_path())), dirEc);
        file = CreateFileW(nativeTmp.c_str(), GENERIC_WRITE, 0, nullptr, CREATE_ALWAYS, FILE_ATTRIBUTE_NORMAL, nullptr);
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
        DeleteFileW(nativeTmp.c_str());
        return false;
    }

    const DWORD moveFlags = MOVEFILE_REPLACE_EXISTING | (flushToDisk ? MOVEFILE_WRITE_THROUGH : 0u);
    for (int attempt = 0; attempt < 3; ++attempt) {
        if (MoveFileExW(nativeTmp.c_str(), nativeDst.c_str(), moveFlags)) return true;
        if (attempt < 2) Sleep(20);
    }
    DeleteFileW(nativeTmp.c_str());
    return false;
}

const fs::path& GetAppRoot() {
#if defined(LEAPAPER_SETTINGS_SELFTEST)
    if (!g_selfTestRoot.empty()) return g_selfTestRoot;
#endif
    static const fs::path* kRoot = new fs::path(fs::path(GetCurrentExePath()).parent_path());
    return *kRoot;
}

const fs::path& GetDataRoot() {
    static const fs::path* kData = new fs::path([]() {
        auto dataDir = GetAppRoot() / L"data";
        // A read-only or virtualized install directory makes every later write fail; keep the first
        // failure instead of discarding it, so the cause can be reported once instead of silently
        // degrading to "settings are not saved".
        const fs::path dirs[] = { dataDir / L"config", dataDir / L"wallpapers", dataDir / L"logs" };
        for (const auto& dir : dirs) {
            std::error_code ec;
            fs::create_directories(fs::path(NativePath(dir)), ec);
            if (ec && !g_dataRootError) {
                g_dataRootError = ec;
                g_dataRootErrorPath = dir.wstring();
            }
        }
        return dataDir;
    }());
    return *kData;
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

static std::wstring StripExtendedPrefix(std::wstring s) {
    if (s.starts_with(L"\\\\?\\UNC\\")) return L"\\\\" + s.substr(8);
    if (s.starts_with(L"\\\\?\\")) return s.substr(4);
    return s;
}

static bool TryStripCaseInsensitiveRootPrefix(const fs::path& targetNorm, const fs::path& rootNorm, std::wstring& outRel) {
    std::wstring targetStr = StripExtendedPrefix(targetNorm.native());
    std::wstring rootStr = StripExtendedPrefix(rootNorm.native());
    std::replace(targetStr.begin(), targetStr.end(), L'/', L'\\');
    std::replace(rootStr.begin(), rootStr.end(), L'/', L'\\');
    while (rootStr.size() > 3 && rootStr.back() == L'\\') rootStr.pop_back();
    if (rootStr.empty() || targetStr.size() <= rootStr.size()) return false;
    if (CompareStringOrdinal(targetStr.c_str(), static_cast<int>(rootStr.size()),
                             rootStr.c_str(), static_cast<int>(rootStr.size()), TRUE) != CSTR_EQUAL) {
        return false;
    }
    size_t relStart = rootStr.size();
    if (rootStr.back() != L'\\') {
        if (targetStr[relStart] != L'\\') return false;
        ++relStart;
    }
    if (relStart >= targetStr.size()) return false;
    const fs::path rel(targetStr.substr(relStart));
    if (!IsRelativeInsideRoot(rel)) return false;
    outRel = rel.wstring();
    std::replace(outRel.begin(), outRel.end(), L'\\', L'/');
    return true;
}

std::wstring ToPortablePath(const fs::path& fullPath) {
    if (fullPath.empty()) return {};
    // Anchor a relative input to the app root instead of the current working directory: a caller
    // may hand over "data/wallpapers/x.mp4" while the CWD is something else entirely, and the
    // canonical fallback below would then either escape the portable tree or miss it.
    // Normalizing first matters: lexically_relative() does not resolve "..", so
    // "<root>/data/../../x.mp4" would yield "data/../../x.mp4", pass the first-element test below
    // and be stored as a "portable" path that actually points outside the portable folder.
    const fs::path appRoot = GetAppRoot().lexically_normal();
    const fs::path absolute = (fullPath.is_absolute() ? fullPath : (appRoot / fullPath)).lexically_normal();
    // Fast case-insensitive prefix check avoids disk I/O and handles >= 248-char paths even when
    // LongPathsEnabled is off or drive/directory casing differs.
    std::wstring portable;
    if (TryStripCaseInsensitiveRootPrefix(absolute, appRoot, portable)) {
        return portable;
    }
    static const fs::path* kCanonicalRoot = new fs::path([]() {
        std::error_code rootEc;
        auto r = fs::weakly_canonical(fs::path(NativePath(GetAppRoot())), rootEc);
        return rootEc ? GetAppRoot().lexically_normal() : fs::path(StripExtendedPrefix(r.native())).lexically_normal();
    }());
    std::error_code ec;
    auto target = fs::weakly_canonical(fs::path(NativePath(absolute)), ec);
    if (ec) return absolute.wstring();
    const fs::path targetClean = fs::path(StripExtendedPrefix(target.native())).lexically_normal();
    if (TryStripCaseInsensitiveRootPrefix(targetClean, *kCanonicalRoot, portable)) {
        return portable;
    }
    return absolute.wstring();
}

fs::path ResolvePortablePath(const std::wstring& storedPath) {
    if (storedPath.empty()) return {};
    fs::path p(storedPath);
    return (p.is_absolute() ? p : (GetAppRoot() / p)).lexically_normal();
}

std::vector<fs::path> ListLocalWallpapers() {
    std::vector<std::pair<fs::path, fs::file_time_type>> items;
    const fs::path wallpapersDir = GetWallpapersDir();
    std::error_code ec;
    for (fs::directory_iterator it(fs::path(NativePath(wallpapersDir)), ec), end; !ec && it != end; it.increment(ec)) {
        const auto& entry = *it;
        auto ext = entry.path().extension().wstring();
        std::transform(ext.begin(), ext.end(), ext.begin(), ::towlower);
        if (!IsSupportedVideoExtension(ext)) continue;
        std::error_code fileEc;
        if (!entry.is_regular_file(fileEc) || fileEc) continue;
        const auto mtime = entry.last_write_time(fileEc);
        // Keep unextended paths for display and ToPortablePath() even when wallpapersDir was extended.
        items.emplace_back(wallpapersDir / entry.path().filename(), fileEc ? fs::file_time_type::min() : mtime);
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
    // Without a byte-order mark: an ASCII/UTF-8 INI holds no NUL byte at all, while a UTF-16 one
    // puts one into every code unit, so a high NUL ratio in the head of the file identifies it.
    // Sampling the head keeps a large file cheap.
    const size_t sample = std::min<size_t>(bytes.size(), 512);
    if (sample >= 4) {
        size_t zeros = 0;
        size_t zerosAtEven = 0;
        size_t zerosAtOdd = 0;
        for (size_t i = 0; i < sample; ++i) {
            if (byteAt(i) != 0x00) continue;
            ++zeros;
            if (i % 2 == 0) ++zerosAtEven;
            else ++zerosAtOdd;
        }
        if (zeros * 4 >= sample) {
            // The parity of the NUL byte is what separates the two UTF-16 orders: LE text keeps it
            // at odd offsets, BE text at even ones. Requiring an overwhelming 3:1 majority stops a
            // binary file with scattered NULs from being decoded as UTF-16 and then rejected as an
            // unrecognised configuration (which would also block saving for that session).
            if (zerosAtOdd * 4 >= zeros * 3) return IniEncoding::Utf16Le;
            if (zerosAtEven * 4 >= zeros * 3) return IniEncoding::Utf16Be;
        }
    }
    return IniEncoding::Utf8;
}

// Decodes UTF-16 code units with a source encoding this file can name, without relying on the
// host's endianness. Returns false when the text cannot be converted to valid UTF-8.
static bool DecodeUtf16Ini(std::string_view bytes, bool bigEndian, std::string& outUtf8) {
    if (bytes.size() % 2 != 0) return false;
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
    fs::copy_file(fs::path(NativePath(cfgPath)), fs::path(NativePath(badPath)), fs::copy_options::overwrite_existing, copyEc);
    std::wstring line = L"SettingsStore: ";
    line += reason;
    if (copyEc) {
        line += L" The file was left untouched (copying it to settings.ini.bad failed).";
    } else {
        line += L" The file was left untouched and copied to settings.ini.bad.";
    }
    AppendLog(line);
}

// This build always writes UTF-8, but a hand-edited file saved as "ANSI" holds the wallpaper path
// in the system code page. Rejecting it outright would drop the path, and the next save would then
// erase it from the file for good; decoding it with the code page Notepad used is the only
// reading that can still be right. Valid UTF-8 never reaches the fallback.
static std::wstring DecodeIniPathValue(std::string_view v) {
    if (auto wide = Utf8ToWide(v); !wide.empty()) return wide;
    if (v.empty() || v.size() > static_cast<size_t>(std::numeric_limits<int>::max())) return {};
    const int len = MultiByteToWideChar(CP_ACP, MB_ERR_INVALID_CHARS, v.data(), static_cast<int>(v.size()), nullptr, 0);
    if (len <= 0) return {};
    std::wstring wide(static_cast<size_t>(len), L'\0');
    if (!MultiByteToWideChar(CP_ACP, MB_ERR_INVALID_CHARS, v.data(), static_cast<int>(v.size()), wide.data(), len)) return {};
    return wide;
}

// Takes the file explicitly so the self-test can exercise parsing, decoding and the untrusted
// path on throw-away files without touching the live settings.ini. The public entry point below
// always passes GetConfigFile().
static bool LoadSettingsFromFile(const fs::path& cfgPath, AppSettings& s) {
    s = AppSettings{};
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

    // NUL counts as blank here: a file that holds nothing but NUL bytes (and whitespace) is what a
    // power loss can leave behind when the size reached the disk but the data did not. It carries
    // no setting at all, so loading defaults and letting the next save replace it loses nothing,
    // whereas treating it as untrusted would block every save on every later start.
    constexpr std::string_view kBlankBytes(" \t\r\n\0", 5);
    const bool hasPayload = rest.find_first_not_of(kBlankBytes) != std::string_view::npos;
    if (!hasPayload && rest.find('\0') != std::string_view::npos) {
        AppendLog(L"SettingsStore: settings.ini held only NUL bytes (an interrupted write); using defaults.");
    }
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
            else if (auto path = DecodeIniPathValue(v); !path.empty() && path.find(L'\0') == std::wstring::npos) {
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

bool LoadSettings(AppSettings& s) { return LoadSettingsFromFile(GetConfigFile(), s); }

// Copies the on-disk settings.ini once per process, right before the first overwrite: a ruined
// write can then be rolled back by one version. At most one flag test is added to later saves.
static void BackupConfigBeforeFirstSave(const fs::path& cfgPath) {
    static bool done = false;
    if (done) return;
    std::error_code existsEc;
    const fs::path nativeCfg(NativePath(cfgPath));
    if (!fs::exists(nativeCfg, existsEc) || existsEc) return;  // first run: nothing to keep yet
    done = true;
    fs::path bakPath = cfgPath;
    bakPath += L".bak";
    std::error_code copyEc;
    fs::copy_file(nativeCfg, fs::path(NativePath(bakPath)), fs::copy_options::overwrite_existing, copyEc);
    if (copyEc) {
        AppendLog(L"SettingsStore: could not back up settings.ini before saving it (settings.ini.bak).");
    }
}

static bool SaveSettingsToFile(const fs::path& cfgPath, const AppSettings& s) {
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

    std::string langUtf8 = WideToUtf8(s.language);
    if (langUtf8.empty() || langUtf8.find_first_of(std::string_view("\r\n\0", 3)) != std::string::npos) {
        langUtf8 = "zh-CN";
    }
    appendStr("language", langUtf8);
    appendBool("autoStart", s.autoStart);
    appendBool("mute", s.mute);
    appendInt("volume", std::clamp(s.volume, 0, 100));
    appendBool("pauseOnFullscreen", s.pauseOnFullscreen);
    appendBool("pauseOnMaximized", s.pauseOnMaximized);
    appendBool("pauseOnBattery", s.pauseOnBattery);
    std::string activeWallpaperUtf8;
    if (!s.activeWallpaper.empty()) {
        activeWallpaperUtf8 = WideToUtf8(s.activeWallpaper);
        if (activeWallpaperUtf8.empty() ||
            activeWallpaperUtf8.find_first_of(std::string_view("\r\n\0", 3)) != std::string::npos) {
            AppendLog(L"SettingsStore: activeWallpaper contains invalid characters; settings.ini was not written.");
            return false;
        }
    }
    appendStr("activeWallpaper", activeWallpaperUtf8);
    appendBool("taskbarEnabled", s.taskbarEnabled);
    appendInt("taskbarDesktopStyle", std::clamp(s.taskbarDesktopStyle, 0, 3));
    appendInt("taskbarMaximizedStyle", std::clamp(s.taskbarMaximizedStyle, 0, 3));
    appendInt("taskbarStartStyle", std::clamp(s.taskbarStartStyle, 0, 3));
    appendInt("taskbarIconStyle", std::clamp(s.taskbarIconStyle, 0, 2));
    appendBool("taskbarDynamicMaximized", s.taskbarDynamicMaximized);
    appendBool("taskbarDynamicStart", s.taskbarDynamicStart);
    appendBool("taskbarHideLine", s.taskbarHideLine);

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

bool SaveSettings(const AppSettings& s) { return SaveSettingsToFile(GetConfigFile(), s); }

void CleanInterruptedImports() {
    std::error_code ec;
    constexpr std::wstring_view prefix = L".leapaper-import-";
    constexpr std::wstring_view suffix = L".tmp";
    const auto isNumber = [](std::wstring_view part) {
        return !part.empty() && part.size() <= 10 &&
            std::all_of(part.begin(), part.end(), [](wchar_t c) { return c >= L'0' && c <= L'9'; });
    };
    for (fs::directory_iterator it(fs::path(NativePath(GetWallpapersDir())), ec), end; !ec && it != end; it.increment(ec)) {
        const auto name = it->path().filename().wstring();
        if (!name.starts_with(prefix) || !name.ends_with(suffix) || name.size() <= prefix.size() + suffix.size()) continue;
        const auto ids = std::wstring_view(name).substr(prefix.size(), name.size() - prefix.size() - suffix.size());
        const auto split = ids.find(L'-');
        if (split == std::wstring_view::npos || !isNumber(ids.substr(0, split)) || !isNumber(ids.substr(split + 1))) continue;
        const std::wstring nativePath = NativePath(it->path());
        const auto attr = GetFileAttributesW(nativePath.c_str());
        if (attr != INVALID_FILE_ATTRIBUTES && !(attr & (FILE_ATTRIBUTE_DIRECTORY | FILE_ATTRIBUTE_REPARSE_POINT))) {
            DeleteFileW(nativePath.c_str());
        }
    }

    // Only the application's actual atomic-write targets can have a staging file here.
    const auto isAtomicTempName = [&](std::wstring_view name) {
        if (name == L"settings.ini.tmp" || name == L"crop_cache.ini.tmp") return true;
        if (!name.ends_with(suffix)) return false;
        const auto stem = name.substr(0, name.size() - suffix.size());
        const auto tidDot = stem.rfind(L'.');
        if (tidDot == std::wstring_view::npos || tidDot == 0 || tidDot + 1 >= stem.size()) return false;
        const auto pidPart = stem.substr(0, tidDot);
        const auto pidDot = pidPart.rfind(L'.');
        if (pidDot == std::wstring_view::npos || pidDot == 0 || pidDot + 1 >= pidPart.size()) return false;
        const auto target = pidPart.substr(0, pidDot);
        return (target == L"settings.ini" || target == L"crop_cache.ini") &&
               isNumber(pidPart.substr(pidDot + 1)) && isNumber(stem.substr(tidDot + 1));
    };
    std::error_code cfgEc;
    for (fs::directory_iterator it(fs::path(NativePath(GetConfigFile().parent_path())), cfgEc), end; !cfgEc && it != end; it.increment(cfgEc)) {
        const auto name = it->path().filename().wstring();
        if (!isAtomicTempName(name)) continue;
        const std::wstring nativePath = NativePath(it->path());
        const auto attr = GetFileAttributesW(nativePath.c_str());
        if (attr != INVALID_FILE_ATTRIBUTES && !(attr & (FILE_ATTRIBUTE_DIRECTORY | FILE_ATTRIBUTE_REPARSE_POINT))) {
            DeleteFileW(nativePath.c_str());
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
    // Windows documents a 260-character maximum command line (including NUL) for Run/RunOnce.
    if (command.size() >= MAX_PATH) return false;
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

// WideToUtf8() rejects the whole string on an unpaired surrogate. NTFS names may contain one, and
// several log lines embed a file path, so a strict conversion would write an empty line exactly when
// the path is the interesting part. A diagnostic only needs to stay readable: without
// WC_ERR_INVALID_CHARS the conversion substitutes U+FFFD and is otherwise identical.
static std::string LogTextToUtf8(std::wstring_view w) {
    if (w.empty() || w.size() > static_cast<size_t>(std::numeric_limits<int>::max())) return {};
    const int len = WideCharToMultiByte(CP_UTF8, 0, w.data(), static_cast<int>(w.size()), nullptr, 0, nullptr, nullptr);
    if (len <= 0) return {};
    std::string lossy(static_cast<size_t>(len), '\0');
    if (!WideCharToMultiByte(CP_UTF8, 0, w.data(), static_cast<int>(w.size()), lossy.data(), len, nullptr, nullptr)) return {};
    return lossy;
}

void AppendLog(const std::wstring& msg) {
    SrwLockGuard lock(g_logMtx);
    auto logPath = GetLogsDir() / L"leapaper.log";
    const std::wstring nativeLog = NativePath(logPath);
    const fs::path nativeLogPath(nativeLog);
    // The real size is read once at startup and again only when the cached count passes the limit.
    if (!g_logState.bytesKnown) {
        std::error_code ecSize;
        const auto logSize = fs::file_size(nativeLogPath, ecSize);
        g_logState.bytes = ecSize ? 0 : logSize;
        g_logState.bytesKnown = true;
    }
    DWORD rotateError = 0;  // non-zero: rotation failed (reported once, see below)
    if (g_logState.bytes > kLogRotateBytes) {
        std::error_code ecSize;
        const auto logSize = fs::file_size(nativeLogPath, ecSize);
        if (ecSize) {
            g_logState.bytes = 0;  // rotated or removed elsewhere; start counting from scratch
        } else {
            g_logState.bytes = logSize;
            if (g_logState.bytes > kLogRotateBytes) {
                auto oldLog = GetLogsDir() / L"leapaper.log.old";
                const std::wstring nativeOldLog = NativePath(oldLog);
                if (!MoveFileExW(nativeLog.c_str(), nativeOldLog.c_str(), MOVEFILE_REPLACE_EXISTING) &&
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
        nativeLog.c_str(), FILE_APPEND_DATA,
        FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE,
        nullptr, OPEN_ALWAYS, FILE_ATTRIBUTE_NORMAL, nullptr);
    if (file == INVALID_HANDLE_VALUE && GetLastError() == ERROR_PATH_NOT_FOUND) {
        std::error_code dirEc;
        fs::create_directories(fs::path(NativePath(logPath.parent_path())), dirEc);
        file = CreateFileW(
            nativeLog.c_str(), FILE_APPEND_DATA,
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
    const std::string body = LogTextToUtf8(msg);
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

#if defined(LEAPAPER_SETTINGS_SELFTEST)
// The standalone CTest executable uses a scratch root, never the real portable data directory.

struct SettingsSelfTestReport {
    int failures = 0;

    void Check(bool ok, const char* what) {
        if (ok) return;
        ++failures;
        std::fprintf(stderr, "settings self-test: FAILED %s\n", what);
    }
};

static bool WriteRawTestFile(const fs::path& path, std::string_view bytes) {
    const std::wstring native = NativePath(path);
    HANDLE file = CreateFileW(native.c_str(), GENERIC_WRITE, 0, nullptr, CREATE_ALWAYS, FILE_ATTRIBUTE_NORMAL, nullptr);
    if (file == INVALID_HANDLE_VALUE) return false;
    DWORD written = 0;
    const bool ok = bytes.empty() ||
        (WriteFile(file, bytes.data(), static_cast<DWORD>(bytes.size()), &written, nullptr) &&
         written == static_cast<DWORD>(bytes.size()));
    CloseHandle(file);
    return ok;
}

// Produces the raw code units of a UTF-16 file; the fixtures below are BMP-only, so no surrogate
// handling is needed. `bigEndian` writes the high byte first.
static std::string Utf16CodeUnits(std::wstring_view text, bool bigEndian) {
    std::string out;
    out.reserve(text.size() * 2);
    for (const wchar_t ch : text) {
        const auto code = static_cast<std::uint16_t>(ch);
        const auto lo = static_cast<char>(code & 0xFFu);
        const auto hi = static_cast<char>((code >> 8) & 0xFFu);
        out.push_back(bigEndian ? hi : lo);
        out.push_back(bigEndian ? lo : hi);
    }
    return out;
}

static bool DialogFilterContains(const wchar_t* filter, std::wstring_view needle) {
    if (!filter) return false;
    for (const wchar_t* part = filter; *part;) {
        const std::wstring_view piece(part);
        if (piece.find(needle) != std::wstring_view::npos) return true;
        part += piece.size() + 1;
    }
    return false;
}

static bool SameSettings(const AppSettings& a, const AppSettings& b) {
    return a.language == b.language && a.autoStart == b.autoStart && a.mute == b.mute &&
           a.volume == b.volume && a.pauseOnFullscreen == b.pauseOnFullscreen &&
           a.pauseOnMaximized == b.pauseOnMaximized && a.pauseOnBattery == b.pauseOnBattery &&
           a.activeWallpaper == b.activeWallpaper && a.taskbarEnabled == b.taskbarEnabled &&
           a.taskbarDesktopStyle == b.taskbarDesktopStyle &&
           a.taskbarMaximizedStyle == b.taskbarMaximizedStyle &&
           a.taskbarStartStyle == b.taskbarStartStyle && a.taskbarIconStyle == b.taskbarIconStyle &&
           a.taskbarDynamicMaximized == b.taskbarDynamicMaximized &&
           a.taskbarDynamicStart == b.taskbarDynamicStart && a.taskbarHideLine == b.taskbarHideLine;
}

static int RunSettingsStoreSelfTest() {
    SettingsSelfTestReport report;
    const fs::path configDir = GetConfigFile().parent_path();
    const fs::path wallpaperDir = GetWallpapersDir();

    const fs::path backupPath = configDir / L"selftest-backup.ini";
    const fs::path parsePath = configDir / L"selftest-parse.ini";
    const fs::path nulPath = configDir / L"selftest-nul.ini";
    const fs::path roundPath = configDir / L"selftest-round.ini";
    const fs::path untrustedPath = configDir / L"selftest-untrusted.ini";
    const fs::path utf16Path = configDir / L"selftest-utf16le.ini";
    const fs::path utf16BePath = configDir / L"selftest-utf16be.ini";
    const fs::path atomicPath = configDir / L"selftest-atomic.txt";
    const fs::path atomicTemp = configDir / L"settings.ini.1234.5678.tmp";
    const fs::path keepTemp = configDir / L"selftest-keep.tmp";
    const fs::path legacySettingsTemp = configDir / L"settings.ini.tmp";
    const fs::path legacyCropTemp = configDir / L"crop_cache.ini.tmp";
    const fs::path cropTemp = configDir / L"crop_cache.ini.1234.5678.tmp";
    const fs::path unrelatedAtomicTemp = configDir / L"notes.1234.5678.tmp";
    const fs::path targetDir = configDir / L"selftest-target-dir";
    const fs::path tempDir = configDir / L"settings.ini.1.2.tmp";
    const fs::path importTemp = wallpaperDir / (L".leapaper-import-" + std::to_wstring(GetCurrentProcessId()) +
                                                L"-" + std::to_wstring(GetCurrentThreadId() + 1) + L".tmp");
    const fs::path keepImport = wallpaperDir / L".leapaper-import-not-a-pair.tmp";

    // A. The one-version .bak is taken from the file that is about to be replaced, exactly once per
    //    process - and this is deliberately the first save of the process.
    const std::string originalConfig = "language=zh-CN\nvolume=11\n";
    report.Check(WriteRawTestFile(backupPath, originalConfig), "write the backup fixture");
    AppSettings firstSave;  // defaults, except the volume that is about to change
    firstSave.volume = 55;
    report.Check(SaveSettingsToFile(backupPath, firstSave), "save a settings file");
    fs::path backupCopyPath = backupPath;
    backupCopyPath += L".bak";
    std::string backupCopy;
    report.Check(ReadSmallTextFile(backupCopyPath, backupCopy) && backupCopy == originalConfig,
                 "the first save keeps a .bak of the replaced file");
    firstSave.volume = 56;
    report.Check(SaveSettingsToFile(backupPath, firstSave), "save a second time");
    backupCopy.clear();
    report.Check(ReadSmallTextFile(backupCopyPath, backupCopy) && backupCopy == originalConfig,
                 "later saves do not rotate the .bak again");

    // B. WriteAtomicTextFile commits the payload and leaves no temporary behind; a failing rename
    //    (the destination is a directory) removes its temporary and leaves the destination alone.
    report.Check(WriteAtomicTextFile(atomicPath, "payload\n", false), "atomic write commits");
    std::string atomicBytes;
    report.Check(ReadSmallTextFile(atomicPath, atomicBytes) && atomicBytes == "payload\n",
                 "atomic write reads back");
    const auto hasTemporary = [&](std::wstring_view stem) {
        std::error_code dirEc;
        for (fs::directory_iterator it(configDir, dirEc), end; !dirEc && it != end; it.increment(dirEc)) {
            const std::wstring name = it->path().filename().wstring();
            if (name.starts_with(stem) && name.ends_with(L".tmp")) return true;
        }
        return false;
    };
    report.Check(!hasTemporary(L"selftest-atomic.txt."), "a successful atomic write leaves no temporary");
    std::error_code dirEc;
    fs::create_directories(targetDir, dirEc);
    report.Check(fs::is_directory(targetDir, dirEc), "create the atomic-failure target directory");
    report.Check(!WriteAtomicTextFile(targetDir, "payload\n", false), "an atomic write onto a directory fails");
    report.Check(!hasTemporary(L"selftest-target-dir."), "a failed atomic write removes its temporary");

    // C. Known keys are applied, numeric values are clamped, a value may contain '=', and unknown
    //    keys do not make the file untrusted as long as one known key was recognised.
    const std::string parseText =
        "language=en-US\n"
        "volume=999\n"
        "taskbarIconStyle=9\n"
        "pauseOnBattery=true\n"
        "mute=False\n"
        "activeWallpaper=data/wallpapers/a=b.mp4\n"
        "futureKey=ignored\n";
    report.Check(WriteRawTestFile(parsePath, parseText), "write the parsing fixture");
    AppSettings parsed;
    report.Check(LoadSettingsFromFile(parsePath, parsed), "a file with a known key is trusted");
    report.Check(parsed.language == L"en-US", "language is parsed");
    report.Check(parsed.volume == 100, "volume is clamped to 100");
    report.Check(parsed.taskbarIconStyle == 2, "taskbarIconStyle is clamped to 2");
    report.Check(parsed.pauseOnBattery, "a boolean true value is parsed");
    report.Check(!parsed.mute, "a boolean false value is recognised regardless of case");
    report.Check(parsed.activeWallpaper == L"data/wallpapers/a=b.mp4", "a value may contain an equals sign");

    // D. An embedded NUL cannot be part of a path; the value is rejected instead of being truncated.
    std::string nulText = "activeWallpaper=data/wallpapers/a";
    nulText.push_back('\0');
    nulText += "b.mp4\nvolume=12\n";
    report.Check(WriteRawTestFile(nulPath, nulText), "write the embedded-NUL fixture");
    AppSettings nulParsed;
    report.Check(LoadSettingsFromFile(nulPath, nulParsed), "a file with another known key stays trusted");
    report.Check(nulParsed.activeWallpaper.empty(), "an embedded NUL in activeWallpaper is rejected");
    report.Check(nulParsed.volume == 12, "other keys are still parsed");

    // E. A file with payload but not a single known key is not trusted: its bytes stay and a .bad
    //    copy is kept next to it.
    const std::string untrustedText = "junk with no known key\n";
    report.Check(WriteRawTestFile(untrustedPath, untrustedText), "write the untrusted fixture");
    AppSettings untrusted;
    report.Check(!LoadSettingsFromFile(untrustedPath, untrusted), "a file without a known key is not trusted");
    std::string untrustedBytes;
    report.Check(ReadSmallTextFile(untrustedPath, untrustedBytes) && untrustedBytes == untrustedText,
                 "an untrusted file is left untouched");
    fs::path untrustedBadPath = untrustedPath;
    untrustedBadPath += L".bad";
    std::string untrustedBadBytes;
    report.Check(ReadSmallTextFile(untrustedBadPath, untrustedBadBytes) && untrustedBadBytes == untrustedText,
                 "an untrusted file is copied to .bad");

    // F. UTF-16 files (PowerShell ">" and Notepad "Unicode") are decoded, and a later save is UTF-8.
    //    The BE fixture has no byte-order mark, so it also covers the NUL-parity heuristic.
    const std::wstring utf16Text = L"language=en-US\nvolume=77\n";
    std::string utf16Le = "\xFF\xFE";
    utf16Le += Utf16CodeUnits(utf16Text, false);
    report.Check(WriteRawTestFile(utf16Path, utf16Le), "write the UTF-16LE fixture");
    AppSettings utf16Loaded;
    report.Check(LoadSettingsFromFile(utf16Path, utf16Loaded) && utf16Loaded.language == L"en-US" &&
                 utf16Loaded.volume == 77, "a UTF-16LE settings file is decoded");
    report.Check(SaveSettingsToFile(utf16Path, utf16Loaded), "save after loading UTF-16");
    std::string utf8Bytes;
    report.Check(ReadSmallTextFile(utf16Path, utf8Bytes) && utf8Bytes.find('\0') == std::string::npos &&
                 utf8Bytes.starts_with("language=en-US"), "the rewritten settings file is UTF-8");
    const std::string utf16Be = Utf16CodeUnits(utf16Text, true);
    report.Check(WriteRawTestFile(utf16BePath, utf16Be), "write the BOM-less UTF-16BE fixture");
    AppSettings utf16BeLoaded;
    report.Check(LoadSettingsFromFile(utf16BePath, utf16BeLoaded) && utf16BeLoaded.volume == 77,
                 "a BOM-less UTF-16BE settings file is decoded");

    // G. Portable paths: a path under the app root is stored relative with forward slashes and
    //    resolves back; a relative input uses the app root, not the current directory; a file
    //    outside the app root stays absolute.
    const fs::path portableTarget = GetAppRoot() / L"data" / L"wallpapers" / L"selftest-video.mp4";
    const std::wstring portable = ToPortablePath(portableTarget);
    report.Check(portable == L"data/wallpapers/selftest-video.mp4",
                 "a path under the app root becomes a portable path");
    report.Check(ResolvePortablePath(portable).generic_wstring() == portableTarget.generic_wstring(),
                 "a portable path resolves back to the same file");
    report.Check(ToPortablePath(fs::path(L"data/wallpapers/relative.mp4")) == L"data/wallpapers/relative.mp4",
                 "a relative input is anchored to the app root");
    report.Check(ResolvePortablePath(std::wstring()).empty(), "an empty portable path resolves to empty");
    if (!GetAppRoot().parent_path().empty()) {
        const fs::path outside = GetAppRoot().parent_path() / L"leapaper-selftest-outside.mp4";
        report.Check(fs::path(ToPortablePath(outside)).is_absolute(),
                     "a file outside the app root stays absolute");
        const fs::path dotDotEscape = GetAppRoot() / L"data" / L".." / L".." / L"leapaper-selftest-outside.mp4";
        report.Check(fs::path(ToPortablePath(dotDotEscape)).is_absolute(),
                     "a path that leaves the app root through '..' is not stored as portable");
    }
    report.Check(ToPortablePath(GetAppRoot() / L"data" / L"x" / L".." / L"wallpapers" / L"dots.mp4") ==
                     L"data/wallpapers/dots.mp4",
                 "a '..' that stays inside the app root is normalized away");

    // H. CleanInterruptedImports removes only the exact temporary shapes this build and the older
    //    builds produced, and never a user file or a directory.
    report.Check(WriteRawTestFile(importTemp, "stale"), "write a stale import staging file");
    report.Check(WriteRawTestFile(keepImport, "keep"), "write an import-shaped name that is not <pid>-<tid>");
    report.Check(WriteRawTestFile(atomicTemp, "stale"), "write a stale atomic temporary");
    report.Check(WriteRawTestFile(keepTemp, "keep"), "write an unrelated .tmp file");
    report.Check(WriteRawTestFile(legacySettingsTemp, "stale"), "write the legacy settings.ini.tmp");
    report.Check(WriteRawTestFile(legacyCropTemp, "stale"), "write the legacy crop_cache.ini.tmp");
    report.Check(WriteRawTestFile(cropTemp, "stale"), "write a stale crop_cache.ini atomic temporary");
    report.Check(WriteRawTestFile(unrelatedAtomicTemp, "keep"), "write an unrelated atomic-shaped temporary");
    fs::create_directories(tempDir, dirEc);
    CleanInterruptedImports();
    report.Check(!fs::exists(importTemp), "a stale import staging file is removed");
    report.Check(fs::exists(keepImport), "an import-shaped name that is not <pid>-<tid> is kept");
    report.Check(!fs::exists(atomicTemp), "a stale atomic temporary is removed");
    report.Check(fs::exists(keepTemp), "an unrelated .tmp file is kept");
    report.Check(!fs::exists(legacySettingsTemp), "the legacy settings.ini.tmp is removed");
    report.Check(!fs::exists(legacyCropTemp), "the legacy crop_cache.ini.tmp is removed");
    report.Check(!fs::exists(cropTemp), "a stale crop_cache.ini atomic temporary is removed");
    report.Check(fs::exists(unrelatedAtomicTemp), "an unrelated atomic-shaped temporary is kept");
    report.Check(fs::exists(tempDir), "a directory with a temporary-shaped name is kept");

    // I. Every persisted field survives a save/load round trip; forgetting a field in either
    //    direction (a very easy mistake when AppSettings grows) makes this check fail.
    AppSettings expected;
    expected.language = L"en-US";
    expected.autoStart = true;
    expected.mute = false;
    expected.volume = 42;
    expected.pauseOnFullscreen = false;
    expected.pauseOnMaximized = false;
    expected.pauseOnBattery = false;
    expected.activeWallpaper = L"data/wallpapers/round-trip.mp4";
    expected.taskbarEnabled = false;
    expected.taskbarDesktopStyle = 0;
    expected.taskbarMaximizedStyle = 1;
    expected.taskbarStartStyle = 2;
    expected.taskbarIconStyle = 0;
    expected.taskbarDynamicMaximized = true;
    expected.taskbarDynamicStart = true;
    expected.taskbarHideLine = false;
    report.Check(SaveSettingsToFile(roundPath, expected), "save every field");
    AppSettings roundTripped;
    report.Check(LoadSettingsFromFile(roundPath, roundTripped) && SameSettings(roundTripped, expected),
                 "every field survives a save/load round trip");

    // J. The picker filter and the library scan share one container table.
    report.Check(IsSupportedVideoExtension(L".mp4"), "mp4 is a supported container");
    report.Check(IsSupportedVideoExtension(L".wmv"), "wmv is a supported container");
    report.Check(!IsSupportedVideoExtension(L".MP4"), "extension matching requires an already-lowered extension");
    report.Check(!IsSupportedVideoExtension(L"mp4"), "the leading dot is required");
    const wchar_t* filter = VideoFileDialogFilter();
    report.Check(DialogFilterContains(filter, L"*.mp4;*.mov;*.mkv;*.webm;*.wmv"),
                 "the file dialog filter lists every supported container");
    report.Check(DialogFilterContains(filter, L"All Files (*.*)"),
                 "the file dialog filter keeps the all-files entry");

    // K. AppendLog reaches the scratch log directory.
    AppendLog(L"SettingsStore self-test log line");
    const fs::path logPath = GetLogsDir() / L"leapaper.log";
    std::string logBytes;
    report.Check(ReadSmallTextFile(logPath, logBytes, 3) &&
                 logBytes.find("SettingsStore self-test log line") != std::string::npos,
                 "AppendLog writes to data/logs/leapaper.log");

    // L. A missing configuration is the normal first-run path: defaults are returned, no error, and
    //    no file is created, so the first real save is still allowed to create it.
    const fs::path missingPath = configDir / L"selftest-missing.ini";
    AppSettings missingSettings;
    report.Check(LoadSettingsFromFile(missingPath, missingSettings),
                 "a missing settings file loads defaults without error");
    report.Check(missingSettings.volume == AppSettings{}.volume &&
                 missingSettings.language == AppSettings{}.language,
                 "a missing settings file yields the compiled-in defaults");
    report.Check(!fs::exists(missingPath), "loading a missing configuration does not create the file");

    // M. A file holding only NUL bytes (what a power loss can leave) carries no setting: defaults
    //    are loaded and the file may be replaced, instead of blocking every later save.
    const fs::path zeroPath = configDir / L"selftest-zero.ini";
    report.Check(WriteRawTestFile(zeroPath, std::string(64, '\0')), "write the NUL-only fixture");
    AppSettings zeroLoaded;
    zeroLoaded.volume = -1;
    report.Check(LoadSettingsFromFile(zeroPath, zeroLoaded) && zeroLoaded.volume == AppSettings{}.volume,
                 "a NUL-only settings file loads defaults and stays writable");
    std::string zeroWithJunk(64, '\0');
    zeroWithJunk += "junk";
    report.Check(WriteRawTestFile(zeroPath, zeroWithJunk), "write the NUL-and-junk fixture");
    report.Check(!LoadSettingsFromFile(zeroPath, zeroLoaded), "NUL bytes plus unknown text stay untrusted");

    // N. A wallpaper path that is not valid UTF-8 (an "ANSI" save) is decoded with the system code
    //    page instead of being dropped. The expectation is computed with the same code page, so the
    //    check holds on any runner (on a UTF-8 code page the bytes stay invalid and the path empty).
    const std::string ansiValue = "data/wallpapers/\xC4\xE3.mp4";
    std::wstring ansiExpected;
    if (const int n = MultiByteToWideChar(CP_ACP, MB_ERR_INVALID_CHARS, ansiValue.data(),
                                          static_cast<int>(ansiValue.size()), nullptr, 0); n > 0) {
        ansiExpected.resize(static_cast<size_t>(n));
        MultiByteToWideChar(CP_ACP, MB_ERR_INVALID_CHARS, ansiValue.data(), static_cast<int>(ansiValue.size()),
                            ansiExpected.data(), n);
    }
    const fs::path ansiPath = configDir / L"selftest-ansi.ini";
    report.Check(WriteRawTestFile(ansiPath, "activeWallpaper=" + ansiValue + "\nvolume=13\n"), "write the ANSI fixture");
    AppSettings ansiLoaded;
    report.Check(LoadSettingsFromFile(ansiPath, ansiLoaded) && ansiLoaded.volume == 13 &&
                 ansiLoaded.activeWallpaper == ansiExpected,
                 "a non-UTF-8 wallpaper path is decoded with the system code page");

    // O. A log message with an unpaired surrogate (legal in an NTFS name) is still written.
    std::wstring loneSurrogate = L"SettingsStore self-test lone surrogate ";
    loneSurrogate.push_back(static_cast<wchar_t>(0xD800));
    loneSurrogate += L" tail";
    AppendLog(loneSurrogate);
    logBytes.clear();
    report.Check(ReadSmallTextFile(logPath, logBytes, 3) &&
                 logBytes.find("self-test lone surrogate \xEF\xBF\xBD tail") != std::string::npos,
                 "a log line with an unpaired surrogate keeps its text");

    // P. Truncated/odd-length UTF-16 files (including a 3-byte BOM+byte file) are rejected as
    //    untrusted instead of being truncated or treated as an empty default file.
    const fs::path oddUtf16Path = configDir / L"selftest-utf16-odd.ini";
    std::string truncatedBom = "\xFF\xFE\x41";
    report.Check(WriteRawTestFile(oddUtf16Path, truncatedBom), "write the 3-byte UTF-16 fixture");
    AppSettings oddLoaded;
    report.Check(!LoadSettingsFromFile(oddUtf16Path, oddLoaded),
                 "a 3-byte UTF-16 BOM file is rejected as untrusted");
    std::string oddUtf16 = "\xFF\xFE" + Utf16CodeUnits(L"volume=15\n", false);
    oddUtf16.push_back('x');
    report.Check(WriteRawTestFile(oddUtf16Path, oddUtf16), "write the odd-byte UTF-16 fixture");
    report.Check(!LoadSettingsFromFile(oddUtf16Path, oddLoaded),
                 "an odd-byte UTF-16 file is rejected as untrusted");

    // Q. Saving an activeWallpaper with an unpaired UTF-16 surrogate or newline fails cleanly
    //    instead of silently writing an empty or injected INI line.
    const fs::path badSurrogateSave = configDir / L"selftest-surrogate-save.ini";
    AppSettings badSaveSettings;
    badSaveSettings.activeWallpaper = L"data/wallpapers/bad";
    badSaveSettings.activeWallpaper.push_back(static_cast<wchar_t>(0xD800));
    badSaveSettings.activeWallpaper += L".mp4";
    report.Check(!SaveSettingsToFile(badSurrogateSave, badSaveSettings),
                 "saving an unpaired-surrogate activeWallpaper fails instead of erasing it");
    report.Check(!fs::exists(badSurrogateSave), "failed surrogate save does not write a file");
    badSaveSettings.activeWallpaper = L"data/wallpapers/a.mp4\nvolume=99";
    report.Check(!SaveSettingsToFile(badSurrogateSave, badSaveSettings),
                 "saving an activeWallpaper with newline fails cleanly");

    // R. NativePath extended-length prefixing (short, >=248 local, UNC, already-prefixed).
    report.Check(NativePath(fs::path(L"C:\\short\\a.mp4")) == L"C:\\short\\a.mp4",
                 "NativePath leaves short paths unprefixed");
    const std::wstring longLocal = L"C:\\" + std::wstring(260, L'a') + L"\\clip.mp4";
    report.Check(NativePath(fs::path(longLocal)) == L"\\\\?\\" + longLocal,
                 "NativePath prefixes long local paths with \\\\?\\");
    const std::wstring longUnc = L"\\\\server\\share\\" + std::wstring(260, L'b') + L"\\clip.mp4";
    report.Check(NativePath(fs::path(longUnc)) == L"\\\\?\\UNC\\" + longUnc.substr(2),
                 "NativePath prefixes long UNC paths with \\\\?\\UNC\\");
    report.Check(NativePath(fs::path(L"\\\\?\\" + longLocal)) == L"\\\\?\\" + longLocal,
                 "NativePath does not double-prefix already extended paths");

    // S. UTF-8 BOM + language=system + ReadSmallTextFile outMissing distinction.
    const fs::path bomPath = configDir / L"selftest-utf8-bom.ini";
    report.Check(WriteRawTestFile(bomPath, "\xEF\xBB\xBF" "language=system\nvolume=42\n"), "write UTF-8 BOM fixture");
    AppSettings bomLoaded;
    report.Check(LoadSettingsFromFile(bomPath, bomLoaded) && bomLoaded.language == L"system" && bomLoaded.volume == 42,
                 "UTF-8 BOM settings file loads with language=system");
    bool missingFlag = false;
    std::string dummyOut;
    report.Check(!ReadSmallTextFile(configDir / L"does-not-exist.ini", dummyOut, 0, &missingFlag) && missingFlag,
                 "ReadSmallTextFile reports outMissing=true for absent files");

    // T. ToPortablePath case-insensitive prefix & relative escape normalization.
    std::wstring upperRoot = GetAppRoot().wstring();
    for (wchar_t& ch : upperRoot) ch = static_cast<wchar_t>(::towupper(ch));
    report.Check(ToPortablePath(fs::path(upperRoot) / L"data" / L"wallpapers" / L"demo.mp4") == L"data/wallpapers/demo.mp4",
                 "ToPortablePath matches app root case-insensitively");
    const std::wstring escaped = ToPortablePath(fs::path(L"../outside-selftest.mp4"));
    report.Check(fs::path(escaped).is_absolute() && escaped.find(L"..") == std::wstring::npos,
                 "ToPortablePath returns a normalized absolute path for relative escapes");

    if (report.failures != 0) {
        std::fprintf(stderr, "settings self-test: %d check(s) failed\n", report.failures);
        return 1;
    }
    return 0;
}
#endif

} // namespace leapaper

#if defined(LEAPAPER_SETTINGS_SELFTEST)
int main() {
    std::error_code ec;
    const auto parent = fs::temp_directory_path(ec);
    if (ec) return 1;
    const auto prefix = L"Leapaper-test-" + std::to_wstring(GetCurrentProcessId()) + L"-";
    for (unsigned i = 0; i < 16; ++i) {
        const auto scratch = parent / (prefix + std::to_wstring(i));
        if (!fs::create_directory(scratch, ec)) {
            if (ec) return 1;
            continue;
        }
        int rc = 1;
        try {
            leapaper::g_selfTestRoot = scratch;
            rc = leapaper::RunSettingsStoreSelfTest();
        } catch (const std::exception& e) {
            std::fprintf(stderr, "settings self-test: %s\n", e.what());
        }
        fs::remove_all(scratch, ec);
        return ec ? 1 : rc;
    }
    return 1;
}
#endif
