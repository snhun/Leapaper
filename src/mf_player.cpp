#include "mf_player.h"
#include "settings_store.h"
#include <dxgi1_3.h>
#include <mfreadwrite.h>
#include <algorithm>
#include <charconv>
#include <cmath>
#include <cstddef>
#include <cstdio>
#include <fstream>
#include <mutex>
#include <unordered_map>

using Microsoft::WRL::ComPtr;

namespace leapaper {

static ComPtr<IDXGIAdapter1> FindAdapterForMonitor(HMONITOR targetMon) {
    ComPtr<IDXGIFactory1> factory;
    if (FAILED(CreateDXGIFactory1(IID_PPV_ARGS(&factory)))) return nullptr;

    for (UINT i = 0; ; ++i) {
        ComPtr<IDXGIAdapter1> adapter;
        if (factory->EnumAdapters1(i, &adapter) == DXGI_ERROR_NOT_FOUND) break;

        DXGI_ADAPTER_DESC1 adesc{};
        if (SUCCEEDED(adapter->GetDesc1(&adesc)) && (adesc.Flags & DXGI_ADAPTER_FLAG_SOFTWARE)) {
            continue;
        }

        for (UINT o = 0; ; ++o) {
            ComPtr<IDXGIOutput> output;
            if (adapter->EnumOutputs(o, &output) == DXGI_ERROR_NOT_FOUND) break;
            DXGI_OUTPUT_DESC odesc{};
            if (SUCCEEDED(output->GetDesc(&odesc)) && odesc.Monitor == targetMon) {
                return adapter;
            }
        }
    }
    return nullptr;
}

class DCompEngineNotify final : public IMFMediaEngineNotify {
    LONG _ref = 1;
    std::atomic<HWND> _notifyHwnd;
public:
    explicit DCompEngineNotify(HWND hwnd) : _notifyHwnd(hwnd) {}

    void Detach() { _notifyHwnd.store(nullptr); }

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
        HWND hwnd = _notifyHwnd.load();
        switch (event) {
        case MF_MEDIA_ENGINE_EVENT_LOADEDMETADATA:
            if (hwnd && IsWindow(hwnd)) PostMessageW(hwnd, WM_MF_META_READY, 0, 0);
            break;
        case MF_MEDIA_ENGINE_EVENT_FORMATCHANGE:
            if (param1 == 0 && hwnd && IsWindow(hwnd)) {
                PostMessageW(hwnd, WM_MF_BIND_SURFACE, 1, 0);
            }
            break;
        case MF_MEDIA_ENGINE_EVENT_FIRSTFRAMEREADY:
            if (hwnd && IsWindow(hwnd)) PostMessageW(hwnd, WM_MF_BIND_SURFACE, 0, 0);
            break;
        case MF_MEDIA_ENGINE_EVENT_TIMELINE_MARKER:
            if (hwnd && IsWindow(hwnd)) PostMessageW(hwnd, WM_MF_LOOP_SEEK, 0, 0);
            break;
        case MF_MEDIA_ENGINE_EVENT_SEEKED:
            if (hwnd && IsWindow(hwnd)) PostMessageW(hwnd, WM_MF_SEEKED, 0, 0);
            break;
        case MF_MEDIA_ENGINE_EVENT_ENDED:
            if (hwnd && IsWindow(hwnd)) PostMessageW(hwnd, WM_MF_ENDED, 0, 0);
            break;
        case MF_MEDIA_ENGINE_EVENT_ERROR:
            AppendLog(L"Media Foundation playback error code: " + std::to_wstring(param1));
            if (hwnd && IsWindow(hwnd)) PostMessageW(hwnd, WM_MF_ERROR, param1, 0);
            break;
        default:
            break;
        }
        return S_OK;
    }
};

struct SharedCropResult {
    std::mutex mtx;
    std::atomic<uint32_t> activeGen{ 0 };
    std::atomic<bool> workerRunning{ false };
    bool hasPendingJob = false;
    std::wstring pendingPath;
    HWND pendingNotifyHwnd = nullptr;
    uint32_t pendingGen = 0;
    uint32_t generation = 0;
    MFVideoNormalizedRect rect{ 0.0f, 0.0f, 1.0f, 1.0f };
};

