// Exercise the Windows RecorderEngine without reading the desktop or opening a microphone.
#include <windows.h>

#include <atomic>
#include <chrono>
#include <filesystem>
#include <fstream>
#include <future>
#include <iostream>
#include <memory>
#include <stdexcept>
#include <string>
#include <utility>
#include <vector>

#include "core/storage.h"
#include "recorder/audio_capture.h"
#include "recorder/desktop_capture.h"
#include "recorder/mf_writer.h"
#include "recorder/record_watchdog.h"
#include "recorder/recorder_engine.h"

#define CHECK(x) do { if (!(x)) throw std::runtime_error(#x); } while (false)

namespace {
namespace fs = std::filesystem;
using namespace std::chrono_literals;

enum class Mode { CancelStartup, NoFrames, Overflow, StopOverflow, DrainError, FinalizeError, Abandon, Save };

// Only the worker mutates these fields. Start, the promises and Stop synchronize observations.
struct Attempt {
    Mode mode;
    pellic::RecordWatchdog& watchdog;
    pellic::MicLevelMeter* meter = nullptr;
    pellic::AudioCapture::Sink sink;
    fs::path staged;
    bool tickSent = false;
    bool finalized = false;
    std::promise<void> firstTick;
    std::promise<void> released;

    void SignalTick() {
        if (tickSent) return;
        tickSent = true;
        firstTick.set_value();
    }
};
Attempt* active = nullptr;

void SendOversizedBlock() {
    constexpr uint32_t frames = 48000 * 4 + 1;
    static const std::vector<int16_t> samples(frames * 2, 1);
    active->sink(samples.data(), frames, 0);
}
}  // namespace

