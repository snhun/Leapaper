#include "mf_player.h"
#include "settings_store.h"
#include <dxgi1_3.h>
#include <mfreadwrite.h>
#include <algorithm>
#include <cmath>
#include <cstddef>
#include <mutex>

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
            break;
        default:
            break;
        }
        return S_OK;
    }
};

struct MediaFoundationPlayer::SharedCropResult {
    std::mutex mtx;
    uint32_t generation = 0;
    MFVideoNormalizedRect rect{ 0.0f, 0.0f, 1.0f, 1.0f };
};

namespace {

// Classify a BGRA32 pixel as solid black or solid white letterbox/pillarbox bar
static inline bool IsBlackBarPixel(const BYTE* px) {
    return px[0] <= 18 && px[1] <= 18 && px[2] <= 18;
}

static inline bool IsWhiteBarPixel(const BYTE* px) {
    return px[0] >= 238 && px[1] >= 238 && px[2] >= 238;
}

static bool IsRowBar(const BYTE* row, UINT32 w, bool checkWhite) {
    const UINT32 step = std::max<UINT32>(1u, w / 160u);
    UINT32 total = 0, barCount = 0;
    for (UINT32 x = 0; x < w; x += step) {
        const BYTE* px = row + static_cast<size_t>(x) * 4u;
        ++total;
        if (checkWhite ? IsWhiteBarPixel(px) : IsBlackBarPixel(px)) ++barCount;
    }
    return total > 0 && (barCount * 100u >= total * 98u);
}

static bool IsColBar(const BYTE* base, ptrdiff_t pitch, UINT32 h, UINT32 x, bool checkWhite) {
    const UINT32 step = std::max<UINT32>(1u, h / 120u);
    UINT32 total = 0, barCount = 0;
    const size_t xOff = static_cast<size_t>(x) * 4u;
    for (UINT32 y = 0; y < h; y += step) {
        const BYTE* px = base + static_cast<ptrdiff_t>(y) * pitch + xOff;
        ++total;
        if (checkWhite ? IsWhiteBarPixel(px) : IsBlackBarPixel(px)) ++barCount;
    }
    return total > 0 && (barCount * 100u >= total * 98u);
}

static void MeasureFrameBars(const BYTE* base, ptrdiff_t pitch, UINT32 w, UINT32 h,
                             UINT32& outL, UINT32& outT, UINT32& outR, UINT32& outB) {
    const UINT32 maxX = (w * 28u) / 100u;
    const UINT32 maxY = (h * 28u) / 100u;

    auto scanEdge = [&](bool white) {
        UINT32 t = 0, b = 0, l = 0, r = 0;
        while (t < maxY && IsRowBar(base + static_cast<ptrdiff_t>(t) * pitch, w, white)) ++t;
        while (b < maxY && IsRowBar(base + static_cast<ptrdiff_t>(h - 1u - b) * pitch, w, white)) ++b;
        while (l < maxX && IsColBar(base, pitch, h, l, white)) ++l;
        while (r < maxX && IsColBar(base, pitch, h, w - 1u - r, white)) ++r;
        outL = std::max(outL, l);
        outT = std::max(outT, t);
        outR = std::max(outR, r);
        outB = std::max(outB, b);
    };

    outL = outT = outR = outB = 0;
    scanEdge(false); // black bars
    scanEdge(true);  // white bars
}

struct CropProbeArgs {
    std::wstring path;
    HWND notifyHwnd = nullptr;
    uint32_t generation = 0;
    std::shared_ptr<MediaFoundationPlayer::SharedCropResult> result;
};

static DWORD WINAPI BorderCropProbeThreadProc(LPVOID param) {
    std::unique_ptr<CropProbeArgs> args(reinterpret_cast<CropProbeArgs*>(param));
    if (!args || !args->result || args->path.empty()) return 0;

    CoInitializeEx(nullptr, COINIT_MULTITHREADED);

    ComPtr<IMFAttributes> attrs;
    if (SUCCEEDED(MFCreateAttributes(&attrs, 2)) && attrs) {
        attrs->SetUINT32(MF_SOURCE_READER_ENABLE_VIDEO_PROCESSING, TRUE);
    }

    ComPtr<IMFSourceReader> reader;
    if (SUCCEEDED(MFCreateSourceReaderFromURL(args->path.c_str(), attrs.Get(), &reader)) && reader) {
        reader->SetStreamSelection(MF_SOURCE_READER_ALL_STREAMS, FALSE);
        reader->SetStreamSelection(MF_SOURCE_READER_FIRST_VIDEO_STREAM, TRUE);

        ComPtr<IMFMediaType> outType;
        if (SUCCEEDED(MFCreateMediaType(&outType)) && outType) {
            outType->SetGUID(MF_MT_MAJOR_TYPE, MFMediaType_Video);
            outType->SetGUID(MF_MT_SUBTYPE, MFVideoFormat_RGB32);
            reader->SetCurrentMediaType(MF_SOURCE_READER_FIRST_VIDEO_STREAM, nullptr, outType.Get());
        }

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
            UINT32 w = 0, h = 0;
            if (FAILED(reader->GetCurrentMediaType(MF_SOURCE_READER_FIRST_VIDEO_STREAM, &curType)) || !curType ||
                FAILED(MFGetAttributeSize(curType.Get(), MF_MT_FRAME_SIZE, &w, &h)) || w < 64 || h < 64) {
                continue;
            }

            ComPtr<IMFMediaBuffer> buf;
            if (FAILED(sample->ConvertToContiguousBuffer(&buf)) || !buf) continue;

            UINT32 fL = 0, fT = 0, fR = 0, fB = 0;
            bool measured = false;

            ComPtr<IMF2DBuffer> buf2d;
            if (SUCCEEDED(buf.As(&buf2d)) && buf2d) {
                BYTE* scan0 = nullptr;
                LONG pitch = 0;
                if (SUCCEEDED(buf2d->Lock2D(&scan0, &pitch)) && scan0 && pitch != 0) {
                    MeasureFrameBars(scan0, static_cast<ptrdiff_t>(pitch), w, h, fL, fT, fR, fB);
                    buf2d->Unlock2D();
                    measured = true;
                }
            }
            if (!measured) {
                BYTE* data = nullptr;
                DWORD maxLen = 0, curLen = 0;
                if (SUCCEEDED(buf->Lock(&data, &maxLen, &curLen)) && data && curLen >= w * h * 4u) {
                    LONG stride = static_cast<LONG>(MFGetAttributeUINT32(curType.Get(), MF_MT_DEFAULT_STRIDE, w * 4u));
                    if (stride == 0) stride = static_cast<LONG>(w * 4u);
                    const BYTE* topRow = (stride > 0)
                        ? data
                        : (data + static_cast<ptrdiff_t>(h - 1u) * static_cast<ptrdiff_t>(-stride));
                    MeasureFrameBars(topRow, static_cast<ptrdiff_t>(stride), w, h, fL, fT, fR, fB);
                    buf->Unlock();
                    measured = true;
                }
            }

            if (measured) {
                sampledW = w;
                sampledH = h;
                minL = std::min(minL, fL);
                minT = std::min(minT, fT);
                minR = std::min(minR, fR);
                minB = std::min(minB, fB);
                ++validFrames;
            }
        }

        if (validFrames > 0 && sampledW >= 64 && sampledH >= 64) {
            // Ignore tiny <4px noise; add +2px safety shave to remove compressed gray edge seam
            const UINT32 cropL = (minL >= 4u) ? (minL + 2u) : 0u;
            const UINT32 cropR = (minR >= 4u) ? (minR + 2u) : 0u;
            const UINT32 cropT = (minT >= 4u) ? (minT + 2u) : 0u;
            const UINT32 cropB = (minB >= 4u) ? (minB + 2u) : 0u;

            if ((cropL > 0 || cropR > 0 || cropT > 0 || cropB > 0) &&
                (cropL + cropR) * 2u < sampledW && (cropT + cropB) * 2u < sampledH) {
                MFVideoNormalizedRect nr{};
                nr.left   = static_cast<float>(cropL) / static_cast<float>(sampledW);
                nr.top    = static_cast<float>(cropT) / static_cast<float>(sampledH);
                nr.right  = 1.0f - static_cast<float>(cropR) / static_cast<float>(sampledW);
                nr.bottom = 1.0f - static_cast<float>(cropB) / static_cast<float>(sampledH);

                {
                    std::lock_guard<std::mutex> lock(args->result->mtx);
                    args->result->generation = args->generation;
                    args->result->rect = nr;
                }
                if (args->notifyHwnd && IsWindow(args->notifyHwnd)) {
                    PostMessageW(args->notifyHwnd, WM_MF_CROP_READY, static_cast<WPARAM>(args->generation), 0);
                }
            }
        }
    }

