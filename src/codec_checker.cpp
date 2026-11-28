#include "codec_checker.h"
#include <windows.h>
#include <shellapi.h>
#include <mfapi.h>
#include <mfidl.h>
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
        MFT_ENUM_FLAG_SYNCMFT | MFT_ENUM_FLAG_ASYNCMFT | MFT_ENUM_FLAG_HARDWARE | MFT_ENUM_FLAG_LOCALMFT,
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

CodecCheckResult CheckVideoCodecs() {
    if (FAILED(MFStartup(MF_VERSION))) return {{}, true};
    const auto h264 = HasMfVideoDecoder(MFVideoFormat_H264);
    const auto hevc = HasMfVideoDecoder(MFVideoFormat_HEVC);
    const auto av1 = HasMfVideoDecoder(kSubtypeAV1);
    const auto vp9 = HasMfVideoDecoder(kSubtypeVP90);
    MFShutdown();
    if (!h264 || !hevc || !av1 || !vp9) return {{}, true};
    return {{
        { L"H.264 (MP4)", *h264, L"", false },
        { L"HEVC (H.265)", *hevc, L"9N4WGH0Z6VHQ", false },
        { L"AV1", *av1, L"9MVZQVXJBQ9V", true },
        { L"VP9 (WebM)", *vp9, L"9N4D0MSMP0PT", true },
    }};
}

void InstallMissingCodecs(const CodecCheckResult& result) {
    std::vector<std::wstring> wingetIds;
    bool needHevc = false;
    bool needMediaFeaturePack = false;
    bool needVp9 = false;

    for (const auto& c : result.codecs) {
        if (c.installed) continue;
        if (c.storeProductId.empty()) {
            needMediaFeaturePack = true;
            continue;
        }
        if (c.freeViaWinget) {
            wingetIds.push_back(c.storeProductId);
            if (c.storeProductId == L"9N4D0MSMP0PT") {
                needVp9 = true;
            }
        } else {
            needHevc = true;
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
            launched = reinterpret_cast<INT_PTR>(ShellExecuteW(nullptr, L"open", powershell.c_str(),
                           cmd.c_str(), systemDir, SW_SHOWNORMAL)) > 32;
        }
        if (!launched) {
            // Fallback for systems without a working command-line installer.
            for (const auto& id : wingetIds) {
                std::wstring uri = L"ms-windows-store://pdp/?ProductId=" + id;
                ShellExecuteW(nullptr, L"open", uri.c_str(), nullptr, nullptr, SW_SHOWNORMAL);
            }
        }
    }

    if (needHevc) {
        ShellExecuteW(nullptr, L"open", L"ms-windows-store://pdp/?ProductId=9N4WGH0Z6VHQ", nullptr, nullptr, SW_SHOWNORMAL);
    }

    if (needMediaFeaturePack) {
        ShellExecuteW(nullptr, L"open", L"ms-settings:optionalfeatures", nullptr, nullptr, SW_SHOWNORMAL);
    }
}

} // namespace leapaper