namespace {

static std::mutex g_cropCacheMtx;
static bool g_cropCacheLoaded = false;
static std::unordered_map<std::string, MFVideoNormalizedRect> g_cropCache;

static std::string BuildCropCacheKey(const std::wstring& path) {
    namespace fs = std::filesystem;
    std::error_code ecSz, ecTime;
    fs::path p(path);
    auto sz = fs::file_size(p, ecSz);
    if (ecSz) return {};
    auto mtime = fs::last_write_time(p, ecTime);
    const long long mtimeTicks = ecTime ? 0LL : static_cast<long long>(mtime.time_since_epoch().count());
    std::string utf8 = WideToUtf8(p.filename().wstring());
    if (utf8.empty()) return {};
    return utf8 + "|" + std::to_string(sz) + "|" + std::to_string(mtimeTicks);
}

static void EnsureCropCacheLoadedLocked() {
    if (g_cropCacheLoaded) return;
    g_cropCacheLoaded = true;
    auto cacheFile = GetDataRoot() / L"config" / L"crop_cache.ini";
    std::ifstream in(cacheFile, std::ios::binary);
    if (!in.is_open()) return;
    std::string line;
    while (std::getline(in, line)) {
        if (!line.empty() && line.back() == '\r') line.pop_back();
        auto eq = line.rfind('=');
        if (eq == std::string::npos) continue;
        std::string key = line.substr(0, eq);
        auto parseFloat = [](const char* p, const char* end, float& outVal) -> const char* {
            auto res = std::from_chars(p, end, outVal);
            return (res.ec == std::errc()) ? res.ptr : nullptr;
        };
        const char* cur = line.c_str() + eq + 1;
        const char* end = line.c_str() + line.size();
        float l = 0.0f, t = 0.0f, r = 1.0f, b = 1.0f;
        if ((cur = parseFloat(cur, end, l)) && cur < end && *cur == ',' &&
            (cur = parseFloat(cur + 1, end, t)) && cur < end && *cur == ',' &&
            (cur = parseFloat(cur + 1, end, r)) && cur < end && *cur == ',' &&
            (cur = parseFloat(cur + 1, end, b)) &&
            l >= 0.0f && t >= 0.0f && r <= 1.0f && b <= 1.0f && (r - l) > 0.2f && (b - t) > 0.2f) {
            g_cropCache[key] = MFVideoNormalizedRect{ l, t, r, b };
        }
    }
}

static bool LookupCropCache(const std::wstring& path, MFVideoNormalizedRect& outRect) {
    std::string key = BuildCropCacheKey(path);
    if (key.empty()) return false;
    std::lock_guard<std::mutex> lock(g_cropCacheMtx);
    EnsureCropCacheLoadedLocked();
    auto it = g_cropCache.find(key);
    if (it == g_cropCache.end()) return false;
    outRect = it->second;
    return true;
}

static void StoreCropCache(const std::wstring& path, const MFVideoNormalizedRect& rect) {
    std::string key = BuildCropCacheKey(path);
    if (key.empty()) return;
    std::lock_guard<std::mutex> lock(g_cropCacheMtx);
    EnsureCropCacheLoadedLocked();
    if (auto it = g_cropCache.find(key); it != g_cropCache.end()) {
        if (std::fabs(it->second.left - rect.left) < 1e-5f &&
            std::fabs(it->second.top - rect.top) < 1e-5f &&
            std::fabs(it->second.right - rect.right) < 1e-5f &&
            std::fabs(it->second.bottom - rect.bottom) < 1e-5f) {
            return;
        }
    } else if (g_cropCache.size() >= 256) {
        g_cropCache.erase(g_cropCache.begin());
    }
    g_cropCache[key] = rect;
    auto cacheFile = GetDataRoot() / L"config" / L"crop_cache.ini";
    auto tmpFile = cacheFile;
    tmpFile += L".tmp";
    {
        std::ofstream out(tmpFile, std::ios::binary | std::ios::trunc);
        if (!out.is_open()) return;
        auto formatFloat = [](char* dst, char* end, float v) -> char* {
            auto res = std::to_chars(dst, end, v, std::chars_format::fixed, 5);
            return (res.ec == std::errc()) ? res.ptr : nullptr;
        };
        char buf[96];
        for (const auto& [k, r] : g_cropCache) {
            char* cur = buf;
            char* end = buf + sizeof(buf) - 1;
            if ((cur = formatFloat(cur, end, r.left)) && cur < end && (*cur++ = ',') &&
                (cur = formatFloat(cur, end, r.top)) && cur < end && (*cur++ = ',') &&
                (cur = formatFloat(cur, end, r.right)) && cur < end && (*cur++ = ',') &&
                (cur = formatFloat(cur, end, r.bottom))) {
                *cur = '\0';
                out << k << "=" << buf << "\n";
            }
        }
        out.flush();
        if (!out.good()) {
            out.close();
            std::error_code ec;
            std::filesystem::remove(tmpFile, ec);
            return;
        }
    }
    bool moved = false;
    for (int attempt = 0; attempt < 3; ++attempt) {
        if (MoveFileExW(tmpFile.c_str(), cacheFile.c_str(), MOVEFILE_REPLACE_EXISTING)) {
            moved = true;
            break;
        }
        Sleep(20);
    }
    if (!moved) {
        std::error_code ec;
        std::filesystem::remove(tmpFile, ec);
    }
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

static DWORD WINAPI BorderCropProbeThreadProc(LPVOID param) {
    std::unique_ptr<CropProbeWorkerArg> arg(reinterpret_cast<CropProbeWorkerArg*>(param));
    if (!arg || !arg->state) return 0;
    auto& state = arg->state;

    HRESULT coHr = CoInitializeEx(nullptr, COINIT_MULTITHREADED);
    HRESULT mfHr = MFStartup(MF_VERSION);

    while (true) {
        std::wstring jobPath;
        HWND jobNotifyHwnd = nullptr;
        uint32_t jobGen = 0;
        {
            std::lock_guard<std::mutex> lock(state->mtx);
            if (!state->hasPendingJob) {
                state->workerRunning.store(false, std::memory_order_release);
                break;
            }
            jobPath = std::move(state->pendingPath);
            jobNotifyHwnd = state->pendingNotifyHwnd;
            jobGen = state->pendingGen;
            state->hasPendingJob = false;
        }

        if (jobPath.empty() || state->activeGen.load() != jobGen) continue;
        if (FAILED(mfHr)) continue;

        ComPtr<IMFAttributes> attrs;
        if (SUCCEEDED(MFCreateAttributes(&attrs, 2)) && attrs) {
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
        if (!reader) continue;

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
            if (state->activeGen.load() != jobGen) break;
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

            ComPtr<IMFMediaBuffer> buf;
            if (FAILED(sample->ConvertToContiguousBuffer(&buf)) || !buf) continue;

            UINT32 fL = 0, fT = 0, fR = 0, fB = 0;
            bool measured = false;
            const size_t minRowBytes = static_cast<size_t>(w) * (isLuma ? 1u : 4u);

            ComPtr<IMF2DBuffer> buf2d;
            if (SUCCEEDED(buf.As(&buf2d)) && buf2d) {
                BYTE* scan0 = nullptr;
                LONG pitch = 0;
                if (SUCCEEDED(buf2d->Lock2D(&scan0, &pitch))) {
                    const size_t absPitch = static_cast<size_t>(pitch < 0 ? -static_cast<int64_t>(pitch) : static_cast<int64_t>(pitch));
                    if (scan0 && absPitch >= minRowBytes) {
                        MeasureFrameBars(scan0, static_cast<ptrdiff_t>(pitch), w, h, isLuma, fL, fT, fR, fB);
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
                            : (data + static_cast<ptrdiff_t>(h - 1u) * static_cast<ptrdiff_t>(-stride));
                        MeasureFrameBars(topRow, static_cast<ptrdiff_t>(stride), w, h, isLuma, fL, fT, fR, fB);
                        measured = true;
                    }
                    buf->Unlock();
                }
            }

            if (measured) {
                if (validFrames > 0 && (w != sampledW || h != sampledH)) {
                    continue; // Skip mismatched resolution frame in variable-res streams
                }
                sampledW = w;
                sampledH = h;
                minL = std::min(minL, fL);
                minT = std::min(minT, fT);
                minR = std::min(minR, fR);
                minB = std::min(minB, fB);
                ++validFrames;
                // Early exit: if frame already has zero borders on all 4 sides, intersection is guaranteed zero
                if (minL == 0 && minT == 0 && minR == 0 && minB == 0) break;
            }
        }

        if (validFrames > 0 && sampledW >= 64 && sampledH >= 64 &&
            state->activeGen.load() == jobGen) {
            // Ignore tiny <4px noise; add +2px safety shave to remove compressed gray edge seam
            const UINT32 cropL = (minL >= 4u) ? (minL + 2u) : 0u;
            const UINT32 cropR = (minR >= 4u) ? (minR + 2u) : 0u;
            const UINT32 cropT = (minT >= 4u) ? (minT + 2u) : 0u;
            const UINT32 cropB = (minB >= 4u) ? (minB + 2u) : 0u;

            MFVideoNormalizedRect nr{ 0.0f, 0.0f, 1.0f, 1.0f };
            bool hasCrop = false;
            if ((cropL > 0 || cropR > 0 || cropT > 0 || cropB > 0) &&
                (cropL + cropR) * 2u < sampledW && (cropT + cropB) * 2u < sampledH) {
                nr.left   = static_cast<float>(cropL) / static_cast<float>(sampledW);
                nr.top    = static_cast<float>(cropT) / static_cast<float>(sampledH);
                nr.right  = 1.0f - static_cast<float>(cropR) / static_cast<float>(sampledW);
                nr.bottom = 1.0f - static_cast<float>(cropB) / static_cast<float>(sampledH);
                hasCrop = true;
            }
            StoreCropCache(jobPath, nr);
            if (hasCrop) {
                {
                    std::lock_guard<std::mutex> lock(state->mtx);
                    state->generation = jobGen;
                    state->rect = nr;
                }
                if (jobNotifyHwnd && IsWindow(jobNotifyHwnd)) {
                    PostMessageW(jobNotifyHwnd, WM_MF_CROP_READY, static_cast<WPARAM>(jobGen), 0);
                }
            }
        }
    }

    if (SUCCEEDED(mfHr)) MFShutdown();
    if (SUCCEEDED(coHr)) CoUninitialize();
    HeapCompact(GetProcessHeap(), 0);
    return 0;
}

} // namespace

MediaFoundationPlayer::MediaFoundationPlayer() = default;

MediaFoundationPlayer::~MediaFoundationPlayer() {
    Shutdown();
}

bool MediaFoundationPlayer::Initialize(HWND hostHwnd, bool muted, int volume) {
    if (_initialized) return true;
    _hostHwnd = hostHwnd;
    _muted = muted;
    _volume = std::clamp(volume, 0, 100);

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
        return false;
    }

