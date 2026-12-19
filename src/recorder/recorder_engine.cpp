#include "recorder/recorder_engine.h"

#include <windows.h>

#include <algorithm>
#include <atomic>
#include <cmath>
#include <condition_variable>
#include <cstring>
#include <deque>
#include <filesystem>
#include <mutex>
#include <thread>
#include <vector>

#include "core/image_buffer.h"
#include "recorder/audio_capture.h"
#include "recorder/audio_queue.h"
#include "recorder/recording_output.h"
#include "recorder/record_watchdog.h"
#include "recorder/desktop_capture.h"
#include "recorder/gif_writer.h"
#include "recorder/mf_scope.h"
#include "recorder/mf_writer.h"

namespace pellic {

namespace {

constexpr int kMinCanvasWidth = 160;   // hardware encoders refuse very small frames
constexpr int kMinCanvasHeight = 96;
constexpr int64_t kMaxVideoBacklog = 60;
constexpr int kEarlyFallbackFrames = 12;

LONGLONG QpcNow() noexcept {
    LARGE_INTEGER v{};
    ::QueryPerformanceCounter(&v);
    return v.QuadPart;
}

LONGLONG QpcFrequency() noexcept {
    static const LONGLONG f = [] {
        LARGE_INTEGER v{};
        ::QueryPerformanceFrequency(&v);
        return v.QuadPart;
    }();
    return f;
}

}  // namespace

struct RecorderEngine::Impl {
    RecorderConfig config;
    std::thread worker;
    std::atomic<bool> stopRequested{false};
    std::atomic<bool> recording{false};
    HANDLE stopEvent = nullptr;
    LONGLONG qpcStart = 0;

    std::mutex readyMutex;
    std::condition_variable readyCv;
    bool ready = false;
    bool startOk = false;
    std::wstring startError;

    mutable std::mutex statsMutex;
    RecorderStats stats;
    std::wstring finishError;
    std::wstring publishedPath;
    bool finishOk = false;
    RecordingOutput output;

    std::mutex audioMutex;
    AudioQueue audioQueue;
    std::atomic<bool> audioOverflow{false};

    void SignalReady(bool ok, std::wstring error) {
        {
            std::lock_guard<std::mutex> lock(readyMutex);
            ready = true;
            startOk = ok;
            startError = std::move(error);
        }
        readyCv.notify_all();
    }

