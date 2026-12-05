#pragma once
#include <string>
#include <vector>

namespace leapaper {

struct CodecStatus {
    std::wstring name;
    bool installed = false;
    std::wstring storeProductId;
    bool freeViaWinget = true;
    bool detected = true;
};

struct CodecCheckResult {
    std::vector<CodecStatus> codecs;
    bool unavailable = false;
    bool allInstalled() const {
        if (codecs.empty()) return false;
        for (const auto& c : codecs) if (!c.detected || !c.installed) return false;
        return true;
    }
    bool hasMissing() const {
        for (const auto& c : codecs) if (c.detected && !c.installed) return true;
        return false;
    }
};

// Media Foundation, DirectComposition, D3D11 and DXGI are delay-loaded (CMakeLists /DELAYLOAD:...).
// On a system that lacks them (Windows N before the Media Feature Pack, stripped LTSC images) the
// first call into such a DLL raises a delay-load SEH exception instead of returning an HRESULT, so
// an HRESULT check cannot guard it. Probe System32 for the files first: this only stats paths, so a
// taskbar-only session still never loads Media Foundation or D3D.
struct VideoRuntime {
    bool mfplat = false;       // mfplat.dll: MFStartup and every IMF* object
    bool mfreadwrite = false;  // mfreadwrite.dll: IMFSourceReader, used by the border-crop helper
    bool d3d11 = false;        // d3d11.dll
    bool dxgi = false;         // dxgi.dll: adapter/output enumeration
    bool dcomp = false;        // dcomp.dll: windowless-swapchain presentation
    bool CanPlay() const { return mfplat && d3d11 && dxgi && dcomp; }
    bool CanProbe() const { return mfplat && mfreadwrite; }
};
VideoRuntime ProbeVideoRuntime();
// First file required by VideoRuntime::CanPlay() that is missing, or nullptr when all are present.
const wchar_t* MissingPlaybackRuntimeFile(const VideoRuntime& runtime);

CodecCheckResult CheckVideoCodecs();
bool InstallMissingCodecs(const CodecCheckResult& result);

} // namespace leapaper
