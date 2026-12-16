#pragma once

#include <chrono>
#include <filesystem>
#include <fstream>
#include <iomanip>
#include <random>
#include <string>
#ifdef _WIN32
#include <windows.h>
#endif

namespace pellic {

// Encoders only see a private path. Only a finalized recording is published.
// Interrupted work remains in .pending, outside the gallery, for diagnosis.
class RecordingOutput {
public:
    bool Begin(const std::filesystem::path& target, std::wstring& error) {
        target_ = target;
        std::error_code ec;
        auto root = target.parent_path() / ".pending";
        std::filesystem::create_directories(root, ec);
        if (ec) return Fail(error, L"could not create recording staging directory");
        const auto clock = std::chrono::steady_clock::now().time_since_epoch().count();
        for (unsigned attempt = 0; attempt != 128; ++attempt) {
            directory_ = root / (std::to_string(clock) + "-" + std::to_string(std::random_device{}()));
            if (std::filesystem::create_directory(directory_, ec)) break;
            if (ec || attempt == 127) return Fail(error, L"could not reserve recording staging directory");
        }
        working_ = directory_ / target.filename();
        std::ofstream receipt(directory_ / "receipt.txt", std::ios::binary);
        const auto name = target.filename().u8string();
        receipt << "pellic-recording-v1\nprepared\n";
        receipt << std::quoted(std::string(name.begin(), name.end())) << '\n';
        receipt.flush();
        if (!receipt) return Fail(error, L"could not write recording receipt");
        return true;
    }
    const std::filesystem::path& WorkingPath() const noexcept { return working_; }
    bool Publish(std::wstring& error) {
        std::error_code ec;
        if (working_.empty() || !std::filesystem::is_regular_file(working_, ec) ||
            std::filesystem::file_size(working_, ec) == 0 || ec) {
            return Fail(error, L"recording output is missing or empty");
        }
#ifdef _WIN32
        // Same-volume rename with no REPLACE_EXISTING, including a racing target.
        if (!::MoveFileExW(working_.c_str(), target_.c_str(), MOVEFILE_WRITE_THROUGH)) {
            return Fail(error, L"could not publish recording; staged file was retained");
        }
#else
        std::filesystem::create_hard_link(working_, target_, ec);
        if (ec) return Fail(error, L"could not publish recording; staged file was retained");
        std::filesystem::remove(working_, ec);
#endif
        // The publication is committed; cleanup failure must not trigger retry.
        std::filesystem::remove_all(directory_, ec);
        return true;
    }
private:
    std::filesystem::path target_, directory_, working_;
    static bool Fail(std::wstring& error, const wchar_t* text) { error = text; return false; }
};
}  // namespace pellic