    void Run();
};

void RecorderEngine::Impl::Run() {
    ComScope com;
    MfScope mf;

    const bool isGif = (config.options.format == RecordFormat::Gif);
    const int fps = EffectiveRecordFps(config.options.format, config.options.fps);

    const int regionW = static_cast<int>(config.region.right - config.region.left);
    const int regionH = static_cast<int>(config.region.bottom - config.region.top);
    if (regionW <= 0 || regionH <= 0) {
        SignalReady(false, L"empty region");
        return;
    }
    if (!isGif && !mf.ok()) {
        SignalReady(false, L"Media Foundation could not start");
        return;
    }
    std::wstring outputError;
    if (!output.Begin(config.outputPath, outputError)) {
        SignalReady(false, outputError);
        return;
    }

    // Output size: scaled content centered on a canvas that is never smaller than the minimum.
    const auto content = ComputeOutputSize(regionW, regionH, config.options.resolution, config.options.format);
    const int canvasW = (std::max)(content.first, kMinCanvasWidth);
    const int canvasH = (std::max)(content.second, kMinCanvasHeight);
    const int contentX = (canvasW - content.first) / 2;
    const int contentY = (canvasH - content.second) / 2;
    const double scale = static_cast<double>(content.first) / regionW;

    RegionCapturer capturer;
    if (!capturer.Open(config.region, config.allowDuplication)) {
        SignalReady(false, L"screen capture could not start");
        return;
    }

    ImageBuffer frame = ImageBuffer::Create(canvasW, canvasH);
    UniqueHDC frameDc;
    HGDIOBJ oldFrameBitmap = nullptr;
    if (frame.Empty()) {
        SignalReady(false, L"out of memory");
        return;
    }
    {
        HDC screen = ::GetDC(nullptr);
        frameDc.reset(::CreateCompatibleDC(screen));
        ::ReleaseDC(nullptr, screen);
    }
    oldFrameBitmap = ::SelectObject(frameDc.get(), frame.Bitmap());
    const bool letterboxed = (canvasW != content.first || canvasH != content.second);
    if (letterboxed) {
        ::PatBlt(frameDc.get(), 0, 0, canvasW, canvasH, BLACKNESS);
    }

    // The clock starts here; audio and video share it.
    qpcStart = QpcNow();
    const LONGLONG freq = QpcFrequency();

    AudioCapture audio;
    AudioCapture::Sink audioSink = [this](const int16_t* samples, uint32_t frames, LONGLONG ts) {
        // Encoder startup audio predates the video clock and is not recorded.
        if (!recording.load()) return;
        std::lock_guard<std::mutex> lock(audioMutex);
        if (!audioQueue.Push(samples, frames, ts)) {
            audioOverflow = true;
            stopRequested = true;
            if (stopEvent) ::SetEvent(stopEvent);
        }
    };
    int audioSources = 0;
    if (!isGif && (config.options.systemAudio || config.options.microphone)) {
        AudioCaptureConfig ac;
        ac.systemAudio = config.options.systemAudio;
        ac.microphone = config.options.microphone;
        ac.microphoneId = config.options.micDeviceId;
        ac.micMeter = config.micMeter;
        audioSources = audio.Start(ac, qpcStart, audioSink);
    }

    // Writers.
    std::unique_ptr<Mp4Writer> mp4;
    GifWriter gif;
    bool hardware = false;
    bool softwareFallback = false;
    LONGLONG tsBase = 0;
    const LONGLONG audioQpcStart = qpcStart;  // clock the audio threads count from

    auto openMp4 = [&](bool useHardware, const VideoEncoderInfo& enc) -> bool {
        Mp4WriterConfig wc;
        wc.path = output.WorkingPath().wstring();
        wc.width = canvasW;
        wc.height = canvasH;
        wc.fps = fps;
        wc.codec = config.options.format;
        wc.hardware = useHardware;
        wc.hasAdapterLuid = enc.hasAdapterLuid;
        wc.adapterLuid = enc.adapterLuid;
        wc.audio = audioSources > 0;
        mp4 = std::make_unique<Mp4Writer>();
        return mp4->Open(wc);
    };

    std::wstring openError;
    if (isGif) {
        if (!gif.Open(output.WorkingPath().wstring(), canvasW, canvasH)) {
            SignalReady(false, L"GIF encoder: " + gif.LastError());
            return;
        }
    } else {
        hardware = config.encoder.hardware;
        bool opened = openMp4(hardware, config.encoder);
        if (!opened && hardware) {
            openError = mp4->LastError();
            hardware = false;
            softwareFallback = true;
            opened = openMp4(false, config.encoder);
        }
        if (!opened) {
            SignalReady(false, L"video encoder: " + mp4->LastError());
            audio.Stop();
            return;
        }
    }

    {
        std::lock_guard<std::mutex> lock(statsMutex);
        stats.outputWidth = canvasW;
        stats.outputHeight = canvasH;
        stats.fps = fps;
        stats.hardwareEncoder = hardware;
        stats.softwareFallback = softwareFallback;
        stats.hasAudio = audioSources > 0;
        stats.encoderName = isGif ? L"GIF" : (hardware ? config.encoder.displayName : std::wstring(L"Software"));
    }
    // Opening the encoder can take a while; the video timeline starts only now so the first
    // frames are not "late". Audio recorded before this point is discarded.
    qpcStart = QpcNow();
    const LONGLONG audioOffset = (qpcStart - audioQpcStart) * 10000000LL / freq;
    if (config.watchdog && !config.watchdog->Running()) {
        SignalReady(false, L"recording startup deadline exceeded");
        return;
    }
    recording = true;
    SignalReady(true, {});

    // ---- frame loop ----
    uint64_t index = 0;
    uint64_t written = 0;
    uint64_t dropped = 0;
    bool failed = false;
    std::wstring failure;

    // GIF: one frame is held back until the next arrives, so its delay is known.
    std::vector<uint8_t> gifPrev;
    LONGLONG gifPrevTs = 0;
    int64_t gifCsEmitted = 0;
    bool haveGifPrev = false;
    auto flushGif = [&](LONGLONG nextTs) {
        if (!haveGifPrev) {
            return true;
        }
        const int64_t targetCs = (nextTs + 50000) / 100000;  // rounded to 1/100 s, drift-free
        const int delay = static_cast<int>((std::max<int64_t>)(2, targetCs - gifCsEmitted));
        gifCsEmitted += delay;
        return gif.AddFrame(gifPrev.data(), canvasW * 4, delay);
    };

    auto drainAudio = [&]() {
        if (audioSources <= 0 || isGif) {
            return true;
        }
        std::deque<AudioChunk> local;
        {
            std::lock_guard<std::mutex> lock(audioMutex);
            local = audioQueue.Take();
        }
        return WriteAudioChunks(local, [&](const AudioChunk& chunk) {
            const LONGLONG ts = chunk.timestamp - audioOffset - tsBase;
            if (ts < 0) {
                return true;
            }
            if (!mp4->WriteAudio(chunk.samples.data(), chunk.frames, ts)) {
                failure = mp4->LastError();
                if (failure.empty()) failure = L"audio write failed";
                return false;
            }
            return true;
        });
    };

    auto restartInSoftware = [&](LONGLONG currentTs) {
        // The hardware encoder accepted the stream but then failed: start over in software.
        mp4->Finalize();
        hardware = false;
        softwareFallback = true;
        if (!openMp4(false, config.encoder)) {
            return false;
        }
        tsBase = currentTs;
        std::lock_guard<std::mutex> lock(statsMutex);
        stats.hardwareEncoder = false;
        stats.softwareFallback = true;
        stats.encoderName = L"Software";
        return true;
    };

    const LONGLONG ticksPerFrame = (std::max<LONGLONG>)(1, freq / fps);
    while (!stopRequested.load()) {
        const LONGLONG due = qpcStart + static_cast<LONGLONG>(index) * freq / fps;
        LONGLONG now = QpcNow();
        if (now < due) {
            const LONGLONG waitMs = (due - now) * 1000 / freq;
            if (waitMs > 2) {
                ::WaitForSingleObject(stopEvent, static_cast<DWORD>(waitMs - 1));
            }
            while (!stopRequested.load() && QpcNow() < due) {
                ::SwitchToThread();
            }
            if (stopRequested.load()) {
                break;
            }
            now = QpcNow();
        } else if (now - due > ticksPerFrame + ticksPerFrame / 2) {
            // Fell behind: skip the missed ticks instead of bursting.
            const uint64_t current = static_cast<uint64_t>((now - qpcStart) * fps / freq);
            dropped += (current > index) ? (current - index) : 0;
            index = (std::max)(index, current);
        }

        const LONGLONG ts = static_cast<LONGLONG>(index) * 10000000LL / fps;

        capturer.Update();
        capturer.Blit(frameDc.get(), contentX, contentY, content.first, content.second);
        POINT origin{config.region.left, config.region.top};
        DrawCursor(frameDc.get(), POINT{origin.x - static_cast<LONG>(std::lround(contentX / scale)),
                                        origin.y - static_cast<LONG>(std::lround(contentY / scale))}, scale);

        if (isGif) {
            if (!flushGif(ts)) {
                failed = true;
                failure = gif.LastError();
                break;
            }
            gifPrev.assign(frame.Pixels(), frame.Pixels() + static_cast<size_t>(frame.Stride()) * canvasH);
            gifPrevTs = ts;
            haveGifPrev = true;
            ++written;
        } else {
            if (!drainAudio()) { failed = true; break; }
            if (mp4->VideoBacklog() > kMaxVideoBacklog) {
                ++dropped;  // the encoder cannot keep up: skip rather than grow without bound
            } else {
                const LONGLONG dur = 10000000LL / fps;
                bool ok = mp4->WriteVideo(frame.Pixels(), frame.Stride(), ts - tsBase, dur);
                if (!ok && hardware && written < static_cast<uint64_t>(kEarlyFallbackFrames)) {
                    ok = restartInSoftware(ts) && mp4->WriteVideo(frame.Pixels(), frame.Stride(), 0, dur);
                }
                if (!ok) {
                    failed = true;
                    failure = mp4->LastError();
                    break;
                }
                ++written;
            }
        }
        ++index;

        if (config.watchdog && !config.watchdog->Progress()) {
            failed = true;
            failure = L"recording progress deadline exceeded";
            break;
        }

        if ((written & 31u) == 0) {
            std::lock_guard<std::mutex> lock(statsMutex);
            stats.framesWritten = written;
            stats.framesDropped = dropped;
            stats.usingDuplication = capturer.UsingDuplication();
        }
    }

    // ---- finish ----
    if (config.watchdog) config.watchdog->Stop();
    audio.Stop();
    if (audioOverflow.load()) {
        failed = true;
        failure = L"audio encoder could not keep up; recording stopped";
    }
    bool finished = !failed;
    if (isGif) {
        if (finished && haveGifPrev) {
            const LONGLONG endTs = gifPrevTs + 10000000LL / fps;
            finished = flushGif(endTs);
            if (!finished) {
                failure = gif.LastError();
            }
        }
        if (!gif.Close() && finished) {
            finished = false;
            failure = gif.LastError();
        }
    } else {
        if (finished) {
            finished = drainAudio();
        }
        if (!mp4->Finalize() && finished) {
            finished = false;
            failure = mp4->LastError();
        }
    }

    {
        std::lock_guard<std::mutex> lock(statsMutex);
        stats.framesWritten = written;
        stats.framesDropped = dropped;
        stats.usingDuplication = capturer.UsingDuplication();
        stats.softwareFallback = softwareFallback;
        finishOk = finished && written > 0;
        finishError = finishOk ? std::wstring() : (failure.empty() ? L"no frames were recorded" : failure);
    }
    capturer.Close();
    ::SelectObject(frameDc.get(), oldFrameBitmap);
    recording = false;
}

RecorderEngine::RecorderEngine() : impl_(std::make_unique<Impl>()) {}

RecorderEngine::~RecorderEngine() {
    // Losing the session (e.g. WM_QUIT during recording) is not a request to save.
    if (impl_->worker.joinable()) StopInternal(nullptr, false);
}

bool RecorderEngine::Start(const RecorderConfig& config, std::wstring* error) {
    Impl& s = *impl_;
    if (s.worker.joinable()) {
        if (error) *error = L"already recording";
        return false;
    }
    s.config = config;
    s.stopRequested = false;
    s.recording = false;
    s.ready = false;
    s.startOk = false;
    s.startError.clear();
    s.stats = RecorderStats{};
    s.finishOk = false;
    s.finishError.clear();
    s.publishedPath.clear();
    s.output = RecordingOutput{};
    s.audioQueue.Clear();
    s.audioOverflow = false;
    s.stopEvent = ::CreateEventW(nullptr, TRUE, FALSE, nullptr);

    s.worker = std::thread([&s] { s.Run(); });

    std::unique_lock<std::mutex> lock(s.readyMutex);
    s.readyCv.wait(lock, [&s] { return s.ready; });
    const bool ok = s.startOk;
    if (!ok && error) {
        *error = s.startError;
    }
    lock.unlock();
    if (!ok) {
        s.worker.join();
        ::CloseHandle(s.stopEvent);
        s.stopEvent = nullptr;
        if (s.config.watchdog) s.config.watchdog->Complete();
    }
    return ok;
}

bool RecorderEngine::Stop(std::wstring* error) {
    return StopInternal(error, true);
}

bool RecorderEngine::StopInternal(std::wstring* error, bool publish) {
    Impl& s = *impl_;
    if (!s.worker.joinable()) {
        return s.finishOk;
    }
    s.stopRequested = true;
    if (s.config.watchdog) s.config.watchdog->Stop();
    if (s.stopEvent) {
        ::SetEvent(s.stopEvent);
    }
    s.worker.join();
    if (s.stopEvent) {
        ::CloseHandle(s.stopEvent);
        s.stopEvent = nullptr;
    }
    std::lock_guard<std::mutex> lock(s.statsMutex);
    // Join proves every native object (including COM/MF/capture destructors) returned.
    // A late completion cannot publish after its deadline, even if the watchdog thread
    // has not yet been scheduled. Native hangs therefore retain only the staged file.
    if (s.config.watchdog && !s.config.watchdog->Complete()) {
        s.finishOk = false;
        s.finishError = L"recording stop deadline exceeded";
    }
    if (!publish) return false;
    if (s.finishOk && s.publishedPath.empty()) {
        s.finishOk = s.output.Publish(s.finishError);
        if (s.finishOk) s.publishedPath = s.config.outputPath;
    }
    if (!s.finishOk && error) {
        *error = s.finishError;
    }
    return s.finishOk;
}

bool RecorderEngine::IsRecording() const noexcept {
    return impl_->recording.load();
}

LONGLONG RecorderEngine::ElapsedMs() const noexcept {
    if (!impl_->recording.load() || impl_->qpcStart == 0) {
        return 0;
    }
    return (QpcNow() - impl_->qpcStart) * 1000 / QpcFrequency();
}

RecorderStats RecorderEngine::Stats() const {
    std::lock_guard<std::mutex> lock(impl_->statsMutex);
    return impl_->stats;
}

const std::wstring& RecorderEngine::OutputPath() const noexcept {
    return impl_->publishedPath;
}

std::wstring RecorderEngine::PendingPath() const {
    const Impl& s = *impl_;
    if (s.worker.joinable() || s.finishOk) return {};
    const auto& path = s.output.WorkingPath();
    std::error_code ec;
    if (path.empty() || !std::filesystem::is_regular_file(path, ec)) return {};
    return path.wstring();
}

}  // namespace pellic
