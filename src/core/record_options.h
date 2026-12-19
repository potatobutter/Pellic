#pragma once

#include <cstdint>
#include <string>
#include <string_view>
#include <utility>

namespace pellic {

enum class RecordFormat : int {
    Mp4H264 = 0,
    Mp4Hevc = 1,
    Gif = 2,
};

enum class ResolutionPreset : int {
    Source = 0,
    P1080 = 1,
    P720 = 2,
    P480 = 3,
};

// Encoder choice in RecordOptions::encoder: empty = automatic (first hardware encoder, else software).
inline constexpr wchar_t kEncoderSoftware[] = L"software";

// Microphone sensitivity in percent: 100 leaves the microphone unchanged, 0 mutes it.
inline constexpr int kMicGainMin = 0;
inline constexpr int kMicGainMax = 300;
inline constexpr int kMicGainDefault = 100;
inline constexpr int kMicGainStep = 25;  // the steps offered in the session bar's menu

// Clamps a value to kMicGainMin..kMicGainMax.
int ClampMicGainPercent(int percent) noexcept;

// What the session bar remembers between recordings (persisted in settings.ini).
struct RecordOptions {
    ResolutionPreset resolution = ResolutionPreset::Source;
    int fps = 30;                       // 15 / 30 / 60
    std::wstring encoder;               // hardware MFT friendly name, kEncoderSoftware, or empty
    RecordFormat format = RecordFormat::Mp4H264;
    bool systemAudio = true;
    bool microphone = false;
    std::wstring micDeviceId;           // empty = default capture endpoint
    int micGainPercent = kMicGainDefault;  // kMicGainMin..kMicGainMax; applies to the microphone only

    bool operator==(const RecordOptions& other) const noexcept {
        return resolution == other.resolution && fps == other.fps && encoder == other.encoder &&
               format == other.format && systemAudio == other.systemAudio &&
               microphone == other.microphone && micDeviceId == other.micDeviceId &&
               micGainPercent == other.micGainPercent;
    }
    bool operator!=(const RecordOptions& other) const noexcept { return !(*this == other); }
};

// Snaps to 15 / 30 / 60.
int NormalizeRecordFps(int fps) noexcept;
// GIF output never exceeds 15 fps.
int EffectiveRecordFps(RecordFormat format, int fps) noexcept;

// Output frame size for a captured region: aspect ratio kept, never upscaled, limited by the
// preset (source / 1080p / 720p / 480p), by what the codec accepts (H.264 4096x2304, HEVC
// 8192x4320) and, for GIF, by 1280x720. Both dimensions are even and at least 2.
std::pair<int, int> ComputeOutputSize(int srcWidth, int srcHeight, ResolutionPreset preset, RecordFormat format) noexcept;

const char* ResolutionPresetIniValue(ResolutionPreset preset) noexcept;
bool ParseResolutionPreset(std::string_view text, ResolutionPreset& out) noexcept;
const char* RecordFormatIniValue(RecordFormat format) noexcept;
bool ParseRecordFormat(std::string_view text, RecordFormat& out) noexcept;

// File extension (with dot) for a format.
const wchar_t* RecordFormatExtension(RecordFormat format) noexcept;

}  // namespace pellic