namespace pellic {
struct RegionCapturer::Impl {};
RegionCapturer::RegionCapturer() = default;
RegionCapturer::~RegionCapturer() = default;
bool RegionCapturer::Open(const RECT&, bool) { return true; }
void RegionCapturer::Close() {}
bool RegionCapturer::Update() { return true; }
bool RegionCapturer::UsingDuplication() const noexcept { return false; }
void RegionCapturer::Blit(HDC, int, int, int, int) const {}
void DrawCursor(HDC, POINT, double) {}

struct AudioCapture::Impl {};
AudioCapture::AudioCapture() = default;
AudioCapture::~AudioCapture() { Stop(); }
int AudioCapture::Start(const AudioCaptureConfig& config, LONGLONG, Sink sink) {
    active->meter = config.microphone ? config.micMeter : nullptr;
    active->sink = std::move(sink);
    SendOversizedBlock();  // startup samples precede the video clock and must be ignored
    return 1;
}
void AudioCapture::Stop() {
    if (active->sink && active->mode == Mode::StopOverflow) SendOversizedBlock();
    if (active->sink && active->mode == Mode::DrainError) {
        const int16_t samples[2]{1, 1};
        active->sink(samples, 1, 1'000'000'000);  // positive even after subtracting startup time
    }
    active->sink = {};
}

// Keep the file open through Finalize. Windows cannot rename it until native cleanup returns.
struct Mp4Writer::Impl { std::ofstream file; };
Mp4Writer::Mp4Writer() : impl_(std::make_unique<Impl>()) {}
Mp4Writer::~Mp4Writer() {
    impl_.reset();
    active->released.set_value();
}
bool Mp4Writer::Open(const Mp4WriterConfig& config) {
    active->staged = config.path;
    impl_->file.open(active->staged, std::ios::binary);
    impl_->file << "staged";
    if (active->mode == Mode::CancelStartup) active->watchdog.Stop();
    return config.audio && impl_->file.good();
}
int64_t Mp4Writer::VideoBacklog() const noexcept {
    if (active->mode != Mode::NoFrames) return 0;
    active->SignalTick();
    return 1000;  // the user stops while the encoder is still dropping every frame
}
bool Mp4Writer::WriteVideo(const uint8_t*, int, LONGLONG, LONGLONG) {
    if (active->mode == Mode::Overflow) SendOversizedBlock();
    active->SignalTick();
    return true;
}
bool Mp4Writer::WriteAudio(const int16_t*, uint32_t, LONGLONG) { return active->mode != Mode::DrainError; }
bool Mp4Writer::Finalize() {
    active->finalized = true;
    return active->mode != Mode::FinalizeError;
}
const std::wstring& Mp4Writer::LastError() const noexcept {
    static const std::wstring error = L"injected writer failure";
    return error;
}
}  // namespace pellic

namespace {
void RunAttempt(Mode mode, const fs::path& target, pellic::RecordWatchdog& watchdog) {
    Attempt attempt{mode, watchdog};
    active = &attempt;
    auto tick = attempt.firstTick.get_future();
    auto released = attempt.released.get_future();
    pellic::MicLevelMeter meter;
    pellic::RecorderConfig config;
    config.region = RECT{0, 0, 160, 96};
    config.outputPath = target.wstring();
    config.options.microphone = true;
    config.options.systemAudio = false;
    config.micMeter = &meter;
    config.watchdog = &watchdog;
    const bool save = mode == Mode::Save;
    {
        pellic::RecorderEngine engine;
        std::wstring error;
        CHECK(watchdog.Start());
        CHECK(engine.Start(config, &error) == (mode != Mode::CancelStartup));
        CHECK(attempt.meter == &meter);
        CHECK(engine.OutputPath().empty() && !fs::exists(target));
        if (mode != Mode::CancelStartup) {
            CHECK(tick.wait_for(5s) == std::future_status::ready);
            CHECK(engine.PendingPath().empty());
            if (mode == Mode::Overflow) {
                // No stop request from the UI yet. Overflow must end the worker on its own.
                CHECK(released.wait_for(5s) == std::future_status::ready);
                CHECK(!engine.IsRecording());
            }
            if (mode != Mode::Abandon) {
                CHECK(watchdog.Stop());
                CHECK(engine.Stop(&error) == save);
                CHECK(engine.Stop(nullptr) == save);
            }
        }
        if (!save && mode != Mode::Abandon) {
            CHECK(!error.empty() && error.find(L".pending") == std::wstring::npos);
            if (mode == Mode::NoFrames) CHECK(engine.Stats().framesWritten == 0);
            if (mode == Mode::Overflow || mode == Mode::StopOverflow) CHECK(error.find(L"audio") != std::wstring::npos);
            if (mode == Mode::DrainError || mode == Mode::FinalizeError) CHECK(error == L"injected writer failure");
            CHECK(engine.OutputPath().empty() && engine.PendingPath() == attempt.staged.wstring());
            // A retry that fails before staging must not offer the previous file again.
            CHECK(watchdog.Start());
            config.region = RECT{};
            CHECK(!engine.Start(config, &error) && engine.PendingPath().empty());
        } else if (save) {
            CHECK(engine.OutputPath() == target.wstring() && engine.PendingPath().empty());
        }
    }
    CHECK(released.wait_for(0s) == std::future_status::ready);
    CHECK(attempt.finalized == (mode != Mode::CancelStartup));
    CHECK(attempt.staged.parent_path().parent_path() == target.parent_path() / ".pending");
    CHECK(fs::exists(attempt.staged) == !save);
    CHECK(fs::exists(attempt.staged.parent_path() / "receipt.txt") == !save);
    CHECK(fs::exists(target) == save);
    const auto items = pellic::ListCaptures();
    CHECK(save ? items.size() == 1 && items.front().path == target.wstring() : items.empty());
    active = nullptr;
}
}  // namespace

int main() {
    try {
        const auto root = fs::temp_directory_path() / (L"pellic-lifecycle-" + std::to_wstring(::GetCurrentProcessId()));
        CHECK(fs::create_directory(root));
        pellic::SetStorageDirOverrideForTest(root.wstring());
        std::atomic<bool> expired{false};
        pellic::RecordWatchdog watchdog([&](pellic::RecordDeadlineStage) { expired = true; });
        for (Mode mode : {Mode::CancelStartup, Mode::NoFrames, Mode::Overflow, Mode::StopOverflow,
                          Mode::DrainError, Mode::FinalizeError, Mode::Abandon, Mode::Save}) {
            RunAttempt(mode, root / "clip.mp4", watchdog);
        }
        CHECK(!expired && watchdog.Start() && watchdog.Complete());
        fs::remove_all(root);
    } catch (const std::exception& error) {
        std::cerr << error.what() << '\n';
        return 1;
    }
    return 0;
}