    ComPtr<ID3D10Multithread> mt;
    if (SUCCEEDED(_d3dDevice.As(&mt))) mt->SetMultithreadProtected(TRUE);

    auto failInit = [this]() {
        Shutdown();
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
    hr = MFCreateAttributes(&attrs, 4);
    if (FAILED(hr)) return failInit();

    _notify.Reset();
    _notify.Attach(new DCompEngineNotify(_hostHwnd));
    attrs->SetUnknown(MF_MEDIA_ENGINE_CALLBACK, _notify.Get());
    attrs->SetUnknown(MF_MEDIA_ENGINE_DXGI_MANAGER, _dxgiManager.Get());

    // Use standard buffered hardware playback (no REAL_TIME_MODE) so DWM/UI stays completely smooth
    // and native SetLoop(TRUE) pre-rolls frame 0 without flushing the decoder pipeline.
    ComPtr<IMFMediaEngine> baseEngine;
    hr = factory->CreateInstance(0, attrs.Get(), &baseEngine);
    if (FAILED(hr) || FAILED(baseEngine.As(&_engineEx))) {
        AppendLog(L"IMFMediaEngineEx creation failed.");
        return failInit();
    }

    hr = _engineEx->EnableWindowlessSwapchainMode(TRUE);
    if (FAILED(hr)) {
        AppendLog(L"EnableWindowlessSwapchainMode failed.");
        return failInit();
    }

    _engineEx->EnableTimeUpdateTimer(FALSE);
    _engineEx->SetPreload(MF_MEDIA_ENGINE_PRELOAD_AUTOMATIC);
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
    std::wstring savedPath = _currentPath;
    bool savedMuted = _muted;
    int savedVol = _volume;
    bool savedPaused = _paused.load();

    Shutdown();
    if (!Initialize(newHostHwnd, savedMuted, savedVol)) return false;
    if (!savedPath.empty()) {
        LoadFile(savedPath, savedPaused);
    }
    return true;
}

bool MediaFoundationPlayer::RecreateDCompTarget() {
    if (!_initialized || !_hostHwnd || !IsWindow(_hostHwnd)) return false;
    if (RecoverIfDeviceLost()) return true;
    if (!_dcompDevice || !_dcompVisual) return false;

    _dcompTarget.Reset();
    if (FAILED(_dcompDevice->CreateTargetForHwnd(_hostHwnd, TRUE, &_dcompTarget))) {
        return RebindHost(_hostHwnd);
    }
    if (FAILED(_dcompTarget->SetRoot(_dcompVisual.Get()))) {
        return RebindHost(_hostHwnd);
    }
    _lastBoundHandle = nullptr;
    BindDirectCompositionSurface(true);
    return true;
}

bool MediaFoundationPlayer::RecoverIfDeviceLost() {
    if (!_d3dDevice || _d3dDevice->GetDeviceRemovedReason() == S_OK) {
        return false;
    }
    AppendLog(L"D3D11 device lost after fullscreen/standby; rebuilding DirectComposition pipeline.");
    HWND host = _hostHwnd;
    std::wstring savedPath = _currentPath;
    bool savedMuted = _muted;
    int savedVol = _volume;
    bool savedPaused = _paused.load();

    Shutdown();
    if (!Initialize(host, savedMuted, savedVol)) {
        return false;
    }
    if (!savedPath.empty()) {
        LoadFile(savedPath, savedPaused);
    }
    return true;
}

void MediaFoundationPlayer::OnPlaybackError() {
    if (_shuttingDown.load() || !_d3dDevice) return;
    if (_d3dDevice->GetDeviceRemovedReason() == S_OK) return;
    const ULONGLONG now = GetTickCount64();
    if (now - _lastErrorRecoverTick < 5000u) {
        if (++_consecutiveErrorRecovers > 2u) return;
    } else {
        _consecutiveErrorRecovers = 1u;
    }
    _lastErrorRecoverTick = now;
    RecoverIfDeviceLost();
}

void MediaFoundationPlayer::UpdateCurrentPath(const std::wstring& newPath) {
    if (!newPath.empty()) {
        _currentPath = newPath;
    }
}

bool MediaFoundationPlayer::LoadFile(const std::wstring& path, bool startPaused) {
    if (!_engineEx || path.empty()) return false;
    _lastBoundHandle = nullptr;
    _lastWidth = 0;
    _lastHeight = 0;
    _lastVideoW = 0;
    _lastVideoH = 0;
    _duration = 0.0;
    _contentCrop = { 0.0f, 0.0f, 1.0f, 1.0f };
    const uint32_t gen = ++_loadGeneration;
    if (_cropState) _cropState->activeGen.store(gen);
    if (LookupCropCache(path, _contentCrop)) {
        _probedGeneration = gen;
    }
    _engineEx->CancelTimelineMarkerTimer();
    _engineEx->SetAutoPlay(startPaused ? FALSE : TRUE);

    BSTR bstr = SysAllocString(path.c_str());
    if (!bstr) return false;
    HRESULT hr = _engineEx->SetSource(bstr);
    SysFreeString(bstr);
    if (FAILED(hr)) {
        _hasVideo.store(false);
        AppendLog(L"IMFMediaEngine::SetSource failed for: " + path);
        return false;
    }

    _currentPath = path;
    _hasVideo.store(true);
    _paused.store(startPaused);
    _engineEx->SetLoop(TRUE);
    if (startPaused) {
        _engineEx->Pause();
    } else {
        _engineEx->Play();
    }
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
        std::lock_guard<std::mutex> lock(_cropState->mtx);
        _cropState->pendingPath = path;
        _cropState->pendingNotifyHwnd = _hostHwnd;
        _cropState->pendingGen = generation;
        _cropState->hasPendingJob = true;
        if (!_cropState->workerRunning.load(std::memory_order_acquire)) {
            _cropState->workerRunning.store(true, std::memory_order_release);
            shouldSpawn = true;
        }
    }
    if (shouldSpawn) {
        auto* arg = new CropProbeWorkerArg{ _cropState };
        HANDLE hThread = CreateThread(nullptr, 0, BorderCropProbeThreadProc, arg, 0, nullptr);
        if (hThread) {
            SetThreadPriority(hThread, THREAD_PRIORITY_BELOW_NORMAL);
            _cropProbeThreads.push_back(hThread);
        } else {
            {
                std::lock_guard<std::mutex> lock(_cropState->mtx);
                _cropState->hasPendingJob = false;
                _cropState->workerRunning.store(false, std::memory_order_release);
            }
            delete arg;
        }
    }
}

