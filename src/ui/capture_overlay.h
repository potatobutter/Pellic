#pragma once

#include <windows.h>

#include <cstddef>
#include <cstdint>
#include <cwchar>
#include <functional>
#include <optional>
#include <string>
#include <utility>
#include <vector>

#include "core/element_probe.h"
#include "core/element_snap.h"
#include "core/gdiplus_scope.h"
#include "core/guide_color.h"
#include "core/image_buffer.h"
#include "core/window_snap.h"

namespace pellic {

struct CaptureResult {
    bool accepted = false;
    RECT screenRect{};  // Virtual screen coordinates
};

class CaptureOverlay {
public:
    CaptureOverlay() = default;
    ~CaptureOverlay();

    CaptureOverlay(const CaptureOverlay&) = delete;
    CaptureOverlay& operator=(const CaptureOverlay&) = delete;

    bool Start(
        HINSTANCE hInst,
        HWND notifyHwnd,
        const ImageBuffer& frozenScreen,
        RECT virtualRect,
        std::vector<WindowSnapRect> windows,
        std::function<void(CaptureResult)> onFinish);

    // Snap level 1 (default on): window snapping (windows, taskbars, display via wheel).
    // Off = no highlight at all, no probe helper, immediate overlay for drag-select only.
    // Must be called before Start().
    void SetSnapEnabled(bool enabled) noexcept { snapEnabled_ = enabled; }

    // Snap level 2 (default on, needs level 1): element regions via the probe helper.
    // Off = window-level snapping only (wheel window <-> display), no helper, no wait.
    // Must be called before Start().
    void SetSnapRegionsEnabled(bool enabled) noexcept { snapRegions_ = enabled; }

    // Small elements (default on): when off, chains stop at the innermost large region
    // (region kinds at or above the minimum size only; see BuildElementChainLevels).
    // Must be called before Start().
    void SetSnapSmallElementsEnabled(bool enabled) noexcept { snapSmallElements_ = enabled; }

    // Guide line colour (selection border, loupe). System reads the Windows accent when
    // Start() runs, so a change in Windows applies from the next capture. Call before Start().
    void SetGuideColorMode(GuideColorMode mode) noexcept { guideMode_ = mode; }

    // Sticky wheel target loaded from settings (sanitized; a size target or a window
    // target that always reselects the Window level). Must be called before Start();
    // the value also survives captures, so later Starts keep it unless reset here.
    void SetStickySnapTarget(const StickySizeTarget& target) noexcept {
        stickyTarget_ = SanitizeStickySizeTarget(target);
    }
    StickySizeTarget StickySnapTarget() const noexcept { return stickyTarget_; }

