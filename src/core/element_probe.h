#pragma once

#include <windows.h>

#include <memory>
#include <string>
#include <vector>

#include "core/element_snap.h"

namespace pellic {

// Background query of the UI elements under a screen point inside one top-level window.
//
// The capture overlay is topmost while the user hovers, so IUIAutomation::ElementFromPoint would
// return the overlay. The probe instead starts at the known target window (ElementFromHandle):
// on the first query of a session a global ElementFromPoint parent walk runs on its own
// thread inside a bounded grace (works only when nothing covers the point, and can stall
// for seconds on a desktop with a hung provider), then a z-order-independent MSAA hit test
// anchored on the target window (deepest Win32 child, then the target itself) converted
// back to UI Automation, and finally the scoped descent through the children that contain
// the point; the overlay's own process is never a target. Win32 child
// windows are the fallback when UI Automation is unavailable or yields nothing.
//
// UI Automation runs in a short-lived helper process (`Pellic.exe --element-probe`, spawned with the
// first request, one binary request/reply per hover query; the reply pipe's tray read end is a
// uniquely named FILE_FLAG_OVERLAPPED pipe so the reply deadline really fires) because
// UIAutomationCore.dll never unloads from a process once it has talked to another process; the
// resident tray must not keep it (or its memory). A worker thread in the tray owns the helper and
// keeps one request in flight (latest wins). Stop() closes the pipe, so the helper exits at once;
// a hung helper is terminated after a timeout and the Win32 child-window chain is used instead.
struct ElementProbeResult {
    HWND hwnd = nullptr;
    POINT point{};
    // Descendants outer -> inner, raw screen pixels, unclipped, each with its coarse kind
    // (UIA control type mapped in the helper; Win32 child windows count as Pane).
    std::vector<ElementRect> elements;
    // Anchor-subtree snapshot carried with the answer (empty when none was collected), so
    // the overlay can hit-test sibling controls locally while the next answer is in flight.
    ElementSnapshot snapshot;
    // Prefetch delivery (see RequestPrefetch): a whole-window snapshot for `hwnd`
    // (elements empty, windowRect = the frozen window rect, snapshot anchor = the
    // window), or the batch terminator isPrefetchEnd (no snapshot). Prefetch results
    // arrive on the same message as real answers; the overlay caches them per HWND.
    bool isPrefetch = false;
    bool isPrefetchEnd = false;
    // Interim Win32 fallback delivered while the helper's real answer is still
    // pending (the helper stays open and the real answer follows when it
    // lands). Not counted as the real first answer in the overlay statistics.
    bool isInterim = false;
    // Early answer (isEarlyAnswer): the descent proved the default highlight
    // fixed (DefaultFixedByPrefix) and sent its prefix before finishing; the
    // complete answer for the same request follows as a normal result and
    // only adds the finer wheel levels. Partial answer (isPartialAnswer):
    // a time-based prefix sent while a descent call was still in flight.
    // Neither counts as the real first answer (no prefetch trigger, no
    // round-trip sample); the overlay may reveal with them but a later
    // complete answer still refines the highlight.
    bool isEarlyAnswer = false;
    bool isPartialAnswer = false;
    // Diagnostics of the descent that built this chain: the slowest single
    // FindAllBuildCache call (ms, child count, depth), the ms spent in
    // attempts whose chain was discarded (a shallow descent replaced after
    // registration, a slow MSAA walk, the registration wait), and for an
    // early/partial frame the ms from the helper's query start to that frame.
    uint32_t slowestRectMs = 0;
    uint32_t slowestRectChildren = 0;
    uint32_t slowestRectDepth = 0;
    uint32_t rejectedMs = 0;
    uint32_t preliminaryMs = 0;
    // isPrefetch only: a cumulative partial snapshot of a window whose walk a real
    // request paused (entries not yet expanded are flagged frontier); a later partial
    // or the final snapshot of the same window replaces it.
    bool isPartial = false;
    RECT windowRect{};
    // Late snapshot frame for the preceding real answer (sent after the answer,
    // never instead of it): elements empty, snapshot carries the anchor path and
    // entries. The overlay only stores it (when its anchor still matches the
    // applied answer's anchor for the same window); it never moves the shown
    // highlight by itself. source/chainMs/helperStartMs/retryUsed describe the
    // real answer frame (1=MSAA, 2=UIA walk, 3=descent, 4=point lookup); on a
    // snapshot frame chainMs carries the snapshot walk time.
    bool isSnapshotFrame = false;
    uint32_t source = 0;
    uint32_t chainMs = 0;
    uint32_t helperStartMs = 0;
    bool retryUsed = false;
    // First-answer diagnostics for the per-capture timing log (all GetTickCount64
    // values on this machine, 0 when unknown): when the tray worker spawned the
    // helper, when its UI Automation session was ready (first ready progress
    // frame), when the helper wrote the answer frame, and when the tray worker
    // read it. rectMs/rectCalls count the rectangle queries that built the
    // chain (MSAA accLocation calls, or UIA descent FindAll calls + their time).
    uint64_t helperSpawnedTickMs = 0;
    uint64_t helperReadyTickMs = 0;
    uint64_t answerSentTickMs = 0;
    uint64_t answerReceivedTickMs = 0;
    uint32_t rectQueryMs = 0;
    uint32_t rectQueryCalls = 0;
};

class ElementProbe {
public:
    ElementProbe();
    ~ElementProbe();
    ElementProbe(const ElementProbe&) = delete;
    ElementProbe& operator=(const ElementProbe&) = delete;

