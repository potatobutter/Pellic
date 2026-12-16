#include "recorder/mf_writer.h"

#include <windows.h>
#include <codecapi.h>
#include <d3d11.h>
#include <d3d11_4.h>
#include <dxgi1_4.h>
#include <mfapi.h>
#include <mferror.h>
#include <mfidl.h>
#include <mfreadwrite.h>
#include <wrl/client.h>

#include <algorithm>
#include <cstdio>
#include <cstring>

namespace pellic {

namespace {

using Microsoft::WRL::ComPtr;

std::wstring HrText(const wchar_t* what, HRESULT hr) {
    wchar_t buf[96]{};
    std::swprintf(buf, std::size(buf), L"%ls (0x%08X)", what, static_cast<unsigned>(hr));
    return buf;
}

bool CreateD3DDevice(bool hasLuid, uint64_t luid, ComPtr<ID3D11Device>& device) {
    ComPtr<IDXGIFactory1> factory1;
    if (FAILED(::CreateDXGIFactory1(IID_PPV_ARGS(&factory1)))) {
        return false;
    }

    ComPtr<IDXGIAdapter> adapter;
    if (hasLuid) {
        ComPtr<IDXGIFactory4> factory4;
        if (SUCCEEDED(factory1.As(&factory4))) {
            LUID id{};
            id.LowPart = static_cast<DWORD>(luid & 0xFFFFFFFFull);
            id.HighPart = static_cast<LONG>(luid >> 32);
            ComPtr<IDXGIAdapter1> byLuid;
            if (SUCCEEDED(factory4->EnumAdapterByLuid(id, IID_PPV_ARGS(&byLuid)))) {
                adapter = byLuid;
            }
        }
    }

    const D3D_FEATURE_LEVEL levels[] = {D3D_FEATURE_LEVEL_11_1, D3D_FEATURE_LEVEL_11_0, D3D_FEATURE_LEVEL_10_1, D3D_FEATURE_LEVEL_10_0};
    D3D_FEATURE_LEVEL got{};
    const UINT flags = D3D11_CREATE_DEVICE_BGRA_SUPPORT | D3D11_CREATE_DEVICE_VIDEO_SUPPORT;
    const HRESULT hr = ::D3D11CreateDevice(
        adapter.Get(),
        adapter ? D3D_DRIVER_TYPE_UNKNOWN : D3D_DRIVER_TYPE_HARDWARE,
        nullptr,
        flags,
        levels,
        static_cast<UINT>(std::size(levels)),
        D3D11_SDK_VERSION,
        &device,
        &got,
        nullptr);
    if (FAILED(hr)) {
        return false;
    }
    ComPtr<ID3D11Multithread> multithread;
    if (SUCCEEDED(device.As(&multithread))) {
        multithread->SetMultithreadProtected(TRUE);
    }
    return true;
}

}  // namespace

uint32_t DefaultVideoBitrate(int width, int height, int fps) noexcept {
    // About 0.12 bits per pixel per frame suits screen content; clamp to a sensible range.
    const double bps = static_cast<double>(width) * height * fps * 0.12;
    return static_cast<uint32_t>((std::clamp)(bps, 1.5e6, 60.0e6));
}

struct Mp4Writer::Impl {
    ComPtr<IMFSinkWriter> writer;
    ComPtr<ID3D11Device> d3dDevice;
    ComPtr<IMFDXGIDeviceManager> deviceManager;
    DWORD videoStream = 0;
    DWORD audioStream = 0;
    bool haveAudio = false;
    bool began = false;
    bool finalized = false;
    int width = 0;
    int height = 0;
    std::wstring error;
    HRESULT hr = S_OK;