    CoUninitialize();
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
    D3D_FEATURE_LEVEL levels[] = { D3D_FEATURE_LEVEL_11_1, D3D_FEATURE_LEVEL_11_0 };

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

    ComPtr<IDXGIDevice> dxgiDevice;
    if (FAILED(_d3dDevice.As(&dxgiDevice))) return false;
    dxgiDevice->SetGPUThreadPriority(-5);
    ComPtr<IDXGIDevice1> dxgiDevice1;
    if (SUCCEEDED(dxgiDevice.As(&dxgiDevice1)) && dxgiDevice1) {
        dxgiDevice1->SetMaximumFrameLatency(1);
    }

    hr = DCompositionCreateDevice(dxgiDevice.Get(), IID_PPV_ARGS(&_dcompDevice));
    if (FAILED(hr)) {
        AppendLog(L"DCompositionCreateDevice failed.");
        return false;
    }
    hr = _dcompDevice->CreateTargetForHwnd(_hostHwnd, TRUE, &_dcompTarget);
    if (FAILED(hr)) return false;
    hr = _dcompDevice->CreateVisual(&_dcompVisual);
    if (FAILED(hr)) return false;
    hr = _dcompTarget->SetRoot(_dcompVisual.Get());
    if (FAILED(hr)) return false;