    void Cancel();
    // Spawns the element-probe helper now (before the screen grab in
    // ExecuteCaptureSnapshot) so process start + COM/UI Automation init
    // overlap the grab and the buffer build. No-op unless both snap levels
    // are on (SetSnapEnabled/SetSnapRegionsEnabled first). The helper is
    // always torn down by StopProbePrewarm(), by a failed Start, or by
    // CleanupResources when the capture ends.
    void PrewarmProbe();
    void StopProbePrewarm() { probe_.Stop(); }
    // Timing anchor for the per-capture timing log line: the hotkey tick and
    // the tick right after the screen grab (GetTickCount64 values, 0 = unset).
    // Set by the app before Start(); production only.
    void SetCaptureStartTicks(ULONGLONG hotkeyTickMs, ULONGLONG grabbedTickMs) noexcept {
        hotkeyTickMs_ = hotkeyTickMs;
        grabbedTickMs_ = grabbedTickMs;
    }
    bool IsActive() const noexcept;
    HWND Handle() const noexcept;
    // Visible highlight rectangle a click would capture right now (virtual-screen pixels);
    // empty while the overlay is still hidden waiting for the first probe answer, while
    // a window-transition hold suppresses the highlight, and when the snap master
    // toggle is off. Used by tests.
    RECT HoverRect() const noexcept { return (awaitingReveal_ || highlightHold_) ? RECT{} : hoverRect_; }
    ElementChain ChainForTest() const { return chain_; }
    ElementSnapshot SnapshotForTest() const { return snapshot_; }
    int LevelsUpForTest() const noexcept { return levelsUp_; }
    // True once the deferred first reveal has shown the overlay window (tests assert the
    // window stays hidden until the first applied probe answer).
    bool IsRevealedForTest() const noexcept { return revealed_; }
    // Diagnostics for the cross-window prefetch test (why a sync move held or missed).
    bool HighlightHeldForTest() const noexcept { return highlightHold_; }
    bool AwaitingRevealForTest() const noexcept { return awaitingReveal_; }
    HWND ChainHwndForTest() const noexcept { return chainHwnd_; }
    // True once the element-probe worker session exists (tests prove the off and
    // window-only levels never start one).
    bool ProbeRunningForTest() const noexcept { return probe_.IsRunning(); }
    // True once the size pill has been rendered (Start warms it while hidden,
    // so the reveal does not pay the first GDI+ font load; tests assert the
    // preparation happened before any answer arrived).
    bool PillWarmedForTest() const noexcept { return !pillCache_.Empty(); }
    // True once the first visible paint completed (tests bound the reveal).
    bool FirstPaintDoneForTest() const noexcept { return firstPaintTickMs_ != 0; }
    // Kind of answer that revealed the first frame: 0 none, 1 early,
    // 2 partial, 3 complete, 4 interim, 5 cap/other (tests assert the
    // preliminary kinds and that the complete answer did not move the rect).
    int FirstFrameKindForTest() const noexcept {
        if (::wcscmp(firstFrameKind_, L"early") == 0) return 1;
        if (::wcscmp(firstFrameKind_, L"partial") == 0) return 2;
        if (::wcscmp(firstFrameKind_, L"complete") == 0) return 3;
        if (::wcscmp(firstFrameKind_, L"interim") == 0) return 4;
        return ::wcscmp(firstFrameKind_, L"none") == 0 ? 0 : 5;
    }
    bool CompleteChangedHighlightForTest() const noexcept { return completeChangedKnown_ && completeChangedHighlight_; }
    // True when the 500 ms reveal cap was extended toward 750 ms because a
    // live helper still had the current point's request outstanding.
    bool CapExtendedForTest() const noexcept { return capExtended_; }
    // GetTickCount64 when the first preliminary (early/partial) frame was
    // sent by the helper, 0 when none arrived this capture.
    uint64_t PrelimSentTickForTest() const noexcept { return prelimSentTickMs_; }
    // Helper-side ms from receiving the request to sending the first frame.
    long long FirstFramePrelimMsForTest() const noexcept { return static_cast<long long>(firstFramePrelimMs_); }
    // Prefetch cache state (tests prove a window change resolves instantly from a
    // prefetched snapshot and that the cache is empty with regions off).
    bool PrefetchedForTest(HWND hwnd) const noexcept { return prefetchCache_.Contains(hwnd); }
    // The cache holds a whole-window snapshot of `hwnd` with no unexpanded (frontier)
    // entry: a partial snapshot makes PrefetchedForTest true long before this.
    bool PrefetchedCompleteForTest(HWND hwnd) const noexcept {
        const PrefetchedWindowSnapshot* item = prefetchCache_.Find(hwnd);
        if (item == nullptr) {
            return false;
        }
        for (const SnapshotEntry& e : item->snapshot.entries) {
            if (e.frontier) {
                return false;
            }
        }
        return true;
    }
    size_t PrefetchedWindowCountForTest() const noexcept { return prefetchCache_.WindowCount(); }
    // The cached snapshot itself (tests dump its entries when a cache hit misses).
    const ElementSnapshot* PrefetchedSnapshotForTest(HWND hwnd) const noexcept {
        const PrefetchedWindowSnapshot* item = prefetchCache_.Find(hwnd);
        return item != nullptr ? &item->snapshot : nullptr;
    }
    // Per-capture hover/prefetch statistics (the numbers of the end-of-capture summary line).
    struct HoverStats {
        int localResolutions = 0;  // hover moves resolved locally (snapshot / prefetch cache)
        int probeRequests = 0;     // requests issued for a point the local data could not resolve
        std::vector<unsigned> roundTripMs;  // request -> applied answer (bounded sample)
        int prefetchRequested = 0;     // windows the prefetch batch asked for
        int prefetchFinal = 0;         // final whole-window snapshots received
        int prefetchPartial = 0;       // partial snapshots received
        int prefetchFinalFrontier = 0; // finals that still had unexpanded entries
        HWND firstHwnd = nullptr;      // the window asked for first (the one under the cursor)
        bool firstFinalReceived = false;
        bool firstComplete = false;    // ... and it had no unexpanded entries
        ULONGLONG firstAnswerAtMs = 0;
        ULONGLONG firstFinalAfterMs = 0;
    };
    const HoverStats& HoverStatsForTest() const noexcept { return stats_; }
    // One-shot initial cursor point for tests (the real cursor may sit on another
    // desktop in the harness); the next Start uses it instead of GetCursorPos.
    void SetInitialCursorPointForTest(POINT pt) noexcept { initialCursorOverrideForTest_ = pt; }
    // One-shot millisecond clock for the activation grace period (tests move it without
    // sleeping); the next capture uses it instead of GetTickCount64.
    void SetClockForTest(std::function<ULONGLONG()> clock) { clockForTest_ = std::move(clock); }
    // Applies a probe answer exactly as the worker's would be (tests drive deterministic
    // answer sequences without the helper or the message queue); true when it was applied.
    bool InjectProbeResultForTest(ElementProbeResult res);
    // Re-activations the grace period has queued so far in this capture.
    int GraceReactivationsForTest() const noexcept { return graceReactivations_; }
    // One-shot hook run inside the next show after the grace timestamp is set and before
    // any show/activate call (tests deliver the synchronous deactivation from there).
    void SetBeforeActivateHookForTest(std::function<void()> hook) { beforeActivateHookForTest_ = std::move(hook); }

private:
    // How the overlay window was first shown (logged; see RevealOverlay).
    enum class RevealReason {
        Immediate,
        FinalTarget,
        ProbeAnswer,
        CapTimer,
        InterimFallback,
        EarlyAnswer,
        PartialAnswer
    };
    // WM_ACTIVATEAPP(FALSE): true when the overlay stays (hidden, or inside the grace period
    // after it was shown and re-activated); false when it must cancel. See capture_overlay.cpp.
    bool HandleAppDeactivated(LPARAM newThreadId);
    ULONGLONG NowMs() const;
    // Shown at the end of Start (revealed without a wait) or by RevealOverlay.
    void ShowOverlayWindow(RevealReason reason);
    void LogOverlayEnd(const wchar_t* why, const std::wstring& detail) const;
    // One INFO timing line per capture at the first visible paint (see
    // LogCaptureTiming in the .cpp); no-op until that paint happened.
    void LogCaptureTiming(bool force = false);