void MediaFoundationPlayer::OnCropReady(uint32_t generation) {
    if (_shuttingDown.load() || !_cropState || generation != _loadGeneration.load()) return;
    MFVideoNormalizedRect nr{ 0.0f, 0.0f, 1.0f, 1.0f };
    {
        std::lock_guard<std::mutex> lock(_cropState->mtx);
        if (_cropState->generation != generation) return;
        nr = _cropState->rect;
    }
    _contentCrop = nr;
    BindDirectCompositionSurface(true);
}

void MediaFoundationPlayer::ArmPreEosLoopMarker() {
    if (!_engineEx || !std::isfinite(_duration) || _duration <= 0.5) return;
    double target = std::max(0.1, _duration - 0.10);
    _engineEx->SetTimelineMarkerTimer(target);
}

void MediaFoundationPlayer::OnMetadataReady() {
    if (!_engineEx) return;
    _duration = _engineEx->GetDuration();
    ArmPreEosLoopMarker();
    BindDirectCompositionSurface(true);
}

void MediaFoundationPlayer::OnFirstFrameReady() {
    // Only reset device-lost recovery throttle once a frame actually decodes and renders (P0-6)
    _consecutiveErrorRecovers = 0;
    BindDirectCompositionSurface(true);
    const uint32_t gen = _loadGeneration.load();
    if (_probedGeneration != gen && !_currentPath.empty()) {
        _probedGeneration = gen;
        StartBorderCropProbe(_currentPath, gen);
    }
}

