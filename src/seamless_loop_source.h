#pragma once
#include <windows.h>
#include <mfmediaengine.h>
#include <wrl/client.h>
#include <cstdint>

namespace leapaper {

// Media Engine extension that wraps seekable local video sources in a zero-copy continuous-timeline
// IMFMediaSource. At the end of each pass, only the underlying demuxer seeks back to 0 while the
// hardware decoder, DirectComposition swapchain and presentation clock keep running uninterrupted —
// eliminating both the end-of-clip seek stall and the tail-frame truncation of early-seek looping
// with virtually zero extra memory.
class ISeamlessLoopExtension : public IMFMediaEngineExtension {
public:
    virtual void SetEnabled(bool enabled, uint32_t loadGen) noexcept = 0;
    virtual bool WasWrappedForLoad(uint32_t loadGen) const noexcept = 0;
    virtual void ResetLastLoadFlag() noexcept = 0;
};

Microsoft::WRL::ComPtr<ISeamlessLoopExtension> CreateSeamlessLoopExtension();

} // namespace leapaper
