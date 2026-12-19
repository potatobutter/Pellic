#pragma once

#include <chrono>
#include <condition_variable>
#include <functional>
#include <mutex>
#include <thread>
#include <utility>

#include "recorder/record_deadline.h"

namespace pellic {

// Constructed only by the short-lived recorder helper. The tray does not instantiate
// this thread, timer or any recorder object. The timeout callback must not acquire
// recorder/native locks; production terminates the isolated helper with failure.
class RecordWatchdog {
public:
    explicit RecordWatchdog(std::function<void(RecordDeadlineStage)> expired, RecordTimeouts timeouts = {})
        : deadline_(timeouts), expired_(std::move(expired)), thread_([this] { Watch(); }) {}
    ~RecordWatchdog() {
        { std::lock_guard lock(mutex_); closed_ = true; }
        changed_.notify_all();
        thread_.join();
    }
    RecordWatchdog(const RecordWatchdog&) = delete;
    RecordWatchdog& operator=(const RecordWatchdog&) = delete;

    bool Start() { return Change(&RecordDeadline::Start); }
    bool Running() { return Change(&RecordDeadline::Running); }
    bool Stop() { return Change(&RecordDeadline::Stop); }
    bool Complete() { return Change(&RecordDeadline::Complete); }
    bool Progress() {
        std::lock_guard lock(mutex_);
        return !expiredFired_ && deadline_.Progress(Now());
    }

private:
    static uint64_t Now() noexcept {
        return static_cast<uint64_t>(std::chrono::duration_cast<std::chrono::milliseconds>(
            std::chrono::steady_clock::now().time_since_epoch()).count());
    }
    bool Change(bool (RecordDeadline::*operation)(uint64_t) noexcept) {
        bool ok;
        { std::lock_guard lock(mutex_); ok = !expiredFired_ && (deadline_.*operation)(Now()); }
        changed_.notify_all();
        return ok;
    }
    void Watch() {
        std::unique_lock lock(mutex_);
        while (!closed_) {
            if (deadline_.Stage() == RecordDeadlineStage::Idle) {
                changed_.wait(lock);
                continue;
            }
            const auto now = Now();
            if (deadline_.Expired(now)) {
                expiredFired_ = true;
                const auto stage = deadline_.Stage();
                lock.unlock();
                expired_(stage);
                return;
            }
            changed_.wait_for(lock, std::chrono::milliseconds(deadline_.Remaining(now)));
        }
    }

    std::mutex mutex_;
    std::condition_variable changed_;
    RecordDeadline deadline_;
    std::function<void(RecordDeadlineStage)> expired_;
    bool closed_ = false;
    bool expiredFired_ = false;
    std::thread thread_;
};

}  // namespace pellic
