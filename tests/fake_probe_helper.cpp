// Test-only stand-in for `Pellic.exe --element-probe`, pointed at by
// SetElementProbeHelperExeForTest in the timeout/prefetch tests. It speaks the same
// fixed binary wire format on stdin/stdout (tagged reply frames; a prefetch batch is
// a flagged request header + count + work items). Behaviour is selected by the
// inherited environment variable PELLIC_FAKE_PROBE_HELPER_MODE:
//   sleep           read one request, then sleep 30 s without replying (a hung helper)
//   reply           answer every request immediately with one Pane element around the point
//   prefetch-slow  threaded like the real helper: real requests are answered
//                   immediately from the request loop while a prefetch thread
//                   "collects" each window in 700 ms, pausing (cutting the
//                   window short, retrying it whole after a 40 ms idle gap,
//                   capped at 3 attempts per window) whenever a real request
//                   lands, and otherwise sends one prefetch frame per window
//                   plus exactly one terminator when the batch really ends
//   prefetch-cut   like prefetch-slow, but the first window's collection is
//                   always cut short after 80 ms (simulating a window that is
//                   preempted on every attempt): it is dropped without a frame
//                   after the attempt cap, the rest of the batch still arrives
//   late-reply    first real request sleeps 600 ms, then answers with the
//                   target window inset by 40 px (kind Pane); later requests
//                   answer at once the same way
//   slow-reply    like late-reply but the first request sleeps 1200 ms (past
//                   the tray's 400 ms interim fallback, inside its deadline)
//   reply-250     like late-reply but the first request sleeps 250 ms (a
//                   healthy cold first reply: inside the 500 ms reveal cap,
//                   past the old 150 ms cap)
//   prefetch-hang  single-threaded legacy behaviour: the first window sleeps
//                   30 s (a hung app): the tray's no-progress watchdog abandons
//                   the batch wait, and a real request issued meanwhile hits the
//                   reply deadline because this stand-in never reads it in time
// Anything else acts as reply. This binary is never shipped.
#include <windows.h>

#include <atomic>
#include <chrono>
#include <condition_variable>
#include <cstdint>
#include <cstdio>
#include <cwchar>
#include <cstring>
#include <deque>
#include <memory>
#include <mutex>
#include <string>
#include <thread>

