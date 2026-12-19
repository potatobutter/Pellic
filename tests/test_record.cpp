// Recording smoke tests: the capture -> encode pipeline and the recorder child process.
// They read the live desktop, so they skip under PELLIC_CI=1 or without an input desktop.
#include <windows.h>
#include <mfapi.h>

#include <cstdio>
#include <filesystem>
#include <fstream>
#include <iterator>
#include <set>
#include <string>
#include <vector>

#include "../tests/ci_env.h"
#include "core/record_args.h"
#include "core/record_options.h"
#include "recorder/audio_capture.h"
#include "recorder/encoder_enum.h"
#include "recorder/media_probe.h"
#include "recorder/mf_scope.h"
#include "recorder/recorder_engine.h"

namespace {

int g_total = 0;
int g_failed = 0;

void Check(bool ok, const char* what) {
    ++g_total;
    if (!ok) {
        ++g_failed;
        std::printf("  [FAIL] %s\n", what);
    } else {
        std::printf("  [ OK ] %s\n", what);
    }
}

std::filesystem::path TempRoot() {
    wchar_t exe[MAX_PATH]{};
    ::GetModuleFileNameW(nullptr, exe, MAX_PATH);
    return std::filesystem::path(exe).parent_path() / L"rec_tmp";
}

RECT SmallRegion() {
    const int x = ::GetSystemMetrics(SM_XVIRTUALSCREEN);
    const int y = ::GetSystemMetrics(SM_YVIRTUALSCREEN);
    return RECT{x, y, x + 320, y + 180};
}

void TestEncoderEnumeration() {
    std::printf("TestEncoderEnumeration\n");
    pellic::ComScope com;
    pellic::MfScope mf;
    const auto encoders = pellic::EnumerateVideoEncoders();
    bool software = false;
    for (const auto& e : encoders) {
        std::printf("    encoder: %ls (%s, %s)\n", e.displayName.c_str(), e.hardware ? "hardware" : "software",
                    e.codec == pellic::RecordFormat::Mp4Hevc ? "HEVC" : "H.264");
        software = software || !e.hardware;
    }
    Check(software, "a software encoder is offered");
    pellic::VideoEncoderInfo out;
    Check(pellic::ResolveEncoder(encoders, pellic::RecordFormat::Mp4H264, pellic::kEncoderSoftware, out) && !out.hardware,
          "software choice resolves");
}

bool RecordClip(pellic::RecordFormat format, const wchar_t* ext, int fps, pellic::VideoProbe* probe,
                pellic::RecorderStats* stats, std::wstring* path, bool softwareOnly, DWORD ms) {
    pellic::ComScope com;
    pellic::MfScope mf;
    pellic::RecorderConfig cfg;
    cfg.region = SmallRegion();
    cfg.options.format = format;
    cfg.options.fps = fps;
    cfg.options.systemAudio = false;
    cfg.options.microphone = false;
    cfg.allowDuplication = true;
    if (format != pellic::RecordFormat::Gif) {
        const auto encoders = pellic::EnumerateVideoEncoders();
        if (!pellic::ResolveEncoder(encoders, format, softwareOnly ? pellic::kEncoderSoftware : L"", cfg.encoder)) {
            return false;
        }
    }
    std::filesystem::create_directories(TempRoot());
    cfg.outputPath = (TempRoot() / (std::wstring(softwareOnly ? L"smoke_sw" : L"smoke_auto") + ext)).wstring();
    std::error_code ec;
    std::filesystem::remove(cfg.outputPath, ec);

    pellic::RecorderEngine engine;
    std::wstring error;
    if (!engine.Start(cfg, &error)) {
        std::printf("    start failed: %ls\n", error.c_str());
        return false;
    }
    ::Sleep(ms);
    if (!engine.Stop(&error)) {
        std::printf("    stop failed: %ls\n", error.c_str());
        return false;
    }
    *stats = engine.Stats();
    *path = cfg.outputPath;
    if (format != pellic::RecordFormat::Gif) {
        *probe = pellic::ProbeVideoFile(cfg.outputPath);
    }
    return true;
}

void TestMp4Software() {
    std::printf("TestMp4Software\n");
    pellic::VideoProbe probe;
    pellic::RecorderStats stats;
    std::wstring path;
    const bool ok = RecordClip(pellic::RecordFormat::Mp4H264, L".mp4", 30, &probe, &stats, &path, true, 1200);
    Check(ok, "software H.264 recording completes");
    if (!ok) {
        return;
    }
    std::error_code ec;
    const auto size = std::filesystem::file_size(path, ec);
    Check(!ec && size > 1024, "MP4 is not empty");
    Check(probe.ok, "MP4 can be probed");
    Check(probe.width == 320 && probe.height == 180, "MP4 has the expected frame size");
    Check(probe.codec == L"H264", "MP4 codec is H.264");
    Check(stats.framesWritten >= 20, "about 1 s of frames was written");
    std::printf("    %dx%d %.2f fps %ls %lld ms, %llu bytes, frames=%llu dropped=%llu dda=%d\n", probe.width, probe.height,
                probe.fps, probe.codec.c_str(), probe.durationMs, static_cast<unsigned long long>(size),
                static_cast<unsigned long long>(stats.framesWritten), static_cast<unsigned long long>(stats.framesDropped),
                stats.usingDuplication ? 1 : 0);
}

void TestMp4AutoEncoder() {
    std::printf("TestMp4AutoEncoder\n");
    pellic::VideoProbe probe;
    pellic::RecorderStats stats;
    std::wstring path;
    const bool ok = RecordClip(pellic::RecordFormat::Mp4H264, L".mp4", 30, &probe, &stats, &path, false, 1200);
    Check(ok, "default-encoder recording completes");
    if (ok) {
        Check(probe.ok && probe.width == 320 && probe.height == 180, "default-encoder MP4 has the expected size");
        std::printf("    encoder=%ls hardware=%d fallback=%d\n", stats.encoderName.c_str(), stats.hardwareEncoder ? 1 : 0,
                    stats.softwareFallback ? 1 : 0);
    }
}

void TestGif() {
    std::printf("TestGif\n");
    pellic::VideoProbe probe;
    pellic::RecorderStats stats;
    std::wstring path;
    const bool ok = RecordClip(pellic::RecordFormat::Gif, L".gif", 30, &probe, &stats, &path, true, 1200);
    Check(ok, "GIF recording completes");
    if (ok) {
        std::error_code ec;
        const auto size = std::filesystem::file_size(path, ec);
        Check(!ec && size > 200, "GIF is not empty");
        Check(stats.fps <= 15, "GIF is capped at 15 fps");
    }
}

void TestRecorderProcess() {
    std::printf("TestRecorderProcess\n");
    wchar_t exe[MAX_PATH]{};
    ::GetModuleFileNameW(nullptr, exe, MAX_PATH);
    const std::filesystem::path pellic = std::filesystem::path(exe).parent_path() / L"Pellic.exe";
    if (!std::filesystem::exists(pellic)) {
        Check(false, "Pellic.exe next to the test");
        return;
    }
    const std::filesystem::path root = TempRoot() / L"proc";
    std::filesystem::create_directories(root);

    pellic::RecordSessionArgs args;
    args.rect = SmallRegion();
    args.storageDir = (root / L"storage").wstring();
    args.settingsPath = (root / L"settings.ini").wstring();
    args.autoStart = true;
    args.autoStopMs = 1500;
    std::filesystem::create_directories(args.storageDir);
    std::set<std::filesystem::path> existing;
    for (const auto& entry : std::filesystem::directory_iterator(args.storageDir)) {
        existing.insert(entry.path());
    }
    // The bar and its menus follow the interface language chosen in settings.ini, which the child
    // reads itself (portable mode and the packaged app included). English here, so the language and
    // the text lookup are both visible in the child's own log line.
    {
        std::ofstream settingsFile(args.settingsPath, std::ios::binary | std::ios::trunc);
        Check(settingsFile.is_open(), "settings.ini for the recorder child was written");
        settingsFile << "language=en\r\n";
    }

    std::wstring cmd = L"\"" + pellic.wstring() + L"\" " + pellic::kRecordSessionSwitch + pellic::SerializeRecordArgs(args);
    STARTUPINFOW si{};
    si.cb = sizeof(si);
    PROCESS_INFORMATION pi{};
    if (!::CreateProcessW(nullptr, cmd.data(), nullptr, nullptr, FALSE, 0, nullptr, nullptr, &si, &pi)) {
        Check(false, "recorder process starts");
        return;
    }
    ::CloseHandle(pi.hThread);
    const DWORD wait = ::WaitForSingleObject(pi.hProcess, 30000);
    DWORD code = 99;
    if (wait == WAIT_OBJECT_0) {
        ::GetExitCodeProcess(pi.hProcess, &code);
    } else {
        ::TerminateProcess(pi.hProcess, 98);  // this test started it
    }
    ::CloseHandle(pi.hProcess);
    Check(wait == WAIT_OBJECT_0, "recorder process exits by itself");
    Check(code == pellic::kRecordExitSaved, "recorder process reports a saved clip");

    // The child resolved the language from that settings.ini before its first text lookup, and the
    // recording bar's own lookup returned the English wording (tests/test_core.cpp covers the table
    // in both languages; this line is the child's evidence).
    {
        std::string logText;
        if (std::ifstream logFile(root / L"storage" / L"logs" / L"pellic.log", std::ios::binary);
            logFile.is_open()) {
            logText.assign(
                std::istreambuf_iterator<char>(logFile), std::istreambuf_iterator<char>());
        }
        Check(logText.find("language=en") != std::string::npos, "recorder child logs language=en");
        Check(
            logText.find("source label=Source") != std::string::npos,
            "recorder child looks its text up in English");
    }

    std::wstring clip;
    // An old clip or a failed recording under .pending cannot satisfy this run.
    for (const auto& entry : std::filesystem::directory_iterator(args.storageDir)) {
        if (entry.path().extension() == L".mp4" && !existing.contains(entry.path())) {
            clip = entry.path().wstring();
        }
    }
    Check(!clip.empty(), "an MP4 was saved in the storage folder");
    if (!clip.empty()) {
        pellic::ComScope com;
        pellic::MfScope mf;
        const pellic::VideoProbe probe = pellic::ProbeVideoFile(clip);
        Check(probe.ok && probe.width == 320 && probe.height == 180, "saved clip has the expected size");
        std::printf("    %ls: %dx%d %.2f fps %ls %lld ms\n", clip.c_str(), probe.width, probe.height, probe.fps,
                    probe.codec.c_str(), probe.durationMs);

        // The gallery's poster helper child.
        const std::wstring jpg = (root / L"poster.jpg").wstring();
        std::filesystem::remove(jpg);
        std::wstring tcmd = L"\"" + pellic.wstring() + L"\" " + pellic::kVideoThumbSwitch +
                            pellic::SerializeVideoThumbArgs(clip, jpg, 200, 120);
        PROCESS_INFORMATION tpi{};
        if (::CreateProcessW(nullptr, tcmd.data(), nullptr, nullptr, FALSE, 0, nullptr, nullptr, &si, &tpi)) {
            ::CloseHandle(tpi.hThread);
            const DWORD w = ::WaitForSingleObject(tpi.hProcess, 20000);
            DWORD tcode = 99;
            if (w == WAIT_OBJECT_0) {
                ::GetExitCodeProcess(tpi.hProcess, &tcode);
            } else {
                ::TerminateProcess(tpi.hProcess, 98);
            }
            ::CloseHandle(tpi.hProcess);
            Check(tcode == 0, "video-thumb helper succeeds");
        }
        std::error_code ec2;
        Check(std::filesystem::exists(jpg) && std::filesystem::file_size(jpg, ec2) > 100, "poster JPEG was written");

        // Batch: one helper makes several posters; a failing job leaves no partial file and the
        // exit code reports it, while the other jobs still succeed.
        {
            std::vector<pellic::VideoThumbJob> jobs;
            for (int i = 0; i < 3; ++i) {
                jobs.push_back({clip, (root / (L"batch" + std::to_wstring(i) + L".jpg")).wstring()});
                std::filesystem::remove(jobs.back().outPath);
            }
            jobs.push_back({(root / L"missing.mp4").wstring(), (root / L"batch_missing.jpg").wstring()});
            std::wstring bcmd = L"\"" + pellic.wstring() + L"\" " + pellic::kVideoThumbSwitch +
                                     pellic::SerializeVideoThumbBatch(jobs, 224, 141);
            PROCESS_INFORMATION bpi{};
            LARGE_INTEGER f, t0, t1;
            ::QueryPerformanceFrequency(&f);
            ::QueryPerformanceCounter(&t0);
            DWORD bcode = 99;
            if (::CreateProcessW(nullptr, bcmd.data(), nullptr, nullptr, FALSE, 0, nullptr, nullptr, &si, &bpi)) {
                ::CloseHandle(bpi.hThread);
                if (::WaitForSingleObject(bpi.hProcess, 30000) == WAIT_OBJECT_0) {
                    ::GetExitCodeProcess(bpi.hProcess, &bcode);
                } else {
                    ::TerminateProcess(bpi.hProcess, 98);
                }
                ::CloseHandle(bpi.hProcess);
            }
            ::QueryPerformanceCounter(&t1);
            const double ms = 1000.0 * static_cast<double>(t1.QuadPart - t0.QuadPart) / static_cast<double>(f.QuadPart);
            std::printf("    batch of 3 posters + 1 failing job: %.0f ms\n", ms);
            Check(bcode == 1, "batch helper reports the failed job");
            for (int i = 0; i < 3; ++i) {
                std::error_code e3;
                Check(std::filesystem::exists(jobs[i].outPath) && std::filesystem::file_size(jobs[i].outPath, e3) > 100,
                      "batch poster JPEG was written");
            }
            Check(!std::filesystem::exists(jobs[3].outPath), "failed job leaves no JPEG behind");
            // Generous bound: it only catches the old ~1 s per file decode path coming back.
            Check(ms < 6000.0, "three posters in one helper take well under 6 s");
        }
    }
}

// Microphone sensitivity and the gauge rules: pure functions, so they run without a device.
void TestMicMeter() {
    Check(pellic::ClampMicGainPercent(-1) == 0 && pellic::ClampMicGainPercent(300) == 300,
          "sensitivity stays within 0-300 %");
    Check(pellic::ScaleMicSample(10000, 100) == 10000, "100 % leaves a sample unchanged");
    Check(pellic::ScaleMicSample(10000, 300) == 30000, "300 % triples a sample without clamping");
    Check(pellic::ScaleMicSample(-20000, 300) == -60000, "negative samples scale symmetrically");
    Check(pellic::ScaleMicSample(10000, 0) == 0, "0 % mutes the microphone");
    Check(pellic::MicMeterSegments(0) == 0 && pellic::MicMeterSegments(183) == 0, "silence lights no segment");
    Check(pellic::MicMeterSegments(184) == 1, "the quietest threshold lights one segment");
    Check(pellic::MicMeterSegments(11627) == pellic::kMicMeterSegments, "a peak near -9 dBFS lights every segment");
    Check(!pellic::MicMeterClipped(32766) && pellic::MicMeterClipped(32767), "full scale counts as clipping");

    pellic::MicLevelMeter meter;
    Check(meter.GainPercent() == 100, "the meter starts at 100 %");
    meter.SetGainPercent(450);
    Check(meter.GainPercent() == 300, "the meter clamps sensitivity");
    meter.NotePeak(100);
    meter.NotePeak(5000);
    meter.NotePeak(200);
    Check(meter.TakePeak() == 5000, "TakePeak returns the largest peak since the last call");
    Check(meter.TakePeak() == 0, "TakePeak resets after it is read");
}

}  // namespace

int main() {
    TestMicMeter();
    TestEncoderEnumeration();
    // PELLIC_FORCE_REC_TESTS=1 runs them on a session whose input desktop is unavailable (the
    // pipeline then records whatever the fallback capture returns).
    wchar_t force[4]{};
    const bool forced = ::GetEnvironmentVariableW(L"PELLIC_FORCE_REC_TESTS", force, 4) == 1 && force[0] == L'1';
    if (pellic_test::SkipInteractive() && !forced) {
        pellic_test::ReportSkip("recording smoke tests");
    } else {
        TestMp4Software();
        TestMp4AutoEncoder();
        TestGif();
        TestRecorderProcess();
    }
    std::printf("\nSummary: %d checks, %d failed\n", g_total, g_failed);
    return g_failed == 0 ? 0 : 1;
}
