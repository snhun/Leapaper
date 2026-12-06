#include "codec_checker.h"
#include "settings_store.h"
#include <windows.h>
#include <shellapi.h>
#include <mfapi.h>
#include <optional>

namespace leapaper {

static constexpr GUID kSubtypeAV1  = { 0x31305641, 0x0000, 0x0010, { 0x80, 0x00, 0x00, 0xAA, 0x00, 0x38, 0x9B, 0x71 } };
static constexpr GUID kSubtypeVP90 = { 0x30395056, 0x0000, 0x0010, { 0x80, 0x00, 0x00, 0xAA, 0x00, 0x38, 0x9B, 0x71 } };

static std::optional<bool> HasMfVideoDecoder(const GUID& subtype) {
    MFT_REGISTER_TYPE_INFO inType{};
    inType.guidMajorType = MFMediaType_Video;
    inType.guidSubtype = subtype;

    IMFActivate** activates = nullptr;
    UINT32 count = 0;
    HRESULT hr = MFTEnumEx(
        MFT_CATEGORY_VIDEO_DECODER,
        MFT_ENUM_FLAG_SYNCMFT | MFT_ENUM_FLAG_ASYNCMFT | MFT_ENUM_FLAG_HARDWARE | MFT_ENUM_FLAG_LOCALMFT | MFT_ENUM_FLAG_SORTANDFILTER,
        &inType, nullptr, &activates, &count);

    if (activates) {
        for (UINT32 i = 0; i < count; ++i) {
            if (activates[i]) activates[i]->Release();
        }
        CoTaskMemFree(activates);
    }
    if (FAILED(hr)) return std::nullopt;
    return count > 0;
}

static bool IsWingetAvailable() {
    return SearchPathW(nullptr, L"winget.exe", nullptr, 0, nullptr, nullptr) != 0;
}

static bool HasSystemDll(const std::wstring& systemDir, const wchar_t* name) {
    const std::wstring fullPath = systemDir + L"\\" + name;
    const DWORD attrs = GetFileAttributesW(fullPath.c_str());
    return attrs != INVALID_FILE_ATTRIBUTES && (attrs & FILE_ATTRIBUTE_DIRECTORY) == 0;
}

VideoRuntime ProbeVideoRuntime() {
    VideoRuntime runtime;
    wchar_t systemDir[MAX_PATH]{};
    const UINT length = GetSystemDirectoryW(systemDir, ARRAYSIZE(systemDir));
    // A truncated or failed System32 lookup must not be mistaken for "everything present".
    if (length == 0 || length >= ARRAYSIZE(systemDir)) return runtime;
    const std::wstring dir(systemDir, length);
    runtime.mfplat = HasSystemDll(dir, L"mfplat.dll");
    runtime.mfreadwrite = HasSystemDll(dir, L"mfreadwrite.dll");
    runtime.d3d11 = HasSystemDll(dir, L"d3d11.dll");
    runtime.dxgi = HasSystemDll(dir, L"dxgi.dll");
    runtime.dcomp = HasSystemDll(dir, L"dcomp.dll");
    return runtime;
}

const wchar_t* MissingPlaybackRuntimeFile(const VideoRuntime& runtime) {
    if (!runtime.mfplat) return L"mfplat.dll";
    if (!runtime.d3d11) return L"d3d11.dll";
    if (!runtime.dxgi) return L"dxgi.dll";
    if (!runtime.dcomp) return L"dcomp.dll";
    return nullptr;
}

CodecCheckResult CheckVideoCodecs() {
    CodecCheckResult result;
    // Probing the runtime first keeps MFStartup from raising an uncatchable delay-load exception on
    // Windows N (see VideoRuntime).
    if (!ProbeVideoRuntime().mfplat) {
        result.codecs = {
            { L"Media Feature Pack (H.264)", false, L"", false, true },
        };
        AppendLog(L"Codec check: Media Foundation runtime (mfplat.dll) is missing; "
                  L"Windows N needs the Media Feature Pack.");
        return result;
    }
    if (FAILED(MFStartup(MF_VERSION))) {
        result.unavailable = true;
        return result;
    }
    const auto h264 = HasMfVideoDecoder(MFVideoFormat_H264);
    const auto hevc = HasMfVideoDecoder(MFVideoFormat_HEVC);
    const auto av1 = HasMfVideoDecoder(kSubtypeAV1);
    const auto vp9 = HasMfVideoDecoder(kSubtypeVP90);
    MFShutdown();
    // A failed enumeration is unknown, not proof that the codec is absent.
    result.codecs = {
        { L"H.264 (MP4)", h264.value_or(false), L"", false, h264.has_value() },
        { L"HEVC (H.265)", hevc.value_or(false), L"9N4WGH0Z6VHQ", false, hevc.has_value() },
        { L"AV1", av1.value_or(false), L"9MVZQVXJBQ9V", true, av1.has_value() },
        { L"VP9 (WebM)", vp9.value_or(false), L"9N4D0MSMP0PT", true, vp9.has_value() },
    };
    // "Unavailable" is reserved for "the platform could not answer at all".
    result.unavailable = !h264 && !hevc && !av1 && !vp9;
    return result;
}

// ShellExecuteW reports success as a value greater than 32; anything else is a silent no-op for the
// user (Store and ms-settings protocols are routinely blocked on managed images). Leave a trace so
// "install button does nothing" can be diagnosed from the log.
static bool OpenExternal(const wchar_t* target, const wchar_t* what) {
    const auto result = reinterpret_cast<INT_PTR>(
        ShellExecuteW(nullptr, L"open", target, nullptr, nullptr, SW_SHOWNORMAL));
    if (result > 32) return true;
    AppendLog(std::wstring(L"Codec setup: could not open ") + what + L" (" + target +
              L"), ShellExecute returned " + std::to_wstring(static_cast<long long>(result)) + L".");
    return false;
}

static bool IsValidStoreProductId(const std::wstring& id) {
    if (id.empty() || id.size() > 32) return false;
    for (wchar_t ch : id) {
        const bool ok = (ch >= L'0' && ch <= L'9') || (ch >= L'A' && ch <= L'Z') || (ch >= L'a' && ch <= L'z');
        if (!ok) return false;
    }
    return true;
}

bool InstallMissingCodecs(const CodecCheckResult& result) {
    std::vector<std::wstring> wingetIds;
    std::vector<std::wstring> storeOnlyIds;
    bool anyLaunched = false;
    bool needMediaFeaturePack = false;
    bool needVp9 = false;

    for (const auto& c : result.codecs) {
        if (!c.detected || c.installed) continue;
        if (c.storeProductId.empty()) {
            needMediaFeaturePack = true;
            continue;
        }
        if (!IsValidStoreProductId(c.storeProductId)) continue;
        if (c.freeViaWinget) {
            wingetIds.push_back(c.storeProductId);
            if (c.storeProductId == L"9N4D0MSMP0PT") {
                needVp9 = true;
            }
        } else {
            storeOnlyIds.push_back(c.storeProductId);
        }
    }

    if (!wingetIds.empty()) {
        // Web Media Extensions (9N5TDP8VCMHS) is only needed alongside VP9/WebM container support
        if (needVp9) {
            wingetIds.push_back(L"9N5TDP8VCMHS");
        }
        wchar_t systemDir[MAX_PATH]{};
        const auto length = GetSystemDirectoryW(systemDir, ARRAYSIZE(systemDir));
        bool launched = false;
        if (length > 0 && length < ARRAYSIZE(systemDir) && IsWingetAvailable()) {
            const auto powershell = std::wstring(systemDir, length) + L"\\WindowsPowerShell\\v1.0\\powershell.exe";
            std::wstring cmd;
            cmd.reserve(256);
            cmd += L"-NoProfile -NoExit -Command \"";
            for (const auto& id : wingetIds) {
                cmd += L"winget install --id ";
                cmd += id;
                cmd += L" --source msstore --accept-package-agreements --accept-source-agreements; ";
            }
            cmd += L"Write-Host 'Done! Please click Check Codecs again.'\"";
            const auto launchResult = reinterpret_cast<INT_PTR>(ShellExecuteW(
                nullptr, L"open", powershell.c_str(), cmd.c_str(), systemDir, SW_SHOWNORMAL));
            launched = launchResult > 32;
            if (!launched) {
                AppendLog(L"Codec setup: could not start the winget helper (ShellExecute returned " +
                          std::to_wstring(static_cast<long long>(launchResult)) +
                          L"); falling back to Store product pages.");
            }
        }
        if (!launched) {
            // Fallback for systems without a working command-line installer.
            for (const auto& id : wingetIds) {
                std::wstring uri = L"ms-windows-store://pdp/?ProductId=" + id;
                anyLaunched |= OpenExternal(uri.c_str(), L"Microsoft Store product page");
            }
        }
        anyLaunched |= launched;
    }

    for (const auto& id : storeOnlyIds) {
        std::wstring uri = L"ms-windows-store://pdp/?ProductId=" + id;
        anyLaunched |= OpenExternal(uri.c_str(), L"Microsoft Store extension page");
    }

    if (needMediaFeaturePack) {
        anyLaunched |= OpenExternal(L"ms-settings:optionalfeatures", L"optional features settings");
    }
    return anyLaunched;
}

} // namespace leapaper