    static LRESULT CALLBACK WndProc(HWND hwnd, UINT msg, WPARAM wParam, LPARAM lParam);
    LRESULT HandleMessage(HWND hwnd, UINT msg, WPARAM wParam, LPARAM lParam);

    void OnPaint();
    void RequestFrameUpdate();
    void ComposeAndPresent();
    void ComposeBackBuffer(std::vector<RECT>& outDirtyRects);
    bool EnsurePillCache(int selW, int selH, float dpiScale);
    void EnsureLoupeMask(int loupeSize, float radius);
    void Finish(CaptureResult result);
    void CleanupResources() noexcept;

    void UpdateHoverAt(POINT screenPt);
    // Applies the pending probe result; true when an answer covering the cursor was
    // accepted (the caller must repaint even when the rectangle is unchanged, because
    // clearing a hold or revealing changes what is painted at the same rectangle).
    bool ApplyElementResult();
    bool ApplyProbeResult(ElementProbeResult& res);
    // Shows the overlay window for the first time (deferred reveal): forces a full
    // first frame so the resolved highlight is the first thing seen.
    void RevealOverlay(RevealReason reason);
    // While hidden, polls the real cursor: a physical move re-resolves the hover point
    // so the reveal answer covers where the cursor actually is.
    void PollCursorWhileHidden();
    // Re-reads the real cursor while hidden; a physical move since the last read re-resolves
    // the hover point. No-op once revealed, and not re-entered from inside UpdateHoverAt.
    void FollowCursorWhileHidden();
    // Follows the cursor, then applies the pending element answer (stale ones are rejected).
    bool ApplyElementResultFollowingCursor();
    // At the cap while hidden: a level that no longer holds the cursor is replaced by the
    // window (or display) frame at the current cursor before the reveal.
    void PreferCurrentFrameWhileHidden();
    // Reveals at the 500/750 ms bound with the best frame at the current cursor.
    void RevealAtCapExpiry();
    void ArmRevealTimers();
    void DisarmRevealTimers() noexcept;
    // At the 500 ms reveal cap: extends the absolute deadline toward 750 ms
    // (rearming the cap timer) when the probe session is alive with the
    // current point's request still outstanding. Returns true when extended.
    bool TryExtendRevealCap();
    void RefreshHoverFromChain();
    // True when switching the highlight to `next` would only widen it to an ancestor level
    // (a rectangle strictly containing the shown one) while the cursor is still inside the
    // shown one. See ApplyProbeResult / TryApplySnapshot (highlight stability).
    bool WouldWidenHighlight(const RECT& next) const noexcept;
    void LogKeptInnerHighlight(const wchar_t* source, const RECT& kept, const RECT& wider);
    // When a sticky wheel target is active, resolves screenPt through it (the Window
    // level for a window target, the closest-sized level for a size target, the
    // default where neither applies); otherwise leaves levelsUp_ alone.
    void ApplyStickySelection(POINT screenPt);
    // Resolves screenPt against the last probe answer's snapshot (sibling controls inside
    // its anchor) and, on a hit below the anchor, provisionally replaces the chain so the
    // highlight moves instantly; the next real probe answer still confirms/replaces it.
    bool TryApplySnapshot(POINT screenPt);
    // The snapshot lookup behind TryApplySnapshot: `snapshot` is the chain window's
    // snapshot (the answer's, or its prefetch cache entry).
    bool TryApplySnapshotFrom(const ElementSnapshot& snapshot, POINT screenPt);
    // Local data (the held snapshot or the prefetch cache) resolves `screenPt` inside `hwnd`.
    bool LocalSnapshotHit(HWND hwnd, POINT screenPt) const;
    void LogHoverSummary() const;
    // Suppresses the painted hover highlight briefly across a window change (transition
    // hold); wheel input is swallowed meanwhile. A timer bounds the wait. The initial
    // wait for the first probe answer needs no hold: the window itself stays hidden.
    // A window change resolved from the prefetch cache (or a same-window snapshot)
    // needs no hold either: UpdateHoverAt only begins one on a cache miss.
    void BeginHighlightHold(UINT durationMs);
    void ClearHighlightHold() noexcept;
    // Replaces the chain's display level with the monitor rect at screenPt (the cursor can
    // cross to another display over a spanning window), keeping the wheel-selected rectangle.
    void RebuildChainDisplayLevel(POINT screenPt);
    // Minimum element size (physical px) for the chain's window monitor, for DefaultLevelsUp.
    int ChainMinSizePx() const noexcept;
    void UpdateDragRect(POINT screenPt);
    RECT ClampToVirtualRect(const RECT& rc) const noexcept;
    RECT GetMonitorRectAtPoint(POINT screenPt) const noexcept;
    POINT ClientToScreenPoint(LPARAM lParam) const noexcept;
    POINT ClampScreenPoint(POINT pt) const noexcept;

