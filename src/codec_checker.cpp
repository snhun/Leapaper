#include "codec_checker.h"
#include <windows.h>
#include <shellapi.h>
#include <mfapi.h>
#include <mfidl.h>

namespace leapaper {

static constexpr GUID kSubtypeAV1  = { 0x31305641, 0x0000, 0x0010, { 0x80, 0x00, 0x00, 0xAA, 0x00, 0x38, 0x9B, 0x71 } };
static constexpr GUID kSubtypeVP90 = { 0x30395056, 0x0000, 0x0010, { 0x80, 0x00, 0x00, 0xAA, 0x00, 0x38, 0x9B, 0x71 } };

static bool HasMfVideoDecoder(const GUID& subtype) {
    MFT_REGISTER_TYPE_INFO inType{};
    inType.guidMajorType = MFMediaType_Video;
    inType.guidSubtype = subtype;

    IMFActivate** activates = nullptr;
    UINT32 count = 0;
    HRESULT hr = MFTEnumEx(
        MFT_CATEGORY_VIDEO_DECODER,
        MFT_ENUM_FLAG_SYNCMFT | MFT_ENUM_FLAG_ASYNCMFT | MFT_ENUM_FLAG_HARDWARE | MFT_ENUM_FLAG_LOCALMFT,
        &inType, nullptr, &activates, &count);

    if (SUCCEEDED(hr) && activates) {
        for (UINT32 i = 0; i < count; ++i) {
            if (activates[i]) activates[i]->Release();
        }
        CoTaskMemFree(activates);
        return count > 0;
    }
    return false;
}

static bool IsWingetAvailable() {
    return SearchPathW(nullptr, L"winget.exe", nullptr, 0, nullptr, nullptr) != 0;
}

CodecCheckResult CheckVideoCodecs() {
    CodecCheckResult res;
    const HRESULT startup = MFStartup(MF_VERSION);
    auto hasDecoder = [startup](const GUID& subtype) { return SUCCEEDED(startup) && HasMfVideoDecoder(subtype); };
    res.codecs.push_back({ L"H.264 (MP4)", hasDecoder(MFVideoFormat_H264), L"", false });
    res.codecs.push_back({ L"HEVC (H.265)", hasDecoder(MFVideoFormat_HEVC), L"9N4WGH0Z6VHQ", false });
    res.codecs.push_back({ L"AV1", hasDecoder(kSubtypeAV1), L"9MVZQVXJBQ9V", true });
    res.codecs.push_back({ L"VP9 (WebM)", hasDecoder(kSubtypeVP90), L"9N4D0MSMP0PT", true });
    if (SUCCEEDED(startup)) MFShutdown();
    return res;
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
        if (IsWingetAvailable()) {
            std::wstring cmd;
            cmd.reserve(256);
            cmd += L"-NoExit -Command \"";
            for (const auto& id : wingetIds) {
                cmd += L"winget install --id ";
                cmd += id;
                cmd += L" --source msstore --accept-package-agreements --accept-source-agreements; ";
            }
            cmd += L"Write-Host 'Done! Please click Check Codecs again.'\"";
            ShellExecuteW(nullptr, L"open", L"powershell.exe", cmd.c_str(), nullptr, SW_SHOWNORMAL);
        } else {
            // Fallback for LTSC or minimal Windows editions without winget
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