    bool Fail(const wchar_t* what, HRESULT code) {
        if (SUCCEEDED(hr)) {
            hr = code;
            error = HrText(what, code);
        }
        return false;
    }
};

Mp4Writer::Mp4Writer() : impl_(std::make_unique<Impl>()) {}
Mp4Writer::~Mp4Writer() {
    if (impl_ && impl_->writer && !impl_->finalized) {
        Finalize();
    }
}

const std::wstring& Mp4Writer::LastError() const noexcept { return impl_->error; }
HRESULT Mp4Writer::LastHr() const noexcept { return impl_->hr; }

bool Mp4Writer::Open(const Mp4WriterConfig& config) {
    Impl& s = *impl_;
    s = Impl{};
    s.width = config.width;
    s.height = config.height;

    ComPtr<IMFAttributes> attrs;
    HRESULT hr = ::MFCreateAttributes(&attrs, 4);
    if (FAILED(hr)) {
        return s.Fail(L"MFCreateAttributes", hr);
    }
    attrs->SetUINT32(MF_READWRITE_ENABLE_HARDWARE_TRANSFORMS, config.hardware ? TRUE : FALSE);
    attrs->SetUINT32(MF_SINK_WRITER_DISABLE_THROTTLING, TRUE);

    if (config.hardware) {
        if (!CreateD3DDevice(config.hasAdapterLuid, config.adapterLuid, s.d3dDevice)) {
            return s.Fail(L"D3D11CreateDevice", E_FAIL);
        }
        UINT token = 0;
        hr = ::MFCreateDXGIDeviceManager(&token, &s.deviceManager);
        if (FAILED(hr)) {
            return s.Fail(L"MFCreateDXGIDeviceManager", hr);
        }
        hr = s.deviceManager->ResetDevice(s.d3dDevice.Get(), token);
        if (FAILED(hr)) {
            return s.Fail(L"IMFDXGIDeviceManager::ResetDevice", hr);
        }
        attrs->SetUnknown(MF_SINK_WRITER_D3D_MANAGER, s.deviceManager.Get());
    }

    hr = ::MFCreateSinkWriterFromURL(config.path.c_str(), nullptr, attrs.Get(), &s.writer);
    if (FAILED(hr)) {
        return s.Fail(L"MFCreateSinkWriterFromURL", hr);
    }

    const bool hevc = (config.codec == RecordFormat::Mp4Hevc);
    const uint32_t bitrate = config.videoBitrate != 0
        ? config.videoBitrate
        : DefaultVideoBitrate(config.width, config.height, config.fps);

    // Video: encoded output type, then the BGRA input type (the writer inserts the converter).
    auto makeVideoOut = [&](bool withProfile) -> ComPtr<IMFMediaType> {
        ComPtr<IMFMediaType> out;
        if (FAILED(::MFCreateMediaType(&out))) {
            return nullptr;
        }
        out->SetGUID(MF_MT_MAJOR_TYPE, MFMediaType_Video);
        out->SetGUID(MF_MT_SUBTYPE, hevc ? MFVideoFormat_HEVC : MFVideoFormat_H264);
        out->SetUINT32(MF_MT_AVG_BITRATE, bitrate);
        out->SetUINT32(MF_MT_INTERLACE_MODE, MFVideoInterlace_Progressive);
        ::MFSetAttributeSize(out.Get(), MF_MT_FRAME_SIZE, static_cast<UINT32>(config.width), static_cast<UINT32>(config.height));
        ::MFSetAttributeRatio(out.Get(), MF_MT_FRAME_RATE, static_cast<UINT32>(config.fps), 1);
        ::MFSetAttributeRatio(out.Get(), MF_MT_PIXEL_ASPECT_RATIO, 1, 1);
        if (withProfile) {
            out->SetUINT32(MF_MT_MPEG2_PROFILE, hevc ? eAVEncH265VProfile_Main_420_8 : eAVEncH264VProfile_High);
        }
        return out;
    };

    ComPtr<IMFMediaType> videoOut = makeVideoOut(true);
    if (!videoOut) {
        return s.Fail(L"MFCreateMediaType", E_FAIL);
    }
    hr = s.writer->AddStream(videoOut.Get(), &s.videoStream);
    if (FAILED(hr)) {
        return s.Fail(L"AddStream(video)", hr);
    }

    ComPtr<IMFMediaType> videoIn;
    ::MFCreateMediaType(&videoIn);
    videoIn->SetGUID(MF_MT_MAJOR_TYPE, MFMediaType_Video);
    videoIn->SetGUID(MF_MT_SUBTYPE, MFVideoFormat_RGB32);
    videoIn->SetUINT32(MF_MT_INTERLACE_MODE, MFVideoInterlace_Progressive);
    ::MFSetAttributeSize(videoIn.Get(), MF_MT_FRAME_SIZE, static_cast<UINT32>(config.width), static_cast<UINT32>(config.height));
    ::MFSetAttributeRatio(videoIn.Get(), MF_MT_FRAME_RATE, static_cast<UINT32>(config.fps), 1);
    ::MFSetAttributeRatio(videoIn.Get(), MF_MT_PIXEL_ASPECT_RATIO, 1, 1);
    videoIn->SetUINT32(MF_MT_DEFAULT_STRIDE, static_cast<UINT32>(config.width * 4));  // positive: top-down
    videoIn->SetUINT32(MF_MT_ALL_SAMPLES_INDEPENDENT, TRUE);
    hr = s.writer->SetInputMediaType(s.videoStream, videoIn.Get(), nullptr);
    if (FAILED(hr)) {
        return s.Fail(L"SetInputMediaType(video)", hr);
    }

    if (config.audio) {
        ComPtr<IMFMediaType> audioOut;
        ::MFCreateMediaType(&audioOut);
        audioOut->SetGUID(MF_MT_MAJOR_TYPE, MFMediaType_Audio);
        audioOut->SetGUID(MF_MT_SUBTYPE, MFAudioFormat_AAC);
        audioOut->SetUINT32(MF_MT_AUDIO_BITS_PER_SAMPLE, 16);
        audioOut->SetUINT32(MF_MT_AUDIO_SAMPLES_PER_SECOND, 48000);
        audioOut->SetUINT32(MF_MT_AUDIO_NUM_CHANNELS, 2);
        audioOut->SetUINT32(MF_MT_AUDIO_AVG_BYTES_PER_SECOND, 20000);  // 160 kbit/s
        audioOut->SetUINT32(MF_MT_AAC_PAYLOAD_TYPE, 0);
        audioOut->SetUINT32(MF_MT_AAC_AUDIO_PROFILE_LEVEL_INDICATION, 0x29);
        hr = s.writer->AddStream(audioOut.Get(), &s.audioStream);
        if (SUCCEEDED(hr)) {
            ComPtr<IMFMediaType> audioIn;
            ::MFCreateMediaType(&audioIn);
            audioIn->SetGUID(MF_MT_MAJOR_TYPE, MFMediaType_Audio);
            audioIn->SetGUID(MF_MT_SUBTYPE, MFAudioFormat_PCM);
            audioIn->SetUINT32(MF_MT_AUDIO_BITS_PER_SAMPLE, 16);
            audioIn->SetUINT32(MF_MT_AUDIO_SAMPLES_PER_SECOND, 48000);
            audioIn->SetUINT32(MF_MT_AUDIO_NUM_CHANNELS, 2);
            audioIn->SetUINT32(MF_MT_AUDIO_BLOCK_ALIGNMENT, 4);
            audioIn->SetUINT32(MF_MT_AUDIO_AVG_BYTES_PER_SECOND, 48000 * 4);
            hr = s.writer->SetInputMediaType(s.audioStream, audioIn.Get(), nullptr);
        }
        if (FAILED(hr)) {
            return s.Fail(L"audio stream", hr);
        }
        s.haveAudio = true;
    }

    hr = s.writer->BeginWriting();
    if (FAILED(hr)) {
        return s.Fail(L"BeginWriting", hr);
    }
    s.began = true;
    return true;
}

bool Mp4Writer::WriteVideo(const uint8_t* bgra, int stride, LONGLONG timestamp100ns, LONGLONG duration100ns) {
    Impl& s = *impl_;
    if (!s.writer || !s.began || s.finalized) {
        return false;
    }
    const DWORD rowBytes = static_cast<DWORD>(s.width) * 4;
    const DWORD size = rowBytes * static_cast<DWORD>(s.height);

    ComPtr<IMFMediaBuffer> buffer;
    HRESULT hr = ::MFCreateMemoryBuffer(size, &buffer);
    if (FAILED(hr)) {
        return s.Fail(L"MFCreateMemoryBuffer", hr);
    }
    BYTE* dst = nullptr;
    hr = buffer->Lock(&dst, nullptr, nullptr);
    if (FAILED(hr)) {
        return s.Fail(L"IMFMediaBuffer::Lock", hr);
    }
    if (stride == static_cast<int>(rowBytes)) {
        std::memcpy(dst, bgra, size);
    } else {
        for (int y = 0; y < s.height; ++y) {
            std::memcpy(dst + static_cast<size_t>(y) * rowBytes, bgra + static_cast<size_t>(y) * stride, rowBytes);
        }
    }
    hr = buffer->Unlock();
    if (FAILED(hr)) return s.Fail(L"IMFMediaBuffer::Unlock(video)", hr);
    hr = buffer->SetCurrentLength(size);
    if (FAILED(hr)) return s.Fail(L"IMFMediaBuffer::SetCurrentLength(video)", hr);

    ComPtr<IMFSample> sample;
    hr = ::MFCreateSample(&sample);
    if (FAILED(hr)) {
        return s.Fail(L"MFCreateSample", hr);
    }
    hr = sample->AddBuffer(buffer.Get());
    if (FAILED(hr)) return s.Fail(L"IMFSample::AddBuffer(video)", hr);
    hr = sample->SetSampleTime(timestamp100ns);
    if (FAILED(hr)) return s.Fail(L"IMFSample::SetSampleTime(video)", hr);
    hr = sample->SetSampleDuration(duration100ns);
    if (FAILED(hr)) return s.Fail(L"IMFSample::SetSampleDuration(video)", hr);
    hr = s.writer->WriteSample(s.videoStream, sample.Get());
    if (FAILED(hr)) {
        return s.Fail(L"WriteSample(video)", hr);
    }
    return true;
}

bool Mp4Writer::WriteAudio(const int16_t* samples, uint32_t frames, LONGLONG timestamp100ns) {
    Impl& s = *impl_;
    if (!s.writer || !s.began || s.finalized || !s.haveAudio || frames == 0) {
        return false;
    }
    if (FAILED(s.hr)) return false;
    if (!samples || frames > MAXDWORD / 4) return s.Fail(L"invalid audio buffer", E_INVALIDARG);
    const DWORD size = frames * 4;
    ComPtr<IMFMediaBuffer> buffer;
    HRESULT hr = ::MFCreateMemoryBuffer(size, &buffer);
    if (FAILED(hr)) {
        return s.Fail(L"MFCreateMemoryBuffer(audio)", hr);
    }
    BYTE* dst = nullptr;
    hr = buffer->Lock(&dst, nullptr, nullptr);
    if (FAILED(hr)) {
        return s.Fail(L"IMFMediaBuffer::Lock(audio)", hr);
    }
    std::memcpy(dst, samples, size);
    hr = buffer->Unlock();
    if (FAILED(hr)) return s.Fail(L"IMFMediaBuffer::Unlock(audio)", hr);
    hr = buffer->SetCurrentLength(size);
    if (FAILED(hr)) return s.Fail(L"IMFMediaBuffer::SetCurrentLength(audio)", hr);

    ComPtr<IMFSample> sample;
    hr = ::MFCreateSample(&sample);
    if (FAILED(hr)) return s.Fail(L"MFCreateSample(audio)", hr);
    hr = sample->AddBuffer(buffer.Get());
    if (FAILED(hr)) return s.Fail(L"IMFSample::AddBuffer(audio)", hr);
    hr = sample->SetSampleTime(timestamp100ns);
    if (FAILED(hr)) return s.Fail(L"IMFSample::SetSampleTime(audio)", hr);
    hr = sample->SetSampleDuration(static_cast<LONGLONG>(frames) * 10000000LL / 48000);
    if (FAILED(hr)) return s.Fail(L"IMFSample::SetSampleDuration(audio)", hr);
    hr = s.writer->WriteSample(s.audioStream, sample.Get());
    if (FAILED(hr)) {
        return s.Fail(L"WriteSample(audio)", hr);
    }
    return true;
}

int64_t Mp4Writer::VideoBacklog() const noexcept {
    const Impl& s = *impl_;
    if (!s.writer || !s.began || s.finalized) {
        return 0;
    }
    MF_SINK_WRITER_STATISTICS stats{};
    stats.cb = sizeof(stats);
    if (FAILED(s.writer->GetStatistics(s.videoStream, &stats))) {
        return 0;
    }
    const int64_t pending = static_cast<int64_t>(stats.qwNumSamplesReceived) - static_cast<int64_t>(stats.qwNumSamplesEncoded);
    return pending > 0 ? pending : 0;
}

bool Mp4Writer::Finalize() {
    Impl& s = *impl_;
    if (!s.writer || s.finalized) {
        return s.finalized && SUCCEEDED(s.hr);
    }
    s.finalized = true;
    bool ok = SUCCEEDED(s.hr);
    if (s.began) {
        const HRESULT hr = s.writer->Finalize();
        if (FAILED(hr)) {
            s.Fail(L"IMFSinkWriter::Finalize", hr);
            ok = false;
        }
    }
    s.writer.Reset();
    s.deviceManager.Reset();
    s.d3dDevice.Reset();
    return ok;
}

}  // namespace pellic