namespace {

constexpr uint32_t kWireMagic = 0x31454C50;  // "PLE1", same as element_probe.cpp
constexpr uint32_t kWireRequestPrefetchBatch = 2;
constexpr uint32_t kWireReplyReal = 0;
constexpr uint32_t kWireReplyPrefetch = 1;
constexpr uint32_t kWireReplyPrefetchEnd = 2;
constexpr uint32_t kWireReplySnapshot = 5;
// Mirrors of the real helper's pause/resume constants (see element_probe.cpp).
constexpr auto kResumeIdleGap = std::chrono::milliseconds(40);
constexpr auto kResumeMaxIdleGap = std::chrono::milliseconds(320);
constexpr int kMaxAttemptsPerWindow = 3;
constexpr DWORD kWindowCollectMs = 700;
constexpr DWORD kSelfCutCollectMs = 80;

#pragma pack(push, 1)
struct WireRequest {
    uint32_t magic = kWireMagic;
    uint32_t reserved = 0;
    uint64_t hwnd = 0;
    int32_t x = 0;
    int32_t y = 0;
    uint64_t captureStartTickMs = 0;  // mirrors element_probe.cpp
};
static_assert(sizeof(WireRequest) == 32, "WireRequest layout must match element_probe.cpp");
struct WireElement {
    RECT rc{};
    int32_t kind = 0;
};
struct WireReplyHeader {
    uint32_t chainCount = 0;
    uint32_t snapshotCount = 0;
    int32_t anchorIndex = -1;
    uint32_t reserved = 0;
    uint64_t hwnd = 0;
    uint32_t chainMs = 0;
    uint32_t helperStartMs = 0;
    uint32_t source = 0;
    uint32_t flags = 0;
    uint32_t rectMs = 0;
    uint32_t rectCalls = 0;
    uint64_t sentTickMs = 0;
    uint32_t slowestRectMs = 0;
    uint32_t slowestRectChildren = 0;
    uint32_t slowestRectDepth = 0;
    uint32_t rejectedMs = 0;
    uint32_t preliminaryMs = 0;
};
struct WireSnapshotElement {
    RECT rc{};
    int32_t kind = 0;
    int32_t parent = -1;
};
struct WirePrefetchWindow {
    uint64_t hwnd = 0;
    RECT rc{};
};
#pragma pack(pop)

void FakeLog(const char* msg, long long extra = -1) {
    wchar_t path[MAX_PATH]{};
    DWORD n = ::GetTempPathW(MAX_PATH, path);
    if (n == 0 || n >= MAX_PATH) {
        return;
    }
    std::wstring full = std::wstring(path, n) + L"pellic_fake_debug.log";
    HANDLE f = ::CreateFileW(full.c_str(), FILE_APPEND_DATA, FILE_SHARE_READ | FILE_SHARE_WRITE, nullptr,
                             OPEN_ALWAYS, FILE_ATTRIBUTE_NORMAL, nullptr);
    if (f == INVALID_HANDLE_VALUE) {
        return;
    }
    char buf[256];
    const int len = std::snprintf(buf, sizeof(buf), "[%llu] %s %lld\n",
                                  static_cast<unsigned long long>(::GetTickCount64()), msg, extra);
    DWORD written = 0;
    if (len > 0) {
        ::WriteFile(f, buf, static_cast<DWORD>(len), &written, nullptr);
    }
    ::CloseHandle(f);
}

bool ReadExact(HANDLE h, void* buf, DWORD size) {
    auto* p = static_cast<uint8_t*>(buf);
    while (size > 0) {
        DWORD got = 0;
        if (!::ReadFile(h, p, size, &got, nullptr) || got == 0) {
            return false;
        }
        p += got;
        size -= got;
    }
    return true;
}

bool WriteExact(HANDLE h, const void* buf, DWORD size) {
    const auto* p = static_cast<const uint8_t*>(buf);
    while (size > 0) {
        DWORD put = 0;
        if (!::WriteFile(h, p, size, &put, nullptr) || put == 0) {
            return false;
        }
        p += put;
        size -= put;
    }
    return true;
}

// Serializes frames from the request loop and the prefetch thread.
std::mutex g_writeMutex;

bool WriteFrame(HANDLE out, uint32_t tag, uint64_t hwnd, const WireElement* chain, uint32_t chainCount,
                const WireSnapshotElement* snap, uint32_t snapCount, int32_t anchorIndex = -1) {
    WireReplyHeader header;
    header.chainCount = chainCount;
    header.snapshotCount = snapCount;
    header.anchorIndex = anchorIndex;
    header.reserved = tag;
    header.hwnd = hwnd;
    std::lock_guard<std::mutex> lock(g_writeMutex);
    return WriteExact(out, &header, sizeof(header)) &&
           (chainCount == 0 || WriteExact(out, chain, chainCount * sizeof(WireElement))) &&
           (snapCount == 0 || WriteExact(out, snap, snapCount * sizeof(WireSnapshotElement)));
}

// One prefetched window: the window itself (kind Window=1) plus an inset pane
// (kind Pane=2) so a cached chain resolves points inside the pane.
bool WritePrefetchFrame(HANDLE out, const WirePrefetchWindow& w) {
    WireSnapshotElement entries[2];
    entries[0].rc = w.rc;
    entries[0].kind = 1;
    entries[0].parent = -1;
    entries[1].rc = RECT{w.rc.left + 10, w.rc.top + 10, w.rc.right - 10, w.rc.bottom - 10};
    if (entries[1].rc.right <= entries[1].rc.left || entries[1].rc.bottom <= entries[1].rc.top) {
        entries[1].rc = w.rc;
    }
    entries[1].kind = 2;
    entries[1].parent = 0;
    return WriteFrame(out, kWireReplyPrefetch, w.hwnd, nullptr, 0, entries, 2);
}

bool RequestPending(HANDLE in) {
    DWORD avail = 0;
    return ::PeekNamedPipe(in, nullptr, 0, nullptr, &avail, nullptr) && avail >= sizeof(WireRequest);
}

// Pause/resume control mirroring the real helper's PrefetchControl.
struct FakeControl {
    std::mutex mutex;
    std::condition_variable cv;
    bool abort = false;
    bool pauseRequested = false;
    bool realPending = false;
    bool hasLastReal = false;
    std::chrono::steady_clock::time_point lastRealServed{};
    int consecutiveCuts = 0;
    std::chrono::milliseconds requiredIdle{kResumeIdleGap};
    std::atomic<bool> stopCollect{false};

