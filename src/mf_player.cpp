#include "mf_player.h"
#include "settings_store.h"
#include <dxgi1_3.h>
#include <algorithm>
#include <cmath>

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
    return true;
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

    // Center-crop ("cover") normalized source rect so any video aspect ratio fills the
    // monitor edge-to-edge without black pillarbox/letterbox bars or distortion.
    MFVideoNormalizedRect srcRect{ 0.0f, 0.0f, 1.0f, 1.0f };
    if (vidW > 0 && vidH > 0) {
        const double videoAspect = static_cast<double>(vidW) / static_cast<double>(vidH);
        const double screenAspect = static_cast<double>(dstW) / static_cast<double>(dstH);
        if (videoAspect > screenAspect * 1.001) {
            const float keepW = static_cast<float>(screenAspect / videoAspect);
            const float margin = (1.0f - keepW) * 0.5f;
            srcRect.left = margin;
            srcRect.right = 1.0f - margin;
        } else if (screenAspect > videoAspect * 1.001) {
            const float keepH = static_cast<float>(videoAspect / screenAspect);
            const float margin = (1.0f - keepH) * 0.5f;
            srcRect.top = margin;
            srcRect.bottom = 1.0f - margin;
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
