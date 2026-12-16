#pragma once

#include <cstdint>
#include <cstddef>
#include <deque>
#include <utility>
#include <vector>

namespace pellic {

struct AudioChunk {
    std::vector<int16_t> samples;
    int64_t timestamp = 0;
    uint32_t frames = 0;
};

// Called under the recorder's audio mutex. The limit covers both capture
// sources together and is checked before allocating/copying sample storage.
class AudioQueue {
public:
    explicit AudioQueue(size_t maxFrames = 48000 * 4, size_t maxChunks = 512)
        : maxFrames_(maxFrames), maxChunks_(maxChunks) {}
    bool Push(const int16_t* samples, uint32_t frames, int64_t timestamp) {
        if (frames == 0) return true;
        if (!samples || frames > maxFrames_ - frames_ || chunks_.size() >= maxChunks_) return false;
        AudioChunk chunk;
        chunk.samples.assign(samples, samples + static_cast<size_t>(frames) * 2);
        chunk.frames = frames;
        chunk.timestamp = timestamp;
        chunks_.push_back(std::move(chunk));
        frames_ += frames;
        return true;
    }
    std::deque<AudioChunk> Take() {
        std::deque<AudioChunk> result;
        result.swap(chunks_);
        frames_ = 0;
        return result;
    }
    void Clear() { chunks_.clear(); frames_ = 0; }
    size_t Frames() const noexcept { return frames_; }
private:
    size_t maxFrames_, maxChunks_, frames_ = 0;
    std::deque<AudioChunk> chunks_;
};

template<class Writer>
bool WriteAudioChunks(const std::deque<AudioChunk>& chunks, Writer&& write) {
    for (const auto& chunk : chunks) {
        if (!write(chunk)) return false;
    }
    return true;
}

}  // namespace pellic
