#pragma once

#include <windows.h>

#include <cstdint>
#include <memory>
#include <string>

#include "core/record_options.h"
#include "recorder/encoder_enum.h"

namespace pellic {

class RecordWatchdog;
class MicLevelMeter;  // recorder/audio_capture.h

struct RecorderConfig {
    RECT region{};                  // virtual-screen pixels
    RecordOptions options;
    VideoEncoderInfo encoder;       // already resolved (ignored for GIF)
    std::wstring outputPath;        // full path; the extension matches options.format
    MicLevelMeter* micMeter = nullptr;  // owned by the caller; receives the microphone level
    bool allowDuplication = true;   // false forces GDI capture
    RecordWatchdog* watchdog = nullptr; // helper-owned; outlives all native worker cleanup
};

struct RecorderStats {
    int outputWidth = 0;
    int outputHeight = 0;
    int fps = 0;
    bool hardwareEncoder = false;
    bool softwareFallback = false;  // the hardware encoder failed and the software one took over
    bool usingDuplication = false;
    bool hasAudio = false;
    uint64_t framesWritten = 0;
    uint64_t framesDropped = 0;
    std::wstring encoderName;
};

// The whole capture -> encode pipeline. Everything it loads (Direct3D, DXGI, Media
// Foundation, WASAPI) lives in the process that calls it, which is always the short-lived
// recorder process (or a test), never the tray.
//
// A worker thread paces the frames at a constant rate from a monotonic clock: each tick
// refreshes the region (the previous picture stays when the desktop is idle, so an idle desktop
// still produces frames), draws the cursor, scales, and hands the frame to the encoder. Audio
// arrives from its own clock-driven thread and is written by the same worker.
class RecorderEngine {
public:
    RecorderEngine();
    ~RecorderEngine();

    RecorderEngine(const RecorderEngine&) = delete;
    RecorderEngine& operator=(const RecorderEngine&) = delete;

    // Returns once recording runs (or failed to start, with `error` set).
    bool Start(const RecorderConfig& config, std::wstring* error);
    // Stops, flushes, joins native cleanup, then publishes. Returns false (with `error`)
    // when the output is unusable or completion missed the helper's deadline.
    bool Stop(std::wstring* error);

    bool IsRecording() const noexcept;
    LONGLONG ElapsedMs() const noexcept;
    RecorderStats Stats() const;
    const std::wstring& OutputPath() const noexcept;
    // After a failed Start/Stop only. Never send this path to the gallery or the log.
    std::wstring PendingPath() const;

private:
    bool StopInternal(std::wstring* error, bool publish);
    struct Impl;
    std::unique_ptr<Impl> impl_;
};

}  // namespace pellic
