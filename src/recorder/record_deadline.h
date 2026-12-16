#pragma once

#include <algorithm>
#include <cstdint>
#include <limits>

namespace pellic {

enum class RecordDeadlineStage { Idle, Starting, Recording, Stopping };

struct RecordTimeouts {
    uint64_t startupMs = 30000;
    uint64_t stalledFrameMs = 15000;
    uint64_t stopMs = 30000;
};

// Pure monotonic-clock policy. The helper watchdog serializes access to this object.
// Once a deadline passes, late progress/completion cannot revive or publish that job.
class RecordDeadline {
public:
    explicit RecordDeadline(RecordTimeouts timeouts = {}) : timeouts_(timeouts) {}

    bool Start(uint64_t now) noexcept {
        if (stage_ != RecordDeadlineStage::Idle) return false;
        stage_ = RecordDeadlineStage::Starting;
        deadline_ = After(now, timeouts_.startupMs);
        return true;
    }
    bool Running(uint64_t now) noexcept {
        if (stage_ != RecordDeadlineStage::Starting || Expired(now)) return false;
        stage_ = RecordDeadlineStage::Recording;
        deadline_ = After(now, timeouts_.stalledFrameMs);
        return true;
    }
    bool Progress(uint64_t now) noexcept {
        if (Expired(now)) return false;
        // A frame already in flight may finish after the user requested stop.
        // Accept it without changing the fixed drain/cleanup deadline.
        if (stage_ == RecordDeadlineStage::Stopping) return true;
        if (stage_ != RecordDeadlineStage::Recording) return false;
        deadline_ = After(now, timeouts_.stalledFrameMs);
        return true;
    }
    bool Stop(uint64_t now) noexcept {
        if (Expired(now)) return false;
        // Audio drain, Finalize, native destructors and thread join share one budget.
        // Repeated stop requests or a late frame must never extend it.
        if (stage_ != RecordDeadlineStage::Stopping) {
            const auto limit = After(now, timeouts_.stopMs);
            deadline_ = stage_ == RecordDeadlineStage::Starting ? (std::min)(deadline_, limit) : limit;
            stage_ = RecordDeadlineStage::Stopping;
        }
        return true;
    }
    bool Complete(uint64_t now) noexcept {
        if (Expired(now)) return false;
        stage_ = RecordDeadlineStage::Idle;
        deadline_ = 0;
        return true;
    }
    bool Expired(uint64_t now) const noexcept {
        return stage_ != RecordDeadlineStage::Idle && now >= deadline_;
    }
    RecordDeadlineStage Stage() const noexcept { return stage_; }
    uint64_t Remaining(uint64_t now) const noexcept { return now < deadline_ ? deadline_ - now : 0; }

private:
    static uint64_t After(uint64_t now, uint64_t delay) noexcept {
        return now + (std::min)(delay, (std::numeric_limits<uint64_t>::max)() - now);
    }
    RecordTimeouts timeouts_;
    RecordDeadlineStage stage_ = RecordDeadlineStage::Idle;
    uint64_t deadline_ = 0;
};

}  // namespace pellic
