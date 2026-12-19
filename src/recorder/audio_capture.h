#pragma once

#include <windows.h>

#include <atomic>
#include <cstdint>
#include <functional>
#include <memory>
#include <string>
#include <vector>

#include "core/record_options.h"

namespace pellic {

struct AudioDeviceInfo {
    std::wstring id;
    std::wstring name;
};

// Active microphones / capture endpoints, default first is not guaranteed (use the id "" for
// the default endpoint).
std::vector<AudioDeviceInfo> EnumerateMicrophones();

// Shared by the microphone capture thread and the session bar. The bar sets the sensitivity; the
// capture thread reports the loudest microphone sample (after sensitivity) of each block, and the
// bar takes that peak on its own timer. Both sides use relaxed atomics, so neither waits for the other.
class MicLevelMeter {
public:
    void SetGainPercent(int percent) noexcept;
    int GainPercent() const noexcept;

    // Largest post-sensitivity magnitude since the previous call (0 = nothing captured).
    uint32_t TakePeak() noexcept;
    void NotePeak(uint32_t peak) noexcept;

private:
    std::atomic<int> gainPercent_{kMicGainDefault};
    std::atomic<uint32_t> peak_{0};
};

// Segments lit on the microphone gauge, 0..kMicMeterSegments, from a peak in 16-bit units.
inline constexpr int kMicMeterSegments = 5;
int MicMeterSegments(uint32_t peak) noexcept;
// True when the peak reaches full scale, i.e. the sensitivity pushes the sample into clipping.
bool MicMeterClipped(uint32_t peak) noexcept;
// sample * gainPercent / 100 without clamping, so the meter can see the overshoot.
int32_t ScaleMicSample(int16_t sample, int gainPercent) noexcept;

struct AudioCaptureConfig {
    bool systemAudio = false;         // WASAPI loopback of the default render endpoint
    bool microphone = false;
    std::wstring microphoneId;        // empty = default capture endpoint
    MicLevelMeter* micMeter = nullptr;  // optional: sensitivity in, level out (microphone only)
};

// Captures system audio and/or a microphone through WASAPI (shared mode, the audio engine
// converts to 48 kHz stereo 16-bit) and delivers one continuous, clock-driven stream: the
// mixer produces exactly as many frames as wall-clock time demands, padding silence (loopback
// delivers nothing while the system is silent) and mixing both sources by summing.
class AudioCapture {
public:
    using Sink = std::function<void(const int16_t* stereoSamples, uint32_t frames, LONGLONG timestamp100ns)>;

    AudioCapture();
    ~AudioCapture();

    AudioCapture(const AudioCapture&) = delete;
    AudioCapture& operator=(const AudioCapture&) = delete;

    // Initializes the devices on the capture thread and starts it. `qpcStart` is the
    // QueryPerformanceCounter value that corresponds to timestamp 0. Returns the number of
    // sources that came up (0 = no audio will be produced and the thread is not running).
    int Start(const AudioCaptureConfig& config, LONGLONG qpcStart, Sink sink);
    void Stop();

private:
    struct Impl;
    std::unique_ptr<Impl> impl_;
};

}  // namespace pellic
