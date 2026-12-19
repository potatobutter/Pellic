#include "recorder/audio_capture.h"

#include <windows.h>
#include <audioclient.h>
#include <mmdeviceapi.h>
#include <propidl.h>
#include <wrl/client.h>

#include <algorithm>
#include <atomic>
#include <condition_variable>
#include <cstring>
#include <deque>
#include <mutex>
#include <thread>

#include "recorder/mf_scope.h"

namespace pellic {

namespace {

using Microsoft::WRL::ComPtr;

constexpr uint32_t kRate = 48000;
constexpr size_t kMaxFifoFrames = kRate / 4;     // never hold more than 250 ms per source
constexpr size_t kTrimToFrames = kRate / 10;     // when over the limit, keep the newest 100 ms

// PKEY_Device_FriendlyName (the SDK header defines it only with extra include-guard tricks).
const PROPERTYKEY kPkeyDeviceFriendlyName = {{0xa45c254e, 0xdf1c, 0x4efd, {0x80, 0x20, 0x67, 0xd1, 0x46, 0xa8, 0x50, 0xe0}}, 14};

struct Source {
    ComPtr<IAudioClient> client;
    ComPtr<IAudioCaptureClient> capture;
    std::deque<int16_t> fifo;   // interleaved stereo
    bool active = false;
};

bool InitSource(IMMDevice* device, bool loopback, Source& out) {
    if (FAILED(device->Activate(__uuidof(IAudioClient), CLSCTX_ALL, nullptr, reinterpret_cast<void**>(out.client.GetAddressOf())))) {
        return false;
    }
    WAVEFORMATEX format{};
    format.wFormatTag = WAVE_FORMAT_PCM;
    format.nChannels = 2;
    format.nSamplesPerSec = kRate;
    format.wBitsPerSample = 16;
    format.nBlockAlign = 4;
    format.nAvgBytesPerSec = kRate * 4;

    DWORD flags = AUDCLNT_STREAMFLAGS_AUTOCONVERTPCM | AUDCLNT_STREAMFLAGS_SRC_DEFAULT_QUALITY;
    if (loopback) {
        flags |= AUDCLNT_STREAMFLAGS_LOOPBACK;
    }
    if (FAILED(out.client->Initialize(AUDCLNT_SHAREMODE_SHARED, flags, 1000000 /* 100 ms */, 0, &format, nullptr))) {
        return false;
    }
    if (FAILED(out.client->GetService(__uuidof(IAudioCaptureClient), reinterpret_cast<void**>(out.capture.GetAddressOf())))) {
        return false;
    }
    out.active = true;
    return true;
}

void Drain(Source& src) {
    if (!src.active) {
        return;
    }
    UINT32 packet = 0;
    while (SUCCEEDED(src.capture->GetNextPacketSize(&packet)) && packet > 0) {
        BYTE* data = nullptr;
        UINT32 frames = 0;
        DWORD flags = 0;
        if (FAILED(src.capture->GetBuffer(&data, &frames, &flags, nullptr, nullptr))) {
            break;
        }
        if ((flags & AUDCLNT_BUFFERFLAGS_SILENT) != 0 || data == nullptr) {
            src.fifo.insert(src.fifo.end(), static_cast<size_t>(frames) * 2, int16_t{0});
        } else {
            const auto* samples = reinterpret_cast<const int16_t*>(data);
            src.fifo.insert(src.fifo.end(), samples, samples + static_cast<size_t>(frames) * 2);
        }
        src.capture->ReleaseBuffer(frames);
    }
    if (src.fifo.size() > kMaxFifoFrames * 2) {
        src.fifo.erase(src.fifo.begin(), src.fifo.end() - static_cast<std::ptrdiff_t>(kTrimToFrames * 2));
    }
}

}  // namespace

std::vector<AudioDeviceInfo> EnumerateMicrophones() {
    std::vector<AudioDeviceInfo> result;
    ComPtr<IMMDeviceEnumerator> enumerator;
    if (FAILED(::CoCreateInstance(__uuidof(MMDeviceEnumerator), nullptr, CLSCTX_ALL, IID_PPV_ARGS(&enumerator)))) {
        return result;
    }
    ComPtr<IMMDeviceCollection> collection;
    if (FAILED(enumerator->EnumAudioEndpoints(eCapture, DEVICE_STATE_ACTIVE, &collection))) {
        return result;
    }
    UINT count = 0;
    collection->GetCount(&count);
    for (UINT i = 0; i < count; ++i) {
        ComPtr<IMMDevice> device;
        if (FAILED(collection->Item(i, &device))) {
            continue;
        }
        LPWSTR id = nullptr;
        if (FAILED(device->GetId(&id)) || id == nullptr) {
            continue;
        }
        AudioDeviceInfo info;
        info.id = id;
        ::CoTaskMemFree(id);

        ComPtr<IPropertyStore> props;
        if (SUCCEEDED(device->OpenPropertyStore(STGM_READ, &props))) {
            PROPVARIANT name;
            ::PropVariantInit(&name);
            if (SUCCEEDED(props->GetValue(kPkeyDeviceFriendlyName, &name)) && name.vt == VT_LPWSTR && name.pwszVal) {
                info.name = name.pwszVal;
            }
            ::PropVariantClear(&name);
        }
        if (info.name.empty()) {
            info.name = info.id;
        }
        result.push_back(std::move(info));
    }
    return result;
}

void MicLevelMeter::SetGainPercent(int percent) noexcept {
    gainPercent_.store(ClampMicGainPercent(percent), std::memory_order_relaxed);
}

int MicLevelMeter::GainPercent() const noexcept {
    return gainPercent_.load(std::memory_order_relaxed);
}

uint32_t MicLevelMeter::TakePeak() noexcept {
    return peak_.exchange(0, std::memory_order_relaxed);
}

void MicLevelMeter::NotePeak(uint32_t peak) noexcept {
    uint32_t current = peak_.load(std::memory_order_relaxed);
    while (peak > current && !peak_.compare_exchange_weak(current, peak, std::memory_order_relaxed)) {
    }
}

namespace {

// Lit-segment thresholds in 16-bit units: -45, -36, -27, -18 and -9 dBFS.
constexpr uint32_t kMicMeterThresholds[kMicMeterSegments] = {184, 519, 1464, 4126, 11627};
constexpr uint32_t kFullScalePeak = 32767;
// Peaks above this are only ever compared with the thresholds, so the meter stops counting here.
constexpr uint32_t kMicPeakCap = 65535;

}  // namespace

int MicMeterSegments(uint32_t peak) noexcept {
    int lit = 0;
    for (const uint32_t threshold : kMicMeterThresholds) {
        if (peak >= threshold) {
            ++lit;
        }
    }
    return lit;
}

bool MicMeterClipped(uint32_t peak) noexcept {
    return peak >= kFullScalePeak;
}

int32_t ScaleMicSample(int16_t sample, int gainPercent) noexcept {
    return static_cast<int32_t>(sample) * ClampMicGainPercent(gainPercent) / 100;
}

struct AudioCapture::Impl {
    std::thread thread;
    std::atomic<bool> stop{false};
    HANDLE stopEvent = nullptr;

