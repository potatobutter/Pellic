#include "recorder/encoder_enum.h"

#include <windows.h>
#include <mfapi.h>
#include <mfidl.h>
#include <mftransform.h>
#include <wrl/client.h>

#include <algorithm>

#include "core/ui_text.h"
#include "recorder/mf_scope.h"

namespace pellic {

namespace {

using Microsoft::WRL::ComPtr;

// MFT_ENUM_ADAPTER_LUID is declared in newer SDKs only; this is its documented value.
const GUID kMftEnumAdapterLuid = {0x1d39518c, 0xe220, 0x4da8, {0xa0, 0x7f, 0xba, 0x17, 0x25, 0x52, 0xd6, 0xb1}};

void CollectCodec(RecordFormat codec, std::vector<VideoEncoderInfo>& out) {
    const GUID subtype = (codec == RecordFormat::Mp4Hevc) ? MFVideoFormat_HEVC : MFVideoFormat_H264;
    MFT_REGISTER_TYPE_INFO outputType{MFMediaType_Video, subtype};

    // Hardware encoders: one entry per friendly name.
    {
        IMFActivate** activates = nullptr;
        UINT32 count = 0;
        const HRESULT hr = ::MFTEnum2(
            MFT_CATEGORY_VIDEO_ENCODER,
            MFT_ENUM_FLAG_HARDWARE | MFT_ENUM_FLAG_SORTANDFILTER,
            nullptr,
            &outputType,
            nullptr,
            &activates,
            &count);
        if (SUCCEEDED(hr) && activates != nullptr) {
            for (UINT32 i = 0; i < count; ++i) {
                LPWSTR name = nullptr;
                UINT32 nameLen = 0;
                if (SUCCEEDED(activates[i]->GetAllocatedString(MFT_FRIENDLY_NAME_Attribute, &name, &nameLen)) && name) {
                    VideoEncoderInfo info;
                    info.id = name;
                    info.displayName = name;
                    info.codec = codec;
                    info.hardware = true;
                    UINT64 luid = 0;
                    if (SUCCEEDED(activates[i]->GetUINT64(kMftEnumAdapterLuid, &luid))) {
                        info.hasAdapterLuid = true;
                        info.adapterLuid = luid;
                    }
                    const bool duplicate = std::any_of(out.begin(), out.end(), [&](const VideoEncoderInfo& e) {
                        return e.codec == codec && e.hardware && e.id == info.id;
                    });
                    if (!duplicate) {
                        out.push_back(std::move(info));
                    }
                    ::CoTaskMemFree(name);
                }
                activates[i]->Release();
            }
            ::CoTaskMemFree(activates);
        }
    }

    // Software encoder (Microsoft H.264 always; HEVC only when the HEVC extension is installed).
    {
        IMFActivate** activates = nullptr;
        UINT32 count = 0;
        const HRESULT hr = ::MFTEnumEx(
            MFT_CATEGORY_VIDEO_ENCODER,
            MFT_ENUM_FLAG_SYNCMFT | MFT_ENUM_FLAG_SORTANDFILTER,
            nullptr,
            &outputType,
            &activates,
            &count);
        if (SUCCEEDED(hr) && activates != nullptr) {
            if (count > 0) {
                VideoEncoderInfo info;
                info.id = kEncoderSoftware;
                info.displayName = UiText(UiTextId::EncoderSoftware);
                info.codec = codec;
                info.hardware = false;
                out.push_back(std::move(info));
            }
            for (UINT32 i = 0; i < count; ++i) {
                activates[i]->Release();
            }
            ::CoTaskMemFree(activates);
        }
    }
}

}  // namespace

std::vector<VideoEncoderInfo> EnumerateVideoEncoders() {
    std::vector<VideoEncoderInfo> all;
    MfScope mf;
    if (!mf.ok()) {
        return all;
    }
    CollectCodec(RecordFormat::Mp4H264, all);
    CollectCodec(RecordFormat::Mp4Hevc, all);
    return all;
}

std::vector<VideoEncoderInfo> EncodersForCodec(const std::vector<VideoEncoderInfo>& all, RecordFormat codec) {
    std::vector<VideoEncoderInfo> result;
    for (const VideoEncoderInfo& e : all) {
        if (e.codec == codec && e.hardware) {
            result.push_back(e);
        }
    }
    for (const VideoEncoderInfo& e : all) {
        if (e.codec == codec && !e.hardware) {
            result.push_back(e);
        }
    }
    return result;
}

bool ResolveEncoder(
    const std::vector<VideoEncoderInfo>& all,
    RecordFormat codec,
    const std::wstring& choice,
    VideoEncoderInfo& out) {
    const std::vector<VideoEncoderInfo> candidates = EncodersForCodec(all, codec);
    if (candidates.empty()) {
        return false;
    }
    if (!choice.empty()) {
        for (const VideoEncoderInfo& e : candidates) {
            if (e.id == choice) {
                out = e;
                return true;
            }
        }
    }
    out = candidates.front();  // hardware first, software when there is none
    return true;
}

}  // namespace pellic
