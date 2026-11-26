#pragma once
#include <windows.h>
#include <d3d11.h>
#include <dcomp.h>
#include <mfapi.h>
#include <mfmediaengine.h>
#include <wrl/client.h>
#include <atomic>
#include <memory>
#include <string>
#include <vector>

namespace leapaper {

static constexpr UINT WM_MF_BIND_SURFACE = WM_APP + 10;
static constexpr UINT WM_MF_META_READY   = WM_APP + 11;
static constexpr UINT WM_MF_ENDED        = WM_APP + 12;
static constexpr UINT WM_MF_LOOP_SEEK    = WM_APP + 13;
static constexpr UINT WM_MF_SEEKED       = WM_APP + 14;
static constexpr UINT WM_MF_CROP_READY   = WM_APP + 15;
static constexpr UINT WM_MF_ERROR        = WM_APP + 16;

class DCompEngineNotify;
struct SharedCropResult;

class MediaFoundationPlayer {
public:
    MediaFoundationPlayer();
    ~MediaFoundationPlayer();

    bool Initialize(HWND hostHwnd, bool muted, int volume);
    bool RebindHost(HWND newHostHwnd);
    bool RecreateDCompTarget();
    bool LoadFile(const std::wstring& path, bool startPaused = false);
    void UpdateCurrentPath(const std::wstring& newPath);
    void OnMetadataReady();
    void OnFirstFrameReady();
    void OnPlaybackEnded();
    void OnLoopMarker();
    void OnSeekCompleted();
    void OnCropReady(uint32_t generation);
    void OnPlaybackError();
    void BindDirectCompositionSurface(bool forceUpdate = false);
    void CommitSurface();
    void SetPaused(bool paused);
    void SetMuted(bool muted);
    void SetVolume(int volume);
    void OnResize();
    void TrimGpuMemory();
    void Shutdown();

private:
    bool RecoverIfDeviceLost();
    void ArmPreEosLoopMarker();
    void StartBorderCropProbe(const std::wstring& path, uint32_t generation);

    HWND _hostHwnd = nullptr;
    bool _initialized = false;
    std::atomic<bool> _paused{ false };
    bool _muted = true;
    int _volume = 35;
    std::atomic<bool> _hasVideo{ false };
    std::wstring _currentPath;
    double _duration = 0.0;
    HANDLE _lastBoundHandle = nullptr;
    LONG _lastWidth = 0;
    LONG _lastHeight = 0;
    DWORD _lastVideoW = 0;
    DWORD _lastVideoH = 0;
    std::atomic<uint32_t> _loadGeneration{ 0 };
    uint32_t _probedGeneration = 0;
    ULONGLONG _lastErrorRecoverTick = 0;
    uint8_t _consecutiveErrorRecovers = 0;
    std::atomic<bool> _shuttingDown{ false };
    MFVideoNormalizedRect _contentCrop{ 0.0f, 0.0f, 1.0f, 1.0f };
    std::shared_ptr<SharedCropResult> _cropState;
    std::vector<HANDLE> _cropProbeThreads;

    Microsoft::WRL::ComPtr<ID3D11Device> _d3dDevice;
    Microsoft::WRL::ComPtr<IMFDXGIDeviceManager> _dxgiManager;
    Microsoft::WRL::ComPtr<IDCompositionDevice> _dcompDevice;
    Microsoft::WRL::ComPtr<IDCompositionTarget> _dcompTarget;
    Microsoft::WRL::ComPtr<IDCompositionVisual> _dcompVisual;
    Microsoft::WRL::ComPtr<IUnknown> _dcompSurface;
    Microsoft::WRL::ComPtr<DCompEngineNotify> _notify;
    Microsoft::WRL::ComPtr<IMFMediaEngineEx> _engineEx;
};

} // namespace leapaper
