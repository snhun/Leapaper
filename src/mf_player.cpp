#include "mf_player.h"
#include "seamless_loop_source.h"
#include "settings_store.h"
#include "srw_lock.h"
#include "codec_checker.h"
#include <dxgi1_3.h>
#include <mfreadwrite.h>
#include <algorithm>
#include <charconv>
#include <cmath>
#include <cstddef>
#include <cstdint>
#include <cwctype>
#include <filesystem>
#include <new>
#include <string_view>
#include <utility>

using Microsoft::WRL::ComPtr;

namespace leapaper {

static ComPtr<IDXGIAdapter1> FindAdapterForMonitor(HMONITOR targetMon) {
    ComPtr<IDXGIFactory1> factory;
    if (FAILED(CreateDXGIFactory1(IID_PPV_ARGS(&factory)))) return nullptr;

    for (UINT i = 0; ; ++i) {
        ComPtr<IDXGIAdapter1> adapter;
        if (FAILED(factory->EnumAdapters1(i, &adapter))) break;

        DXGI_ADAPTER_DESC1 adesc{};
        if (SUCCEEDED(adapter->GetDesc1(&adesc)) && (adesc.Flags & DXGI_ADAPTER_FLAG_SOFTWARE)) {
            continue;
        }

        for (UINT o = 0; ; ++o) {
            ComPtr<IDXGIOutput> output;
            if (FAILED(adapter->EnumOutputs(o, &output))) break;
            DXGI_OUTPUT_DESC odesc{};
            if (SUCCEEDED(output->GetDesc(&odesc)) && odesc.Monitor == targetMon) {
                return adapter;
            }
        }
    }
    return nullptr;
}

// Drop engine notifications that are still queued for the source we are about to replace, so a
// stale FIRSTFRAMEREADY/ENDED/ERROR from the outgoing video cannot be attributed to the new one
// (matters when the user switches wallpapers quickly). Bounded: only engine messages are touched
// and a runaway producer cannot stall the caller.
static void DiscardQueuedEngineMessages(HWND hwnd) {
    if (!hwnd) return;
    MSG pending{};
    // PeekMessage(PM_REMOVE) returns the OLDEST queued message first, so stopping after 64 would
    // keep exactly the newest - and most likely still relevant - leftovers of the outgoing source.
    // Drain the whole engine range instead, with a hard bound so a runaway producer cannot stall us.
    for (int i = 0; i < 512; ++i) {
        if (!PeekMessageW(&pending, hwnd, WM_MF_BIND_SURFACE, WM_MF_ERROR, PM_REMOVE)) break;
    }
}

// Diagnostics are opt-in; never log on the normal playback callback path.
static bool LoopTraceEnabled() {
    static const bool enabled = [] {
        wchar_t raw[2]{};
        return GetEnvironmentVariableW(L"LEAPAPER_TRACE_LOOP", raw, ARRAYSIZE(raw)) == 1 && raw[0] == L'1';
    }();
    return enabled;
}

static bool SeamlessLoopDisabledByEnv() {
    static const bool disabled = [] {
        wchar_t raw[2]{};
        return GetEnvironmentVariableW(L"LEAPAPER_DISABLE_SEAMLESS_LOOP", raw, ARRAYSIZE(raw)) == 1 && raw[0] == L'1';
    }();
    return disabled;
}

// DirectComposition has no rebuild path of its own here: if Commit()/SetContent() start failing
// (device loss, driver update) the desktop keeps whatever was last composed. The HRESULTs used to be
// dropped silently, which made that state indistinguishable from "nothing to draw". Report the first
// failure of each call site once so the log explains a stale wallpaper.
static void ReportDCompFailure(HRESULT hr, const wchar_t* op) {
    if (SUCCEEDED(hr)) return;
    // One latch per call site (op is a string literal per site). A single shared latch meant one
    // transient CreateSurfaceFromHandle failure silenced the later Commit failures that actually
    // explain a stale desktop.
    static SrwLock lock;
    static const wchar_t* reported[8]{};
    bool log = false;
    {
        SrwLockGuard guard(lock);
        for (const wchar_t*& slot : reported) {
            if (slot && wcscmp(slot, op) == 0) break;
            if (!slot) {
                slot = op;
                log = true;
                break;
            }
        }
    }
    if (log) {
        AppendLog(L"DirectComposition: " + std::wstring(op) + L" failed, hr=" +
                  std::to_wstring(static_cast<unsigned long>(hr)) + L"; composition may stay stale.");
    }
}

class DCompEngineNotify final : public IMFMediaEngineNotify {
    LONG _ref = 1;
    std::atomic<HWND> _notifyHwnd;
    std::atomic<uint32_t> _loadGen{ 0 };
public:
    explicit DCompEngineNotify(HWND hwnd) : _notifyHwnd(hwnd) {}

    void Detach() { _notifyHwnd.store(nullptr); }
    // Re-target notifications after the host window is swapped; keeps the engine (and its
    // callback registration) alive instead of rebuilding it just to change the HWND.
    void Attach(HWND hwnd) { _notifyHwnd.store(hwnd); }
    void SetGeneration(uint32_t gen) { _loadGen.store(gen, std::memory_order_release); }

