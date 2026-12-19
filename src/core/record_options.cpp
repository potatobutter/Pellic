#include "core/record_options.h"

#include <algorithm>
#include <cmath>

namespace pellic {

namespace {

struct Box {
    int w;
    int h;
};

Box PresetBox(ResolutionPreset preset) noexcept {
    switch (preset) {
    case ResolutionPreset::P1080: return {1920, 1080};
    case ResolutionPreset::P720: return {1280, 720};
    case ResolutionPreset::P480: return {854, 480};
    case ResolutionPreset::Source: break;
    }
    return {0, 0};
}

Box CodecBox(RecordFormat format) noexcept {
    switch (format) {
    case RecordFormat::Mp4Hevc: return {8192, 4320};
    case RecordFormat::Gif: return {1280, 720};
    case RecordFormat::Mp4H264: break;
    }
    return {4096, 2304};
}

int EvenFloor(double value) noexcept {
    int v = static_cast<int>(std::floor(value));
    v &= ~1;
    return (std::max)(v, 2);
}

}  // namespace

int NormalizeRecordFps(int fps) noexcept {
    if (fps <= 22) {
        return 15;
    }
    if (fps <= 45) {
        return 30;
    }
    return 60;
}

int EffectiveRecordFps(RecordFormat format, int fps) noexcept {
    const int normalized = NormalizeRecordFps(fps);
    return format == RecordFormat::Gif ? (std::min)(normalized, 15) : normalized;
}

int ClampMicGainPercent(int percent) noexcept {
    return (std::clamp)(percent, kMicGainMin, kMicGainMax);
}

std::pair<int, int> ComputeOutputSize(int srcWidth, int srcHeight, ResolutionPreset preset, RecordFormat format) noexcept {
    srcWidth = (std::max)(srcWidth, 2);
    srcHeight = (std::max)(srcHeight, 2);

    double scale = 1.0;
    const Box codec = CodecBox(format);
    scale = (std::min)(scale, static_cast<double>(codec.w) / srcWidth);
    scale = (std::min)(scale, static_cast<double>(codec.h) / srcHeight);

    const Box limit = PresetBox(preset);
    if (limit.w > 0) {
        scale = (std::min)(scale, static_cast<double>(limit.w) / srcWidth);
        scale = (std::min)(scale, static_cast<double>(limit.h) / srcHeight);
    }

    if (scale >= 1.0) {
        return {EvenFloor(srcWidth), EvenFloor(srcHeight)};
    }
    return {EvenFloor(srcWidth * scale), EvenFloor(srcHeight * scale)};
}

const char* ResolutionPresetIniValue(ResolutionPreset preset) noexcept {
    switch (preset) {
    case ResolutionPreset::P1080: return "1080p";
    case ResolutionPreset::P720: return "720p";
    case ResolutionPreset::P480: return "480p";
    case ResolutionPreset::Source: break;
    }
    return "source";
}

bool ParseResolutionPreset(std::string_view text, ResolutionPreset& out) noexcept {
    if (text == "source") {
        out = ResolutionPreset::Source;
    } else if (text == "1080p") {
        out = ResolutionPreset::P1080;
    } else if (text == "720p") {
        out = ResolutionPreset::P720;
    } else if (text == "480p") {
        out = ResolutionPreset::P480;
    } else {
        return false;
    }
    return true;
}

const char* RecordFormatIniValue(RecordFormat format) noexcept {
    switch (format) {
    case RecordFormat::Mp4Hevc: return "mp4_hevc";
    case RecordFormat::Gif: return "gif";
    case RecordFormat::Mp4H264: break;
    }
    return "mp4_h264";
}

bool ParseRecordFormat(std::string_view text, RecordFormat& out) noexcept {
    if (text == "mp4_h264") {
        out = RecordFormat::Mp4H264;
    } else if (text == "mp4_hevc") {
        out = RecordFormat::Mp4Hevc;
    } else if (text == "gif") {
        out = RecordFormat::Gif;
    } else {
        return false;
    }
    return true;
}

const wchar_t* RecordFormatExtension(RecordFormat format) noexcept {
    return format == RecordFormat::Gif ? L".gif" : L".mp4";
}

}  // namespace pellic
