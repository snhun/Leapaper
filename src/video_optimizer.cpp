#include "video_optimizer.h"
#include "codec_checker.h"
#include "desktop_host.h"
#include "settings_store.h"
#include <d3d11.h>
#include <mfapi.h>
#include <mfidl.h>
#include <mferror.h>
#include <mfreadwrite.h>
#include <wrl/client.h>
#include <algorithm>
#include <cerrno>
#include <climits>
#include <cmath>
#include <cstdio>
#include <cwchar>
#include <numeric>
#include <string>
#include <string_view>
#include <vector>

using Microsoft::WRL::ComPtr;
namespace fs = std::filesystem;

namespace leapaper {

namespace {

constexpr int kRcWritten = 0;
constexpr int kRcFailed = 1;
constexpr int kRcUsage = 2;
constexpr int kRcNotNeeded = 10;
constexpr int kRcUnsupported = 11;

// Values of MFVideoTransferFunction / MFVideoPrimaries / eAVEncH264VProfile, spelled out because
// not every SDK flavour declares the newer enumerators.
constexpr UINT32 kTransferPQ = 15;       // MFVideoTransFunc_2084 (HDR10)
constexpr UINT32 kTransferHLG = 16;      // MFVideoTransFunc_HLG
constexpr UINT32 kPrimariesBT2020 = 9;   // MFVideoPrimaries_BT2020
constexpr UINT32 kH264ProfileHigh = 100; // eAVEncH264VProfile_High

// Only shrink when it saves a real share of the decode buffers (pixel count scales them).
constexpr double kMinPixelSaving = 0.8;
// Bits per pixel per frame for the re-encode: visually clean for wallpaper content at 1080p-1440p.
constexpr double kBitsPerPixel = 0.12;
// The child prints progress at least once per percent; silence this long means it hung.
constexpr ULONGLONG kHelperStallMs = 90000;

void ReportProgress(int percent) {
    char buf[16];
    const int n = std::snprintf(buf, sizeof(buf), "p %d\n", percent);
    HANDLE out = GetStdHandle(STD_OUTPUT_HANDLE);
    if (n > 0 && out && out != INVALID_HANDLE_VALUE) {
        DWORD written = 0;
        WriteFile(out, buf, static_cast<DWORD>(n), &written, nullptr);
    }
}

UINT32 EvenDimension(double v) {
    const auto rounded = static_cast<UINT32>(std::llround(std::clamp(v, 64.0, 32768.0)));
    return std::max<UINT32>(64, rounded & ~1u);
}

void AppendQuotedArg(std::wstring& out, std::wstring_view arg) {
    out.push_back(L'"');
    size_t backslashes = 0;
    for (wchar_t ch : arg) {
        if (ch == L'\\') {
            ++backslashes;
        } else if (ch == L'"') {
            out.append(backslashes * 2 + 1, L'\\');
            out.push_back(L'"');
            backslashes = 0;
        } else {
            if (backslashes > 0) {
                out.append(backslashes, L'\\');
                backslashes = 0;
            }
            out.push_back(ch);
        }
    }
    if (backslashes > 0) out.append(backslashes * 2, L'\\');
    out.push_back(L'"');
}

bool SameOptionalBlob(IMFMediaType* a, IMFMediaType* b, REFGUID key) {
    UINT32 lenA = 0, lenB = 0;
    const bool hasA = SUCCEEDED(a->GetBlobSize(key, &lenA));
    const bool hasB = SUCCEEDED(b->GetBlobSize(key, &lenB));
    if (hasA != hasB) return false;
    if (!hasA) return true;
    if (lenA != lenB) return false;
    if (lenA == 0) return true;
    std::vector<BYTE> bufA(lenA), bufB(lenB);
    return SUCCEEDED(a->GetBlob(key, bufA.data(), lenA, nullptr)) &&
           SUCCEEDED(b->GetBlob(key, bufB.data(), lenB, nullptr)) &&
           bufA == bufB;
}

bool SameOptionalUint32(IMFMediaType* a, IMFMediaType* b, REFGUID key) {
    UINT32 valA = 0, valB = 0;
    const bool hasA = SUCCEEDED(a->GetUINT32(key, &valA));
    const bool hasB = SUCCEEDED(b->GetUINT32(key, &valB));
    return hasA == hasB && (!hasA || valA == valB);
}

void CopyOptionalUint32(IMFMediaType* dst, IMFMediaType* primary, IMFMediaType* fallback, REFGUID key) {
    UINT32 val = 0;
    if ((primary && SUCCEEDED(primary->GetUINT32(key, &val))) ||
        (fallback && SUCCEEDED(fallback->GetUINT32(key, &val)))) {
        dst->SetUINT32(key, val);
    }
}

bool ParseUInt(const wchar_t* text, UINT32 lo, UINT32 hi, UINT32& out) {
    if (!text || *text < L'0' || *text > L'9') return false;
    wchar_t* end = nullptr;
    errno = 0;
    const unsigned long v = std::wcstoul(text, &end, 10);
    if (errno == ERANGE || !end || *end != L'\0' || v < lo || v > hi) return false;
    out = static_cast<UINT32>(v);
    return true;
}

// Properties that a plain 8-bit SDR H.264 re-encode would distort (non-square PAR, rotation, HDR).
bool IsUnsupportedVideoType(IMFMediaType* type) {
    if (!type) return true;
    UINT32 parNum = 1, parDen = 1;
    if (SUCCEEDED(MFGetAttributeRatio(type, MF_MT_PIXEL_ASPECT_RATIO, &parNum, &parDen)) &&
        parNum && parDen && parNum != parDen) {
        return true;
    }
    if (MFGetAttributeUINT32(type, MF_MT_VIDEO_ROTATION, 0) != 0) return true;
    const UINT32 transfer = MFGetAttributeUINT32(type, MF_MT_TRANSFER_FUNCTION, 0);
    const UINT32 primaries = MFGetAttributeUINT32(type, MF_MT_VIDEO_PRIMARIES, 0);
    return transfer == kTransferPQ || transfer == kTransferHLG || primaries == kPrimariesBT2020;
}

// Same subtype and the same frame size/stride/aperture (video) or sample rate/channels/config (audio).
bool SameEssentialFormat(IMFMediaType* a, IMFMediaType* b, bool video) {
    if (!a || !b) return false;
    GUID sa{}, sb{};
    if (FAILED(a->GetGUID(MF_MT_SUBTYPE, &sa)) || FAILED(b->GetGUID(MF_MT_SUBTYPE, &sb)) || sa != sb) return false;
    if (video) {
        UINT32 wa = 0, ha = 0, wb = 0, hb = 0;
        return SUCCEEDED(MFGetAttributeSize(a, MF_MT_FRAME_SIZE, &wa, &ha)) &&
               SUCCEEDED(MFGetAttributeSize(b, MF_MT_FRAME_SIZE, &wb, &hb)) && wa == wb && ha == hb &&
               SameOptionalUint32(a, b, MF_MT_DEFAULT_STRIDE) &&
               SameOptionalBlob(a, b, MF_MT_MINIMUM_DISPLAY_APERTURE);
    }
    const UINT32 rateA = MFGetAttributeUINT32(a, MF_MT_AUDIO_SAMPLES_PER_SECOND, 0);
    const UINT32 rateB = MFGetAttributeUINT32(b, MF_MT_AUDIO_SAMPLES_PER_SECOND, 0);
    const UINT32 chA = MFGetAttributeUINT32(a, MF_MT_AUDIO_NUM_CHANNELS, 0);
    const UINT32 chB = MFGetAttributeUINT32(b, MF_MT_AUDIO_NUM_CHANNELS, 0);
    if (rateA == 0 || rateA != rateB || chA == 0 || chA != chB) return false;
    if (sa == MFAudioFormat_PCM) {
        const UINT32 bitsA = MFGetAttributeUINT32(a, MF_MT_AUDIO_BITS_PER_SAMPLE, 0);
        const UINT32 bitsB = MFGetAttributeUINT32(b, MF_MT_AUDIO_BITS_PER_SAMPLE, 0);
        if (bitsA == 0 || bitsA != bitsB) return false;
    } else if (sa == MFAudioFormat_AAC) {
        if (!SameOptionalBlob(a, b, MF_MT_USER_DATA)) return false;
    }
    return true;
}

int TranscodeWithManager(const std::wstring& src, const std::wstring& dst, UINT32 maxW, UINT32 maxH, UINT32 maxFps,
                         IMFDXGIDeviceManager* dxgiManager) {
    const std::wstring nativeSrc = NativePath(fs::path(src));
    const std::wstring nativeDst = NativePath(fs::path(dst));
    ComPtr<IMFAttributes> readerAttrs;
    if (FAILED(MFCreateAttributes(&readerAttrs, dxgiManager ? 3 : 2))) return kRcFailed;
    // Advanced processing lets the reader decode, scale and convert the frame rate in one step.
    readerAttrs->SetUINT32(MF_SOURCE_READER_ENABLE_ADVANCED_VIDEO_PROCESSING, TRUE);
    readerAttrs->SetUINT32(MF_READWRITE_ENABLE_HARDWARE_TRANSFORMS, TRUE);
    if (dxgiManager) readerAttrs->SetUnknown(MF_SOURCE_READER_D3D_MANAGER, dxgiManager);
    // Open via IMFByteStream so Win32 extended-length paths (\\?\) and filenames containing '#'
    // bypass MF URL fragment parsing.
    ComPtr<IMFByteStream> srcStream;
    if (FAILED(MFCreateFile(MF_ACCESSMODE_READ, MF_OPENMODE_FAIL_IF_NOT_EXIST, MF_FILEFLAGS_NONE,
                            nativeSrc.c_str(), &srcStream)) || !srcStream) {
        return kRcFailed;
    }
    ComPtr<IMFSourceReader> reader;
    if (FAILED(MFCreateSourceReaderFromByteStream(srcStream.Get(), readerAttrs.Get(), &reader))) return kRcFailed;

    // ReadSample(ANY_STREAM) reports real stream indices, so pick the first video/audio by index.
    DWORD videoIdx = MAXDWORD;
    DWORD audioIdx = MAXDWORD;
    ComPtr<IMFMediaType> videoNative;
    ComPtr<IMFMediaType> audioNative;
    for (DWORD i = 0; i < 64; ++i) {
        ComPtr<IMFMediaType> type;
        const HRESULT hr = reader->GetNativeMediaType(i, 0, &type);
        if (hr == MF_E_INVALIDSTREAMNUMBER) break;
        if (FAILED(hr) || !type) continue;
        GUID major{};
        if (FAILED(type->GetGUID(MF_MT_MAJOR_TYPE, &major))) continue;
        if (major == MFMediaType_Video && videoIdx == MAXDWORD) {
            videoIdx = i;
            videoNative = type;
        } else if (major == MFMediaType_Audio && audioIdx == MAXDWORD) {
            audioIdx = i;
            audioNative = type;
        }
    }
    if (videoIdx == MAXDWORD) return kRcUnsupported;

    UINT32 srcW = 0, srcH = 0;
    if (FAILED(MFGetAttributeSize(videoNative.Get(), MF_MT_FRAME_SIZE, &srcW, &srcH)) ||
        srcW < 64 || srcH < 64 || srcW > 32768 || srcH > 32768) {
        return kRcUnsupported;
    }
    UINT32 rateNum = 0, rateDen = 0;
    if (FAILED(MFGetAttributeRatio(videoNative.Get(), MF_MT_FRAME_RATE, &rateNum, &rateDen)) || !rateNum || !rateDen) {
        return kRcUnsupported;
    }
    // Things a plain 8-bit SDR re-encode would get wrong: keep those files untouched.
    if (IsUnsupportedVideoType(videoNative.Get())) return kRcUnsupported;

    // Frame rate: keep every n-th frame (60 -> 30, 59.94 -> 29.97, 50 -> 25), so motion stays even.
    const double srcFps = static_cast<double>(rateNum) / rateDen;
    if (!std::isfinite(srcFps) || srcFps < 1.0 || srcFps > 1000.0) return kRcUnsupported;
    const UINT32 step = srcFps > maxFps + 0.5 ? static_cast<UINT32>(std::ceil(srcFps / maxFps - 1e-6)) : 1u;
    const uint64_t rawDen = static_cast<uint64_t>(rateDen) * step;
    const uint64_t rateGcd = std::gcd<uint64_t>(rateNum, rawDen);
    const uint64_t reducedNum = rateNum / rateGcd;
    const uint64_t reducedDen = rawDen / rateGcd;
    if (reducedNum == 0 || reducedDen == 0 || reducedNum > UINT32_MAX || reducedDen > UINT32_MAX) {
        return kRcUnsupported;
    }
    const UINT32 outRateNum = static_cast<UINT32>(reducedNum);
    const UINT32 outRateDen = static_cast<UINT32>(reducedDen);
    const double outFps = srcFps / step;

    // Size: the host stretches the video to cover the whole target ("cover"), so the smallest useful
    // rendition is the one whose shorter fit still covers it.
    const double scale = std::min(1.0, std::max(static_cast<double>(maxW) / srcW, static_cast<double>(maxH) / srcH));
    UINT32 outW = srcW & ~1u;
    UINT32 outH = srcH & ~1u;
    if (scale * scale <= kMinPixelSaving) {
        outW = EvenDimension(srcW * scale);
        outH = EvenDimension(srcH * scale);
    }
    const bool resize = outW != (srcW & ~1u) || outH != (srcH & ~1u);
    if (!resize && step == 1) return kRcNotNeeded;

    if (FAILED(reader->SetStreamSelection(static_cast<DWORD>(MF_SOURCE_READER_ALL_STREAMS), FALSE)) ||
        FAILED(reader->SetStreamSelection(videoIdx, TRUE)) ||
        (audioIdx != MAXDWORD && FAILED(reader->SetStreamSelection(audioIdx, TRUE)))) {
        return kRcFailed;
    }

    ComPtr<IMFMediaType> rawType;
    if (FAILED(MFCreateMediaType(&rawType))) return kRcFailed;
    rawType->SetGUID(MF_MT_MAJOR_TYPE, MFMediaType_Video);
    rawType->SetGUID(MF_MT_SUBTYPE, MFVideoFormat_NV12);
    MFSetAttributeSize(rawType.Get(), MF_MT_FRAME_SIZE, outW, outH);
    MFSetAttributeRatio(rawType.Get(), MF_MT_FRAME_RATE, outRateNum, outRateDen);
    MFSetAttributeRatio(rawType.Get(), MF_MT_PIXEL_ASPECT_RATIO, 1, 1);
    rawType->SetUINT32(MF_MT_INTERLACE_MODE, MFVideoInterlace_Progressive);
    if (FAILED(reader->SetCurrentMediaType(videoIdx, nullptr, rawType.Get()))) return kRcFailed;
    ComPtr<IMFMediaType> rawCurrent;
    if (FAILED(reader->GetCurrentMediaType(videoIdx, &rawCurrent))) return kRcFailed;
    if (IsUnsupportedVideoType(rawCurrent.Get())) return kRcUnsupported;

    LONGLONG duration = 0;
    PROPVARIANT var;
    PropVariantInit(&var);
    if (SUCCEEDED(reader->GetPresentationAttribute(static_cast<DWORD>(MF_SOURCE_READER_MEDIASOURCE), MF_PD_DURATION, &var)) &&
        var.vt == VT_UI8) {
        duration = static_cast<LONGLONG>(var.uhVal.QuadPart);
    }
    PropVariantClear(&var);

    // Never spend more bits than the source had (it already looked fine at that rate).
    double bitrate = static_cast<double>(outW) * outH * outFps * kBitsPerPixel;
    WIN32_FILE_ATTRIBUTE_DATA fad{};
    if (duration > 0 && GetFileAttributesExW(nativeSrc.c_str(), GetFileExInfoStandard, &fad)) {
        const double bytes = static_cast<double>((static_cast<ULONGLONG>(fad.nFileSizeHigh) << 32) | fad.nFileSizeLow);
        const double sourceBps = bytes * 8.0 * 1e7 / static_cast<double>(duration);
        if (sourceBps > 0) bitrate = std::min(bitrate, sourceBps);
    }
    bitrate = std::clamp(bitrate, 1.5e6, 60e6);

    ComPtr<IMFAttributes> writerAttrs;
    if (FAILED(MFCreateAttributes(&writerAttrs, dxgiManager ? 3 : 2))) return kRcFailed;
    writerAttrs->SetUINT32(MF_READWRITE_ENABLE_HARDWARE_TRANSFORMS, TRUE);
    // The destination is a staging name without a usable extension: name the container explicitly.
    writerAttrs->SetGUID(MF_TRANSCODE_CONTAINERTYPE, MFTranscodeContainerType_MPEG4);
    if (dxgiManager) writerAttrs->SetUnknown(MF_SINK_WRITER_D3D_MANAGER, dxgiManager);
    ComPtr<IMFByteStream> dstStream;
    if (FAILED(MFCreateFile(MF_ACCESSMODE_WRITE, MF_OPENMODE_DELETE_IF_EXIST, MF_FILEFLAGS_NONE,
                            nativeDst.c_str(), &dstStream)) || !dstStream) {
        return kRcFailed;
    }
    ComPtr<IMFSinkWriter> writer;
    if (FAILED(MFCreateSinkWriterFromURL(nullptr, dstStream.Get(), writerAttrs.Get(), &writer))) return kRcFailed;

    ComPtr<IMFMediaType> encType;
    if (FAILED(MFCreateMediaType(&encType))) return kRcFailed;
    encType->SetGUID(MF_MT_MAJOR_TYPE, MFMediaType_Video);
    encType->SetGUID(MF_MT_SUBTYPE, MFVideoFormat_H264);
    encType->SetUINT32(MF_MT_AVG_BITRATE, static_cast<UINT32>(bitrate));
    encType->SetUINT32(MF_MT_MPEG2_PROFILE, kH264ProfileHigh);
    MFSetAttributeSize(encType.Get(), MF_MT_FRAME_SIZE, outW, outH);
    MFSetAttributeRatio(encType.Get(), MF_MT_FRAME_RATE, outRateNum, outRateDen);
    MFSetAttributeRatio(encType.Get(), MF_MT_PIXEL_ASPECT_RATIO, 1, 1);
    encType->SetUINT32(MF_MT_INTERLACE_MODE, MFVideoInterlace_Progressive);
    CopyOptionalUint32(encType.Get(), rawCurrent.Get(), videoNative.Get(), MF_MT_YUV_MATRIX);
    CopyOptionalUint32(encType.Get(), rawCurrent.Get(), videoNative.Get(), MF_MT_VIDEO_NOMINAL_RANGE);
    CopyOptionalUint32(encType.Get(), rawCurrent.Get(), videoNative.Get(), MF_MT_VIDEO_PRIMARIES);
    CopyOptionalUint32(encType.Get(), rawCurrent.Get(), videoNative.Get(), MF_MT_TRANSFER_FUNCTION);
    DWORD videoOut = 0;
    if (FAILED(writer->AddStream(encType.Get(), &videoOut))) return kRcFailed;
    if (FAILED(writer->SetInputMediaType(videoOut, rawCurrent.Get(), nullptr))) return kRcFailed;

    // Audio is kept: raw MP4 AAC with AudioSpecificConfig is copied as is, anything else (including
    // ADTS AAC in MKV/MOV, MP3, Vorbis, Opus, WMA, etc.) is decoded to native-rate PCM and encoded
    // to AAC. If neither works, fail so no wallpaper loses sound.
    DWORD audioOut = MAXDWORD;
    ComPtr<IMFMediaType> audioWriterInput;  // the type the writer was told to expect on the audio stream
    if (audioIdx != MAXDWORD) {
        GUID subtype{};
        audioNative->GetGUID(MF_MT_SUBTYPE, &subtype);
        UINT32 userDataLen = 0;
        bool hasRawAacConfig = false;
        // For MFAudioFormat_AAC, MF_MT_USER_DATA holds the 12-byte HEAACWAVEINFO tail followed by
        // AudioSpecificConfig (>= 2 bytes), where bytes 0..1 encode wPayloadType (0 = raw AAC).
        if (subtype == MFAudioFormat_AAC &&
            MFGetAttributeUINT32(audioNative.Get(), MF_MT_AAC_PAYLOAD_TYPE, 0) == 0 &&
            SUCCEEDED(audioNative->GetBlobSize(MF_MT_USER_DATA, &userDataLen)) &&
            userDataLen >= 14 && userDataLen <= 256) {
            std::vector<BYTE> userData(userDataLen);
            if (SUCCEEDED(audioNative->GetBlob(MF_MT_USER_DATA, userData.data(), userDataLen, nullptr))) {
                const uint16_t payloadType = static_cast<uint16_t>(userData[0]) |
                                             (static_cast<uint16_t>(userData[1]) << 8);
                hasRawAacConfig = (payloadType == 0);
            }
        }
        const bool canCopyAac = hasRawAacConfig &&
                                SUCCEEDED(reader->SetCurrentMediaType(audioIdx, nullptr, audioNative.Get()));
        bool copiedAac = false;
        if (canCopyAac) {
            if (SUCCEEDED(writer->AddStream(audioNative.Get(), &audioOut))) {
                if (FAILED(writer->SetInputMediaType(audioOut, audioNative.Get(), nullptr))) {
                    return kRcFailed;
                }
                audioWriterInput = audioNative;
                copiedAac = true;
            }
        }
        if (!copiedAac) {
            // Request 16-bit PCM without forcing 48 kHz / stereo so the decoder keeps the native
            // sample rate and channel layout (IMFSourceReader does not insert an audio resampler).
            ComPtr<IMFMediaType> pcm;
            if (FAILED(MFCreateMediaType(&pcm))) return kRcFailed;
            pcm->SetGUID(MF_MT_MAJOR_TYPE, MFMediaType_Audio);
            pcm->SetGUID(MF_MT_SUBTYPE, MFAudioFormat_PCM);
            pcm->SetUINT32(MF_MT_AUDIO_BITS_PER_SAMPLE, 16);
            ComPtr<IMFMediaType> pcmCurrent;
            if (FAILED(reader->SetCurrentMediaType(audioIdx, nullptr, pcm.Get())) ||
                FAILED(reader->GetCurrentMediaType(audioIdx, &pcmCurrent))) {
                return kRcFailed;
            }
            const UINT32 sampleRate = MFGetAttributeUINT32(pcmCurrent.Get(), MF_MT_AUDIO_SAMPLES_PER_SECOND, 0);
            const UINT32 channels = MFGetAttributeUINT32(pcmCurrent.Get(), MF_MT_AUDIO_NUM_CHANNELS, 0);
            // Windows inbox MF AAC encoder only supports 44.1/48 kHz and 1/2/6 channels; bail out
            // with kRcUnsupported rather than triggering a wasted software D3D-less retry pass.
            if ((sampleRate != 44100u && sampleRate != 48000u) ||
                (channels != 1u && channels != 2u && channels != 6u)) {
                return kRcUnsupported;
            }
            ComPtr<IMFMediaType> aac;
            if (FAILED(MFCreateMediaType(&aac))) return kRcFailed;
            aac->SetGUID(MF_MT_MAJOR_TYPE, MFMediaType_Audio);
            aac->SetGUID(MF_MT_SUBTYPE, MFAudioFormat_AAC);
            aac->SetUINT32(MF_MT_AUDIO_BITS_PER_SAMPLE, 16);
            aac->SetUINT32(MF_MT_AUDIO_SAMPLES_PER_SECOND, sampleRate);
            aac->SetUINT32(MF_MT_AUDIO_NUM_CHANNELS, channels);
            aac->SetUINT32(MF_MT_AUDIO_AVG_BYTES_PER_SECOND, channels == 1 ? 12000u : 24000u);  // 96 / 192 kbit/s
            aac->SetUINT32(MF_MT_AAC_PAYLOAD_TYPE, 0);
            if (FAILED(writer->AddStream(aac.Get(), &audioOut)) ||
                FAILED(writer->SetInputMediaType(audioOut, pcmCurrent.Get(), nullptr))) {
                return kRcFailed;
            }
            audioWriterInput = pcmCurrent;
        }
    }

    if (FAILED(writer->BeginWriting())) return kRcFailed;

    const LONGLONG frameDuration = std::max<LONGLONG>(1, std::llround(1e7 * outRateDen / outRateNum));
    LONGLONG nextSlot = LLONG_MIN;
    LONGLONG lastVideoEnd = 0;
    bool hasBaseTs = false;
    LONGLONG baseTs = 0;
    bool videoDone = false;
    bool audioDone = audioOut == MAXDWORD;
    UINT32 framesWritten = 0;
    int lastPercent = 0;
    ULONGLONG lastReportTick = GetTickCount64();
    ReportProgress(0);
    while (!videoDone || !audioDone) {
        DWORD stream = 0, flags = 0;
        LONGLONG ts = 0;
        ComPtr<IMFSample> sample;
        if (FAILED(reader->ReadSample(static_cast<DWORD>(MF_SOURCE_READER_ANY_STREAM), 0, &stream, &flags, &ts, &sample))) {
            return kRcFailed;
        }
        if (flags & MF_SOURCE_READERF_ERROR) return kRcFailed;
        // A mid-stream format change would need a new encoder configuration; leave such files alone.
        if (flags & (MF_SOURCE_READERF_NATIVEMEDIATYPECHANGED | MF_SOURCE_READERF_CURRENTMEDIATYPECHANGED)) {
            // Sources commonly refine a type on the first sample (including bitstream-signaled HDR
            // or PAR from HEVC/H.264 VUI, or AAC metadata). Re-check HDR/PAR/rotation as well as
            // the writer's expected shape before continuing.
            ComPtr<IMFMediaType> current;
            const bool isVideo = stream == videoIdx;
            if ((stream != videoIdx && stream != audioIdx) ||
                FAILED(reader->GetCurrentMediaType(stream, &current)) || !current ||
                !SameEssentialFormat(current.Get(), isVideo ? rawCurrent.Get() : audioWriterInput.Get(), isVideo)) {
                return kRcUnsupported;
            }
            if (isVideo) {
                ComPtr<IMFMediaType> refreshedNative;
                if (IsUnsupportedVideoType(current.Get()) ||
                    (SUCCEEDED(reader->GetNativeMediaType(videoIdx, 0, &refreshedNative)) &&
                     refreshedNative && IsUnsupportedVideoType(refreshedNative.Get()))) {
                    return kRcUnsupported;
                }
            }
        }
        if (flags & MF_SOURCE_READERF_ENDOFSTREAM) {
            if (stream == videoIdx) {
                videoDone = true;
                if (framesWritten == 0) return kRcFailed;
            } else if (stream == audioIdx) {
                audioDone = true;
            }
        }
        // Reject pathological timestamps near LLONG_MIN/LLONG_MAX before signed arithmetic.
        constexpr LONGLONG kMaxSaneTs = 86400LL * 365LL * 10000000LL;
        if (ts < -kMaxSaneTs || ts > kMaxSaneTs) continue;
        if (!hasBaseTs && (sample || (flags & MF_SOURCE_READERF_STREAMTICK))) {
            hasBaseTs = true;
            baseTs = (ts < 0) ? ts : 0;
        }
        const LONGLONG adjTs = ts - baseTs;
        if (flags & MF_SOURCE_READERF_STREAMTICK) {
            const DWORD out = (stream == videoIdx) ? videoOut : (stream == audioIdx ? audioOut : MAXDWORD);
            if (out != MAXDWORD && adjTs >= 0) writer->SendStreamTick(out, adjTs);
        }
        if (!sample || adjTs < 0) continue;
        if (baseTs != 0) sample->SetSampleTime(adjTs);
        if (stream == videoIdx) {
            // Only thin frames when reducing FPS (step > 1); leaving step == 1 untouched preserves
            // variable-frame-rate cadence on resize-only transcodes.
            if (step > 1) {
                if (nextSlot != LLONG_MIN && adjTs < nextSlot - frameDuration / 4) continue;
                nextSlot = (nextSlot == LLONG_MIN ? adjTs : nextSlot) + frameDuration;
                if (nextSlot <= adjTs) nextSlot = adjTs + frameDuration;
                sample->SetSampleDuration(frameDuration);
            }
            LONGLONG sampleDur = frameDuration;
            if (step == 1) {
                LONGLONG origDur = 0;
                if (SUCCEEDED(sample->GetSampleDuration(&origDur)) && origDur > 0 && origDur <= 10000000LL) {
                    sampleDur = origDur;
                } else {
                    sample->SetSampleDuration(frameDuration);
                }
            }
            if (FAILED(writer->WriteSample(videoOut, sample.Get()))) return kRcFailed;
            if (adjTs + sampleDur > lastVideoEnd) lastVideoEnd = adjTs + sampleDur;
            ++framesWritten;
        } else if (stream == audioIdx && audioOut != MAXDWORD) {
            // Do not let trailing audio samples/padding extend past the final video frame, which
            // would freeze the last frame at the loop seam.
            if (videoDone && lastVideoEnd > 0 && adjTs >= lastVideoEnd) {
                audioDone = true;
                continue;
            }
            if (FAILED(writer->WriteSample(audioOut, sample.Get()))) return kRcFailed;
        }
        const ULONGLONG nowTick = GetTickCount64();
        if (duration > 0) {
            const int percent = static_cast<int>(std::clamp(
                std::floor(static_cast<double>(adjTs) * 100.0 / static_cast<double>(duration)), 0.0, 99.0));
            if (percent > lastPercent || nowTick - lastReportTick >= 2000) {
                if (percent > lastPercent) lastPercent = percent;
                lastReportTick = nowTick;
                ReportProgress(lastPercent);
            }
        } else if (nowTick - lastReportTick >= 2000) {
            lastReportTick = nowTick;
            ReportProgress(0);
        }
    }
    if (framesWritten == 0) return kRcFailed;
    if (FAILED(writer->Finalize())) return kRcFailed;
    ReportProgress(100);
    return kRcWritten;
}

int Transcode(const std::wstring& src, const std::wstring& dst, UINT32 maxW, UINT32 maxH, UINT32 maxFps,
              const VideoRuntime& runtime) {
    ComPtr<ID3D11Device> d3dDevice;
    ComPtr<IMFDXGIDeviceManager> dxgiManager;
    if (runtime.d3d11 && runtime.dxgi) {
        constexpr D3D_FEATURE_LEVEL levels[] = {
            D3D_FEATURE_LEVEL_11_1, D3D_FEATURE_LEVEL_11_0, D3D_FEATURE_LEVEL_10_1, D3D_FEATURE_LEVEL_10_0
        };
        if (SUCCEEDED(D3D11CreateDevice(nullptr, D3D_DRIVER_TYPE_HARDWARE, nullptr,
                                        D3D11_CREATE_DEVICE_VIDEO_SUPPORT | D3D11_CREATE_DEVICE_BGRA_SUPPORT,
                                        levels, ARRAYSIZE(levels), D3D11_SDK_VERSION,
                                        &d3dDevice, nullptr, nullptr)) && d3dDevice) {
            ComPtr<ID3D10Multithread> mt;
            if (SUCCEEDED(d3dDevice.As(&mt)) && mt) mt->SetMultithreadProtected(TRUE);
            UINT resetToken = 0;
            if (SUCCEEDED(MFCreateDXGIDeviceManager(&resetToken, &dxgiManager)) && dxgiManager &&
                FAILED(dxgiManager->ResetDevice(d3dDevice.Get(), resetToken))) {
                dxgiManager.Reset();
            }
        }
    }
    int rc = TranscodeWithManager(src, dst, maxW, maxH, maxFps, dxgiManager.Get());
    if (rc == kRcFailed && dxgiManager) {
        // Retry once without a shared D3D11 manager in case a hardware MFT rejected surface sharing.
        DeleteFileW(NativePath(fs::path(dst)).c_str());
        dxgiManager.Reset();
        d3dDevice.Reset();
        rc = TranscodeWithManager(src, dst, maxW, maxH, maxFps, nullptr);
    }
    return rc;
}

} // namespace

VideoTarget CurrentWallpaperTarget() {
    VideoTarget target;
    // Share the desktop host's DPI-aware monitor union so mixed-DPI virtual desktops match.
    RECT virtualRc{};
    if (GetDesktopVirtualRect(virtualRc) &&
        (virtualRc.right - virtualRc.left) >= 320 && (virtualRc.bottom - virtualRc.top) >= 240) {
        target.width = std::clamp<UINT32>(static_cast<UINT32>(virtualRc.right - virtualRc.left), 64u, 32768u);
        target.height = std::clamp<UINT32>(static_cast<UINT32>(virtualRc.bottom - virtualRc.top), 64u, 32768u);
    } else {
        // Unknown layout: never shrink, only cap the frame rate.
        target.width = 32768;
        target.height = 32768;
    }
    return target;
}

OptimizeOutcome OptimizeVideoViaHelper(const fs::path& src, const fs::path& dst, const VideoTarget& target,
                                       const std::atomic<bool>& cancel, std::atomic<ULONGLONG>* progressTick) {
    const auto removeDst = [&dst]() { DeleteFileW(NativePath(dst).c_str()); };
    if (target.width < 64 || target.height < 64 || target.maxFps == 0) return OptimizeOutcome::Failed;
    // Same guard as the crop helper: without mfreadwrite the child would die on a delay-load fault.
    if (!ProbeVideoRuntime().CanProbe()) return OptimizeOutcome::Failed;

    std::wstring args = L"--optimize-video ";
    AppendQuotedArg(args, src.wstring());
    args += L' ';
    AppendQuotedArg(args, dst.wstring());
    args += L' ';
    args += std::to_wstring(target.width);
    args += L' ';
    args += std::to_wstring(target.height);
    args += L' ';
    args += std::to_wstring(target.maxFps);

    HelperProcessPipe child{};
    if (!SpawnSelfWithStdoutPipe(args, CREATE_NO_WINDOW | BELOW_NORMAL_PRIORITY_CLASS, 4096, child)) {
        return OptimizeOutcome::Failed;
    }
    CloseHandle(child.hThread);
    child.hThread = nullptr;
    // Tie the child to this process: if Leapaper exits or crashes mid-transcode, the encoder goes too.
    HANDLE job = AttachProcessToKillOnCloseJob(child.hProcess);

    OptimizeOutcome outcome = OptimizeOutcome::Failed;
    bool exited = false;
    ULONGLONG lastOutput = GetTickCount64();
    char buf[256];
    auto terminateChild = [&]() {
        if (job) {
            CloseHandle(job);
            job = nullptr;
        }
        TerminateProcess(child.hProcess, 1);
        WaitForSingleObject(child.hProcess, 2000);
    };
    for (;;) {
        if (cancel.load()) {
            terminateChild();
            outcome = OptimizeOutcome::Cancelled;
            break;
        }
        const DWORD wait = WaitForSingleObject(child.hProcess, 100);
        DWORD available = 0;
        while (PeekNamedPipe(child.hStdoutRead, nullptr, 0, nullptr, &available, nullptr) && available > 0) {
            DWORD got = 0;
            if (!ReadFile(child.hStdoutRead, buf, std::min<DWORD>(available, sizeof(buf)), &got, nullptr) || got == 0) break;
            lastOutput = GetTickCount64();
            if (progressTick) progressTick->store(lastOutput, std::memory_order_relaxed);
        }
        if (wait == WAIT_OBJECT_0) {
            exited = true;
            break;
        }
        if (GetTickCount64() - lastOutput > kHelperStallMs) {
            AppendLog(L"Video optimizer: the helper stopped reporting progress; keeping the original file.");
            terminateChild();
            break;
        }
    }

    DWORD exitCode = kRcFailed;
    if (exited) GetExitCodeProcess(child.hProcess, &exitCode);
    CloseHandle(child.hProcess);
    CloseHandle(child.hStdoutRead);
    if (job) CloseHandle(job);

    if (exited) {
        switch (exitCode) {
        case kRcWritten:     outcome = OptimizeOutcome::Written; break;
        case kRcNotNeeded:   outcome = OptimizeOutcome::NotNeeded; break;
        case kRcUnsupported: outcome = OptimizeOutcome::Unsupported; break;
        default:             outcome = OptimizeOutcome::Failed; break;
        }
    }
    if (outcome != OptimizeOutcome::Written) removeDst();
    return outcome;
}

int RunVideoOptimizeSubprocess(int argc, wchar_t** argv) {
    if (argc != 7 || !argv) return kRcUsage;
    const std::wstring src = argv[2];
    const std::wstring dst = argv[3];
    UINT32 maxW = 0, maxH = 0, maxFps = 0;
    if (src.empty() || dst.empty() || !ParseUInt(argv[4], 64, 32768, maxW) || !ParseUInt(argv[5], 64, 32768, maxH) ||
        !ParseUInt(argv[6], 1, 240, maxFps)) {
        return kRcUsage;
    }
    // A crash in a codec must not pop a WER dialog for an invisible helper; the parent sees "failed".
    SetErrorMode(SEM_FAILCRITICALERRORS | SEM_NOGPFAULTERRORBOX);
    std::error_code ec;
    const fs::path nativeSrcPath(NativePath(fs::path(src)));
    const fs::path nativeDstPath(NativePath(fs::path(dst)));
    if (!fs::is_regular_file(nativeSrcPath, ec)) return kRcFailed;
    if (fs::equivalent(nativeSrcPath, nativeDstPath, ec)) return kRcUsage;
    const VideoRuntime runtime = ProbeVideoRuntime();
    if (!runtime.CanProbe()) return kRcFailed;
    if (FAILED(CoInitializeEx(nullptr, COINIT_MULTITHREADED))) return kRcFailed;
    int rc = kRcFailed;
    if (SUCCEEDED(MFStartup(MF_VERSION))) {
        try {
            rc = Transcode(src, dst, maxW, maxH, maxFps, runtime);
        } catch (...) {
            rc = kRcFailed;
        }
        MFShutdown();
    }
    CoUninitialize();
    if (rc != kRcWritten) DeleteFileW(NativePath(fs::path(dst)).c_str());
    return rc;
}

} // namespace leapaper