    STDMETHODIMP QueryInterface(REFIID riid, void** ppv) override {
        if (!ppv) return E_POINTER;
        if (riid == __uuidof(IUnknown) || riid == __uuidof(IMFMediaEngineNotify)) {
            *ppv = static_cast<IMFMediaEngineNotify*>(this);
            AddRef();
            return S_OK;
        }
        *ppv = nullptr;
        return E_NOINTERFACE;
    }
    STDMETHODIMP_(ULONG) AddRef() override { return InterlockedIncrement(&_ref); }
    STDMETHODIMP_(ULONG) Release() override {
        ULONG r = InterlockedDecrement(&_ref);
        if (r == 0) delete this;
        return r;
    }
    STDMETHODIMP EventNotify(DWORD event, DWORD_PTR param1, DWORD) override {
        if (LoopTraceEnabled()) {
            switch (event) {
            case MF_MEDIA_ENGINE_EVENT_PLAYING:
            case MF_MEDIA_ENGINE_EVENT_WAITING:
            case MF_MEDIA_ENGINE_EVENT_SEEKING:
            case MF_MEDIA_ENGINE_EVENT_SEEKED:
            case MF_MEDIA_ENGINE_EVENT_FIRSTFRAMEREADY:
            case MF_MEDIA_ENGINE_EVENT_ENDED:
                AppendLog(L"Media Engine loop trace: event=" + std::to_wstring(event) +
                          L" tick=" + std::to_wstring(GetTickCount64()));
                break;
            default:
                break;
            }
        }
        HWND hwnd = _notifyHwnd.load();
        const LPARAM genParam = static_cast<LPARAM>(_loadGen.load(std::memory_order_acquire));
        switch (event) {
        case MF_MEDIA_ENGINE_EVENT_LOADEDMETADATA:
            if (hwnd && IsWindow(hwnd)) PostMessageW(hwnd, WM_MF_META_READY, 0, genParam);
            break;
        case MF_MEDIA_ENGINE_EVENT_FORMATCHANGE:
            if (param1 == 0 && hwnd && IsWindow(hwnd)) {
                PostMessageW(hwnd, WM_MF_BIND_SURFACE, 1, genParam);
            }
            break;
        case MF_MEDIA_ENGINE_EVENT_FIRSTFRAMEREADY:
            if (hwnd && IsWindow(hwnd)) PostMessageW(hwnd, WM_MF_BIND_SURFACE, 0, genParam);
            break;
        case MF_MEDIA_ENGINE_EVENT_TIMELINE_MARKER:
            if (hwnd && IsWindow(hwnd)) PostMessageW(hwnd, WM_MF_LOOP_MARKER, 0, genParam);
            break;
        case MF_MEDIA_ENGINE_EVENT_SEEKED:
            if (hwnd && IsWindow(hwnd)) PostMessageW(hwnd, WM_MF_SEEKED, 0, genParam);
            break;
        case MF_MEDIA_ENGINE_EVENT_ENDED:
            if (hwnd && IsWindow(hwnd)) PostMessageW(hwnd, WM_MF_ENDED, 0, genParam);
            break;
        case MF_MEDIA_ENGINE_EVENT_ERROR:
            if (hwnd && IsWindow(hwnd)) PostMessageW(hwnd, WM_MF_ERROR, param1, genParam);
            break;
        default:
            break;
        }
        return S_OK;
    }
};

struct SharedCropResult {
    SrwLock mtx;
    std::atomic<uint32_t> activeGen{ 0 };
    std::atomic<bool> workerRunning{ false };
    bool hasPendingJob = false;
    std::wstring pendingPath;
    HWND notifyHwnd = nullptr;
    uint32_t pendingGen = 0;
    uint32_t generation = 0;
    std::wstring probedPath;
    MFVideoNormalizedRect rect{ 0.0f, 0.0f, 1.0f, 1.0f };
};

namespace {

static SrwLock g_cropCacheMtx;
static bool g_cropCacheLoaded = false;
// Immortal allocation: BorderCropProbeThreadProc may be detached on bounded shutdown timeout, so
// the cache container must never be destroyed by CRT atexit() while a worker thread is unwinding.
static auto& CropCache() {
    static auto* cache = new std::vector<std::pair<std::string, MFVideoNormalizedRect>>();
    return *cache;
}
static constexpr std::string_view kCropCacheKeyVersion = "visible-v2|";

static bool ParseCropRectCsv(std::string_view csv, MFVideoNormalizedRect& outRect) {
    auto parseFloat = [](const char* p, const char* end, float& outVal) -> const char* {
        auto res = std::from_chars(p, end, outVal);
        return (res.ec == std::errc()) ? res.ptr : nullptr;
    };
    const char* cur = csv.data();
    const char* end = csv.data() + csv.size();
    float l = 0.0f, t = 0.0f, r = 1.0f, b = 1.0f;
    if ((cur = parseFloat(cur, end, l)) && cur < end && *cur == ',' &&
        (cur = parseFloat(cur + 1, end, t)) && cur < end && *cur == ',' &&
        (cur = parseFloat(cur + 1, end, r)) && cur < end && *cur == ',' &&
        (cur = parseFloat(cur + 1, end, b)) &&
        l >= 0.0f && t >= 0.0f && r <= 1.0f && b <= 1.0f && (r - l) > 0.2f && (b - t) > 0.2f) {
        outRect = MFVideoNormalizedRect{ l, t, r, b };
        return true;
    }
    return false;
}

static size_t FormatCropRectCsv(const MFVideoNormalizedRect& r, char* dst, size_t cap) {
    auto formatFloat = [](char* p, char* end, float v) -> char* {
        auto res = std::to_chars(p, end, v, std::chars_format::fixed, 5);
        return (res.ec == std::errc()) ? res.ptr : nullptr;
    };
    char* cur = dst;
    char* end = dst + cap;
    if ((cur = formatFloat(cur, end, r.left)) && cur < end && (*cur++ = ',') &&
        (cur = formatFloat(cur, end, r.top)) && cur < end && (*cur++ = ',') &&
        (cur = formatFloat(cur, end, r.right)) && cur < end && (*cur++ = ',') &&
        (cur = formatFloat(cur, end, r.bottom))) {
        return static_cast<size_t>(cur - dst);
    }
    return 0;
}

static auto FindCropCacheEntryLocked(std::string_view key) {
    auto& cache = CropCache();
    for (auto it = cache.begin(); it != cache.end(); ++it) {
        if (it->first == key) return it;
    }
    return cache.end();
}

static std::string BuildCropCacheKey(const std::wstring& path) {
    namespace fs = std::filesystem;
    std::error_code ecSz, ecTime;
    fs::path p(path);
    const fs::path nativeP(NativePath(p));
    auto sz = fs::file_size(nativeP, ecSz);
    if (ecSz) return {};
    auto mtime = fs::last_write_time(nativeP, ecTime);
    const long long mtimeTicks = ecTime ? 0LL : static_cast<long long>(mtime.time_since_epoch().count());
    std::string utf8 = WideToUtf8(p.filename().wstring());
    if (utf8.empty()) return {};
    // FNV-1a over the normalized, case-folded full path so cold-start portable paths and
    // library paths share one cache entry while identical filenames in different folders stay distinct.
    const std::wstring normPath = p.lexically_normal().wstring();
    uint64_t pathHash = 14695981039346656037ull;
    for (wchar_t ch : normPath) {
        if (ch == L'/') ch = L'\\';
        ch = static_cast<wchar_t>(::towlower(ch));
        pathHash ^= static_cast<uint64_t>(static_cast<uint32_t>(ch));
        pathHash *= 1099511628211ull;
    }
    return std::string(kCropCacheKeyVersion) + utf8 + "|" + std::to_string(sz) + "|" +
           std::to_string(mtimeTicks) + "|" + std::to_string(pathHash);
}

static void EnsureCropCacheLoadedLocked() {
    if (g_cropCacheLoaded) return;
    g_cropCacheLoaded = true;
    auto cacheFile = GetDataRoot() / L"config" / L"crop_cache.ini";
    std::string content;
    if (!ReadSmallTextFile(cacheFile, content)) return;

    std::string_view rest(content);
    while (!rest.empty()) {
        const size_t nl = rest.find('\n');
        std::string_view line = (nl == std::string_view::npos) ? rest : rest.substr(0, nl);
        if (nl == std::string_view::npos) rest = {};
        else rest.remove_prefix(nl + 1);

        if (!line.empty() && line.back() == '\r') line.remove_suffix(1);
        const size_t eq = line.rfind('=');
        if (eq == std::string_view::npos) continue;
        const std::string_view key = line.substr(0, eq);
        if (!key.starts_with(kCropCacheKeyVersion)) continue; // older probes could count decoder padding
        MFVideoNormalizedRect rect{};
        if (ParseCropRectCsv(line.substr(eq + 1), rect)) {
            auto& cache = CropCache();
            if (auto it = FindCropCacheEntryLocked(key); it != cache.end()) {
                it->second = rect;
            } else if (cache.size() < 256) {
                cache.emplace_back(std::string(key), rect);
            }
        }
    }
}

static bool LookupCropCache(const std::wstring& path, MFVideoNormalizedRect& outRect) {
    std::string key = BuildCropCacheKey(path);
    if (key.empty()) return false;
    SrwLockGuard lock(g_cropCacheMtx);
    EnsureCropCacheLoadedLocked();
    auto& cache = CropCache();
    auto it = FindCropCacheEntryLocked(key);
    if (it == cache.end()) return false;
    outRect = it->second;
    return true;
}

static void StoreCropCache(const std::wstring& path, const MFVideoNormalizedRect& rect) {
    std::string key = BuildCropCacheKey(path);
    if (key.empty()) return;
    SrwLockGuard lock(g_cropCacheMtx);
    EnsureCropCacheLoadedLocked();
    auto& cache = CropCache();
    if (auto it = FindCropCacheEntryLocked(key); it != cache.end()) {
        if (std::fabs(it->second.left - rect.left) < 1e-5f &&
            std::fabs(it->second.top - rect.top) < 1e-5f &&
            std::fabs(it->second.right - rect.right) < 1e-5f &&
            std::fabs(it->second.bottom - rect.bottom) < 1e-5f) {
            return;
        }
        it->second = rect;
    } else {
        if (cache.size() >= 256) {
            cache.erase(cache.begin());
        }
        cache.emplace_back(std::move(key), rect);
    }

    std::string out;
    out.reserve(cache.size() * 72);
    char buf[96];
    for (const auto& [k, r] : cache) {
        if (const size_t n = FormatCropRectCsv(r, buf, sizeof(buf)); n > 0) {
            out.append(k);
            out.push_back('=');
            out.append(buf, n);
            out.push_back('\n');
        }
    }
    WriteAtomicTextFile(GetDataRoot() / L"config" / L"crop_cache.ini", out, false);
}

// Classify a BGRA32 or NV12 luma pixel as solid black or solid white letterbox/pillarbox bar
static inline bool IsBlackBarPixel(const BYTE* px) {
    return px[0] <= 18 && px[1] <= 18 && px[2] <= 18;
}

static inline bool IsWhiteBarPixel(const BYTE* px) {
    return px[0] >= 238 && px[1] >= 238 && px[2] >= 238;
}

static inline bool IsBlackBarLuma(BYTE yVal) {
    return yVal <= 24;
}

static inline bool IsWhiteBarLuma(BYTE yVal) {
    return yVal >= 232;
}

static bool IsRowBar(const BYTE* row, UINT32 w, bool checkWhite, bool isLuma) {
    const UINT32 step = std::max<UINT32>(1u, w / 160u);
    UINT32 total = 0, barCount = 0;
    for (UINT32 x = 0; x < w; x += step) {
        ++total;
        if (isLuma) {
            const BYTE yVal = row[x];
            if (checkWhite ? IsWhiteBarLuma(yVal) : IsBlackBarLuma(yVal)) ++barCount;
        } else {
            const BYTE* px = row + static_cast<size_t>(x) * 4u;
            if (checkWhite ? IsWhiteBarPixel(px) : IsBlackBarPixel(px)) ++barCount;
        }
    }
    return total > 0 && (barCount * 100u >= total * 98u);
}

static bool IsColBar(const BYTE* base, ptrdiff_t pitch, UINT32 h, UINT32 x, bool checkWhite, bool isLuma) {
    const UINT32 step = std::max<UINT32>(1u, h / 120u);
    UINT32 total = 0, barCount = 0;
    // Signed ptrdiff_t prevents unsigned wraparound UB on bottom-up frames (pitch < 0) (BUG-09)
    const ptrdiff_t xOff = static_cast<ptrdiff_t>(x) * (isLuma ? 1 : 4);
    for (UINT32 y = 0; y < h; y += step) {
        const BYTE* px = base + static_cast<ptrdiff_t>(y) * pitch + xOff;
        ++total;
        if (isLuma) {
            if (checkWhite ? IsWhiteBarLuma(*px) : IsBlackBarLuma(*px)) ++barCount;
        } else {
            if (checkWhite ? IsWhiteBarPixel(px) : IsBlackBarPixel(px)) ++barCount;
        }
    }
    return total > 0 && (barCount * 100u >= total * 98u);
}

static void MeasureFrameBars(const BYTE* base, ptrdiff_t pitch, UINT32 w, UINT32 h, bool isLuma,
                             UINT32& outL, UINT32& outT, UINT32& outR, UINT32& outB) {
    const UINT32 maxX = (w * 28u) / 100u;
    const UINT32 maxY = (h * 28u) / 100u;

    auto scanEdge = [&](bool white) {
        UINT32 t = 0, b = 0, l = 0, r = 0;
        while (t < maxY && IsRowBar(base + static_cast<ptrdiff_t>(t) * pitch, w, white, isLuma)) ++t;
        while (b < maxY && IsRowBar(base + static_cast<ptrdiff_t>(h - 1u - b) * pitch, w, white, isLuma)) ++b;
        while (l < maxX && IsColBar(base, pitch, h, l, white, isLuma)) ++l;
        while (r < maxX && IsColBar(base, pitch, h, w - 1u - r, white, isLuma)) ++r;
        outL = std::max(outL, l);
        outT = std::max(outT, t);
        outR = std::max(outR, r);
        outB = std::max(outB, b);
    };

    outL = outT = outR = outB = 0;
    scanEdge(false); // black bars
    scanEdge(true);  // white bars
}

struct CropProbeWorkerArg {
    std::shared_ptr<SharedCropResult> state;
};

// Hold the probe back briefly so the freshly loaded video keeps CPU/GPU/disk to itself while its
// first frame decodes. Sliced so a superseding load cancels the wait (and the wasted file open)
// within ~50 ms instead of after the whole window.
static bool WaitProbeStartWindow(const std::atomic<uint32_t>& activeGen, uint32_t jobGen) {
    constexpr int kSlices = 4;
    constexpr DWORD kSliceMs = 50;
    for (int i = 0; i < kSlices; ++i) {
        if (activeGen.load() != jobGen) return false;
        Sleep(kSliceMs);
    }
    return activeGen.load() == jobGen;
}

struct ProbeAperture {
    UINT32 x = 0;
    UINT32 y = 0;
    UINT32 width;
    UINT32 height;
};

static ProbeAperture GetProbeAperture(IMFMediaType* type, UINT32 width, UINT32 height) {
    // Decoders can return e.g. a coded 320x192 surface for a 320x180 picture. Frames outside the
    // display aperture are padding, not letterbox bars, and the player already excludes them.
    const GUID* const attributes[] = { &MF_MT_MINIMUM_DISPLAY_APERTURE, &MF_MT_GEOMETRIC_APERTURE };
    for (const GUID* attr : attributes) {
        MFVideoArea area{};
        UINT32 blobSize = 0;
        if (FAILED(type->GetBlob(*attr, reinterpret_cast<UINT8*>(&area), sizeof(area), &blobSize)) ||
            blobSize != sizeof(area) || area.OffsetX.value < 0 || area.OffsetY.value < 0 ||
            area.Area.cx < 64 || area.Area.cy < 64) continue;
        const auto x = static_cast<UINT32>(area.OffsetX.value);
        const auto y = static_cast<UINT32>(area.OffsetY.value);
        const auto w = static_cast<UINT32>(area.Area.cx);
        const auto h = static_cast<UINT32>(area.Area.cy);
        if (x <= width && y <= height && w <= width - x && h <= height - y &&
            (!area.OffsetX.fract || w < width - x) && (!area.OffsetY.fract || h < height - y)) {
            return {x, y, w, h};
        }
    }
    return {0, 0, width, height};
}

static bool ProbeVideoBordersInProcess(
    const std::wstring& jobPath,
    MFVideoNormalizedRect& outRect) {
    outRect = MFVideoNormalizedRect{ 0.0f, 0.0f, 1.0f, 1.0f };

    ComPtr<IMFAttributes> attrs;
    if (SUCCEEDED(MFCreateAttributes(&attrs, 1)) && attrs) {
        attrs->SetUINT32(MF_SOURCE_READER_ENABLE_VIDEO_PROCESSING, TRUE);
    }

    ComPtr<IMFSourceReader> reader;
    if (SUCCEEDED(MFCreateSourceReaderFromURL(jobPath.c_str(), attrs.Get(), &reader)) && reader) {
        reader->SetStreamSelection(MF_SOURCE_READER_ALL_STREAMS, FALSE);
        reader->SetStreamSelection(MF_SOURCE_READER_FIRST_VIDEO_STREAM, TRUE);

        ComPtr<IMFMediaType> outType;
        bool formatReady = false;
        if (SUCCEEDED(MFCreateMediaType(&outType)) && outType) {
            outType->SetGUID(MF_MT_MAJOR_TYPE, MFMediaType_Video);
            // Prefer NV12 luma plane (37.5% of RGB32 memory, no software YUV->RGB conversion)
            outType->SetGUID(MF_MT_SUBTYPE, MFVideoFormat_NV12);
            formatReady = SUCCEEDED(reader->SetCurrentMediaType(MF_SOURCE_READER_FIRST_VIDEO_STREAM, nullptr, outType.Get()));
            if (!formatReady) {
                outType->SetGUID(MF_MT_SUBTYPE, MFVideoFormat_RGB32);
                formatReady = SUCCEEDED(reader->SetCurrentMediaType(MF_SOURCE_READER_FIRST_VIDEO_STREAM, nullptr, outType.Get()));
            }
        }
        if (!formatReady) {
            reader.Reset();
        }
    }
    if (!reader) return false;

    LONGLONG dur100ns = 0;
    PROPVARIANT durVar{};
    PropVariantInit(&durVar);
    if (SUCCEEDED(reader->GetPresentationAttribute(MF_SOURCE_READER_MEDIASOURCE, MF_PD_DURATION, &durVar))) {
        if (durVar.vt == VT_UI8) dur100ns = static_cast<LONGLONG>(durVar.uhVal.QuadPart);
        else if (durVar.vt == VT_I8) dur100ns = durVar.hVal.QuadPart;
        PropVariantClear(&durVar);
    }

    const double fracs[3] = { 0.15, 0.45, 0.75 };
    const int numSamples = (dur100ns > 10000000LL) ? 3 : 1;

    UINT32 minL = UINT32_MAX, minT = UINT32_MAX, minR = UINT32_MAX, minB = UINT32_MAX;
    UINT32 sampledW = 0, sampledH = 0;
    int validFrames = 0;

    for (int sIdx = 0; sIdx < numSamples; ++sIdx) {
        if (numSamples > 1) {
            PROPVARIANT pos{};
            PropVariantInit(&pos);
            pos.vt = VT_I8;
            pos.hVal.QuadPart = static_cast<LONGLONG>(dur100ns * fracs[sIdx]);
            reader->SetCurrentPosition(GUID_NULL, pos);
            PropVariantClear(&pos);
        }

        ComPtr<IMFSample> sample;
        for (int tries = 0; tries < 8; ++tries) {
            DWORD flags = 0;
            ComPtr<IMFSample> cur;
            HRESULT hr = reader->ReadSample(MF_SOURCE_READER_FIRST_VIDEO_STREAM, 0, nullptr, &flags, nullptr, &cur);
            if (FAILED(hr) || (flags & MF_SOURCE_READERF_ENDOFSTREAM)) break;
            if (cur) {
                sample = cur;
                break;
            }
        }
        if (!sample) continue;

        ComPtr<IMFMediaType> curType;
        GUID subtype{};
        UINT32 w = 0, h = 0;
        if (FAILED(reader->GetCurrentMediaType(MF_SOURCE_READER_FIRST_VIDEO_STREAM, &curType)) || !curType ||
            FAILED(curType->GetGUID(MF_MT_SUBTYPE, &subtype)) ||
            (subtype != MFVideoFormat_NV12 && subtype != MFVideoFormat_RGB32 && subtype != MFVideoFormat_ARGB32) ||
            FAILED(MFGetAttributeSize(curType.Get(), MF_MT_FRAME_SIZE, &w, &h)) || w < 64 || h < 64) {
            continue;
        }
        const bool isLuma = (subtype == MFVideoFormat_NV12);
        const ProbeAperture aperture = GetProbeAperture(curType.Get(), w, h);

        ComPtr<IMFMediaBuffer> buf;
        if (FAILED(sample->ConvertToContiguousBuffer(&buf)) || !buf) continue;

        UINT32 fL = 0, fT = 0, fR = 0, fB = 0;
        bool measured = false;
        const ptrdiff_t pixelBytes = isLuma ? 1 : 4;
        const size_t minRowBytes = static_cast<size_t>(w) * pixelBytes;
        const auto measure = [&](const BYTE* topRow, ptrdiff_t pitch) {
            const BYTE* visible = topRow + static_cast<ptrdiff_t>(aperture.y) * pitch +
                                  static_cast<ptrdiff_t>(aperture.x) * pixelBytes;
            MeasureFrameBars(visible, pitch, aperture.width, aperture.height, isLuma, fL, fT, fR, fB);
        };

        ComPtr<IMF2DBuffer> buf2d;
        if (SUCCEEDED(buf.As(&buf2d)) && buf2d) {
            BYTE* scan0 = nullptr;
            LONG pitch = 0;
            if (SUCCEEDED(buf2d->Lock2D(&scan0, &pitch))) {
                const size_t absPitch = static_cast<size_t>(pitch < 0 ? -static_cast<int64_t>(pitch) : static_cast<int64_t>(pitch));
                if (scan0 && absPitch >= minRowBytes) {
                    // Lock2D already returns the logical top row even with a negative pitch.
                    // Only the raw linear Lock() fallback needs to move from the first stored row.
                    measure(scan0, pitch);
                    measured = true;
                }
                buf2d->Unlock2D();
            }
        }
        if (!measured) {
            BYTE* data = nullptr;
            DWORD maxLen = 0, curLen = 0;
            if (SUCCEEDED(buf->Lock(&data, &maxLen, &curLen))) {
                UINT32 attrStride = 0;
                LONG stride = 0;
                if (SUCCEEDED(curType->GetUINT32(MF_MT_DEFAULT_STRIDE, &attrStride)) && attrStride != 0) {
                    stride = static_cast<LONG>(attrStride);
                } else if (FAILED(MFGetStrideForBitmapInfoHeader(subtype.Data1, w, &stride)) || stride == 0) {
                    stride = static_cast<LONG>(minRowBytes);
                }
                const size_t absStride = static_cast<size_t>(stride < 0 ? -static_cast<int64_t>(stride) : static_cast<int64_t>(stride));
                if (data && absStride >= minRowBytes &&
                    static_cast<size_t>(curLen) >= absStride * static_cast<size_t>(h)) {
                    const BYTE* topRow = (stride > 0)
                        ? data
                        : (data + static_cast<ptrdiff_t>(h - 1u) * (-static_cast<ptrdiff_t>(stride)));
                    measure(topRow, stride);
                    measured = true;
                }
                buf->Unlock();
            }
        }

        if (measured) {
            if (validFrames > 0 && (aperture.width != sampledW || aperture.height != sampledH)) {
                continue; // Skip mismatched resolution frame in variable-res streams
            }
            sampledW = aperture.width;
            sampledH = aperture.height;
            minL = std::min(minL, fL);
            minT = std::min(minT, fT);
            minR = std::min(minR, fR);
            minB = std::min(minB, fB);
            ++validFrames;
            // Early exit: if frame already has zero borders on all 4 sides, intersection is guaranteed zero
            if (minL == 0 && minT == 0 && minR == 0 && minB == 0) break;
        }
    }

    if (validFrames == 0 || sampledW < 64 || sampledH < 64) return false;

    // Ignore tiny <4px noise; add +2px safety shave to remove compressed gray edge seam
    const UINT32 cropL = (minL >= 4u) ? (minL + 2u) : 0u;
    const UINT32 cropR = (minR >= 4u) ? (minR + 2u) : 0u;
    const UINT32 cropT = (minT >= 4u) ? (minT + 2u) : 0u;
    const UINT32 cropB = (minB >= 4u) ? (minB + 2u) : 0u;

    if ((cropL > 0 || cropR > 0 || cropT > 0 || cropB > 0) &&
        (cropL + cropR) * 2u < sampledW && (cropT + cropB) * 2u < sampledH) {
        outRect.left   = static_cast<float>(cropL) / static_cast<float>(sampledW);
        outRect.top    = static_cast<float>(cropT) / static_cast<float>(sampledH);
        outRect.right  = 1.0f - static_cast<float>(cropR) / static_cast<float>(sampledW);
        outRect.bottom = 1.0f - static_cast<float>(cropB) / static_cast<float>(sampledH);
    }
    return true;
}

// Run the one-time SourceReader border probe inside a short-lived helper child process so the main
// process never loads mfreadwrite.dll or retains 12-33 MB software decode buffers in its heap.
static bool ProbeVideoBordersViaHelper(
    const std::wstring& jobPath,
    const std::atomic<uint32_t>& activeGen,
    uint32_t jobGen,
    MFVideoNormalizedRect& outRect) {
    std::wstring args;
    args.reserve(jobPath.size() + 18);
    args += L"--probe-crop \"";
    args += jobPath;
    args += L"\"";

    // The caller already checked the generation, but Shutdown() can slip in between that check and
    // the spawn; re-validate right before creating the child so exit never leaves an orphan probe.
    if (activeGen.load() != jobGen) return false;
    // Never spawn the helper when the runtime it needs is absent: the child would die on the
    // delay-load of mfreadwrite.dll/mfplat.dll before it could report anything, and the parent would
    // only see "probe failed" without knowing why.
    if (!ProbeVideoRuntime().CanProbe()) return false;

    HelperProcessPipe child{};
    if (!SpawnSelfWithStdoutPipe(args, CREATE_NO_WINDOW | BELOW_NORMAL_PRIORITY_CLASS, 1024, child)) {
        return false;
    }
    HANDLE job = AttachProcessToKillOnCloseJob(child.hProcess);

    bool exited = false;
    bool terminated = false;
    constexpr int kMaxWaitSlices = 300; // 15s cap
    for (int i = 0; i < kMaxWaitSlices; ++i) {
        if (activeGen.load() != jobGen) {
            TerminateProcess(child.hProcess, 1);
            WaitForSingleObject(child.hProcess, 200);
            terminated = true;
            break;
        }
        if (WaitForSingleObject(child.hProcess, 50) == WAIT_OBJECT_0) {
            exited = true;
            break;
        }
    }
    if (!exited && !terminated) {
        TerminateProcess(child.hProcess, 1);
        WaitForSingleObject(child.hProcess, 200);
    }

    DWORD exitCode = 1;
    if (exited) GetExitCodeProcess(child.hProcess, &exitCode);
    CloseHandle(child.hThread);
    CloseHandle(child.hProcess);
    if (job) CloseHandle(job);

    char buf[128]{};
    DWORD totalRead = 0;
    if (exited && exitCode == 0) {
        DWORD available = 0;
        if (PeekNamedPipe(child.hStdoutRead, nullptr, 0, nullptr, &available, nullptr) &&
            available > 0 && available < sizeof(buf)) {
            if (!ReadFile(child.hStdoutRead, buf, available, &totalRead, nullptr) || totalRead != available) {
                totalRead = 0;
            }
        }
    }
    CloseHandle(child.hStdoutRead);

    if (!exited || exitCode != 0 || totalRead == 0) return false;
    std::string_view sv(buf, totalRead);
    while (!sv.empty() && (sv.back() == '\r' || sv.back() == '\n' || sv.back() == ' ')) sv.remove_suffix(1);
    return ParseCropRectCsv(sv, outRect);
}

static DWORD WINAPI BorderCropProbeThreadProc(LPVOID param) {
    std::unique_ptr<CropProbeWorkerArg> arg(reinterpret_cast<CropProbeWorkerArg*>(param));
    if (!arg || !arg->state) return 0;
    auto& state = arg->state;

    while (true) {
        std::wstring jobPath;
        uint32_t jobGen = 0;
        {
            SrwLockGuard lock(state->mtx);
            if (!state->hasPendingJob) {
                state->workerRunning.store(false, std::memory_order_release);
                break;
            }
            jobPath = std::move(state->pendingPath);
            jobGen = state->pendingGen;
            state->hasPendingJob = false;
        }

        if (jobPath.empty() || state->activeGen.load() != jobGen) continue;
        if (!WaitProbeStartWindow(state->activeGen, jobGen)) continue;

        MFVideoNormalizedRect nr{ 0.0f, 0.0f, 1.0f, 1.0f };
        if (!ProbeVideoBordersViaHelper(jobPath, state->activeGen, jobGen, nr)) {
            if (state->activeGen.load() != jobGen) continue;
            // No conclusion: helper unavailable, spawn/permission failure, 15 s cap, unsupported
            // profile. Nothing is persisted for that case - a transient failure must never pin
            // "no crop" onto the file (and the runtime/permission ones are not about the file at
            // all). The generation already stops this session from probing the same source twice, so
            // the worst case is one probe per launch, and only after a first frame exists.
            AppendLog(L"Border crop probe could not measure " + jobPath + L"; no crop applied for this load.");
            continue;
        }
        if (state->activeGen.load() != jobGen) continue;
        StoreCropCache(jobPath, nr);
        {
            SrwLockGuard lock(state->mtx);
            if (state->activeGen.load() != jobGen) continue;
            state->generation = jobGen;
            state->probedPath = jobPath;
            state->rect = nr;
            const HWND notify = state->notifyHwnd;
            if (notify && IsWindow(notify)) {
                PostMessageW(notify, WM_MF_CROP_READY, static_cast<WPARAM>(jobGen), 0);
            }
        }
    }
    return 0;
}

} // namespace

int RunBorderCropProbeSubprocess(const std::wstring& path) {
    SetErrorMode(SEM_FAILCRITICALERRORS | SEM_NOGPFAULTERRORBOX);
    std::error_code ec;
    const std::wstring nativePath = path.empty() ? std::wstring() : NativePath(std::filesystem::path(path));
    if (nativePath.empty() || !std::filesystem::is_regular_file(std::filesystem::path(nativePath), ec)) return 1;
    // This short-lived child is the only place the process ever loads mfreadwrite.dll. On a system
    // without the Media Feature Pack the import would raise a delay-load SEH exception inside the
    // child instead of a clean failure, so prove the runtime exists before the first MF call.
    // Exit code 2 means "runtime missing"; the parent only logs it and leaves the frame uncropped.
    if (!ProbeVideoRuntime().CanProbe()) return 2;
    const HRESULT coHr = CoInitializeEx(nullptr, COINIT_MULTITHREADED);
    if (FAILED(coHr)) return 1;
    const HRESULT mfHr = MFStartup(MF_VERSION);
    int rc = 1;
    if (SUCCEEDED(mfHr)) {
        MFVideoNormalizedRect nr{ 0.0f, 0.0f, 1.0f, 1.0f };
        if (ProbeVideoBordersInProcess(nativePath, nr)) {
            char buf[96];
            const size_t n = FormatCropRectCsv(nr, buf, sizeof(buf) - 1);
            if (n > 0) {
                buf[n] = '\n';
                HANDLE hOut = GetStdHandle(STD_OUTPUT_HANDLE);
                if (hOut && hOut != INVALID_HANDLE_VALUE) {
                    DWORD written = 0;
                    if (WriteFile(hOut, buf, static_cast<DWORD>(n + 1), &written, nullptr) &&
                        written == n + 1) rc = 0;
                }
            }
        }
        MFShutdown();
    }
    CoUninitialize();
    return rc;
}

MediaFoundationPlayer::MediaFoundationPlayer() = default;

MediaFoundationPlayer::~MediaFoundationPlayer() {
    Shutdown();
}

bool MediaFoundationPlayer::Initialize(HWND hostHwnd, bool muted, int volume) {
    if (_appShutdown.load()) return false;
    if (_initialized) {
        // Already live: re-initializing must not throw away a working device/engine (that costs a
        // full D3D + Media Foundation source rebuild). Only forward what may have changed.
        SetMuted(muted);
        SetVolume(volume);
        // No host to bind: keep the live pipeline exactly as before (no-op success).
        if (!hostHwnd) return true;
        if (hostHwnd != _hostHwnd && !RebindHost(hostHwnd)) return false;
        // A removed D3D11 device leaves _initialized set while nothing can be presented. Reporting
        // success here used to be a dead end: every later Initialize() takes this fast path, so no
        // caller-driven retry could ever rebuild the pipeline. Tear the dead pipeline down and fall
        // through to a fresh initialization for the same host instead.
        if (_d3dDevice && SUCCEEDED(_d3dDevice->GetDeviceRemovedReason())) return true;
        AppendLog(L"Media pipeline is unusable (D3D11 device removed); rebuilding it from Initialize().");
        TearDown();
    }
    if (!hostHwnd) return false;

    // Guard the delay-loaded runtime before the first MF/D3D call (see VideoRuntime in
    // codec_checker.h): on Windows N without the Media Feature Pack, MFStartup/d3d11 imports raise a
    // delay-load SEH exception that no HRESULT check can catch.
    const VideoRuntime runtime = ProbeVideoRuntime();
    if (!runtime.CanPlay()) {
        const wchar_t* missing = MissingPlaybackRuntimeFile(runtime);
        AppendLog(std::wstring(L"Media runtime incomplete (") + (missing ? missing : L"unknown") +
                  L" missing); video playback is unavailable on this system.");
        return false;
    }
    _hostHwnd = hostHwnd;
    _muted = muted;
    _volume = std::clamp(volume, 0, 100);

    // The player owns the Media Foundation lifetime (reference counted, balanced in TearDown), so
    // callers never have to sequence a process-wide MFStartup before the first Initialize.
    if (!_mfStarted) {
        if (FAILED(MFStartup(MF_VERSION))) {
            AppendLog(L"MFStartup failed; Media Foundation playback unavailable.");
            return false;
        }
        _mfStarted = true;
    }

    UINT flags = D3D11_CREATE_DEVICE_VIDEO_SUPPORT | D3D11_CREATE_DEVICE_BGRA_SUPPORT;
    D3D_FEATURE_LEVEL levels[] = { D3D_FEATURE_LEVEL_11_1, D3D_FEATURE_LEVEL_11_0, D3D_FEATURE_LEVEL_10_1, D3D_FEATURE_LEVEL_10_0 };

    HMONITOR primaryMon = MonitorFromWindow(_hostHwnd, MONITOR_DEFAULTTOPRIMARY);
    ComPtr<IDXGIAdapter1> adapter = FindAdapterForMonitor(primaryMon);

    HRESULT hr = E_FAIL;
    if (adapter) {
        hr = D3D11CreateDevice(
            adapter.Get(), D3D_DRIVER_TYPE_UNKNOWN, nullptr, flags,
            levels, ARRAYSIZE(levels), D3D11_SDK_VERSION,
            &_d3dDevice, nullptr, nullptr);
    }
    if (FAILED(hr)) {
        hr = D3D11CreateDevice(
            nullptr, D3D_DRIVER_TYPE_HARDWARE, nullptr, flags,
            levels, ARRAYSIZE(levels), D3D11_SDK_VERSION,
            &_d3dDevice, nullptr, nullptr);
    }
    if (FAILED(hr)) {
        AppendLog(L"D3D11CreateDevice failed.");
        TearDown();  // releases the MFStartup reference taken above
        return false;
    }

    ComPtr<ID3D10Multithread> mt;
    if (SUCCEEDED(_d3dDevice.As(&mt))) mt->SetMultithreadProtected(TRUE);

    auto failInit = [this]() {
        TearDown();
        return false;
    };

    ComPtr<IDXGIDevice> dxgiDevice;
    if (FAILED(_d3dDevice.As(&dxgiDevice))) return failInit();
    dxgiDevice->SetGPUThreadPriority(-5);
    ComPtr<IDXGIDevice1> dxgiDevice1;
    if (SUCCEEDED(dxgiDevice.As(&dxgiDevice1)) && dxgiDevice1) {
        dxgiDevice1->SetMaximumFrameLatency(1);
    }

    hr = DCompositionCreateDevice(dxgiDevice.Get(), IID_PPV_ARGS(&_dcompDevice));
    if (FAILED(hr)) {
        AppendLog(L"DCompositionCreateDevice failed.");
        return failInit();
    }
    hr = _dcompDevice->CreateTargetForHwnd(_hostHwnd, TRUE, &_dcompTarget);
    if (FAILED(hr)) return failInit();
    hr = _dcompDevice->CreateVisual(&_dcompVisual);
    if (FAILED(hr)) return failInit();
    _dcompVisual->SetBitmapInterpolationMode(DCOMPOSITION_BITMAP_INTERPOLATION_MODE_LINEAR);
    hr = _dcompTarget->SetRoot(_dcompVisual.Get());
    if (FAILED(hr)) return failInit();

    UINT resetToken = 0;
    hr = MFCreateDXGIDeviceManager(&resetToken, &_dxgiManager);
    if (FAILED(hr)) return failInit();
    hr = _dxgiManager->ResetDevice(_d3dDevice.Get(), resetToken);
    if (FAILED(hr)) return failInit();

    ComPtr<IMFMediaEngineClassFactory> factory;
    hr = CoCreateInstance(CLSID_MFMediaEngineClassFactory, nullptr, CLSCTX_INPROC_SERVER, IID_PPV_ARGS(&factory));
    if (FAILED(hr)) return failInit();

    ComPtr<IMFAttributes> attrs;
    hr = MFCreateAttributes(&attrs, 5);
    if (FAILED(hr)) return failInit();

    _notify.Reset();
    _notify.Attach(new (std::nothrow) DCompEngineNotify(_hostHwnd));
    if (!_notify) return failInit();
    attrs->SetUnknown(MF_MEDIA_ENGINE_CALLBACK, _notify.Get());
    attrs->SetUnknown(MF_MEDIA_ENGINE_DXGI_MANAGER, _dxgiManager.Get());
    _loopExtension = CreateSeamlessLoopExtension();
    if (_loopExtension) {
        attrs->SetUnknown(MF_MEDIA_ENGINE_EXTENSION, _loopExtension.Get());
    }

    // Keep buffered hardware playback; no software rendering or real-time mode.
    ComPtr<IMFMediaEngine> baseEngine;
    hr = factory->CreateInstance(0, attrs.Get(), &baseEngine);
    if (FAILED(hr) || FAILED(baseEngine.As(&_engineEx))) {
        AppendLog(L"IMFMediaEngineEx creation failed.");
        // A created engine must be shut down before its last release (it holds the callback and
        // worker queues); TearDown() only knows about _engineEx.
        if (baseEngine) baseEngine->Shutdown();
        return failInit();
    }

    baseEngine.Reset();
    attrs.Reset();
    factory.Reset();
    hr = _engineEx->EnableWindowlessSwapchainMode(TRUE);
    if (FAILED(hr)) {
        AppendLog(L"EnableWindowlessSwapchainMode failed.");
        return failInit();
    }

    _engineEx->EnableTimeUpdateTimer(FALSE);
    // Local disk playback needs metadata + first frame only; avoids aggressive stream-style read-ahead RAM.
    _engineEx->SetPreload(MF_MEDIA_ENGINE_PRELOAD_METADATA);
    _engineEx->SetLoop(TRUE);
    _engineEx->SetAutoPlay(TRUE);
    _engineEx->SetMuted(_muted ? TRUE : FALSE);
    _engineEx->SetVolume(_volume / 100.0);

    _shuttingDown.store(false);
    if (!_cropState) _cropState = std::make_shared<SharedCropResult>();
    _initialized = true;
    return true;
}

bool MediaFoundationPlayer::RebindHost(HWND newHostHwnd) {
    if (!newHostHwnd || !IsWindow(newHostHwnd)) return false;
    if (!_initialized && !_engineEx && _currentPath.empty()) {
        // Nothing was ever asked to play (taskbar-only run): remember the host instead of spending a
        // D3D device + MediaEngine on an idle pipeline. The next Initialize() builds it for real.
        _hostHwnd = newHostHwnd;
        return true;
    }
    // Fast path: the MediaEngine, its windowless swapchain and the D3D/DComp device are not owned
    // by the HWND, so a host swap only needs a new composition target plus a rebind. That keeps
    // the decoder, audio and crop rect alive across an Explorer restart instead of restarting
    // playback with a black flash. Any failure falls back to the original full rebuild.
    if (RetargetComposition(newHostHwnd)) return true;
    return RebuildPipeline(newHostHwnd);
}

bool MediaFoundationPlayer::RecreateDCompTarget() {
    if (!_hostHwnd || !IsWindow(_hostHwnd)) return false;
    if (!_initialized) return TryRestartPlayback();
    if (HasLostDevice()) return RecoverIfDeviceLost();
    if (RetargetComposition(_hostHwnd)) return true;
    return RebuildPipeline(_hostHwnd);
}

bool MediaFoundationPlayer::RetargetComposition(HWND newHostHwnd) {
    if (!newHostHwnd || !IsWindow(newHostHwnd)) return false;
    if (!_initialized || !_engineEx || !_dcompDevice || !_dcompVisual) return false;

    // Release the old target first: one visual can only be rooted in a single composition tree, and
    // this keeps the proven recreate order. Any failure leaves it to the caller to rebuild.
    _dcompTarget.Reset();
    ComPtr<IDCompositionTarget> newTarget;
    if (FAILED(_dcompDevice->CreateTargetForHwnd(newHostHwnd, TRUE, &newTarget)) || !newTarget) return false;
    if (FAILED(newTarget->SetRoot(_dcompVisual.Get()))) return false;
    _dcompTarget = newTarget;

    _hostHwnd = newHostHwnd;
    if (_notify) _notify->Attach(newHostHwnd);
    // While the old host was being destroyed (Explorer restart) the engine kept running, and any
    // LOADEDMETADATA / FIRSTFRAMEREADY raised in that window was dropped or died in the old queue.
    // Both are one-shot per source, so without them the wallpaper would stay "loading" for good
    // (never confirmed, no loop marker, no crop probe). Re-derive them from the engine state; both
    // handlers re-check that state and are idempotent, so a duplicate with a late real event is harmless.
    const USHORT readyState = _engineEx->GetReadyState();
    const LPARAM genParam = static_cast<LPARAM>(_loadGeneration.load(std::memory_order_acquire));
    if (_hasVideo.load() && !_metadataReady && readyState >= MF_MEDIA_ENGINE_READY_HAVE_METADATA) {
        PostMessageW(newHostHwnd, WM_MF_META_READY, 0, genParam);
    }
    if (_hasVideo.load() && !_presentedFrame.load() && readyState >= MF_MEDIA_ENGINE_READY_HAVE_CURRENT_DATA) {
        PostMessageW(newHostHwnd, WM_MF_BIND_SURFACE, 0, genParam);
    }
    if (_hasVideo.load() && !_sourceFailed.load()) {
        ComPtr<IMFMediaError> err;
        if (SUCCEEDED(_engineEx->GetError(&err)) && err && err->GetErrorCode() != MF_MEDIA_ENGINE_ERR_NOERROR) {
            PostMessageW(newHostHwnd, WM_MF_ERROR, static_cast<WPARAM>(err->GetErrorCode()), genParam);
        }
    }
    // Retarget pending and running probes. If the result was already posted to a destroyed
    // HWND, consumption below recovers it from shared state without waiting for a new probe.
    if (_cropState) {
        SrwLockGuard lock(_cropState->mtx);
        _cropState->notifyHwnd = newHostHwnd;
        const auto gen = _loadGeneration.load();
        if (_cropState->generation == gen && gen != 0 && gen != _cropResolvedGen) {
            PostMessageW(newHostHwnd, WM_MF_CROP_READY, static_cast<WPARAM>(gen), 0);
        }
    }

    // The cached surface belongs to the old composition tree: rebuild it from the engine's live
    // swapchain so no visual keeps pointing at a destroyed target.
    _dcompSurface.Reset();
    _lastBoundHandle = nullptr;
    _lastWidth = 0;
    _lastHeight = 0;
    _lastVideoW = 0;
    _lastVideoH = 0;
    const bool boundOk = BindDirectCompositionSurface(true);
    if (!boundOk) return false;
    if (_dcompSurface) return true;

    // Either nothing was ever presented (paused before the first frame) or the host has no client
    // area yet: retargeting is complete and the next FORMATCHANGE/FIRSTFRAMEREADY binds the surface.
    HANDLE hSwapchain = nullptr;
    const bool engineHasSwapchain =
        SUCCEEDED(_engineEx->GetVideoSwapchainHandle(&hSwapchain)) &&
        hSwapchain != nullptr && hSwapchain != INVALID_HANDLE_VALUE;
    RECT client{};
    const bool hostHasClientArea =
        GetClientRect(newHostHwnd, &client) && client.right > client.left && client.bottom > client.top;
    return !engineHasSwapchain || !hostHasClientArea;
}

bool MediaFoundationPlayer::RebuildPipeline(HWND hostHwnd) {
    if (!hostHwnd || !IsWindow(hostHwnd)) return false;
    const std::wstring savedPath = _currentPath;
    const bool savedMuted = _muted;
    const int savedVol = _volume;
    const bool savedPaused = _paused.load();

    TearDown();
    if (!Initialize(hostHwnd, savedMuted, savedVol)) {
        // Restore the desired pause state (TearDown latched _paused=true) so a subsequent retry
        // does not recover into a permanently paused state after a transient driver/device failure.
        _paused.store(savedPaused);
        // Not a source failure: nothing was decoded. _currentPath is left in place so the caller can
        // retry this same source once the pipeline is healthy again (Initialize() now also refuses
        // after a real Shutdown(), so a latched exit is not reported as a broken wallpaper either).
        // Reporting IsSourceFailed() from here made the caller discard the user's saved wallpaper on
        // a transient driver/device problem.
        AppendLog(L"Pipeline rebuild failed to initialize; keeping the source for a bounded retry.");
        return false;
    }
    return savedPath.empty() || LoadFile(savedPath, savedPaused);
}

bool MediaFoundationPlayer::RecoverIfDeviceLost() {
    if (!_d3dDevice || _d3dDevice->GetDeviceRemovedReason() == S_OK) {
        return false;
    }
    AppendLog(L"D3D11 device lost after fullscreen/standby; rebuilding DirectComposition pipeline.");
    return RebuildPipeline(_hostHwnd);
}

bool MediaFoundationPlayer::TryRestartPlayback() {
    if (_appShutdown.load() || _shuttingDown.load()) return false;
    if (_currentPath.empty() || !_hostHwnd || !IsWindow(_hostHwnd)) return false;
    const ULONGLONG now = GetTickCount64();
    if (_lastRestartAttemptTick != 0 && now - _lastRestartAttemptTick < 3000u) return false;
    _lastRestartAttemptTick = now;
    AppendLog(L"Playback pipeline is idle; rebuilding engine for: " + _currentPath);
    return RebuildPipeline(_hostHwnd);
}

bool MediaFoundationPlayer::HasLostDevice() const {
    // S_OK while the device is alive; a failed reason means TDR/driver update/removal and every
    // present on it will fail. Cheap enough for a watchdog tick and does not touch the pipeline.
    return _d3dDevice && FAILED(_d3dDevice->GetDeviceRemovedReason());
}

bool MediaFoundationPlayer::NeedsPipelineRecovery() const {
    // A driver reset may not produce a Media Foundation notification. Ask from the existing
    // low-rate watchdog; the host owns the retry and the corresponding pause/UI state.
    return !_appShutdown.load() && !_currentPath.empty() && (!_engineEx || HasLostDevice());
}

bool MediaFoundationPlayer::IsStaleEventGen(uint32_t eventGen) const {
    return eventGen != 0 && eventGen != _loadGeneration.load(std::memory_order_acquire);
}

void MediaFoundationPlayer::OnPlaybackError(uint32_t eventGen) {
    if (_shuttingDown.load() || IsStaleEventGen(eventGen) || !_engineEx || !_hasVideo.load()) return;
    if (_d3dDevice && FAILED(_d3dDevice->GetDeviceRemovedReason())) {
        const ULONGLONG now = GetTickCount64();
        if (_lastErrorRecoverTick && now - _lastErrorRecoverTick < 5000u) {
            if (++_consecutiveErrorRecovers > 2u) return;
        } else {
            _consecutiveErrorRecovers = 1u;
        }
        _lastErrorRecoverTick = now;
        RecoverIfDeviceLost();
        return;
    }
    // A notification queued during a switch may belong to the previous source.
    ComPtr<IMFMediaError> error;
    if (SUCCEEDED(_engineEx->GetError(&error)) && error && error->GetErrorCode() != MF_MEDIA_ENGINE_ERR_NOERROR) {
        const uint32_t curGen = _loadGeneration.load(std::memory_order_acquire);
        if (_seamlessLoopForLoad && _loopExtension && _loopExtension->WasWrappedForLoad(curGen) && !_currentPath.empty()) {
            // Transparent fallback: if a specific container/codec disagrees with the continuous
            // looping wrapper, remember it for this session and reload on the stock MF pipeline.
            AppendLog(L"Seamless loop wrapper hit playback error (code=" + std::to_wstring(error->GetErrorCode()) +
                      L", hr=" + std::to_wstring(static_cast<unsigned long>(error->GetExtendedErrorCode())) +
                      L"); retrying clip with native Media Engine looping.");
            RememberSeamlessLoopFallback(_currentPath);
            const std::wstring retryPath = _currentPath;
            const bool retryPaused = _paused.load();
            LoadFile(retryPath, retryPaused);
            return;
        }
        _sourceFailed.store(true);
        // The extended HRESULT is what tells a missing codec from a corrupt file or a decoder/GPU
        // failure; the 1..4 error code alone cannot.
        AppendLog(L"Media Foundation playback error code: " + std::to_wstring(error->GetErrorCode()) +
                  L", hr=" + std::to_wstring(static_cast<unsigned long>(error->GetExtendedErrorCode())));
    }
}

bool MediaFoundationPlayer::IsSeamlessLoopFallbackPath(const std::wstring& path) const {
    for (const auto& entry : _seamlessFallbackPaths) {
        if (_wcsicmp(entry.c_str(), path.c_str()) == 0) return true;
    }
    return false;
}

void MediaFoundationPlayer::RememberSeamlessLoopFallback(const std::wstring& path) {
    if (path.empty() || IsSeamlessLoopFallbackPath(path)) return;
    if (_seamlessFallbackPaths.size() >= 64) _seamlessFallbackPaths.erase(_seamlessFallbackPaths.begin());
    _seamlessFallbackPaths.push_back(path);
}

void MediaFoundationPlayer::UpdateCurrentPath(const std::wstring& newPath) {
    if (!newPath.empty()) {
        _currentPath = newPath;
        // Mirror an already-resolved border crop onto the imported library path so the next cold start hits cache.
        if (_cropResolvedGen != 0 && _cropResolvedGen == _loadGeneration.load()) {
            StoreCropCache(newPath, _contentCrop);
        }
    }
}

bool MediaFoundationPlayer::LoadFile(const std::wstring& path, bool startPaused) {
    if (path.empty()) return false;
    // Track the source the caller asked for from the moment the load starts, not the last one that
    // happened to play: an internal rebuild (Explorer restart, device loss) must restore this path,
    // and ClearSource() must be able to drop it. A failed load therefore also clears any earlier
    // "still playing" assumption instead of resurrecting the previous wallpaper behind the caller.
    _currentPath = path;
    if (!_engineEx) {
        // Nothing to load into (never initialized, or a rebuild failed): report the failure instead
        // of leaving the previous "has video" state behind.
        _hasVideo.store(false);
        _presentedFrame.store(false);
        _sourceFailed.store(true);
        return false;
    }
    BSTR bstr = SysAllocString(path.c_str());
    if (!bstr) {
        _hasVideo.store(false);
        _presentedFrame.store(false);
        _sourceFailed.store(true);
        return false;
    }
    _lastBoundHandle = nullptr;
    _lastWidth = 0;
    _lastHeight = 0;
    _lastVideoW = 0;
    _lastVideoH = 0;
    _contentCrop = { 0.0f, 0.0f, 1.0f, 1.0f };
    _cropNeedsBind = false;
    _metadataReady = false;
    CancelLoopMarker();
    const uint32_t gen = ++_loadGeneration;
    if (_notify) _notify->SetGeneration(gen);
    if (_cropState) _cropState->activeGen.store(gen);
    // Per-source state starts clean and is only advanced by events of the source about to be set.
    _presentedFrame.store(false);
    _sourceFailed.store(false);
    _engineEx->SetAutoPlay(startPaused ? FALSE : TRUE);
    DiscardQueuedEngineMessages(_hostHwnd);

    _seamlessLoopForLoad = !SeamlessLoopDisabledByEnv() && !IsSeamlessLoopFallbackPath(path);
    if (_loopExtension) {
        _loopExtension->ResetLastLoadFlag();
        _loopExtension->SetEnabled(_seamlessLoopForLoad, gen);
    }

    HRESULT hr = _engineEx->SetSource(bstr);
    SysFreeString(bstr);
    if (FAILED(hr)) {
        _hasVideo.store(false);
        _sourceFailed.store(true);
        AppendLog(L"IMFMediaEngine::SetSource failed for: " + path);
        return false;
    }

    // Native looping is the fallback for very short clips and missed markers.
    if (!_engineEx->GetLoop()) {
        const HRESULT loopHr = _engineEx->SetLoop(TRUE);
        if (FAILED(loopHr) || LoopTraceEnabled()) {
            AppendLog(FAILED(loopHr) ? L"Media Engine: could not arm native looping."
                                    : L"Media Engine: re-armed native looping after SetSource.");
        }
    }

    // Let the asynchronous source open start before consulting the border cache.
    if (LookupCropCache(path, _contentCrop)) {
        _probedGeneration = gen;
        _cropResolvedGen = gen;
    }

    _hasVideo.store(true);
    _paused.store(startPaused);
    // SetSource respects SetAutoPlay. Start/pause explicitly only on a user or power transition.
    return true;
}

void MediaFoundationPlayer::StartBorderCropProbe(const std::wstring& path, uint32_t generation) {
    if (_shuttingDown.load() || !_cropState || path.empty()) return;
    // Reap already-finished probe threads while keeping active ones tracked for clean Shutdown (P1-1)
    for (auto it = _cropProbeThreads.begin(); it != _cropProbeThreads.end(); ) {
        if (WaitForSingleObject(*it, 0) == WAIT_OBJECT_0) {
            CloseHandle(*it);
            it = _cropProbeThreads.erase(it);
        } else {
            ++it;
        }
    }
    _cropState->activeGen.store(generation);
    bool shouldSpawn = false;
    {
        SrwLockGuard lock(_cropState->mtx);
        _cropState->pendingPath = path;
        _cropState->notifyHwnd = _hostHwnd;
        _cropState->pendingGen = generation;
        _cropState->hasPendingJob = true;
        if (!_cropState->workerRunning.load(std::memory_order_acquire)) {
            _cropState->workerRunning.store(true, std::memory_order_release);
            shouldSpawn = true;
        }
    }
    if (shouldSpawn) {
        auto* arg = new (std::nothrow) CropProbeWorkerArg{ _cropState };
        HANDLE hThread = arg ? CreateThread(nullptr, 0, BorderCropProbeThreadProc, arg, 0, nullptr) : nullptr;
        if (hThread) {
            SetThreadPriority(hThread, THREAD_PRIORITY_BELOW_NORMAL);
            _cropProbeThreads.push_back(hThread);
        } else {
            {
                SrwLockGuard lock(_cropState->mtx);
                _cropState->hasPendingJob = false;
                _cropState->workerRunning.store(false, std::memory_order_release);
            }
            delete arg;
        }
    }
}

void MediaFoundationPlayer::OnCropReady(uint32_t generation) {
    if (_shuttingDown.load() || !_cropState || generation != _loadGeneration.load() ||
        generation == _cropResolvedGen) return;
    MFVideoNormalizedRect nr{ 0.0f, 0.0f, 1.0f, 1.0f };
    std::wstring probedPath;
    {
        SrwLockGuard lock(_cropState->mtx);
        if (_cropState->generation != generation) return;
        nr = _cropState->rect;
        probedPath = _cropState->probedPath;
    }
    const bool cropChanged = (nr.left != _contentCrop.left || nr.top != _contentCrop.top ||
                              nr.right != _contentCrop.right || nr.bottom != _contentCrop.bottom);
    _contentCrop = nr;
    _cropResolvedGen = generation;
    // Only mirror into crop_cache.ini when background import swapped _currentPath while probing;
    // BorderCropProbeThreadProc already persisted probedPath on the worker thread.
    if (!_currentPath.empty() && _currentPath != probedPath) {
        StoreCropCache(_currentPath, nr);
    }
    if (cropChanged) {
        if (!_paused.load()) BindDirectCompositionSurface(true);
        else _cropNeedsBind = true;
    }
}

void MediaFoundationPlayer::CancelLoopMarker() {
    if (_loopMarkerTime > 0.0 && _engineEx) _engineEx->CancelTimelineMarkerTimer();
    _loopMarkerTime = 0.0;
    if (_hostHwnd) {
        MSG pending{};
        for (int i = 0; i < 16; ++i) {
            if (!PeekMessageW(&pending, _hostHwnd, WM_MF_LOOP_MARKER, WM_MF_LOOP_MARKER, PM_REMOVE)) break;
        }
    }
}

void MediaFoundationPlayer::ArmLoopMarker() {
    if (!_engineEx || _paused.load() || !_hasVideo.load() || !_presentedFrame.load() ||
        _loopMarkerTime > 0.0 || _engineEx->IsSeeking()) return;
    const double duration = _engineEx->GetDuration();
    const double position = _engineEx->GetCurrentTime();
    // Seamless-wrapped sources omit MF_PD_DURATION so GetDuration() is non-finite and this marker
    // stays dormant. On the fallback path (native MF source), keep the skipped tail to ~1 frame
    // instead of 100 ms so seamless loop wallpapers don't jump spatially at the boundary.
    if (!std::isfinite(duration) || duration < 1.0 || !std::isfinite(position)) return;
    const double marker = duration - std::min(0.035, duration * 0.02);
    if (marker - position < 0.020) return;
    if (SUCCEEDED(_engineEx->SetTimelineMarkerTimer(marker))) _loopMarkerTime = marker;
}

void MediaFoundationPlayer::OnLoopMarker(uint32_t eventGen) {
    if (_shuttingDown.load() || IsStaleEventGen(eventGen) || !_engineEx || _paused.load() || !_hasVideo.load() ||
        _loopMarkerTime <= 0.0 || _engineEx->IsSeeking()) return;
    const double at = _engineEx->GetCurrentTime();
    const double duration = _engineEx->GetDuration();
    const double expectedMarker = _loopMarkerTime;
    // The engine's timeline marker is one-shot; clear our record before seeking or re-arming.
    _loopMarkerTime = 0.0;
    if (!std::isfinite(at) || !std::isfinite(duration)) return;
    if (at + 0.035 < expectedMarker) {
        // Native looping already wrapped the clip while this message was queued (or a stale marker
        // arrived after resume); re-arm so the next cycle still loops early cleanly.
        ArmLoopMarker();
        return;
    }
    if (at >= duration) return;
    if (SUCCEEDED(_engineEx->SetCurrentTimeEx(0.0, MF_MEDIA_ENGINE_SEEK_MODE_APPROXIMATE))) {
        if (LoopTraceEnabled()) {
            AppendLog(L"Early loop: position=" + std::to_wstring(at) + L" duration=" + std::to_wstring(duration));
        }
    } else {
        ArmLoopMarker();
    }
}

void MediaFoundationPlayer::OnSeekCompleted(uint32_t eventGen) {
    if (_shuttingDown.load() || IsStaleEventGen(eventGen) || !_engineEx) return;
    // Native fallback and explicit seeks can both invalidate a pending marker.
    CancelLoopMarker();
    ArmLoopMarker();
}

void MediaFoundationPlayer::SyncAudioStreamSelection() {
    if (!_engineEx || !_hasVideo.load() || !_metadataReady) return;
    DWORD streamCount = 0;
    if (FAILED(_engineEx->GetNumberOfStreams(&streamCount)) || streamCount == 0) return;

    bool changed = false;
    bool enabledFirstAudio = false;
    for (DWORD i = 0; i < streamCount; ++i) {
        PROPVARIANT var{};
        PropVariantInit(&var);
        if (SUCCEEDED(_engineEx->GetStreamAttribute(i, MF_MT_MAJOR_TYPE, &var))) {
            const bool isAudio = (var.vt == VT_CLSID && var.puuid && *var.puuid == MFMediaType_Audio);
            PropVariantClear(&var);
            if (!isAudio) continue;

            const BOOL want = (!_muted && !enabledFirstAudio) ? TRUE : FALSE;
            if (want) enabledFirstAudio = true;
            BOOL cur = FALSE;
            if (SUCCEEDED(_engineEx->GetStreamSelection(i, &cur)) && cur != want) {
                if (SUCCEEDED(_engineEx->SetStreamSelection(i, want))) {
                    changed = true;
                }
            }
        }
    }
    if (changed) {
        _engineEx->ApplyStreamSelections();
        // Applying stream selections can rebuild the engine topology and drop an armed loop marker.
        if (_presentedFrame.load() && !_paused.load()) {
            CancelLoopMarker();
            ArmLoopMarker();
        }
    }
}

void MediaFoundationPlayer::OnMetadataReady(uint32_t eventGen) {
    if (_shuttingDown.load() || IsStaleEventGen(eventGen) || !_engineEx || !_hasVideo.load()) return;
    if (!_engineEx->HasVideo()) {
        // A LOADEDMETADATA that was already in flight for the replaced source (quick switch, or the
        // old engine during a rebuild) can arrive after SetSource(); the new source then still
        // reports HAVE_NOTHING and therefore no video. Only a source whose metadata really loaded
        // may be declared video-less, otherwise a stale event pauses and fails a healthy wallpaper.
        if (_engineEx->GetReadyState() < MF_MEDIA_ENGINE_READY_HAVE_METADATA) return;
        _engineEx->Pause();
        _sourceFailed.store(true);
        return;
    }
    _metadataReady = true;
    SyncAudioStreamSelection();
    BindDirectCompositionSurface();
}

void MediaFoundationPlayer::OnFirstFrameReady(uint32_t eventGen) {
    if (_shuttingDown.load() || IsStaleEventGen(eventGen) || !_engineEx || !_hasVideo.load() || !_engineEx->HasVideo()) return;
    if (_engineEx->GetReadyState() < MF_MEDIA_ENGINE_READY_HAVE_CURRENT_DATA) return;
    // Only reset device-lost recovery throttle once a frame actually decodes.
    _consecutiveErrorRecovers = 0;
    _lastRestartAttemptTick = 0;
    // A decoded frame proves the source is playable (including after device loss).
    _sourceFailed.store(false);
    // Subsequent first-frame notifications only need a rebind if the
    // swapchain or geometry actually changed.
    const bool firstPresentation = !_presentedFrame.exchange(true);
    BindDirectCompositionSurface(firstPresentation);
    ArmLoopMarker();
    MaybeStartBorderCropProbe();
}

void MediaFoundationPlayer::MaybeStartBorderCropProbe() {
    const uint32_t gen = _loadGeneration.load();
    if (_paused.load() || !_presentedFrame.load() || _probedGeneration == gen || _currentPath.empty()) return;
    _probedGeneration = gen;
    StartBorderCropProbe(_currentPath, gen);
}

// Status semantics (both are per-load and only meaningful until the next LoadFile/Shutdown):
//  * HasPresentedFrame(): false right after LoadFile() (also after Shutdown/TearDown and after a
//    rebuild that failed to load), set on the first MF_MEDIA_ENGINE_EVENT_FIRSTFRAMEREADY of the
//    current source. It means "this source produced a decoded frame for the swapchain", not "the
//    frame is visible on screen" (Z-order/DWM are the host's business). A queued notification from
//    a source that was superseded microseconds earlier can advance it by one message.
//  * IsSourceFailed(): true when opening or playing the current source failed (SetSource error,
//    Media Foundation error or no video stream); cleared by
//    the next LoadFile and by a successful first frame (so a recovered device loss is not sticky).
// "Neither flag set" is the normal loading state: the caller should keep waiting.
bool MediaFoundationPlayer::HasPresentedFrame() const {
    return _presentedFrame.load(std::memory_order_acquire);
}

bool MediaFoundationPlayer::IsSourceFailed() const {
    return _sourceFailed.load(std::memory_order_acquire);
}

// ENDED is normally suppressed when native looping is enabled. Keep a fallback
// for a real end of stream, not for stale notifications after a source switch.
void MediaFoundationPlayer::OnPlaybackEnded(uint32_t eventGen) {
    if (_shuttingDown.load() || IsStaleEventGen(eventGen) || !_engineEx || _paused.load() || !_hasVideo.load()) return;
    // A queued ENDED may come from the source we just replaced; only act on a genuinely ended one.
    if (!_engineEx->IsEnded()) return;
    CancelLoopMarker();
    _engineEx->SetLoop(TRUE);
    _engineEx->SetCurrentTime(0.0);
    _engineEx->Play();
    const uint32_t gen = _loadGeneration.load(std::memory_order_acquire);
    if (_endedFallbackLoggedGen != gen) {
        _endedFallbackLoggedGen = gen;
        AppendLog(L"Loop used the ENDED restart path (loop flag was off for this source); "
                  L"re-armed from the start of the source.");
    }
}

bool MediaFoundationPlayer::BindDirectCompositionSurface(bool forceUpdate, uint32_t eventGen) {
    if (_shuttingDown.load() || IsStaleEventGen(eventGen) || !_engineEx || !_dcompDevice || !_dcompVisual || !_hostHwnd) {
        return false;
    }

    RECT rc{};
    if (!GetClientRect(_hostHwnd, &rc)) return false;
    const LONG dstW = rc.right - rc.left;
    const LONG dstH = rc.bottom - rc.top;
    if (dstW <= 0 || dstH <= 0) return true;

    DWORD vidW = 0, vidH = 0;
    if (FAILED(_engineEx->GetNativeVideoSize(&vidW, &vidH))) {
        vidW = 0;
        vidH = 0;
    }

    HANDLE hSwapchain = nullptr;
    bool hasSwapchain =
        SUCCEEDED(_engineEx->GetVideoSwapchainHandle(&hSwapchain)) &&
        hSwapchain != nullptr && hSwapchain != INVALID_HANDLE_VALUE;

    // The swapchain handle is part of the cache key: the engine can hand out a new windowless
    // swapchain without changing the output geometry (format change, device reset, resume from
    // standby), and a geometry-only check would then skip the rebind and keep a dead surface.
    if (!forceUpdate && hasSwapchain && hSwapchain == _lastBoundHandle &&
        dstW == _lastWidth && dstH == _lastHeight &&
        vidW == _lastVideoW && vidH == _lastVideoH) {
        return true;
    }

    // Start from auto-detected content rect (with baked-in black/white bars stripped),
    // then center-crop ("cover") inside it so any video fills the display edge-to-edge without distortion.
    MFVideoNormalizedRect srcRect = _contentCrop;
    const float cw = srcRect.right - srcRect.left;
    const float ch = srcRect.bottom - srcRect.top;
    if (vidW > 0 && vidH > 0 && cw > 0.1f && ch > 0.1f) {
        const double effW = static_cast<double>(vidW) * static_cast<double>(cw);
        const double effH = static_cast<double>(vidH) * static_cast<double>(ch);
        const double videoAspect = effW / effH;
        const double screenAspect = static_cast<double>(dstW) / static_cast<double>(dstH);
        if (videoAspect > screenAspect * 1.001) {
            const float keepW = cw * static_cast<float>(screenAspect / videoAspect);
            const float margin = (cw - keepW) * 0.5f;
            srcRect.left += margin;
            srcRect.right -= margin;
        } else if (screenAspect > videoAspect * 1.001) {
            const float keepH = ch * static_cast<float>(videoAspect / screenAspect);
            const float margin = (ch - keepH) * 0.5f;
            srcRect.top += margin;
            srcRect.bottom -= margin;
        }
    }

    // Cap the Media Engine windowless swapchain to the cropped video's native pixel dimensions when
    // smaller than the virtual desktop (e.g. 1080p clip on 4K or dual-monitor), and let DirectComposition
    // hardware scaling stretch it to full size. Cuts swapchain VRAM and video-processor fillrate 4x-12x.
    RECT swapRc = rc;
    bool useScale = false;
    if (vidW > 0 && vidH > 0) {
        const double cropPixW = static_cast<double>(vidW) * static_cast<double>(srcRect.right - srcRect.left);
        const double cropPixH = static_cast<double>(vidH) * static_cast<double>(srcRect.bottom - srcRect.top);
        if (cropPixW >= 64.0 && cropPixH >= 64.0 &&
            (cropPixW < static_cast<double>(dstW) - 1.5 || cropPixH < static_cast<double>(dstH) - 1.5)) {
            if (!_dcompScale) _dcompDevice->CreateScaleTransform(&_dcompScale);
            if (_dcompScale) {
                // std::clamp requires lo <= hi; a host narrower than 64px must not be undefined.
                const LONG maxW = std::max<LONG>(64, dstW);
                const LONG maxH = std::max<LONG>(64, dstH);
                LONG swapW = std::clamp(static_cast<LONG>(std::lround(cropPixW)), 64L, maxW);
                LONG swapH = std::clamp(static_cast<LONG>(std::lround(cropPixH)), 64L, maxH);
                if (swapW < dstW && (swapW & 1)) ++swapW;
                if (swapH < dstH && (swapH & 1)) ++swapH;
                if (swapW < dstW || swapH < dstH) {
                    swapRc = RECT{ 0, 0, swapW, swapH };
                    useScale = true;
                }
            }
        }
    }

    MFARGB border{ 0, 0, 0, 0 };
    bool updatedStream = false;
    if (SUCCEEDED(_engineEx->UpdateVideoStream(&srcRect, &swapRc, &border))) {
        updatedStream = true;
        _lastWidth = dstW;
        _lastHeight = dstH;
        _lastVideoW = vidW;
        _lastVideoH = vidH;
        if (useScale && _dcompScale) {
            _dcompScale->SetScaleX(static_cast<float>(dstW) / static_cast<float>(swapRc.right));
            _dcompScale->SetScaleY(static_cast<float>(dstH) / static_cast<float>(swapRc.bottom));
            _dcompVisual->SetTransform(_dcompScale.Get());
        } else {
            _dcompVisual->SetTransform(static_cast<IDCompositionTransform*>(nullptr));
        }
        // Re-query the swapchain handle AFTER UpdateVideoStream: MF creates or replaces the
        // windowless swapchain on the first call or when swapRc changes dimensions.
        HANDLE postHandle = nullptr;
        if (SUCCEEDED(_engineEx->GetVideoSwapchainHandle(&postHandle)) &&
            postHandle != nullptr && postHandle != INVALID_HANDLE_VALUE) {
            hSwapchain = postHandle;
            hasSwapchain = true;
        }
    }

    bool ok = true;
    if (hasSwapchain) {
        if (hSwapchain != _lastBoundHandle) {
            // Keep the previous surface alive until the new one is proven usable: a failed
            // CreateSurfaceFromHandle must not leave the visual permanently empty.
            ComPtr<IUnknown> newSurface;
            const HRESULT surfaceHr = _dcompDevice->CreateSurfaceFromHandle(hSwapchain, &newSurface);
            ReportDCompFailure(surfaceHr, L"CreateSurfaceFromHandle");
            if (SUCCEEDED(surfaceHr) && newSurface) {
                const HRESULT contentHr = _dcompVisual->SetContent(newSurface.Get());
                ReportDCompFailure(contentHr, L"SetContent");
                if (SUCCEEDED(contentHr)) {
                    _dcompSurface = newSurface;
                    _lastBoundHandle = hSwapchain;
                } else {
                    ok = false;
                }
            } else {
                ok = false;
            }
        }
        if (_dcompSurface) {
            const HRESULT commitHr = _dcompDevice->Commit();
            ReportDCompFailure(commitHr, L"Commit");
            if (FAILED(commitHr)) ok = false;
        }
    } else if (forceUpdate || updatedStream) {
        const HRESULT commitHr = _dcompDevice->Commit();
        ReportDCompFailure(commitHr, L"Commit");
        if (FAILED(commitHr)) ok = false;
    }
    return ok;
}

void MediaFoundationPlayer::CommitSurface() {
    if (_dcompDevice) ReportDCompFailure(_dcompDevice->Commit(), L"Commit");
}

void MediaFoundationPlayer::TrimGpuMemory() {
    if (!_d3dDevice) return;
    ComPtr<IDXGIDevice3> dxgi3;
    if (SUCCEEDED(_d3dDevice.As(&dxgi3))) {
        dxgi3->Trim();
    }
}

void MediaFoundationPlayer::SetPaused(bool paused) {
    const bool wasPaused = _paused.exchange(paused);
    if (wasPaused == paused && (paused || _engineEx)) return;
    if (paused) {
        CancelLoopMarker();
        if (_engineEx) _engineEx->Pause();
        // No Trim here: the host owns the trim policy (5 s debounced timer after any pause,
        // immediate on lock/sleep). Trimming on every pause defeated that debounce, so rapid
        // auto-pause/resume (maximize/restore) made the driver re-allocate on each resume.
        return;
    }
    if (_appShutdown.load()) return;
    if (!_engineEx) {
        // A previous device-lost recovery may have failed outright, leaving no engine at all.
        // Retry a full rebuild (throttled) so the desktop does not stay black until the user
        // re-applies the wallpaper.
        TryRestartPlayback();
        return;
    }
    if (_d3dDevice && FAILED(_d3dDevice->GetDeviceRemovedReason())) {
        RecoverIfDeviceLost();
        return;
    }
    if (!_hasVideo.load()) return;  // no source loaded yet: LoadFile applies autoplay
    // A pause that landed on the last frame can leave the engine ended; resuming then has to start
    // a new cycle explicitly, otherwise the wallpaper stays frozen on that frame forever. One state
    // query per resume, and only an ended engine pays for the seek.
    if (_engineEx->IsEnded()) _engineEx->SetCurrentTime(0.0);
    _engineEx->Play();
    ArmLoopMarker();
    BindDirectCompositionSurface(_cropNeedsBind);
    _cropNeedsBind = false;
    MaybeStartBorderCropProbe();
}

void MediaFoundationPlayer::SetMuted(bool muted) {
    if (_muted == muted) return;
    _muted = muted;
    if (_engineEx) {
        _engineEx->SetMuted(muted ? TRUE : FALSE);
        SyncAudioStreamSelection();
    }
}

void MediaFoundationPlayer::SetVolume(int volume) {
    int clamped = std::clamp(volume, 0, 100);
    if (_volume == clamped) return;
    _volume = clamped;
    if (_engineEx) _engineEx->SetVolume(_volume / 100.0);
}

void MediaFoundationPlayer::OnResize() {
    BindDirectCompositionSurface(false);
}

void MediaFoundationPlayer::Shutdown() {
    // Later calls are harmless (including the destructor after explicit shutdown).
    if (!_appShutdown.exchange(true)) TearDown();
}

void MediaFoundationPlayer::ClearSource() {
    // An application-level Shutdown() already released everything and latched the player; do not
    // revive it behind the caller's back.
    if (_appShutdown.load()) return;
    TearDown();
    // TearDown() releases the pipeline and bumps the load generation (which cancels a running
    // border-crop probe), but it deliberately keeps the source path so an internal rebuild can
    // restore it. For "drop this source" the saved path and every per-source latch must go as well:
    // a stale _currentPath would make the next RebindHost() rebuild and decode a wallpaper the
    // caller has just declared failed.
    _currentPath.clear();
    _contentCrop = MFVideoNormalizedRect{ 0.0f, 0.0f, 1.0f, 1.0f };
    _probedGeneration = 0;
    _cropResolvedGen = 0;
    _cropNeedsBind = false;
    _endedFallbackLoggedGen = 0;
    _lastErrorRecoverTick = 0;
    _lastRestartAttemptTick = 0;
    _consecutiveErrorRecovers = 0;
    _sourceFailed.store(false);
    if (_cropState) {
        SrwLockGuard lock(_cropState->mtx);
        _cropState->notifyHwnd = nullptr;
        _cropState->pendingPath.clear();
        _cropState->probedPath.clear();
        _cropState->generation = 0;
        _cropState->rect = MFVideoNormalizedRect{ 0.0f, 0.0f, 1.0f, 1.0f };
    }
}

void MediaFoundationPlayer::TearDown() {
    _shuttingDown.store(true);
    _metadataReady = false;
    CancelLoopMarker();
    const uint32_t nextGen = ++_loadGeneration;
    if (_cropState) {
        _cropState->activeGen.store(nextGen);
        SrwLockGuard lock(_cropState->mtx);
        _cropState->hasPendingJob = false;
    }
    if (!_cropProbeThreads.empty()) {
        const DWORD count = static_cast<DWORD>(std::min<size_t>(_cropProbeThreads.size(), MAXIMUM_WAIT_OBJECTS));
        // TearDown() runs on the UI thread (app exit, host swap, device-lost rebuild), so the join is
        // capped at the same 500 ms the import worker gets. Bumping the generation above already makes
        // a running probe abandon its helper child within one 50 ms slice, so this only covers the
        // handle bookkeeping; a straggler stays safe because probe threads touch nothing but shared_ptr
        // state and post through IsWindow().
        if (WaitForMultipleObjects(count, _cropProbeThreads.data(), TRUE, 500) == WAIT_TIMEOUT) {
            AppendLog(L"Border crop probe thread still running at teardown; continuing.");
        }
        for (HANDLE h : _cropProbeThreads) {
            if (h) CloseHandle(h);
        }
        _cropProbeThreads.clear();
    }
    _hasVideo.store(false);
    _presentedFrame.store(false);
    _paused.store(true);
    if (_notify) {
        _notify->Detach();
        _notify.Reset();
    }
    if (_engineEx) {
        _engineEx->Shutdown();
        _engineEx.Reset();
    }
    _loopExtension.Reset();
    _seamlessLoopForLoad = false;
    // All Media Foundation objects (engine, device manager) must be released before MFShutdown().
    _dcompSurface.Reset();
    _dcompScale.Reset();
    _dcompVisual.Reset();
    _dcompTarget.Reset();
    _dcompDevice.Reset();
    _dxgiManager.Reset();
    _d3dDevice.Reset();
    _lastBoundHandle = nullptr;
    _lastWidth = 0;
    _lastHeight = 0;
    _lastVideoW = 0;
    _lastVideoH = 0;
    _initialized = false;
    if (_mfStarted) {
        _mfStarted = false;
        MFShutdown();
    }
    // Only an application-level Shutdown() leaves the player latched as down; an internal rebuild
    // (device lost, host swap) must keep event handling and recovery alive.
    if (!_appShutdown.load()) _shuttingDown.store(false);
}

} // namespace leapaper