    std::mutex readyMutex;
    std::condition_variable readyCv;
    bool ready = false;
    int sources = 0;

    void Run(AudioCaptureConfig config, LONGLONG qpcStart, Sink sink) {
        ComScope com;
        Source system;
        Source mic;
        int active = 0;

        {
            ComPtr<IMMDeviceEnumerator> enumerator;
            if (SUCCEEDED(::CoCreateInstance(__uuidof(MMDeviceEnumerator), nullptr, CLSCTX_ALL, IID_PPV_ARGS(&enumerator)))) {
                if (config.systemAudio) {
                    ComPtr<IMMDevice> device;
                    if (SUCCEEDED(enumerator->GetDefaultAudioEndpoint(eRender, eConsole, &device)) &&
                        InitSource(device.Get(), true, system)) {
                        ++active;
                    } else {
                        system = Source{};
                    }
                }
                if (config.microphone) {
                    ComPtr<IMMDevice> device;
                    HRESULT hr = config.microphoneId.empty()
                        ? enumerator->GetDefaultAudioEndpoint(eCapture, eConsole, &device)
                        : enumerator->GetDevice(config.microphoneId.c_str(), &device);
                    if (FAILED(hr) && !config.microphoneId.empty()) {
                        hr = enumerator->GetDefaultAudioEndpoint(eCapture, eConsole, &device);  // unplugged: default
                    }
                    if (SUCCEEDED(hr) && InitSource(device.Get(), false, mic)) {
                        ++active;
                    } else {
                        mic = Source{};
                    }
                }
            }
        }

        {
            std::lock_guard<std::mutex> lock(readyMutex);
            sources = active;
            ready = true;
        }
        readyCv.notify_all();
        if (active == 0) {
            return;
        }

        LARGE_INTEGER freq{};
        ::QueryPerformanceFrequency(&freq);
        if (system.active) {
            system.client->Start();
        }
        if (mic.active) {
            mic.client->Start();
        }

        uint64_t produced = 0;
        std::vector<int16_t> out;
        bool finalPass = false;
        while (true) {
            const bool stopping = stop.load();
            Drain(system);
            Drain(mic);

            LARGE_INTEGER now{};
            ::QueryPerformanceCounter(&now);
            const double elapsed = static_cast<double>(now.QuadPart - qpcStart) / static_cast<double>(freq.QuadPart);
            const int64_t target = static_cast<int64_t>(elapsed * kRate);
            const int64_t need = target - static_cast<int64_t>(produced);
            if (need > 0) {
                const size_t frames = static_cast<size_t>(need);
                out.assign(frames * 2, 0);
                // Sensitivity applies to the microphone only; the system-audio path is untouched.
                const int micGain = config.micMeter ? config.micMeter->GainPercent() : kMicGainDefault;
                uint32_t micPeak = 0;
                auto mixIn = [&](Source& src, bool isMic) {
                    if (!src.active) {
                        return;
                    }
                    const size_t take = (std::min)(frames * 2, src.fifo.size());
                    for (size_t i = 0; i < take; ++i) {
                        int32_t value = src.fifo[i];
                        if (isMic) {
                            value = ScaleMicSample(src.fifo[i], micGain);
                            const uint32_t magnitude = static_cast<uint32_t>(value < 0 ? -value : value);
                            micPeak = (std::max)(micPeak, (std::min)(magnitude, kMicPeakCap));
                        }
                        const int mixed = static_cast<int>(out[i]) + (std::clamp)(value, -32768, 32767);
                        out[i] = static_cast<int16_t>((std::clamp)(mixed, -32768, 32767));
                    }
                    src.fifo.erase(src.fifo.begin(), src.fifo.begin() + static_cast<std::ptrdiff_t>(take));
                };
                mixIn(system, false);
                mixIn(mic, true);
                if (config.micMeter && mic.active) {
                    config.micMeter->NotePeak(micPeak);
                }
                const LONGLONG ts = static_cast<LONGLONG>(produced * 10000000ull / kRate);
                sink(out.data(), static_cast<uint32_t>(frames), ts);
                produced += frames;
            }

            if (finalPass) {
                break;
            }
            if (stopping) {
                finalPass = true;  // one last pass flushes what the devices still hold
                continue;
            }
            ::WaitForSingleObject(stopEvent, 10);
        }

        if (system.active) {
            system.client->Stop();
        }
        if (mic.active) {
            mic.client->Stop();
        }
    }
};

AudioCapture::AudioCapture() : impl_(std::make_unique<Impl>()) {}

AudioCapture::~AudioCapture() {
    Stop();
}

int AudioCapture::Start(const AudioCaptureConfig& config, LONGLONG qpcStart, Sink sink) {
    Stop();
    if (!config.systemAudio && !config.microphone) {
        return 0;
    }
    Impl& s = *impl_;
    s.stop = false;
    s.ready = false;
    s.sources = 0;
    s.stopEvent = ::CreateEventW(nullptr, TRUE, FALSE, nullptr);
    s.thread = std::thread([&s, config, qpcStart, sink = std::move(sink)]() mutable {
        s.Run(config, qpcStart, std::move(sink));
    });

    std::unique_lock<std::mutex> lock(s.readyMutex);
    s.readyCv.wait(lock, [&s] { return s.ready; });
    const int sources = s.sources;
    lock.unlock();
    if (sources == 0) {
        Stop();
    }
    return sources;
}

void AudioCapture::Stop() {
    Impl& s = *impl_;
    if (s.thread.joinable()) {
        s.stop = true;
        if (s.stopEvent) {
            ::SetEvent(s.stopEvent);
        }
        s.thread.join();
    }
    if (s.stopEvent) {
        ::CloseHandle(s.stopEvent);
        s.stopEvent = nullptr;
    }
}

}  // namespace pellic