    // `notify` receives `resultMsg` (no parameters) whenever a result is ready.
    bool Start(HWND notify, UINT resultMsg);
    // Spawns the worker and the helper process now, before any request, so the
    // process start + COM/UI Automation init overlap the screen grab and the
    // overlay buffer build. No window is notified until Start() binds one (a
    // prewarmed session adopts the notify target in Start()). Stop() always
    // tears it down. Idempotent; a no-op once a session exists.
    bool Prewarm();
    // `wantSnapshot` tells the helper the tray currently holds no usable snapshot for
    // this window (it was dropped, or the point missed it), so the helper must collect
    // and send one even when its anchor is unchanged; without it the helper may skip
    // re-collection and send an anchor-only reply, which keeps the tray's snapshot.
    void Request(HWND targetWindow, POINT screenPt, bool wantSnapshot = false,
                 bool includeSmallElements = true, uint64_t captureStartTickMs = 0,
                 bool preReveal = false);
    // Asks the helper to collect whole-window snapshots of the given windows (the caller
    // passes only at-least-partly-visible ones; ordered nearest-first from cursorPt with
    // firstHwnd, the window the cursor is on, always first; excludeHwnd skipped) in the
    // background and stream them back as isPrefetch results: partial snapshots
    // (isPartial) while a window's walk is paused, one final snapshot per window, then
    // one isPrefetchEnd result. Returns the number of windows requested (0: nothing
    // sent). One batch at a time: a duplicate request while one is pending or running
    // is dropped (returns 0). A real Request is always served first but only pauses
    // the batch: the walk of the window being collected keeps its state and resumes
    // after a short idle gap with no real request, so a window is never given up
    // because the cursor keeps moving; the batch ends when every window is done (or
    // its active time budget is spent, leaving unexpanded entries flagged frontier),
    // when a new batch supersedes it, or at shutdown. Nothing runs unless the helper
    // session is already running (the overlay only calls this after the first real
    // answer, with snap_regions on).
    int RequestPrefetch(const std::vector<WindowSnapRect>& windows, POINT cursorPt,
                        HWND excludeHwnd, HWND firstHwnd = nullptr);
    bool TakeResult(ElementProbeResult& out);
    // Joins the worker (waits a bounded time; a stuck cross-process call is left to finish alone).
    void Stop();
    bool IsRunning() const noexcept;
    // True while the helper session is alive and a real request for the current
    // point is still outstanding (pending or in flight, interim delivered or
    // not). Lock-free atomics only: the overlay reads this on its UI thread at
    // the reveal cap to decide whether waiting a little longer can still
    // produce an element-level first frame.
    bool HasLiveOutstandingRequest() const noexcept;

    struct State;

private:
    std::shared_ptr<State> state_;
};

inline constexpr wchar_t kElementProbeSwitch[] = L"--element-probe";

// Entry point of the helper process (`Pellic.exe --element-probe`): serves requests on stdin/stdout.
int RunElementProbeHelper();

// Tests run from another executable; they point the probe at the built Pellic.exe.
void SetElementProbeHelperExeForTest(const std::wstring& exePath);

// Win32-only chain (ChildWindowFromPointEx descent, every rect kind Pane); also used as the
// fallback inside the worker.
std::vector<ElementRect> QueryWin32ChildChain(HWND targetWindow, POINT screenPt);

}  // namespace pellic