void MediaFoundationPlayer::OnLoopMarker() {
    if (_engineEx && !_paused.load() && _hasVideo.load() && std::isfinite(_duration) && _duration > 0.5) {
        _engineEx->SetCurrentTimeEx(0.0, MF_MEDIA_ENGINE_SEEK_MODE_APPROXIMATE);
    }
}

void MediaFoundationPlayer::OnSeekCompleted() {
    if (_engineEx && !_paused.load() && _hasVideo.load() && std::isfinite(_duration) && _duration > 0.5) {
        double now = _engineEx->GetCurrentTime();
        if (std::isfinite(now) && now < _duration * 0.75) {
            ArmPreEosLoopMarker();
        }
    }
}

void MediaFoundationPlayer::OnPlaybackEnded() {
    if (_engineEx && !_paused.load() && _hasVideo.load()) {
        _engineEx->SetCurrentTimeEx(0.0, MF_MEDIA_ENGINE_SEEK_MODE_APPROXIMATE);
        _engineEx->Play();
        ArmPreEosLoopMarker();
    }
}

void MediaFoundationPlayer::BindDirectCompositionSurface(bool forceUpdate) {
    if (!_engineEx || !_dcompDevice || !_dcompVisual || !_hostHwnd) return;

    RECT rc{};
    GetClientRect(_hostHwnd, &rc);
    const LONG dstW = rc.right - rc.left;
    const LONG dstH = rc.bottom - rc.top;
    if (dstW <= 0 || dstH <= 0) return;

    DWORD vidW = 0, vidH = 0;
    if (FAILED(_engineEx->GetNativeVideoSize(&vidW, &vidH))) {
        vidW = 0;
        vidH = 0;
    }

    if (!forceUpdate && _lastBoundHandle != nullptr &&
        dstW == _lastWidth && dstH == _lastHeight &&
        vidW == _lastVideoW && vidH == _lastVideoH) {
        return;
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

    MFARGB border{ 0, 0, 0, 0 };
    if (SUCCEEDED(_engineEx->UpdateVideoStream(&srcRect, &rc, &border))) {
        _lastWidth = dstW;
        _lastHeight = dstH;
        _lastVideoW = vidW;
        _lastVideoH = vidH;
    }

    HANDLE hSwapchain = nullptr;
    if (SUCCEEDED(_engineEx->GetVideoSwapchainHandle(&hSwapchain)) &&
        hSwapchain != nullptr && hSwapchain != INVALID_HANDLE_VALUE) {
        if (hSwapchain != _lastBoundHandle) {
            _dcompSurface.Reset();
            _lastBoundHandle = nullptr;
            if (SUCCEEDED(_dcompDevice->CreateSurfaceFromHandle(hSwapchain, &_dcompSurface))) {
                _dcompVisual->SetContent(_dcompSurface.Get());
                _lastBoundHandle = hSwapchain;
            }
        }
        _dcompDevice->Commit();
    } else if (forceUpdate) {
        _dcompDevice->Commit();
    }
}

void MediaFoundationPlayer::CommitSurface() {
    if (_dcompDevice) _dcompDevice->Commit();
}

void MediaFoundationPlayer::TrimGpuMemory() {
    if (!_d3dDevice) return;
    ComPtr<IDXGIDevice3> dxgi3;
    if (SUCCEEDED(_d3dDevice.As(&dxgi3))) {
        dxgi3->Trim();
    }
}

void MediaFoundationPlayer::SetPaused(bool paused) {
    if (_paused.exchange(paused) == paused) return;
    if (!_engineEx) return;
    if (paused) {
        _engineEx->Pause();
    } else if (_hasVideo.load()) {
        if (RecoverIfDeviceLost()) return;
        if (!_engineEx) return;
        _engineEx->Play();
        BindDirectCompositionSurface(true);
        ArmPreEosLoopMarker();
    }
}

void MediaFoundationPlayer::SetMuted(bool muted) {
    if (_muted == muted) return;
    _muted = muted;
    if (_engineEx) _engineEx->SetMuted(muted ? TRUE : FALSE);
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
    _shuttingDown.store(true);
    const uint32_t nextGen = ++_loadGeneration;
    if (_cropState) {
        _cropState->activeGen.store(nextGen);
        std::lock_guard<std::mutex> lock(_cropState->mtx);
        _cropState->hasPendingJob = false;
    }
    if (!_cropProbeThreads.empty()) {
        const DWORD count = static_cast<DWORD>(std::min<size_t>(_cropProbeThreads.size(), MAXIMUM_WAIT_OBJECTS));
        WaitForMultipleObjects(count, _cropProbeThreads.data(), TRUE, 1500);
        for (HANDLE h : _cropProbeThreads) {
            if (h) CloseHandle(h);
        }
        _cropProbeThreads.clear();
    }
    _hasVideo.store(false);
    _paused.store(true);
    if (_notify) {
        _notify->Detach();
        _notify.Reset();
    }
    if (_engineEx) {
        _engineEx->CancelTimelineMarkerTimer();
        _engineEx->Shutdown();
        _engineEx.Reset();
    }
    _dcompSurface.Reset();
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
}

} // namespace leapaper