    void NoteCut() {
        std::lock_guard<std::mutex> lock(mutex);
        ++consecutiveCuts;
        const int shift = consecutiveCuts < 3 ? consecutiveCuts : 3;
        requiredIdle = kResumeIdleGap * (1 << shift);
        if (requiredIdle > kResumeMaxIdleGap) {
            requiredIdle = kResumeMaxIdleGap;
        }
    }
    void ResetIdle() {
        std::lock_guard<std::mutex> lock(mutex);
        consecutiveCuts = 0;
        requiredIdle = kResumeIdleGap;
    }

    void BeginReal() {
        std::lock_guard<std::mutex> lock(mutex);
        realPending = true;
        pauseRequested = true;
        stopCollect.store(true);
    }
    void EndReal() {
        {
            std::lock_guard<std::mutex> lock(mutex);
            realPending = false;
            pauseRequested = true;
            stopCollect.store(true);
            hasLastReal = true;
            lastRealServed = std::chrono::steady_clock::now();
        }
        cv.notify_all();
    }
    void Abort() {
        {
            std::lock_guard<std::mutex> lock(mutex);
            abort = true;
            stopCollect.store(true);
        }
        cv.notify_all();
    }
    bool Aborted() {
        std::lock_guard<std::mutex> lock(mutex);
        return abort;
    }
    bool WaitResumed() {
        std::unique_lock<std::mutex> lock(mutex);
        for (;;) {
            if (abort) {
                return false;
            }
            const auto now = std::chrono::steady_clock::now();
            const bool idleLongEnough =
                !pauseRequested || (hasLastReal && now - lastRealServed >= requiredIdle);
            if (!realPending && idleLongEnough) {
                pauseRequested = false;
                stopCollect.store(false);
                return true;
            }
            auto wake = now + std::chrono::milliseconds(10);
            if (!realPending && pauseRequested && hasLastReal) {
                const auto resumeAt = lastRealServed + requiredIdle;
                if (resumeAt < wake) {
                    wake = resumeAt;
                }
            }
            if (wake > now) {
                cv.wait_for(lock, wake - now);
            } else {
                cv.wait_for(lock, std::chrono::milliseconds(1));
            }
        }
    }
};

enum class CollectOutcome { Done, Cut, Aborted };

// One simulated window collection: sleeps in slices so a pause (real request)
// or abort cuts it short promptly, like the real walkers' child checks.
CollectOutcome CollectSliced(DWORD durationMs, FakeControl& ctrl) {
    const auto start = std::chrono::steady_clock::now();
    for (;;) {
        if (ctrl.Aborted()) {
            return CollectOutcome::Aborted;
        }
        if (ctrl.stopCollect.load()) {
            return CollectOutcome::Cut;
        }
        if (std::chrono::steady_clock::now() - start >=
            std::chrono::milliseconds(durationMs)) {
            return CollectOutcome::Done;
        }
        ::Sleep(5);
    }
}

void PrefetchThread(HANDLE out, std::deque<WirePrefetchWindow> jobsIn, bool selfCutFirst,
                    std::shared_ptr<FakeControl> ctrl) {
    struct QueuedJob {
        WirePrefetchWindow job;
        int index = 0;
        int attempts = 0;
    };
    std::deque<QueuedJob> queue;
    for (size_t i = 0; i < jobsIn.size(); ++i) {
        queue.push_back(QueuedJob{jobsIn[i], static_cast<int>(i), 0});
    }
    bool writeFailed = false;
    while (!queue.empty() && !writeFailed) {
        FakeLog("wait");
        if (!ctrl->WaitResumed()) {
            FakeLog("wait-abort");
            break;
        }
        FakeLog("resumed idx", queue.front().index);
        const QueuedJob& front = queue.front();
        const bool selfCut = selfCutFirst && front.index == 0;
        const CollectOutcome outcome =
            CollectSliced(selfCut ? kSelfCutCollectMs : kWindowCollectMs, *ctrl);
        FakeLog(outcome == CollectOutcome::Done ? "done idx" : outcome == CollectOutcome::Cut ? "CUT idx" : "ABORT idx",
                front.index);
        if (outcome == CollectOutcome::Aborted || ctrl->Aborted()) {
            break;
        }
        // A pause cut (or, for the self-cut window, a simulated always-cut
        // collection): retry whole after the idle gap, capped per window.
        if (outcome == CollectOutcome::Cut || selfCut) {
            ctrl->NoteCut();
            queue.front().attempts += 1;
            if (queue.front().attempts >= kMaxAttemptsPerWindow) {
                queue.pop_front();  // given up: no frame for this window
            }
            continue;
        }
        FakeLog("write-frame idx", front.index);
        if (!WritePrefetchFrame(out, front.job)) {
            FakeLog("write-frame FAILED idx", front.index);
            writeFailed = true;
            break;
        }
        FakeLog("wrote-frame idx", front.index);
        ctrl->ResetIdle();
        queue.pop_front();
    }
    FakeLog("terminator");
    WriteFrame(out, kWireReplyPrefetchEnd, 0, nullptr, 0, nullptr, 0);
    FakeLog("terminator-done");
}

// Threaded modes (prefetch-slow / prefetch-cut): the request loop keeps
// answering real requests immediately while the prefetch thread pauses/resumes.
int ThreadedPrefetchMain(HANDLE in, HANDLE out, bool selfCutFirst) {
    std::shared_ptr<FakeControl> ctrl;
    std::thread prefetchThread;
    const auto stopPrefetch = [&]() {
        if (ctrl) {
            ctrl->Abort();
        }
        if (prefetchThread.joinable()) {
            prefetchThread.join();
        }
    };
    int exitCode = 0;
    for (;;) {
        WireRequest req;
        if (!ReadExact(in, &req, sizeof(req)) || req.magic != kWireMagic) {
            break;
        }
        if ((req.reserved & kWireRequestPrefetchBatch) != 0) {
            uint32_t count = 0;
            if (!ReadExact(in, &count, sizeof(count)) || count > 64) {
                exitCode = 1;
                break;
            }
            WirePrefetchWindow jobs[64];
            if (count > 0 && !ReadExact(in, jobs, count * sizeof(WirePrefetchWindow))) {
                exitCode = 1;
                break;
            }
            stopPrefetch();
            ctrl = std::make_shared<FakeControl>();
            std::deque<WirePrefetchWindow> queue(jobs, jobs + count);
            FakeLog("batch-spawn count", static_cast<long long>(count));
            try {
                prefetchThread = std::thread(PrefetchThread, out, std::move(queue), selfCutFirst, ctrl);
            } catch (...) {
                exitCode = 1;
                break;
            }
            continue;
        }
        std::shared_ptr<FakeControl> pauseCtrl = ctrl;
        if (pauseCtrl) {
            pauseCtrl->BeginReal();
            FakeLog("real-begin");
        }
        WireElement el;
        el.rc = RECT{req.x - 5, req.y - 5, req.x + 5, req.y + 5};
        el.kind = 2;  // ElementKind::Pane
        if (!WriteFrame(out, kWireReplyReal, req.hwnd, &el, 1, nullptr, 0)) {
            exitCode = 1;
            break;
        }
        if (pauseCtrl) {
            pauseCtrl->EndReal();
            FakeLog("real-end");
        }
    }
    FakeLog("main-exit");
    stopPrefetch();
    FakeLog("main-stopped");
    return exitCode;
}

}  // namespace

