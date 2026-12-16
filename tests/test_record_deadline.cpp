// Actual helper-process timeout tests: no desktop, GPU, MF, audio or network needed.
#include <windows.h>

#include <filesystem>
#include <fstream>
#include <iostream>
#include <stdexcept>
#include <string>
#include <thread>

#include "recorder/record_watchdog.h"
#include "recorder/recording_output.h"
#include "recorder/session_ui.h"

#define CHECK(x) do { if (!(x)) throw std::runtime_error(#x); } while (false)

namespace {
namespace fs = std::filesystem;

int Child(const std::wstring& mode, const fs::path& target) {
    pellic::RecordingOutput output;
    std::wstring error;
    CHECK(output.Begin(target, error));
    { std::ofstream file(output.WorkingPath()); file << "staged-test-output"; }
    // Short injectable budgets only exist in this test executable. Production uses
    // 30 s startup, 15 s frame-loop stall, 30 s stop/drain/cleanup.
    pellic::RecordWatchdog watchdog([](pellic::RecordDeadlineStage) {
        ::TerminateProcess(::GetCurrentProcess(), pellic::kRecordExitTimedOut);
    }, {250, 150, 250});
    std::thread native([&] {
        if (mode == L"cancel-discovery") {
            CHECK(watchdog.Stop());
            ::Sleep(INFINITE);
        }
        CHECK(watchdog.Start());
        if (mode == L"startup") ::Sleep(INFINITE);
        CHECK(watchdog.Running());
        if (mode == L"frame") ::Sleep(INFINITE);
        if (mode == L"static-screen") {
            // A static screen still completes capture/encode iterations. Progress is
            // not tied to a changed desktop image or a new DXGI update.
            for (int i = 0; i < 24; ++i) { ::Sleep(20); CHECK(watchdog.Progress()); }
        }
        CHECK(watchdog.Stop());
        if (mode == L"stop") ::Sleep(INFINITE);
        if (mode == L"drain") {
            for (;;) { ::Sleep(20); watchdog.Progress(); watchdog.Stop(); }
        }
        if (mode == L"cleanup") {
            // Finalize already returned, but releasing a native object has not.
            struct NativeObject { ~NativeObject() { ::Sleep(INFINITE); } } object;
        }
    });
    native.join();
    CHECK(watchdog.Complete());
    CHECK(output.Publish(error));
    return pellic::kRecordExitSaved;
}

void ProcessCase(const fs::path& exe, const fs::path& root, const std::wstring& mode, bool success) {
    const auto dir = root / mode;
    fs::create_directories(dir);
    const auto target = dir / "clip.mp4";
    std::wstring cmd = L"\"" + exe.wstring() + L"\" --child " + mode + L" \"" + target.wstring() + L"\"";
    STARTUPINFOW startup{sizeof(startup)};
    PROCESS_INFORMATION process{};
    CHECK(::CreateProcessW(exe.c_str(), cmd.data(), nullptr, nullptr, FALSE, CREATE_NO_WINDOW,
                           nullptr, nullptr, &startup, &process));
    ::CloseHandle(process.hThread);
    const DWORD waited = ::WaitForSingleObject(process.hProcess, 5000);
    if (waited != WAIT_OBJECT_0) {
        ::TerminateProcess(process.hProcess, 99);
        ::WaitForSingleObject(process.hProcess, 2000);
    }
    DWORD code = 99;
    ::GetExitCodeProcess(process.hProcess, &code);
    ::CloseHandle(process.hProcess);
    CHECK(waited == WAIT_OBJECT_0);
    CHECK(code == static_cast<DWORD>(success ? pellic::kRecordExitSaved : pellic::kRecordExitTimedOut));
    CHECK(fs::exists(target) == success);
    size_t receipts = 0, partial = 0;
    for (const auto& item : fs::recursive_directory_iterator(dir / ".pending")) {
        if (item.path().filename() == "receipt.txt") ++receipts;
        if (item.path().filename() == "clip.mp4") ++partial;
    }
    CHECK(receipts == (success ? 0u : 1u));
    CHECK(partial == (success ? 0u : 1u));
    std::wcout << mode << L": bounded exit, publication and staged receipt verified\n";
}
}  // namespace

int wmain(int argc, wchar_t** argv) {
    try {
        if (argc == 4 && std::wstring(argv[1]) == L"--child") return Child(argv[2], argv[3]);
        wchar_t exeBuffer[32768]{};
        CHECK(::GetModuleFileNameW(nullptr, exeBuffer, 32768) != 0);
        const auto root = fs::temp_directory_path() / (L"pellic-deadline-" + std::to_wstring(::GetCurrentProcessId()));
        fs::create_directories(root);
        for (const auto* mode : {L"startup", L"frame", L"stop", L"drain", L"cleanup", L"cancel-discovery"}) {
            ProcessCase(exeBuffer, root, mode, false);
        }
        ProcessCase(exeBuffer, root, L"static-screen", true);
        CHECK(::GetModuleHandleW(L"mfplat.dll") == nullptr);
        CHECK(::GetModuleHandleW(L"d3d11.dll") == nullptr);
        CHECK(::GetModuleHandleW(L"dxgi.dll") == nullptr);
        fs::remove_all(root);
    } catch (const std::exception& error) {
        std::cerr << error.what() << '\n';
        return 1;
    }
    return 0;
}
