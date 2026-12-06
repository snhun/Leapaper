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
static constexpr UINT WM_MF_LOOP_MARKER  = WM_APP + 13;
static constexpr UINT WM_MF_SEEKED       = WM_APP + 14;
static constexpr UINT WM_MF_CROP_READY   = WM_APP + 15;
static constexpr UINT WM_MF_ERROR        = WM_APP + 16;

class DCompEngineNotify;
class ISeamlessLoopExtension;
struct SharedCropResult;

// Short-lived helper entry point invoked via `Leapaper.exe --probe-crop <path>` so mfreadwrite.dll
// and software decode frame buffers never remain resident in the main wallpaper process.
int RunBorderCropProbeSubprocess(const std::wstring& path);

class MediaFoundationPlayer {
public:
    MediaFoundationPlayer();
    ~MediaFoundationPlayer();

    bool Initialize(HWND hostHwnd, bool muted, int volume);
    bool RebindHost(HWND newHostHwnd);
    bool RecreateDCompTarget();
    bool LoadFile(const std::wstring& path, bool startPaused = false);
    void UpdateCurrentPath(const std::wstring& newPath);
    void OnMetadataReady(uint32_t eventGen = 0);
    void OnFirstFrameReady(uint32_t eventGen = 0);
    void OnPlaybackEnded(uint32_t eventGen = 0);
    void OnLoopMarker(uint32_t eventGen = 0);
    void OnSeekCompleted(uint32_t eventGen = 0);
    void OnCropReady(uint32_t generation);
    void OnPlaybackError(uint32_t eventGen = 0);
    bool BindDirectCompositionSurface(bool forceUpdate = false, uint32_t eventGen = 0);
    void CommitSurface();
    void SetPaused(bool paused);
    void SetMuted(bool muted);
    void SetVolume(int volume);
    void OnResize();
    void TrimGpuMemory();
    void Shutdown();
    // Idle variant of Shutdown(): drops the current source, its remembered path and the GPU/Media
    // Foundation pipeline while the player stays reusable - _appShutdown is never latched. The next
    // Initialize()/LoadFile() starts from a clean pipeline, and because _currentPath is cleared no
    // later rebuild or host re-attach can restore the source the caller has just dropped. Use this
    // for "give the resources back, keep running" (failed source, startup without playback);
    // Shutdown() stays reserved for real application exit.
    void ClearSource();

    // Read-only status for callers that must wait for real output before touching system state.
    // Both are per-load and thread-safe; semantics are documented in mf_player.cpp.
    bool HasPresentedFrame() const;
    bool IsSourceFailed() const;
    // Query on the host thread from the low-rate watchdog; no pipeline work happens here.
    bool NeedsPipelineRecovery() const;

private:
    bool HasLostDevice() const;
    bool RecoverIfDeviceLost();
    bool RetargetComposition(HWND newHostHwnd);
    bool RebuildPipeline(HWND hostHwnd);
    bool TryRestartPlayback();
    void TearDown();
    void SyncAudioStreamSelection();
    void ArmLoopMarker();
    void CancelLoopMarker();
    void MaybeStartBorderCropProbe();
    void StartBorderCropProbe(const std::wstring& path, uint32_t generation);

    bool IsSeamlessLoopFallbackPath(const std::wstring& path) const;
    void RememberSeamlessLoopFallback(const std::wstring& path);
    bool IsStaleEventGen(uint32_t eventGen) const;

    HWND _hostHwnd = nullptr;
    bool _initialized = false;
    bool _metadataReady = false;
    std::atomic<bool> _paused{ false };
    bool _muted = true;
    int _volume = 35;
    std::atomic<bool> _hasVideo{ false };
    // Per-load status: cleared when a new source is loaded, advanced by Media Foundation events.
    std::atomic<bool> _presentedFrame{ false };
    std::atomic<bool> _sourceFailed{ false };
    std::wstring _currentPath;
    HANDLE _lastBoundHandle = nullptr;
    LONG _lastWidth = 0;
    LONG _lastHeight = 0;
    DWORD _lastVideoW = 0;
    DWORD _lastVideoH = 0;
    std::atomic<uint32_t> _loadGeneration{ 0 };
    uint32_t _probedGeneration = 0;
    uint32_t _cropResolvedGen = 0;
    bool _cropNeedsBind = false;
    uint32_t _endedFallbackLoggedGen = 0;
    double _loopMarkerTime = 0.0;
    ULONGLONG _lastErrorRecoverTick = 0;
    ULONGLONG _lastRestartAttemptTick = 0;
    uint8_t _consecutiveErrorRecovers = 0;
    std::atomic<bool> _shuttingDown{ false };
    // Set only by the public Shutdown() (application teardown). Internal rebuilds use TearDown(),
    // which must not permanently disable recovery/surface work the way an app exit does.
    std::atomic<bool> _appShutdown{ false };
    bool _mfStarted = false;
    MFVideoNormalizedRect _contentCrop{ 0.0f, 0.0f, 1.0f, 1.0f };
    std::shared_ptr<SharedCropResult> _cropState;
    std::vector<HANDLE> _cropProbeThreads;
    std::vector<std::wstring> _seamlessFallbackPaths;
    bool _seamlessLoopForLoad = false;

    Microsoft::WRL::ComPtr<ID3D11Device> _d3dDevice;
    Microsoft::WRL::ComPtr<IMFDXGIDeviceManager> _dxgiManager;
    Microsoft::WRL::ComPtr<IDCompositionDevice> _dcompDevice;
    Microsoft::WRL::ComPtr<IDCompositionTarget> _dcompTarget;
    Microsoft::WRL::ComPtr<IDCompositionVisual> _dcompVisual;
    Microsoft::WRL::ComPtr<IDCompositionScaleTransform> _dcompScale;
    Microsoft::WRL::ComPtr<IUnknown> _dcompSurface;
    Microsoft::WRL::ComPtr<DCompEngineNotify> _notify;
    Microsoft::WRL::ComPtr<ISeamlessLoopExtension> _loopExtension;
    Microsoft::WRL::ComPtr<IMFMediaEngineEx> _engineEx;
};

} // namespace leapaper