    struct LoupeMaskPixel {
        uint8_t clipAlpha = 0;
        uint8_t frameR = 0;
        uint8_t frameG = 0;
        uint8_t frameB = 0;
        uint8_t frameAlpha = 0;
    };

    HWND hwnd_ = nullptr;
    HWND notifyHwnd_ = nullptr;
    HWND previousForeground_ = nullptr;  // foreground before the overlay; refocused when it closes
    RECT virtualRect_{};
    std::vector<WindowSnapRect> windows_;

    ImageBuffer frozenCopy_;
    ImageBuffer dimmedBg_;
    ImageBuffer backBuffer_;
    UniqueHDC backDc_;
    UniqueHDC frozenDc_;
    UniqueHDC dimmedDc_;
    HGDIOBJ oldBackBmp_ = nullptr;
    HGDIOBJ oldFrozenBmp_ = nullptr;
    HGDIOBJ oldDimmedBmp_ = nullptr;
    std::optional<GdiplusScope> gdiplusScope_;

    ImageBuffer pillCache_;
    int cachedPillW_ = 0;
    int cachedPillH_ = 0;
    float cachedPillDpi_ = 0.0f;

    GuideColorMode guideMode_ = GuideColorMode::Default;
    GuideColors guideColors_ = DefaultGuideColors();