int wmain() {
    // Per-monitor aware so GetWindowRect returns the same physical coordinates
    // the tray (and the test driver) use; without it the inset/prefetch rects
    // below would be DPI-virtualized on scaled displays.
    ::SetProcessDpiAwarenessContext(DPI_AWARENESS_CONTEXT_PER_MONITOR_AWARE_V2);
    HANDLE in = ::GetStdHandle(STD_INPUT_HANDLE);
    HANDLE out = ::GetStdHandle(STD_OUTPUT_HANDLE);
    if (!in || in == INVALID_HANDLE_VALUE || !out || out == INVALID_HANDLE_VALUE) {
        return 1;
    }
    wchar_t mode[32]{};
    const DWORD modeLen = ::GetEnvironmentVariableW(L"PELLIC_FAKE_PROBE_HELPER_MODE", mode, 32);
    const std::wstring modeStr = modeLen > 0 ? std::wstring(mode, modeLen) : L"reply";
    if (modeStr == L"prefetch-slow") {
        return ThreadedPrefetchMain(in, out, /*selfCutFirst=*/false);
    }
    if (modeStr == L"prefetch-cut") {
        return ThreadedPrefetchMain(in, out, /*selfCutFirst=*/true);
    }
    const bool sleepFirst = modeStr == L"sleep";
    const bool prefetchHang = modeStr == L"prefetch-hang";
    const DWORD firstDelayMs =
        modeStr == L"late-reply" ? 600 : (modeStr == L"slow-reply" ? 1200 : (modeStr == L"reply-250" ? 250 : 0));
    const bool insetReply = firstDelayMs > 0;
    bool slept = false;
    for (;;) {
        WireRequest req;
        if (!ReadExact(in, &req, sizeof(req)) || req.magic != kWireMagic) {
            break;
        }
        if ((req.reserved & kWireRequestPrefetchBatch) != 0) {
            uint32_t count = 0;
            if (!ReadExact(in, &count, sizeof(count)) || count > 64) {
                break;
            }
            WirePrefetchWindow jobs[64];
            if (count > 0 && !ReadExact(in, jobs, count * sizeof(WirePrefetchWindow))) {
                break;
            }
            bool ok = true;
            for (uint32_t i = 0; ok && i < count; ++i) {
                // Slow collection: one window at a time, preemptible between windows.
                ::Sleep((prefetchHang && i == 0) ? 30000 : 700);
                ok = WritePrefetchFrame(out, jobs[i]);
                if (ok && RequestPending(in)) {
                    break;  // legacy prefetch-hang path: abandon the rest of the batch
                }
            }
            if (!ok || !WriteFrame(out, kWireReplyPrefetchEnd, 0, nullptr, 0, nullptr, 0)) {
                break;
            }
            continue;
        }
        if (sleepFirst && !slept) {
            slept = true;
            // Long enough that only the tray's reply deadline (not this sleep ending)
            // can release the worker; the tray then terminates this process.
            ::Sleep(30000);
        }
        if (firstDelayMs > 0 && !slept) {
            slept = true;
            ::Sleep(firstDelayMs);
        }
        WireElement el;
        if (insetReply) {
            RECT wrc{};
            if (::GetWindowRect(reinterpret_cast<HWND>(static_cast<uintptr_t>(req.hwnd)), &wrc) &&
                wrc.right - wrc.left > 200 && wrc.bottom - wrc.top > 200) {
                el.rc = RECT{wrc.left + 40, wrc.top + 40, wrc.right - 40, wrc.bottom - 40};
            } else {
                el.rc = RECT{req.x - 5, req.y - 5, req.x + 5, req.y + 5};
            }
        } else {
            el.rc = RECT{req.x - 5, req.y - 5, req.x + 5, req.y + 5};
        }
        el.kind = 2;  // ElementKind::Pane
        if (!WriteFrame(out, kWireReplyReal, req.hwnd, &el, 1, nullptr, 0)) {
            break;
        }
        if (modeStr == L"slow-snapshot") {
            // Real answer already sent; the snapshot frame lags 700 ms behind.
            FakeLog("slow-snapshot sleeping");
            ::Sleep(700);
            FakeLog("slow-snapshot writing");
            WireSnapshotElement entries[2];
            entries[0].rc = el.rc;
            entries[0].kind = 2;
            entries[0].parent = -1;
            entries[1].rc = RECT{req.x - 2, req.y - 2, req.x + 2, req.y + 2};
            entries[1].kind = 2;
            entries[1].parent = 0;
            if (!WriteFrame(out, kWireReplySnapshot, req.hwnd, &el, 1, entries, 2, 0)) {
                break;
            }
        }
    }
    return 0;
}