    UINT resetToken = 0;
    hr = MFCreateDXGIDeviceManager(&resetToken, &_dxgiManager);
    if (FAILED(hr)) return false;
    hr = _dxgiManager->ResetDevice(_d3dDevice.Get(), resetToken);
    if (FAILED(hr)) return false;

    ComPtr<IMFMediaEngineClassFactory> factory;
    hr = CoCreateInstance(CLSID_MFMediaEngineClassFactory, nullptr, CLSCTX_INPROC_SERVER, IID_PPV_ARGS(&factory));
    if (FAILED(hr)) return false;

    ComPtr<IMFAttributes> attrs;
    hr = MFCreateAttributes(&attrs, 4);
    if (FAILED(hr)) return false;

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
        return false;
    }

    hr = _engineEx->EnableWindowlessSwapchainMode(TRUE);
    if (FAILED(hr)) {
        AppendLog(L"EnableWindowlessSwapchainMode failed.");
        return false;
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

bool MediaFoundationPlayer::RecoverIfDeviceLost() {
    if (!_d3dDevice || _d3dDevice->GetDeviceRemovedReason() == S_OK) {
        return false;
    }
    AppendLog(L"D3D11 device lost after fullscreen/standby; rebuilding DirectComposition pipeline.");
    HWND host = _hostHwnd;
    std::wstring savedPath = _currentPath;
    bool savedMuted = _muted;
    int savedVol = _volume;

    Shutdown();
    if (Initialize(host, savedMuted, savedVol) && !savedPath.empty()) {
        LoadFile(savedPath);
        return true;
    }
    return false;
}

bool MediaFoundationPlayer::LoadFile(const std::wstring& path) {
    if (!_engineEx || path.empty()) return false;
    _currentPath = path;
    _lastBoundHandle = nullptr;
    _lastWidth = 0;
    _lastHeight = 0;
    _lastVideoW = 0;
    _lastVideoH = 0;
    _duration = 0.0;
    _contentCrop = { 0.0f, 0.0f, 1.0f, 1.0f };
    const uint32_t gen = ++_loadGeneration;
    _engineEx->CancelTimelineMarkerTimer();

    BSTR bstr = SysAllocString(path.c_str());
    if (!bstr) return false;
    HRESULT hr = _engineEx->SetSource(bstr);
    SysFreeString(bstr);
    if (FAILED(hr)) {
        AppendLog(L"IMFMediaEngine::SetSource failed for: " + path);
        return false;
    }

    _hasVideo.store(true);
    _paused.store(false);
    _engineEx->SetLoop(TRUE);
    _engineEx->Play();
    BindDirectCompositionSurface(true);
    StartBorderCropProbe(path, gen);
    return true;
}

void MediaFoundationPlayer::StartBorderCropProbe(const std::wstring& path, uint32_t generation) {
    if (_shuttingDown.load() || !_cropState || path.empty()) return;
    auto* args = new CropProbeArgs{ path, _hostHwnd, generation, _cropState };
    HANDLE hThread = CreateThread(nullptr, 0, BorderCropProbeThreadProc, args, 0, nullptr);
    if (hThread) {
        SetThreadPriority(hThread, THREAD_PRIORITY_BELOW_NORMAL);
        CloseHandle(hThread);
    } else {
        delete args;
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

void MediaFoundationPlayer::OnLoopMarker() {
    if (_engineEx && !_paused.load() && _hasVideo.load()) {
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
    _engineEx->UpdateVideoStream(&srcRect, &rc, &border);
    _lastWidth = dstW;
    _lastHeight = dstH;
    _lastVideoW = vidW;
    _lastVideoH = vidH;

    HANDLE hSwapchain = nullptr;
    if (SUCCEEDED(_engineEx->GetVideoSwapchainHandle(&hSwapchain)) &&
        hSwapchain != nullptr && hSwapchain != INVALID_HANDLE_VALUE) {
        if (hSwapchain != _lastBoundHandle) {
            _dcompSurface.Reset();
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
    if (!_engineEx || _paused.load() == paused) return;
    _paused.store(paused);
    if (paused) {
        _engineEx->Pause();
    } else if (_hasVideo.load()) {
        if (RecoverIfDeviceLost()) return;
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
    ++_loadGeneration;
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