    std::vector<LoupeMaskPixel> loupeMask_;
    int loupeMaskSize_ = 0;
    float loupeMaskRadius_ = 0.0f;

    std::function<void(CaptureResult)> onFinish_;

    // Element snapping: chain_ nests [display ->] window -> smallest element under the cursor.
    // The display level (chain_[0] when chainHasDisplay_) is the outermost wheel step above
    // the window; it is never the default highlight. Each level carries its kind and whether
    // it may be the default (large region elements and the window only; controls never).
    bool snapEnabled_ = true;   // level 1: window snapping at all
    bool snapRegions_ = true;   // level 2: element regions via the probe helper (needs level 1)
    bool snapSmallElements_ = true;  // level 3: small regions/controls below the default (needs level 2)
    // Deferred reveal: with element regions on, the overlay window stays hidden (the real
    // desktop untouched) until the first probe answer covering the current cursor point
    // is applied, so the first visible frame already carries the resolved highlight.
    // Targets that need no probe (desktop, taskbar, no-HWND window, regions off) reveal
    // immediately; a reveal cap timer shows the logical rectangle for a hung helper.
    bool revealed_ = true;
    bool awaitingReveal_ = false;
    bool revealTimerArmed_ = false;
    bool pollTimerArmed_ = false;
    POINT lastPolledCursor_{};
    bool hasLastPolledCursor_ = false;
    bool followingCursor_ = false;  // set while FollowCursorWhileHidden runs UpdateHoverAt
    std::optional<POINT> initialCursorOverrideForTest_;
    // Activation grace: a WM_ACTIVATEAPP(FALSE) while the window is hidden never cancels, and
    // one within kActivationGraceMs of the window being shown re-activates it (bounded)
    // instead, because the previous app / a freshly started process can take activation back
    // right after the show. Timestamps come from NowMs(); reset in Start and CleanupResources.
    ULONGLONG startedAtMs_ = 0;
    ULONGLONG shownAtMs_ = 0;
    bool deferredReveal_ = false;  // Start had to wait for a probe answer before showing
    int graceReactivations_ = 0;
    bool loggedSelfDeactivation_ = false;
    // Highlight stability: the chain whose level hoverRect_ was last taken from (a rectangle
    // from another window's chain never blocks this window's levels), and the once-per-
    // capture log of a kept inner highlight.
    HWND hoverHwnd_ = nullptr;
    bool loggedKeptInner_ = false;
    std::function<void()> beforeActivateHookForTest_;
    std::function<ULONGLONG()> clockForTest_;
    // Transition hold: while true the overlay paints no hover highlight (the frozen dimmed
    // screen only) across a window change, so the new window never flashes at window level
    // before its first answer. Cleared when an answer is applied for the new window, a
    // snapshot/taskbar/desktop level resolves locally, or the hold timer expires.
    bool highlightHold_ = false;
    bool holdTimerArmed_ = false;
    bool firstProbeAnswerApplied_ = false;
    // The chain in hand came from an interim Win32 fallback (the helper's real
    // answer is still pending): the real answer that follows must not be
    // widen-blocked against it. Cleared when a real answer applies or the
    // chain is reset.
    bool chainFromInterim_ = false;
    // An early/partial descent prefix is the chain in hand. Unlike an
    // interim chain it is not exempt from the widen block, so a wider
    // interim fallback (or a wider complete answer) is refused while a
    // finer interim may still apply. Cleared when a complete answer
    // applies or the chain is reset.
    bool preliminaryApplied_ = false;
    // First-frame record for the timing log: which kind of answer revealed
    // the overlay ("early"/"partial"/"complete"/"interim"/"cap"/...), when
    // the helper sent it, how many raw levels it carried, and whether that
    // first frame was below window level.
    const wchar_t* firstFrameKind_ = L"none";
    uint64_t firstFrameSentTickMs_ = 0;
    uint32_t firstFramePrelimMs_ = 0;
    uint32_t firstFrameLevels_ = 0;
    bool firstFrameElement_ = false;
    bool capExtended_ = false;
    uint64_t prelimSentTickMs_ = 0;
    bool completeChangedHighlight_ = false;
    bool completeChangedKnown_ = false;
    ElementProbe probe_;
    HWND chainHwnd_ = nullptr;
    ElementChain chain_;
    bool chainHasDisplay_ = false;
    POINT lastRequestPt_{};   // where the last probe request was issued
    bool probeRequested_ = false;
    int levelsUp_ = 0;        // 0 = smallest kept element, larger = parent (wheel)
    int defaultLevelsUp_ = 0; // level chosen by the last probe answer (window for a small leaf)
    // Sticky wheel target: set by wheeling away from the default level (a window
    // target when the wheel lands on the Window level, a size target otherwise),
    // kept across captures, cleared when a wheel step lands back on the default
    // level (see element_snap.h).
    StickySizeTarget stickyTarget_;
    // Last probe answer's anchor snapshot for chainHwnd_ (local sibling hit-testing while
    // the next answer is in flight); cleared with the chain, never kept past the overlay.
    ElementSnapshot snapshot_;
    HWND snapshotHwnd_ = nullptr;
    // Anchor (rect + kind) of the last applied real answer, so a late snapshot
    // frame is attached only when it still belongs to that answer's anchor.
    RECT lastAnswerAnchorRect_{};
    ElementKind lastAnswerAnchorKind_ = ElementKind::Unknown;
    bool hasLastAnswerAnchor_ = false;
    // Per-HWND whole-window prefetch cache for this capture (background snapshots of
    // the other visible windows, collected after the first probe answer). A window
    // change that hits the cache resolves its chain instantly in UpdateHoverAt, so it
    // needs no transition hold; the confirming probe request still goes out. Freed in
    // CleanupResources, so idle tray RAM never carries it. Only used on the probe
    // path (snap_regions on; with regions off there is no helper and no cache use).
    PrefetchSnapshotCache prefetchCache_;
    bool prefetchRequested_ = false;
    HoverStats stats_;
    ULONGLONG lastRequestAtMs_ = 0;  // when the last probe request was issued (round-trip stat)
    // Per-capture timing log state (one INFO line at the first visible paint):
    // anchor ticks from the app, buffer preparation time, reveal stage ticks,
    // and the first real answer's source/rectangle statistics.
    ULONGLONG hotkeyTickMs_ = 0;
    ULONGLONG grabbedTickMs_ = 0;
    ULONGLONG bufferPrepMs_ = 0;
    ULONGLONG revealCalledTickMs_ = 0;
    ULONGLONG setPosTickMs_ = 0;
    ULONGLONG activatedTickMs_ = 0;
    ULONGLONG firstPaintTickMs_ = 0;
    bool timingLogged_ = false;
    uint64_t firstAnswerSpawnedTickMs_ = 0;
    uint64_t firstAnswerReadyTickMs_ = 0;
    uint64_t firstAnswerSentTickMs_ = 0;
    uint64_t firstAnswerReceivedTickMs_ = 0;
    uint32_t firstAnswerSource_ = 0;
    uint32_t firstAnswerLevels_ = 0;
    uint32_t firstAnswerRectCalls_ = 0;
    uint32_t firstAnswerRectMs_ = 0;
    uint32_t firstAnswerSlowestMs_ = 0;
    uint32_t firstAnswerSlowestChildren_ = 0;
    uint32_t firstAnswerSlowestDepth_ = 0;
    uint32_t firstAnswerRejectedMs_ = 0;

    bool active_ = false;
    bool finishing_ = false;
    bool mouseDown_ = false;
    bool dragging_ = false;
    bool hasPrevFrame_ = false;
    bool dirtyPending_ = false;
    bool timerArmed_ = false;
    LONGLONG qpcFreq_ = 0;
    LONGLONG lastPresentQpc_ = 0;
    POINT anchorScreenPt_{};
    POINT cursorScreenPt_{};
    RECT hoverRect_{};
    RECT dragRect_{};
    RECT prevSelLocal_{};
    RECT prevBorderOuter_{};
    RECT prevPillLocal_{};
    RECT prevLoupeLocal_{};
};

// sizeof(CaptureOverlay) as the capture_overlay.cpp object sees it. Another translation unit that
// disagrees was built from a stale header (see CMakeLists.txt); the class then lives in memory
// shorter than the code that writes it assumes.
std::size_t CaptureOverlayObjectSize() noexcept;

}  // namespace pellic
