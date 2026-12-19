#include "core/element_probe.h"
#include "core/log.h"

#include <objbase.h>
#include <ole2.h>
#include <oleacc.h>
#include <oleauto.h>
#include <uiautomation.h>

#include <algorithm>
#include <atomic>
#include <chrono>
#include <condition_variable>
#include <cstdint>
#include <cstring>
#include <cwchar>
#include <deque>
#include <functional>
#include <mutex>
#include <new>
#include <optional>
#include <queue>
#include <string>
#include <thread>

namespace pellic {

namespace {

constexpr int kMaxDepth = 40;
constexpr size_t kMaxWireRects = 64;
constexpr int kMaxFindAllCalls = 80;
constexpr int kMaxBranches = 3;
constexpr uint32_t kWireMagic = 0x31454C50;  // "PLE1"
// WireRequest.reserved flag: collect and send a snapshot even for an unchanged anchor
// (the tray dropped its snapshot, or the point missed it).
constexpr uint32_t kWireRequestWantSnapshot = 1;
// WireRequest.reserved flag: prefetch batch instead of a point query. The fixed
// request is followed by a uint32 count and that many WirePrefetchWindow entries;
// x/y carry the cursor point the tray ordered the batch from. The helper answers
// with tagged prefetch frames (below) from its prefetch thread, never blocking the
// request loop: a real request arriving mid-batch pauses the batch (the walk of the
// window being collected keeps what it has and resumes where it stopped, sending a
// partial frame meanwhile) and the batch resumes once real replies settle; only a
// new batch or shutdown ends it.
constexpr uint32_t kWireRequestPrefetchBatch = 2;
// WireRequest.reserved flag: the tray has small elements off, so the chain
// builder keeps large regions only. The helper needs the same mode to prove
// the default highlight fixed (DefaultFixedByPrefix) exactly as the tray
// will build it.
constexpr uint32_t kWireRequestLargeOnly = 4;
// WireRequest.reserved flag: this request was issued before the first reveal
// (the overlay is still hidden), so the helper's time-based partial answer
// deadline is anchored at the capture start carried in the request instead
// of at the helper's receipt time. Requests after the reveal do not set it
// and keep the plain receipt-relative rule.
constexpr uint32_t kWireRequestPreReveal = 8;
// WireReplyHeader.reserved tags which frame this is (the reply pipe is a stream of
// tagged frames because prefetch frames can land between a real request and its
// answer): 0 = a real query answer, 1 = one prefetched window snapshot,
// 2 = prefetch batch terminator, sent once when the batch really ends (all
// windows done, a new batch superseding it, or shutdown), 3 = a partial prefetch
// snapshot of a window whose walk a real request paused: cumulative (it replaces an
// earlier partial of the same window), possibly followed by more partials and
// finally by one tag-1 frame. Entries whose children were not collected carry
// kWireKindFrontier in their kind (the tray treats a point under one as unresolved).
constexpr uint32_t kWireReplyReal = 0;
constexpr uint32_t kWireReplyPrefetch = 1;
constexpr uint32_t kWireReplyPrefetchEnd = 2;
constexpr uint32_t kWireReplyPrefetchPartial = 3;
// Progress frame (header only, no chain/snapshot arrays): the tray records the
// stage the helper reached so a timeout/cancel log line can name where it was
// stuck. header.chainCount carries the stage id, header.snapshotCount the
// elapsed milliseconds (since helper start for init stages, since the query
// start for query stages), header.hwnd the query target (0 for init stages).
constexpr uint32_t kWireReplyProgress = 4;
// Late snapshot frame for the preceding real answer (tag 5): chain entries carry
// the snapshot's anchor path (anchorIndex = chainCount-1, or -1 for a window
// anchor), snapshot entries the collected subtree. Sent only after the real
// answer frame, so the answer never waits for the snapshot walk; a new real
// request interrupts the walk between cross-process calls.
constexpr uint32_t kWireReplySnapshot = 5;
// Early answer (tag 6): the descent already proved the default highlight
// fixed (DefaultFixedByPrefix on an unambiguous path) and sends its prefix
// before the expensive deeper levels; the complete answer (tag 0) for the
// same request follows. Partial answer (tag 7): published-prefix frame sent
// by a watcher thread ~kPartialAnswerAfterMs after the query start while a
// descent call is still in flight, when it already holds a large region
// below the window. Neither replaces the complete answer.
constexpr uint32_t kWireReplyEarly = 6;
constexpr uint32_t kWireReplyDescentPartial = 7;
// Time-based partial answer: 300 ms after the helper query start, so the
// frame (plus ~80 ms of tray paint) still lands inside the overlay's 500 ms
// reveal cap measured from capture start (the request itself is issued
// shortly after the grab). Checked by a watcher thread reading the path the
// descent publishes before every FindAll call, so a blocking call cannot
// delay it. Requests issued before the first reveal (kWireRequestPreReveal)
// instead anchor at the capture start the tray carries in the request:
// capture start + 400 ms, but never less than ~120 ms after the helper
// received the request (kPartialAnswerMinAfterReceiptMs). A helper that
// only became ready at capture + 350 ms then still answers partial in time
// for the (possibly extended) reveal, instead of always missing it. A
// missing or implausible tick falls back to this plain 300 ms rule.
constexpr auto kPartialAnswerAfter = std::chrono::milliseconds(300);
constexpr auto kPartialAnswerCaptureAnchorMs = std::chrono::milliseconds(400);
constexpr auto kPartialAnswerMinAfterReceiptMs = std::chrono::milliseconds(120);
// Answer source carried on real/snapshot frames (header.source). 0 = none
// (Win32 fallback / unknown). On a snapshot frame header.chainMs carries the
// snapshot walk time instead of the chain build time.
enum WireSource : uint32_t {
    kSrcNone = 0,
    kSrcMsaa = 1,
    kSrcUiaWalk = 2,
    kSrcDescent = 3,
    kSrcPoint = 4,
};
const wchar_t* SourceName(uint32_t src) noexcept {
    switch (src) {
    case kSrcMsaa: return L"MSAA";
    case kSrcUiaWalk: return L"UIA walk";
    case kSrcDescent: return L"descent";
    case kSrcPoint: return L"point";
    default: return L"none";
    }
}
constexpr uint32_t kWireFlagRetry = 1;
enum WireStage : uint32_t {
    kStageProcessCreated = 0,
    kStageUiaCreated = 1,
    kStageRegistrationPending = 2,
    kStageRegistrationDone = 3,
    kStageWindowLookup = 4,
    kStagePointLookup = 5,
    kStageParentWalk = 6,
    kStageMsaa = 7,
    kStageDescent = 8,
    kStageSnapshotWalk = 9,
    // A helper session could not apply the 150/300 ms connection/transaction
    // timeouts (QI for IUIAutomation6 or a put_ call failed). The elapsed-ms
    // field carries the failing HRESULT instead; the tray logs one WARN per
    // capture session and does not treat this as the current query stage.
    kStageUiaTimeoutFailed = 10,
    kStageMax = kStageUiaTimeoutFailed,
};
const wchar_t* StageName(uint32_t stage) noexcept {
    switch (stage) {
    case kStageProcessCreated: return L"process created";
    case kStageUiaCreated: return L"CUIAutomation8 created";
    case kStageRegistrationPending: return L"registration pending";
    case kStageRegistrationDone: return L"registration done";
    case kStageWindowLookup: return L"window lookup";
    case kStagePointLookup: return L"point lookup";
    case kStageParentWalk: return L"parent walk";
    case kStageMsaa: return L"MSAA";
    case kStageDescent: return L"descent";
    case kStageSnapshotWalk: return L"snapshot walk";
    case kStageUiaTimeoutFailed: return L"UIA timeouts not applied";
    default: return L"no progress frame";
    }
}
using ProgressFn = std::function<void(uint32_t stage)>;
// Reports a session whose connection/transaction timeouts could not be applied
// (the failing HRESULT); the helper forwards it to the tray as a progress frame.
using TimeoutFailedFn = std::function<void(HRESULT)>;
// Registration longer than this is logged once (INFO) tray-side when its done
// frame arrives.
constexpr uint32_t kRegistrationSlowMs = 500;
// No real answer within this long after a request: deliver the Win32 child
// fallback as an interim result (helper stays open) and keep waiting.
constexpr auto kInterimFallbackDelay = std::chrono::milliseconds(400);
constexpr int32_t kWireKindFrontier = 0x100;
constexpr bool IsPrefetchSnapshotTag(uint32_t tag) noexcept {
    return tag == kWireReplyPrefetch || tag == kWireReplyPrefetchPartial;
}
// Per-window prefetch budget in the helper, counted as cumulative ACTIVE walking time
// (pauses for real requests do not consume it): a window whose whole-window walk does
// not finish inside it is sent with whatever entries were collected, the unexpanded
// containers flagged frontier (so the tray never trusts a rectangle the missing
// subtree could refine), and never stalls the batch, let alone real requests. The tray
// additionally abandons waiting for a batch that makes no progress for
// kPrefetchNoProgressTimeout (a hung app inside the helper). The budget is generous
// because one cross-process cache build on a plain Win32 window alone can take
// ~650-750 ms and a walk needs a handful of them (root, then each container); only
// windows that really are that slow ever reach it.
constexpr auto kPrefetchWindowBudget = std::chrono::milliseconds(2000);
// A pause sends a partial frame only when at least this many entries were added since
// the last frame of that window (it is a full copy of the cumulative snapshot).
constexpr size_t kPrefetchPartialMinNewEntries = 8;
// Resume only after this long with no real request served. Hover moves issue a
// real request whenever the cursor passed the probe move threshold, which during
// continuous movement is every ~16-20 ms at the overlay (the helper sees them
// coalesced by its round-trip time); a 40 ms gap (2-3 such ticks) means the
// cursor genuinely slowed or stopped, so resuming then does not thrash UIA
// (cut + ElementFromHandle/FindAll restart per tick), while after movement stops
// the added latency is negligible next to the per-window budgets. Consecutive
// cuts double the required gap (up to kPrefetchResumeMaxIdleGap) and a completed
// window resets it: a merely slow real-request cadence (period just over the
// base gap) then stops triggering resumes after a cut or two instead of burning
// every retry of every window during one continuous movement.
constexpr auto kPrefetchResumeIdleGap = std::chrono::milliseconds(40);
constexpr auto kPrefetchResumeMaxIdleGap = std::chrono::milliseconds(320);
// Attempts of the atomic MSAA fallback walk (windows UIA enumerates nothing for) before
// finishing the window without it. UIA walks resume instead of restarting, so a
// window is never abandoned just because the cursor keeps moving.
constexpr int kMaxPrefetchMsaaAttempts = 3;
constexpr auto kPrefetchNoProgressTimeout = std::chrono::milliseconds(5000);
constexpr auto kPrefetchAbsoluteTimeout = std::chrono::milliseconds(30000);
// Whole-query budget across all descent levels. One cross-process cache build can take
// ~650 ms by itself (plain Win32 windows), so a 400 ms budget aborted the descent before
// level 2 and no smaller ancestor was ever sent. Keep it under the tray's reply timeout
// (1500 ms): the overlay keeps showing the previous chain meanwhile, so a longer budget
// only delays the new chain, never blocks hover.
constexpr auto kQueryBudget = std::chrono::milliseconds(1200);
// Slow-rectangle cutoff for the MSAA parent chain: on a slow notebook a
// Chromium accLocation costs 30-45 ms per level (a 24-level chain then takes
// 780-1160 ms), while a UIA descent answers the whole chain in ~150-240 ms.
// When the average accLocation time over the first calls exceeds this, the
// MSAA chain is abandoned at once and the descent answers instead, so the
// first answer never scales as levels x delay. Cheap providers (Explorer
// class apps, ~1-2 ms per call) stay on the MSAA chain.
constexpr long long kSlowRectAvgMs = 15;
constexpr int kSlowRectMinCalls = 2;
// Snapshot collection (helper side): one bounded subtree walk inside the anchor, pruned to
// a neighbourhood of the query point, so neighbouring controls are already known locally.
constexpr int kSnapshotRadiusPx = 600;
constexpr int kSnapshotMaxDepth = 24;
constexpr auto kSnapshotBudget = std::chrono::milliseconds(250);
constexpr auto kSnapshotDeadlineSlack = std::chrono::milliseconds(150);
constexpr auto kFirstReplyTimeout = std::chrono::milliseconds(4000);
constexpr auto kReplyTimeout = std::chrono::milliseconds(1500);
constexpr auto kStopWait = std::chrono::milliseconds(60);
constexpr auto kChildExitWait = std::chrono::milliseconds(500);
constexpr wchar_t kChildGuardEnv[] = L"PELLIC_ELEMENT_PROBE_CHILD";

std::wstring g_helperExeOverride;

#pragma pack(push, 1)
struct WireRequest {
    uint32_t magic = kWireMagic;
    uint32_t reserved = 0;
    uint64_t hwnd = 0;
    int32_t x = 0;
    int32_t y = 0;
    // GetTickCount64 of the capture start (same machine, tray and helper are
    // the same exe). 0 = unknown. Only meaningful together with
    // kWireRequestPreReveal; the helper validates it before anchoring the
    // partial-answer deadline at it.
    uint64_t captureStartTickMs = 0;
};
static_assert(sizeof(WireRequest) == 32, "WireRequest layout must match tests/fake_probe_helper.cpp");
#pragma pack(pop)

// One reply entry: a raw rectangle plus its ElementKind (helper side maps the UIA control
// type; the tray only ever sees this coarse kind).
#pragma pack(push, 1)
struct WireElement {
    RECT rc{};
    int32_t kind = 0;
};

// Reply: header, then the chain entries, then the snapshot entries (preorder, entry 0 is
// the anchor). anchorIndex is the chain index of the anchor level, or -1 for the window.
// reserved is the frame tag (kWireReply*); hwnd is the frame's target window (0 on the
// batch terminator).
struct WireReplyHeader {
    uint32_t chainCount = 0;
    uint32_t snapshotCount = 0;
    int32_t anchorIndex = -1;
    uint32_t reserved = 0;
    uint64_t hwnd = 0;
    // Real answer: chain build ms, helper-start ms (since process start),
    // source (WireSource) and flags (kWireFlagRetry). Snapshot frame: chainMs
    // is the snapshot walk ms, source/flags repeat the answer's.
    uint32_t chainMs = 0;
    uint32_t helperStartMs = 0;
    uint32_t source = 0;
    uint32_t flags = 0;
    // Rectangle-query diagnostics for the chain that produced this frame:
    // total ms spent in accLocation (MSAA) or FindAllBuildCache (descent) and
    // the call count, plus the GetTickCount64 when the helper wrote the frame.
    // Zero on frames that carry no chain diagnosis (prefetch, progress).
    uint32_t rectMs = 0;
    uint32_t rectCalls = 0;
    uint64_t sentTickMs = 0;
    // Descent diagnostics (real/early/partial frames): slowest single
    // FindAllBuildCache call (ms, child count, depth), ms spent in discarded
    // attempts, and for early/partial frames the ms from query start.
    uint32_t slowestRectMs = 0;
    uint32_t slowestRectChildren = 0;
    uint32_t slowestRectDepth = 0;
    uint32_t rejectedMs = 0;
    uint32_t preliminaryMs = 0;
};

// One prefetch work item after a batch request header: the frozen window to collect.
struct WirePrefetchWindow {
    uint64_t hwnd = 0;
    RECT rc{};
};

struct WireSnapshotElement {
    RECT rc{};
    int32_t kind = 0;
    int32_t parent = -1;
};
#pragma pack(pop)

ElementKind KindFromWire(int32_t kind) noexcept {
    if (kind < static_cast<int32_t>(ElementKind::Unknown) || kind > static_cast<int32_t>(ElementKind::Display)) {
        return ElementKind::Unknown;
    }
    return static_cast<ElementKind>(kind);
}

template <typename T>
struct ComPtr {
    T* p = nullptr;
    ComPtr() = default;
    ComPtr(const ComPtr&) = delete;
    ComPtr& operator=(const ComPtr&) = delete;
    ComPtr(ComPtr&& o) noexcept : p(o.p) { o.p = nullptr; }
    ComPtr& operator=(ComPtr&& o) noexcept {
        if (this != &o) {
            reset();
            p = o.p;
            o.p = nullptr;
        }
        return *this;
    }
    ~ComPtr() { reset(); }
    void reset() {
        if (p) {
            p->Release();
            p = nullptr;
        }
    }
    T** put() {
        reset();
        return &p;
    }
    T* operator->() const { return p; }
    explicit operator bool() const { return p != nullptr; }
};

// Deep copy of a COM pointer list (each entry AddRef'ed) for keeping a candidate path alive.
template <typename T>
std::vector<ComPtr<T>> CopyComPtrs(const std::vector<ComPtr<T>>& src) {
    std::vector<ComPtr<T>> out;
    out.reserve(src.size());
    for (const ComPtr<T>& c : src) {
        ComPtr<T> copy;
        if (c) {
            copy.p = c.p;
            copy.p->AddRef();
        }
        out.push_back(std::move(copy));
    }
    return out;
}

// ---- helper process side: UI Automation ------------------------------------------------------

// The path the descent has published for the partial-answer watcher: updated
// before every FindAll call (the path at that moment, innermost pushed level
// included), so the watcher can send a prefix frame while a call is blocked.
struct DescentPublish {
    std::mutex mutex;
    std::vector<ElementRect> path;
    RECT windowRect{};
    RECT virtualRect{};
    int minSizePx = kMinElementSizeDip;
    bool includeSmallElements = true;
    std::atomic<bool> done{false};
};

struct DescentState {
    IUIAutomationCacheRequest* cache = nullptr;
    IUIAutomationCondition* all = nullptr;
    POINT pt{};
    std::chrono::steady_clock::time_point deadline;
    int calls = 0;
    long long rectMs = 0;  // cumulative FindAllBuildCache time
    long long slowestMs = 0;
    int slowestChildren = 0;
    int slowestDepth = 0;
    int ambiguousLevels = 0;  // levels on the current path with != 1 containing child
    bool earlySent = false;
    RECT windowRect{};
    RECT virtualRect{};
    int minSizePx = kMinElementSizeDip;
    bool includeSmallElements = true;
    std::shared_ptr<DescentPublish> publish;
    // Fired once when the prefix first proves the default fixed; carries the
    // prefix plus the rectangle diagnostics collected so far.
    std::function<void(const std::vector<ElementRect>&, uint32_t rectMs, uint32_t rectCalls,
                       uint32_t slowestMs, uint32_t slowestChildren, uint32_t slowestDepth)>
        onEarly;
    std::vector<ElementRect> path;
    std::vector<ElementRect> best;
    std::vector<ComPtr<IUIAutomationElement>> pathElements;
    std::vector<ComPtr<IUIAutomationElement>> bestElements;
};

void PublishDescentPath(const DescentState& st) {
    if (!st.publish) {
        return;
    }
    std::lock_guard<std::mutex> lock(st.publish->mutex);
    st.publish->path = st.path;
}

void PublishDescentContext(DescentState& st) {
    if (!st.publish) {
        return;
    }
    std::lock_guard<std::mutex> lock(st.publish->mutex);
    st.publish->windowRect = st.windowRect;
    st.publish->virtualRect = st.virtualRect;
    st.publish->minSizePx = st.minSizePx;
    st.publish->includeSmallElements = st.includeSmallElements;
}

// Test-only descent delay injection (mirrors PELLIC_ELEMENT_PROBE_ACCLOC_DELAY_MS
// for the MSAA walk): PELLIC_ELEMENT_PROBE_DESCENT_DELAY_MS slept per
// FindAllBuildCache call in the descent, plus
// PELLIC_ELEMENT_PROBE_DESCENT_DELAY_PER_CHILD_MS per child of that call.
struct DescentDelay {
    long perCallMs = 0;
    long perChildMs = 0;
};

DescentDelay ReadDescentDelay() {
    DescentDelay d;
    const auto readMs = [](const wchar_t* name, long cap) {
        wchar_t buf[16]{};
        const DWORD n = ::GetEnvironmentVariableW(name, buf, 16);
        if (n == 0 || n >= 16) {
            return 0L;
        }
        const long v = std::wcstol(buf, nullptr, 10);
        return v > 0 ? (v > cap ? cap : v) : 0L;
    };
    d.perCallMs = readMs(L"PELLIC_ELEMENT_PROBE_DESCENT_DELAY_MS", 5000);
    d.perChildMs = readMs(L"PELLIC_ELEMENT_PROBE_DESCENT_DELAY_PER_CHILD_MS", 100);
    return d;
}

ElementKind MapControlType(CONTROLTYPEID type) noexcept {
    switch (type) {
    case UIA_WindowControlTypeId: return ElementKind::Window;
    case UIA_PaneControlTypeId: return ElementKind::Pane;
    case UIA_DocumentControlTypeId: return ElementKind::Document;
    case UIA_GroupControlTypeId: return ElementKind::Group;
    case UIA_ListControlTypeId: return ElementKind::List;
    case UIA_TreeControlTypeId: return ElementKind::Tree;
    case UIA_DataGridControlTypeId: return ElementKind::DataGrid;
    case UIA_TableControlTypeId: return ElementKind::Table;
    case UIA_CustomControlTypeId: return ElementKind::Custom;
    case UIA_ButtonControlTypeId: return ElementKind::Button;
    case UIA_CalendarControlTypeId: return ElementKind::Calendar;
    case UIA_CheckBoxControlTypeId: return ElementKind::CheckBox;
    case UIA_ComboBoxControlTypeId: return ElementKind::ComboBox;
    case UIA_EditControlTypeId: return ElementKind::Edit;
    case UIA_HyperlinkControlTypeId: return ElementKind::Hyperlink;
    case UIA_ImageControlTypeId: return ElementKind::Image;
    case UIA_ListItemControlTypeId: return ElementKind::ListItem;
    case UIA_MenuControlTypeId: return ElementKind::Menu;
    case UIA_MenuBarControlTypeId: return ElementKind::MenuBar;
    case UIA_MenuItemControlTypeId: return ElementKind::MenuItem;
    case UIA_ProgressBarControlTypeId: return ElementKind::ProgressBar;
    case UIA_RadioButtonControlTypeId: return ElementKind::RadioButton;
    case UIA_ScrollBarControlTypeId: return ElementKind::ScrollBar;
    case UIA_SliderControlTypeId: return ElementKind::Slider;
    case UIA_SpinnerControlTypeId: return ElementKind::Spinner;
    case UIA_SplitButtonControlTypeId: return ElementKind::SplitButton;
    case UIA_StatusBarControlTypeId: return ElementKind::StatusBar;
    case UIA_TabControlTypeId: return ElementKind::Tab;
    case UIA_TabItemControlTypeId: return ElementKind::TabItem;
    case UIA_TextControlTypeId: return ElementKind::Text;
    case UIA_ThumbControlTypeId: return ElementKind::Thumb;
    case UIA_ToolBarControlTypeId: return ElementKind::ToolBar;
    case UIA_ToolTipControlTypeId: return ElementKind::ToolTip;
    case UIA_TreeItemControlTypeId: return ElementKind::TreeItem;
    case UIA_DataItemControlTypeId: return ElementKind::DataItem;
    case UIA_HeaderControlTypeId: return ElementKind::Header;
    case UIA_HeaderItemControlTypeId: return ElementKind::HeaderItem;
    case UIA_TitleBarControlTypeId: return ElementKind::TitleBar;
    case UIA_SeparatorControlTypeId: return ElementKind::Separator;
    case UIA_SemanticZoomControlTypeId: return ElementKind::SemanticZoom;
    case UIA_AppBarControlTypeId: return ElementKind::AppBar;
    default: return ElementKind::Other;
    }
}

long long RectArea(const RECT& rc) {
    return static_cast<long long>(rc.right - rc.left) * (rc.bottom - rc.top);
}

void NoteCandidate(DescentState& st) {
    // Deepest chain wins; on equal depth the one ending in the smaller rectangle.
    if (st.path.size() > st.best.size() ||
        (st.path.size() == st.best.size() && !st.path.empty() && RectArea(st.path.back().rect) < RectArea(st.best.back().rect))) {
        st.best = st.path;
        st.bestElements = CopyComPtrs(st.pathElements);
    }
}

// Depth-first through every child that contains the point. Several siblings can contain it (stacked
// panes, as in Chromium's window), and only one of them leads to the content, so each is followed.
void Descend(IUIAutomationElement* cur, DescentState& st) {
    if (static_cast<int>(st.path.size()) >= kMaxDepth || st.calls >= kMaxFindAllCalls ||
        std::chrono::steady_clock::now() >= st.deadline) {
        NoteCandidate(st);
        return;
    }
    // Publish before the (possibly long) call below: the watcher can answer
    // with this path while the call is still in flight. The path already
    // includes the level whose children are being fetched.
    PublishDescentPath(st);
    ++st.calls;
    const DescentDelay delay = ReadDescentDelay();
    const auto rectStart = std::chrono::steady_clock::now();
    if (delay.perCallMs > 0) {
        ::Sleep(static_cast<DWORD>(delay.perCallMs));
    }
    ComPtr<IUIAutomationElementArray> kids;
    const HRESULT rectHr = cur->FindAllBuildCache(TreeScope_Children, st.all, st.cache, kids.put());
    int count = 0;
    if (SUCCEEDED(rectHr) && kids) {
        kids->get_Length(&count);
        if (delay.perChildMs > 0 && count > 0) {
            ::Sleep(static_cast<DWORD>(delay.perChildMs * count));
        }
    }
    const long long callMs = std::chrono::duration_cast<std::chrono::milliseconds>(
                                 std::chrono::steady_clock::now() - rectStart)
                                 .count();
    st.rectMs += callMs;
    if (callMs > st.slowestMs) {
        st.slowestMs = callMs;
        st.slowestChildren = count;
        st.slowestDepth = static_cast<int>(st.path.size());
    }
    if (FAILED(rectHr) || !kids) {
        NoteCandidate(st);
        return;
    }
    struct Hit {
        ComPtr<IUIAutomationElement> el;
        ElementRect er{};
    };
    std::vector<Hit> hits;
    for (int i = 0; i < count; ++i) {
        ComPtr<IUIAutomationElement> kid;
        if (FAILED(kids->GetElement(i, kid.put())) || !kid) {
            continue;
        }
        BOOL offscreen = FALSE;
        kid->get_CachedIsOffscreen(&offscreen);
        RECT rc{};
        if (offscreen || FAILED(kid->get_CachedBoundingRectangle(&rc)) || !::PtInRect(&rc, st.pt) || RectArea(rc) <= 0) {
            continue;
        }
        CONTROLTYPEID controlType = 0;
        kid->get_CachedControlType(&controlType);
        Hit h;
        h.el = std::move(kid);
        h.er = ElementRect{rc, MapControlType(controlType)};
        hits.push_back(std::move(h));
    }
    if (hits.empty()) {
        NoteCandidate(st);
        return;
    }
    // Front-most (later) siblings first. A level with more (or fewer) than
    // one containing child makes the path ambiguous: another branch could
    // still win, so no early answer may fire below it.
    const bool levelAmbiguous = hits.size() != 1;
    int followed = 0;
    for (size_t i = hits.size(); i-- > 0 && followed < kMaxBranches;) {
        ++followed;
        st.path.push_back(hits[i].er);
        st.pathElements.push_back(std::move(hits[i].el));
        if (levelAmbiguous) {
            ++st.ambiguousLevels;
        }
        PublishDescentPath(st);
        // Early answer: on an unambiguous path the default highlight is
        // fixed as soon as the prefix holds three large levels (or the
        // builder's total cap). Send the prefix now, before the next
        // FindAll -- possibly the expensive level with hundreds of children
        // -- so the first visible frame already carries the final default.
        if (!st.earlySent && st.onEarly && st.ambiguousLevels == 0 &&
            DefaultFixedByPrefix(st.windowRect, st.virtualRect, st.pt, st.path, st.minSizePx,
                                 st.includeSmallElements, true)) {
            st.earlySent = true;
            st.onEarly(st.path, static_cast<uint32_t>(st.rectMs), static_cast<uint32_t>(st.calls),
                       static_cast<uint32_t>(st.slowestMs), static_cast<uint32_t>(st.slowestChildren),
                       static_cast<uint32_t>(st.slowestDepth));
        }
        Descend(st.pathElements.back().p, st);
        if (levelAmbiguous) {
            --st.ambiguousLevels;
        }
        st.pathElements.pop_back();
        st.path.pop_back();
    }
}

struct SafeArrayHolder {
    SAFEARRAY* p = nullptr;
    SafeArrayHolder() = default;
    SafeArrayHolder(const SafeArrayHolder&) = delete;
    SafeArrayHolder& operator=(const SafeArrayHolder&) = delete;
    ~SafeArrayHolder() {
        if (p) {
            ::SafeArrayDestroy(p);
        }
    }
};

bool RuntimeIdsEqual(SAFEARRAY* a, SAFEARRAY* b) noexcept {
    VARTYPE aType = VT_EMPTY;
    VARTYPE bType = VT_EMPTY;
    if (!a || !b || ::SafeArrayGetDim(a) != 1 || ::SafeArrayGetDim(b) != 1 ||
        FAILED(::SafeArrayGetVartype(a, &aType)) || FAILED(::SafeArrayGetVartype(b, &bType)) ||
        aType != VT_I4 || bType != VT_I4) {
        return false;
    }
    LONG aLo = 0, aHi = 0, bLo = 0, bHi = 0;
    if (FAILED(::SafeArrayGetLBound(a, 1, &aLo)) || FAILED(::SafeArrayGetUBound(a, 1, &aHi)) ||
        FAILED(::SafeArrayGetLBound(b, 1, &bLo)) || FAILED(::SafeArrayGetUBound(b, 1, &bHi)) ||
        aHi - aLo != bHi - bLo) {
        return false;
    }
    void* aData = nullptr;
    void* bData = nullptr;
    if (FAILED(::SafeArrayAccessData(a, &aData)) || FAILED(::SafeArrayAccessData(b, &bData))) {
        if (aData) {
            ::SafeArrayUnaccessData(a);
        }
        if (bData) {
            ::SafeArrayUnaccessData(b);
        }
        return false;
    }
    const bool equal = std::memcmp(aData, bData, static_cast<size_t>(aHi - aLo + 1) * sizeof(int)) == 0;
    ::SafeArrayUnaccessData(a);
    ::SafeArrayUnaccessData(b);
    return equal;
}

// One candidate chain plus the live elements behind it (parallel to rects), kept so the
// snapshot walk can start at the anchor element without another search. Exactly one of
// uiaElements / msaaElements is filled, matching the source of the chain.
struct ChainCandidate {
    std::vector<ElementRect> rects;
    std::vector<ComPtr<IUIAutomationElement>> uiaElements;
    std::vector<ComPtr<IAccessible>> msaaElements;
    uint32_t source = kSrcNone;
    // Rectangle-query cost of building this chain (see WireReplyHeader), and
    // whether the MSAA walk was abandoned for exceeding the slow-rectangle
    // cutoff (its partial rects must not be answered with).
    uint32_t rectMs = 0;
    uint32_t rectCalls = 0;
    bool slowRect = false;
    // Descent diagnostics (see WireReplyHeader) and the ms spent in attempts
    // discarded before this chain won.
    uint32_t slowestRectMs = 0;
    uint32_t slowestRectChildren = 0;
    uint32_t slowestRectDepth = 0;
    uint32_t rejectedMs = 0;
};

// Parent walk from an element already known to sit at the point up to the target window
// (one cross-process call per level, cached bounds / kind / offscreen / native handle).
// Succeeds (possibly with an empty descendant list, when the point is on the window
// itself) only when the walk reaches the target window. When the walk reaches another
// top-level window instead (the covering overlay) the walk fails.
std::optional<ChainCandidate> ChainFromElementToTarget(
    IUIAutomationTreeWalker* walker, IUIAutomationCacheRequest* cache,
    IUIAutomationElement* root, HWND target, POINT pt, IUIAutomationElement* start,
    std::chrono::steady_clock::time_point deadline, const ProgressFn* progress = nullptr) {
    if (!walker || !start) {
        return std::nullopt;
    }
    if (progress) {
        (*progress)(kStageParentWalk);
    }
    ComPtr<IUIAutomationElement> cur;
    cur.p = start;
    cur->AddRef();
    const auto reversed = [](std::vector<ElementRect> rectsInner,
                             std::vector<ComPtr<IUIAutomationElement>> elsInner) {
        std::reverse(rectsInner.begin(), rectsInner.end());
        std::reverse(elsInner.begin(), elsInner.end());
        ChainCandidate cand;
        cand.rects = std::move(rectsInner);
        cand.uiaElements = std::move(elsInner);
        return cand;
    };
    SafeArrayHolder rootId;
    root->GetRuntimeId(&rootId.p);  // may stay null; the window-handle check still applies
    std::vector<ElementRect> innerFirst;
    std::vector<ComPtr<IUIAutomationElement>> innerFirstEls;
    for (int depth = 0; depth < kMaxDepth && std::chrono::steady_clock::now() < deadline; ++depth) {
        SafeArrayHolder curId;
        if (SUCCEEDED(cur->GetRuntimeId(&curId.p)) && curId.p && RuntimeIdsEqual(rootId.p, curId.p)) {
            return reversed(std::move(innerFirst), std::move(innerFirstEls));  // the target window: stop below it
        }
        RECT rc{};
        BOOL offscreen = FALSE;
        CONTROLTYPEID controlType = 0;
        void* nativeHandle = nullptr;
        cur->get_CachedBoundingRectangle(&rc);
        cur->get_CachedIsOffscreen(&offscreen);
        cur->get_CachedControlType(&controlType);
        cur->get_CachedNativeWindowHandle(&nativeHandle);
        if (controlType == UIA_WindowControlTypeId && nativeHandle != nullptr) {
            if (nativeHandle == static_cast<void*>(target)) {
                return reversed(std::move(innerFirst), std::move(innerFirstEls));
            }
            return std::nullopt;  // another top-level window (the capture overlay)
        }
        if (!offscreen && RectArea(rc) > 0 && ::PtInRect(&rc, pt)) {
            innerFirst.push_back(ElementRect{rc, MapControlType(controlType)});
            ComPtr<IUIAutomationElement> copy;
            copy.p = cur.p;
            copy.p->AddRef();
            innerFirstEls.push_back(std::move(copy));
        }
        ComPtr<IUIAutomationElement> parent;
        if (FAILED(walker->GetParentElementBuildCache(cur.p, cache, parent.put())) || !parent) {
            return std::nullopt;
        }
        cur = std::move(parent);
    }
    return std::nullopt;
}

// Global point lookup, run on its own thread for the first query of a session
// only (see PointLookupMain): ElementFromPoint hit-tests across the whole
// desktop, so one non-pumping or suspended top-level window anywhere on the
// desktop can stall it for seconds (measured ~2 s against a healthy target
// with such a window alive, ~12 ms without). The anchored paths below are
// what every later query (under the covering overlay, where the global lookup
// can only fail) uses anyway, and they serve as the fallback when the point
// lookup does not finish inside its grace.

// ---- z-order-independent hit test (MSAA anchored on the target window) ----------------------
// ElementFromPoint is global: under the topmost capture overlay it returns the overlay, never
// the target. MSAA hit testing is anchored instead: AccessibleObjectFromWindow on a window
// that belongs to the target (its deepest Win32 child under the point, or the target itself)
// plus recursive accHitTest finds the innermost accessible at the screen point regardless of
// what covers the point in z-order. The hit is converted back to a UIA element
// (ElementFromIAccessibleBuildCache, childId included for simple elements) and the parent
// walk above yields the chain; when conversion is refused (generic OLEACC objects of classic
// Win32 / XAML-island windows), the MSAA parent chain itself (accParent + accLocation +
// accRole) is the fallback chain. MSAA runs only here in the helper process (oleacc.dll is
// delay-loaded); the tray never calls it.

HWND DeepestChildHwnd(HWND target, POINT pt) {
    HWND cur = target;
    for (int depth = 0; depth < kMaxDepth; ++depth) {
        POINT client = pt;
        if (!::ScreenToClient(cur, &client)) {
            break;
        }
        HWND child = ::ChildWindowFromPointEx(
            cur, client, CWP_SKIPINVISIBLE | CWP_SKIPTRANSPARENT | CWP_SKIPDISABLED);
        if (!child || child == cur) {
            child = ::RealChildWindowFromPoint(cur, client);
        }
        if (!child || child == cur) {
            break;
        }
        cur = child;
    }
    return cur;
}

// Chromium windows: the web-content host under the point. The deepest visible
// child is usually "Intermediate D3D Window", whose MSAA object describes only
// the window itself; the `Chrome_RenderWidgetHostHWND` descendant is the host
// whose MSAA hit test reaches the page content. Pick the smallest such window
// containing the point (a visible one when there is one, else the smallest
// containing one: content hosts under a D3D parent need not carry WS_VISIBLE).
struct RenderWidgetSearch {
    POINT pt{};
    HWND bestVisible = nullptr;
    long long bestVisibleArea = 0;
    HWND bestAny = nullptr;
    long long bestAnyArea = 0;
};
BOOL CALLBACK RenderWidgetEnumCb(HWND h, LPARAM lp) {
    auto* st = reinterpret_cast<RenderWidgetSearch*>(lp);
    wchar_t cls[64]{};
    if (::GetClassNameW(h, cls, static_cast<int>(std::size(cls))) == 0 ||
        std::wcscmp(cls, L"Chrome_RenderWidgetHostHWND") != 0) {
        return TRUE;
    }
    RECT rc{};
    if (::GetWindowRect(h, &rc) && ::PtInRect(&rc, st->pt)) {
        const long long area = RectArea(rc);
        if (area > 0 && (st->bestAny == nullptr || area < st->bestAnyArea)) {
            st->bestAny = h;
            st->bestAnyArea = area;
        }
        if (::IsWindowVisible(h) && (st->bestVisible == nullptr || area < st->bestVisibleArea)) {
            st->bestVisible = h;
            st->bestVisibleArea = area;
        }
    }
    return TRUE;
}
HWND FindRenderWidgetHostHwnd(HWND target, POINT pt) {
    if (!target) {
        return nullptr;
    }
    RenderWidgetSearch st;
    st.pt = pt;
    ::EnumChildWindows(target, RenderWidgetEnumCb, reinterpret_cast<LPARAM>(&st));
    return st.bestVisible ? st.bestVisible : st.bestAny;
}

// DPI of the monitor holding rc (96 when unknown) -- the same rule the tray
// uses for the chain minimum size (MonitorDpiAt in capture_overlay.cpp), so
// the helper's early-answer proof matches the tray's chain build.
UINT MonitorDpiForRect(const RECT& rc) {
    UINT dpi = 96;
    const HMONITOR mon = ::MonitorFromRect(&rc, MONITOR_DEFAULTTONEAREST);
    if (HMODULE lib = ::LoadLibraryExW(L"shcore.dll", nullptr, LOAD_LIBRARY_SEARCH_SYSTEM32)) {
        using GetDpiForMonitorFn = HRESULT(WINAPI*)(HMONITOR, int, UINT*, UINT*);
        if (auto fn = reinterpret_cast<GetDpiForMonitorFn>(::GetProcAddress(lib, "GetDpiForMonitor"))) {
            UINT x = 0, y = 0;
            if (mon && SUCCEEDED(fn(mon, 0 /*MDT_EFFECTIVE_DPI*/, &x, &y)) && x != 0) {
                dpi = x;
            }
        }
        ::FreeLibrary(lib);
    }
    return dpi;
}

RECT VirtualScreenRect() {
    const int x = ::GetSystemMetrics(SM_XVIRTUALSCREEN);
    const int y = ::GetSystemMetrics(SM_YVIRTUALSCREEN);
    return RECT{x, y, x + ::GetSystemMetrics(SM_CXVIRTUALSCREEN),
                y + ::GetSystemMetrics(SM_CYVIRTUALSCREEN)};
}

bool IsChromiumWindow(HWND target, POINT pt) {
    wchar_t cls[64]{};
    if (target && ::GetClassNameW(target, cls, static_cast<int>(std::size(cls))) > 0 &&
        std::wcsncmp(cls, L"Chrome_WidgetWin", 16) == 0) {
        return true;
    }
    return FindRenderWidgetHostHwnd(target, pt) != nullptr;
}

// A fast MSAA chain is usable when it already describes the point below the
// window surface: a control leaf, or a leaf covering at most 70 % of the window.
// A leaf covering (nearly) the whole window is the window/client surface itself
// (the D3D child, a generic pane): the descent/point paths may still find the
// content below it, so the answer is not settled yet.
bool MsaaChainUsable(const std::vector<ElementRect>& rects, const RECT& windowRect, POINT pt) {
    if (rects.empty() || RectArea(windowRect) <= 0) {
        return false;
    }
    const ElementRect& leaf = rects.back();
    if (::PtInRect(&leaf.rect, pt) == FALSE || RectArea(leaf.rect) <= 0) {
        return false;
    }
    // The chain must pass through the target window itself (a level with the
    // window's rect, within a few px): a desktop-level hit test can otherwise
    // describe a different overlapping window whose rect contains the point.
    bool hasWindowLevel = false;
    for (const ElementRect& level : rects) {
        const RECT& r = level.rect;
        hasWindowLevel = hasWindowLevel ||
                         (std::abs(r.left - windowRect.left) <= 4 && std::abs(r.top - windowRect.top) <= 4 &&
                          std::abs(r.right - windowRect.right) <= 4 &&
                          std::abs(r.bottom - windowRect.bottom) <= 4);
    }
    if (!hasWindowLevel) {
        return false;
    }
    if (IsControlElementKind(leaf.kind)) {
        return true;
    }
    return RectArea(leaf.rect) * 10 <= RectArea(windowRect) * 7;
}

ElementKind MapMsaaRole(long role) noexcept {
    switch (role) {
    case ROLE_SYSTEM_WINDOW:
    case ROLE_SYSTEM_DIALOG:
    case ROLE_SYSTEM_APPLICATION: return ElementKind::Window;
    case ROLE_SYSTEM_CLIENT:
    case ROLE_SYSTEM_PANE: return ElementKind::Pane;
    case ROLE_SYSTEM_DOCUMENT: return ElementKind::Document;
    case ROLE_SYSTEM_GROUPING: return ElementKind::Group;
    case ROLE_SYSTEM_LIST: return ElementKind::List;
    case ROLE_SYSTEM_OUTLINE: return ElementKind::Tree;
    case ROLE_SYSTEM_TABLE: return ElementKind::Table;
    case ROLE_SYSTEM_MENUPOPUP: return ElementKind::Menu;
    case ROLE_SYSTEM_PUSHBUTTON: return ElementKind::Button;
    case ROLE_SYSTEM_BUTTONDROPDOWN:
    case ROLE_SYSTEM_BUTTONMENU:
    case ROLE_SYSTEM_BUTTONDROPDOWNGRID:
    case ROLE_SYSTEM_SPLITBUTTON: return ElementKind::SplitButton;
    case ROLE_SYSTEM_CHECKBUTTON: return ElementKind::CheckBox;
    case ROLE_SYSTEM_RADIOBUTTON: return ElementKind::RadioButton;
    case ROLE_SYSTEM_TEXT:
    case ROLE_SYSTEM_STATICTEXT: return ElementKind::Text;
    case ROLE_SYSTEM_COMBOBOX:
    case ROLE_SYSTEM_DROPLIST: return ElementKind::ComboBox;
    case ROLE_SYSTEM_LISTITEM: return ElementKind::ListItem;
    case ROLE_SYSTEM_OUTLINEITEM: return ElementKind::TreeItem;
    case ROLE_SYSTEM_LINK: return ElementKind::Hyperlink;
    case ROLE_SYSTEM_GRAPHIC: return ElementKind::Image;
    case ROLE_SYSTEM_MENUITEM: return ElementKind::MenuItem;
    case ROLE_SYSTEM_TOOLBAR: return ElementKind::ToolBar;
    case ROLE_SYSTEM_TOOLTIP: return ElementKind::ToolTip;
    case ROLE_SYSTEM_PAGETAB:
    case ROLE_SYSTEM_PROPERTYPAGE: return ElementKind::TabItem;
    case ROLE_SYSTEM_COLUMNHEADER:
    case ROLE_SYSTEM_ROWHEADER: return ElementKind::HeaderItem;
    case ROLE_SYSTEM_CELL: return ElementKind::DataItem;
    case ROLE_SYSTEM_PROGRESSBAR: return ElementKind::ProgressBar;
    case ROLE_SYSTEM_SLIDER: return ElementKind::Slider;
    case ROLE_SYSTEM_SPINBUTTON: return ElementKind::Spinner;
    case ROLE_SYSTEM_STATUSBAR: return ElementKind::StatusBar;
    case ROLE_SYSTEM_SEPARATOR: return ElementKind::Separator;
    default: return ElementKind::Other;
    }
}

struct MsaaHit {
    ComPtr<IAccessible> inner;
    int childId = 0;  // CHILDID_SELF (0) for an object, else the simple-child id
};

bool HitTestMsaa(HWND anchor, POINT pt, std::chrono::steady_clock::time_point deadline,
                 MsaaHit& out) {
    ComPtr<IAccessible> acc;
    HRESULT hr = ::AccessibleObjectFromWindow(anchor, static_cast<DWORD>(OBJID_CLIENT), __uuidof(IAccessible),
                                              reinterpret_cast<void**>(acc.put()));
    if (FAILED(hr) || !acc) {
        ComPtr<IUnknown> unk;
        hr = ::AccessibleObjectFromWindow(anchor, static_cast<DWORD>(OBJID_CLIENT), __uuidof(IUnknown),
                                          reinterpret_cast<void**>(unk.put()));
        if (SUCCEEDED(hr) && unk) {
            unk->QueryInterface(__uuidof(IAccessible), reinterpret_cast<void**>(acc.put()));
        }
    }
    if (!acc) {
        return false;
    }
    ComPtr<IAccessible> curAcc;
    curAcc.p = acc.p;
    curAcc->AddRef();
    for (int depth = 0; depth < kMaxDepth && std::chrono::steady_clock::now() < deadline; ++depth) {
        VARIANT hit{};
        ::VariantInit(&hit);
        if (FAILED(curAcc->accHitTest(pt.x, pt.y, &hit))) {
            ::VariantClear(&hit);
            return false;
        }
        if (hit.vt == VT_DISPATCH && hit.pdispVal) {
            ComPtr<IAccessible> next;
            const HRESULT hrNext = hit.pdispVal->QueryInterface(
                __uuidof(IAccessible), reinterpret_cast<void**>(next.put()));
            ::VariantClear(&hit);
            if (FAILED(hrNext) || !next) {
                return false;
            }
            curAcc = std::move(next);
            continue;
        }
        if (hit.vt == VT_I4) {
            out.childId = static_cast<int>(hit.lVal);
        } else {
            out.childId = 0;  // VT_EMPTY: nothing below this object hit; it is the innermost
        }
        ::VariantClear(&hit);
        out.inner = std::move(curAcc);
        return true;
    }
    return false;
}

// MSAA parent chain (accParent / accLocation / accRole), outer to inner. Levels above the
// target window are kept raw; the tray-side chain builder clips them to the window and
// drops the window-equal ones.
ChainCandidate MsaaParentChain(const MsaaHit& hit, POINT pt,
                               std::chrono::steady_clock::time_point deadline) {
    ChainCandidate cand;
    std::vector<ElementRect> innerFirst;
    std::vector<ComPtr<IAccessible>> innerFirstAccs;
    if (!hit.inner) {
        return cand;
    }
    ComPtr<IAccessible> curAcc;
    curAcc.p = hit.inner.p;
    curAcc->AddRef();
    VARIANT child{};
    ::VariantInit(&child);
    child.vt = VT_I4;
    child.lVal = hit.childId;
    // Test-only injection: simulate a slow accLocation provider (per-call
    // sleep) so the slow-rectangle cutoff is exercisable deterministically.
    long locDelayMs = 0;
    {
        wchar_t buf[16]{};
        const DWORD n = ::GetEnvironmentVariableW(L"PELLIC_ELEMENT_PROBE_ACCLOC_DELAY_MS", buf, 16);
        if (n > 0 && n < 16) {
            const long v = std::wcstol(buf, nullptr, 10);
            locDelayMs = v > 0 ? (v > 5000 ? 5000 : v) : 0;
        }
    }
    long long locUs = 0;
    int locCalls = 0;
    for (int depth = 0; depth < kMaxDepth && std::chrono::steady_clock::now() < deadline; ++depth) {
        RECT rc{};
        long role = -1;
        long w = 0;
        long h = 0;
        const auto locStart = std::chrono::steady_clock::now();
        if (locDelayMs > 0) {
            ::Sleep(static_cast<DWORD>(locDelayMs));
        }
        curAcc->accLocation(&rc.left, &rc.top, &w, &h, child);
        locUs += std::chrono::duration_cast<std::chrono::microseconds>(
                     std::chrono::steady_clock::now() - locStart)
                     .count();
        ++locCalls;
        cand.rectMs = static_cast<uint32_t>(locUs / 1000);
        cand.rectCalls = static_cast<uint32_t>(locCalls);
        // Slow-rectangle cutoff: once the average accLocation cost is over
        // the budget, abandon this chain instead of paying it per level.
        // The caller answers from the UIA descent instead.
        if (locCalls >= kSlowRectMinCalls && locUs / locCalls > kSlowRectAvgMs * 1000) {
            cand.slowRect = true;
            break;
        }
        rc.right = rc.left + w;
        rc.bottom = rc.top + h;
        VARIANT roleVar{};
        ::VariantInit(&roleVar);
        if (SUCCEEDED(curAcc->get_accRole(child, &roleVar)) && roleVar.vt == VT_I4) {
            role = roleVar.lVal;
        }
        ::VariantClear(&roleVar);
        const bool leaf = innerFirst.empty();
        if (RectArea(rc) > 0 && (leaf || ::PtInRect(&rc, pt))) {
            innerFirst.push_back(ElementRect{rc, MapMsaaRole(role)});
            ComPtr<IAccessible> copy;
            copy.p = curAcc.p;
            copy.p->AddRef();
            innerFirstAccs.push_back(std::move(copy));
        }
        IDispatch* parent = nullptr;
        if (FAILED(curAcc->get_accParent(&parent)) || !parent) {
            if (parent) {
                parent->Release();
            }
            break;
        }
        ComPtr<IAccessible> parentAcc;
        const HRESULT hrParent = parent->QueryInterface(
            __uuidof(IAccessible), reinterpret_cast<void**>(parentAcc.put()));
        parent->Release();
        if (FAILED(hrParent) || !parentAcc) {
            break;
        }
        curAcc = std::move(parentAcc);
        ::VariantClear(&child);
        child.vt = VT_I4;
        child.lVal = 0;
    }
    ::VariantClear(&child);
    std::reverse(innerFirst.begin(), innerFirst.end());
    std::reverse(innerFirstAccs.begin(), innerFirstAccs.end());
    cand.rects = std::move(innerFirst);
    cand.msaaElements = std::move(innerFirstAccs);
    return cand;
}

void ConsiderMsaaChain(std::optional<ChainCandidate>& best, ChainCandidate cand) {
    if (cand.rects.empty()) {
        return;
    }
    if (!best) {
        best = std::move(cand);
        return;
    }
    const long long candArea = RectArea(cand.rects.back().rect);
    const long long bestArea = RectArea(best->rects.back().rect);
    if (candArea < bestArea || (candArea == bestArea && cand.rects.size() > best->rects.size())) {
        best = std::move(cand);
    }
}

// Anchored MSAA hit tests, fastest first: the Chromium content host under the
// point, then the deepest Win32 child, then the target itself. Each hit's chain
// is built purely with MSAA (accParent/accLocation/accRole, ~1-2 ms per call);
// the UIA conversion + per-level parent walk (~18 ms/level on a slow notebook)
// is only a last resort (QueryChainViaUiaConversion). The first anchor whose
// chain is usable (MsaaChainUsable) wins at once -- no later anchor is walked.
// Hits are kept so the conversion fallback can reuse them without re-hitting.
struct MsaaFastResult {
    std::optional<ChainCandidate> best;  // best chain seen (smallest leaf), usable or not
    bool usable = false;                 // best came from an anchor that settled the point
    bool slowRect = false;               // an accLocation walk hit the slow-rectangle cutoff
    std::vector<MsaaHit> hits;           // every successful hit, anchor order
};
MsaaFastResult QueryChainViaMsaaFast(HWND target, POINT pt,
                                     std::chrono::steady_clock::time_point deadline,
                                     const ProgressFn* progress = nullptr) {
    if (progress) {
        (*progress)(kStageMsaa);
    }
    MsaaFastResult out;
    RECT windowRect{};
    ::GetWindowRect(target, &windowRect);
    const HWND candidates[3] = {FindRenderWidgetHostHwnd(target, pt), DeepestChildHwnd(target, pt),
                                target};
    HWND seen[3] = {nullptr, nullptr, nullptr};
    for (int i = 0; i < 3; ++i) {
        const HWND anchor = candidates[i];
        if (anchor == nullptr || std::chrono::steady_clock::now() >= deadline) {
            continue;
        }
        bool duplicate = false;
        for (int j = 0; j < i; ++j) {
            duplicate = duplicate || seen[j] == anchor;
        }
        seen[i] = anchor;
        if (duplicate) {
            continue;
        }
        MsaaHit hit;
        if (!HitTestMsaa(anchor, pt, deadline, hit) || !hit.inner) {
            continue;
        }
        ChainCandidate cand = MsaaParentChain(hit, pt, deadline);
        cand.source = kSrcMsaa;
        out.hits.push_back(std::move(hit));
        if (cand.slowRect) {
            // Rectangle queries are too slow to walk per level: stop here and
            // let the caller answer from the UIA descent. The partial chain
            // is not a candidate (it stops mid-tree), but the hit is kept for
            // the conversion fallback.
            out.slowRect = true;
            if (!out.best) {
                out.best = ChainCandidate{};
                out.best->rectMs = cand.rectMs;
                out.best->rectCalls = cand.rectCalls;
                out.best->slowRect = true;
            }
            return out;
        }
        const bool usable = MsaaChainUsable(cand.rects, windowRect, pt);
        if (usable) {
            out.best = std::move(cand);
            out.usable = true;
            return out;
        }
        ConsiderMsaaChain(out.best, std::move(cand));
    }
    return out;
}

// Last resort where MSAA cannot describe the point: convert a kept MSAA hit to
// UIA and walk to the target (one cross-process call per level). Anchors are
// tried last-first (the target window's hit reaches furthest in Chromium
// trees). Bounded by the query deadline.
std::optional<ChainCandidate> QueryChainViaUiaConversion(
    IUIAutomation* uia, IUIAutomationTreeWalker* walker, IUIAutomationCacheRequest* cache,
    IUIAutomationElement* root, HWND target, POINT pt,
    std::chrono::steady_clock::time_point deadline, const std::vector<MsaaHit>& hits,
    const ProgressFn* progress = nullptr) {
    if (!uia || !walker || !cache || !root) {
        return std::nullopt;
    }
    for (size_t n = hits.size(); n-- > 0;) {
        if (std::chrono::steady_clock::now() >= deadline) {
            break;
        }
        const MsaaHit& hit = hits[n];
        if (!hit.inner) {
            continue;
        }
        ComPtr<IUIAutomationElement> el;
        HRESULT hr = uia->ElementFromIAccessibleBuildCache(hit.inner.p, hit.childId, cache, el.put());
        if (FAILED(hr) || !el) {
            hr = uia->ElementFromIAccessible(hit.inner.p, hit.childId, el.put());
        }
        if (FAILED(hr) || !el) {
            continue;
        }
        if (auto chain = ChainFromElementToTarget(walker, cache, root, target, pt, el.p, deadline, progress)) {
            if (!chain->rects.empty()) {
                chain->source = kSrcUiaWalk;
                return chain;
            }
        }
    }
    return std::nullopt;
}

// ---- snapshot collection --------------------------------------------------------------------
// After the winning chain is known, walk the anchor subtree once (cached FindAll / MSAA
// children), keeping only elements near the query point, nearest first, under a count cap
// and a deadline close to the query deadline so the reply still lands inside the tray's
// timeout. The tray hit-tests this snapshot locally on the next moves.

bool RectsIntersect(const RECT& a, const RECT& b) noexcept {
    RECT inter{};
    return ::IntersectRect(&inter, &a, &b) != FALSE && inter.right > inter.left && inter.bottom > inter.top;
}

long long DistanceSqToRect(POINT pt, const RECT& rc) noexcept {
    const long long dx = pt.x < rc.left ? static_cast<long long>(rc.left - pt.x)
                                        : (pt.x >= rc.right ? static_cast<long long>(pt.x - rc.right + 1) : 0);
    const long long dy = pt.y < rc.top ? static_cast<long long>(rc.top - pt.y)
                                       : (pt.y >= rc.bottom ? static_cast<long long>(pt.y - rc.bottom + 1) : 0);
    return dx * dx + dy * dy;
}

RECT SnapshotNeighbourhood(POINT pt, const RECT& anchorRect) {
    RECT hood{pt.x - kSnapshotRadiusPx, pt.y - kSnapshotRadiusPx, pt.x + kSnapshotRadiusPx + 1,
              pt.y + kSnapshotRadiusPx + 1};
    RECT clipped{};
    if (RectArea(anchorRect) > 0 && ::IntersectRect(&clipped, &hood, &anchorRect) != FALSE) {
        return clipped;
    }
    return hood;
}

// `hood` bounds the walk (the 600 px neighbourhood for an anchor snapshot, the whole
// window for prefetch), `capEntries` bounds the entry count, and `cancel` (prefetch
// only) abandons the walk at the next deadline check when a real request pauses
// prefetch (or the batch is aborted).
// A container whose children were cut off (time, abort or entry cap) is flagged
// frontier, as in the prefetch walk: the tray must treat a point inside it as
// unresolved instead of taking the container for the innermost element.
void CollectSnapshotViaUia(IUIAutomationElement* anchorEl, IUIAutomationCacheRequest* cache,
                           IUIAutomationCondition* all, const RECT& anchorRect, const RECT& hood,
                           POINT pt, std::chrono::steady_clock::time_point deadline,
                           size_t capEntries, const std::atomic<bool>* cancel,
                           std::vector<SnapshotEntry>& entries,
                           const std::function<bool()>* abortPred = nullptr) {
    const auto cancelled = [&] { return (cancel && cancel->load()) || (abortPred && *abortPred && (*abortPred)()); };
    const std::function<void(IUIAutomationElement*, int, int)> visit =
        [&](IUIAutomationElement* cur, int parentIdx, int depth) {
            // The first FindAll always runs: it may itself consume the whole
            // budget, and its already-fetched array must not be thrown away.
            // Deeper levels stay deadline/abort bounded.
            if (depth >= kSnapshotMaxDepth) {
                return;
            }
            if (entries.size() >= capEntries || cancelled() ||
                (depth > 0 && std::chrono::steady_clock::now() >= deadline)) {
                entries[static_cast<size_t>(parentIdx)].frontier = true;
                return;
            }
            ComPtr<IUIAutomationElementArray> kids;
            if (FAILED(cur->FindAllBuildCache(TreeScope_Children, all, cache, kids.put())) || !kids) {
                return;
            }
            int count = 0;
            kids->get_Length(&count);
            if (count > 4096) {
                count = 4096;
            }
            struct Hit {
                ComPtr<IUIAutomationElement> el;
                ElementRect er{};
                long long dist = 0;
            };
            std::vector<Hit> hits;
            for (int i = 0; i < count; ++i) {
                // Cached properties of an already-fetched array are local: scan
                // it fully even past the deadline so a slow FindAll still yields
                // its nearest entries (only an abort stops the scan early).
                if ((i & 15) == 0 && cancelled()) {
                    entries[static_cast<size_t>(parentIdx)].frontier = true;
                    break;
                }
                ComPtr<IUIAutomationElement> kid;
                if (FAILED(kids->GetElement(i, kid.put())) || !kid) {
                    continue;
                }
                BOOL offscreen = FALSE;
                kid->get_CachedIsOffscreen(&offscreen);
                RECT rc{};
                if (offscreen || FAILED(kid->get_CachedBoundingRectangle(&rc)) || RectArea(rc) <= 0 ||
                    !RectsIntersect(rc, hood) || (RectArea(anchorRect) > 0 && !RectsIntersect(rc, anchorRect))) {
                    continue;
                }
                CONTROLTYPEID controlType = 0;
                kid->get_CachedControlType(&controlType);
                Hit h;
                h.el = std::move(kid);
                h.er = ElementRect{rc, MapControlType(controlType)};
                h.dist = DistanceSqToRect(pt, rc);
                hits.push_back(std::move(h));
            }
            std::sort(hits.begin(), hits.end(), [](const Hit& a, const Hit& b) {
                if (a.dist != b.dist) {
                    return a.dist < b.dist;
                }
                return RectArea(a.er.rect) < RectArea(b.er.rect);
            });
            for (Hit& h : hits) {
                if (entries.size() >= capEntries) {
                    // Nearest first: only far children are missing. The anchor's own
                    // listing stays usable; a point in a missing one simply misses.
                    if (parentIdx > 0) {
                        entries[static_cast<size_t>(parentIdx)].frontier = true;
                    }
                    return;
                }
                const int idx = static_cast<int>(entries.size());
                entries.push_back(SnapshotEntry{h.er.rect, h.er.kind, parentIdx});
                // Recurse only into containers and into the hit containing the point:
                // a sibling control's own children cannot change sibling hit-testing,
                // and skipping them keeps the walk (and wire) small.
                if (IsRegionElementKind(h.er.kind) || ::PtInRect(&h.er.rect, pt) != FALSE) {
                    visit(h.el.p, idx, depth + 1);
                }
            }
        };
    visit(anchorEl, 0, 0);
}

void CollectSnapshotViaMsaa(IAccessible* anchorAcc, const RECT& anchorRect, const RECT& hood,
                            POINT pt, std::chrono::steady_clock::time_point deadline,
                            size_t capEntries, const std::atomic<bool>* cancel,
                            std::vector<SnapshotEntry>& entries,
                            const std::function<bool()>* abortPred = nullptr) {
    const auto cancelled = [&] { return (cancel && cancel->load()) || (abortPred && *abortPred && (*abortPred)()); };
    const std::function<void(IAccessible*, int, int)> visit =
        [&](IAccessible* acc, int parentIdx, int depth) {
            if (depth >= kSnapshotMaxDepth) {
                return;
            }
            if (entries.size() >= capEntries || std::chrono::steady_clock::now() >= deadline ||
                cancelled()) {
                entries[static_cast<size_t>(parentIdx)].frontier = true;
                return;
            }
            long count = 0;
            if (FAILED(acc->get_accChildCount(&count)) || count <= 0) {
                return;
            }
            if (count > 4096) {
                count = 4096;
            }
            struct Hit {
                ComPtr<IAccessible> childAcc;
                RECT rc{};
                long role = -1;
                long long dist = 0;
            };
            std::vector<Hit> hits;
            for (long i = 1; i <= count; ++i) {
                // Each accChild call is cross-process and can block for tens of ms on a
                // slow provider; stop scanning at the deadline instead of after it.
                if (std::chrono::steady_clock::now() >= deadline || cancelled()) {
                    entries[static_cast<size_t>(parentIdx)].frontier = true;
                    break;
                }
                // get_accChild takes the child VARIANT (VT_I4 id) and returns the child
                // dispatch, or null for a simple child addressed on this object itself.
                VARIANT childVar{};
                ::VariantInit(&childVar);
                childVar.vt = VT_I4;
                childVar.lVal = i;
                IDispatch* disp = nullptr;
                const HRESULT hrChild = acc->get_accChild(childVar, &disp);
                RECT rc{};
                long role = -1;
                ComPtr<IAccessible> childAcc;
                long w = 0, h = 0;
                if (hrChild == S_OK && disp) {
                    const HRESULT hrQ = disp->QueryInterface(
                        __uuidof(IAccessible), reinterpret_cast<void**>(childAcc.put()));
                    disp->Release();
                    if (FAILED(hrQ) || !childAcc) {
                        ::VariantClear(&childVar);
                        continue;
                    }
                    VARIANT self{};
                    ::VariantInit(&self);
                    self.vt = VT_I4;
                    self.lVal = 0;
                    childAcc->accLocation(&rc.left, &rc.top, &w, &h, self);
                    VARIANT roleVar{};
                    ::VariantInit(&roleVar);
                    if (SUCCEEDED(childAcc->get_accRole(self, &roleVar)) && roleVar.vt == VT_I4) {
                        role = roleVar.lVal;
                    }
                    ::VariantClear(&roleVar);
                    ::VariantClear(&self);
                } else {
                    if (disp) {
                        disp->Release();
                    }
                    acc->accLocation(&rc.left, &rc.top, &w, &h, childVar);
                    VARIANT roleVar{};
                    ::VariantInit(&roleVar);
                    if (SUCCEEDED(acc->get_accRole(childVar, &roleVar)) && roleVar.vt == VT_I4) {
                        role = roleVar.lVal;
                    }
                    ::VariantClear(&roleVar);
                }
                ::VariantClear(&childVar);
                rc.right = rc.left + w;
                rc.bottom = rc.top + h;
                if (RectArea(rc) <= 0 || !RectsIntersect(rc, hood) ||
                    (RectArea(anchorRect) > 0 && !RectsIntersect(rc, anchorRect))) {
                    continue;
                }
                Hit hit;
                hit.childAcc = std::move(childAcc);
                hit.rc = rc;
                hit.role = role;
                hit.dist = DistanceSqToRect(pt, rc);
                hits.push_back(std::move(hit));
            }
            std::sort(hits.begin(), hits.end(), [](const Hit& a, const Hit& b) {
                if (a.dist != b.dist) {
                    return a.dist < b.dist;
                }
                return RectArea(a.rc) < RectArea(b.rc);
            });
            for (Hit& h : hits) {
                if (entries.size() >= capEntries) {
                    // Nearest first: only far children are missing. The anchor's own
                    // listing stays usable; a point in a missing one simply misses.
                    if (parentIdx > 0) {
                        entries[static_cast<size_t>(parentIdx)].frontier = true;
                    }
                    return;
                }
                const int idx = static_cast<int>(entries.size());
                entries.push_back(SnapshotEntry{h.rc, MapMsaaRole(h.role), parentIdx});
                if (h.childAcc &&
                    (IsRegionElementKind(MapMsaaRole(h.role)) || ::PtInRect(&h.rc, pt) != FALSE)) {
                    visit(h.childAcc.p, idx, depth + 1);
                }
            }
        };
    visit(anchorAcc, 0, 0);
}

// Identity of the anchor whose snapshot the helper last sent, so an unchanged anchor can
// skip the ~40-70 ms subtree re-collection: same target HWND, same anchor rect/kind and
// anchor path, and the same UIA runtime id when the anchor element has one (MSAA-only
// anchors fall back to rect + path). collectPt is where the sent snapshot was collected;
// the skip only applies inside that snapshot's neighbourhood, so far moves re-collect.
struct AnchorCacheKey {
    bool valid = false;
    HWND hwnd = nullptr;
    RECT anchorRect{};
    ElementKind anchorKind = ElementKind::Unknown;
    std::vector<ElementRect> anchorPath;
    bool hasRuntimeId = false;
    std::vector<int> runtimeId;
    bool hasCollectPt = false;
    POINT collectPt{};
};

bool AnchorKeysEqual(const AnchorCacheKey& a, const AnchorCacheKey& b) {
    if (!a.valid || !b.valid || a.hwnd != b.hwnd || a.anchorKind != b.anchorKind ||
        ::EqualRect(&a.anchorRect, &b.anchorRect) == FALSE ||
        a.anchorPath.size() != b.anchorPath.size()) {
        return false;
    }
    for (size_t i = 0; i < a.anchorPath.size(); ++i) {
        if (a.anchorPath[i].kind != b.anchorPath[i].kind ||
            ::EqualRect(&a.anchorPath[i].rect, &b.anchorPath[i].rect) == FALSE) {
            return false;
        }
    }
    return !(a.hasRuntimeId && b.hasRuntimeId) || a.runtimeId == b.runtimeId;
}

bool TryGetRuntimeId(IUIAutomationElement* el, std::vector<int>& out) {
    if (!el) {
        return false;
    }
    SafeArrayHolder arr;
    if (FAILED(el->GetRuntimeId(&arr.p)) || !arr.p) {
        return false;
    }
    VARTYPE vt = VT_EMPTY;
    LONG lo = 0, hi = 0;
    if (::SafeArrayGetDim(arr.p) != 1 || FAILED(::SafeArrayGetVartype(arr.p, &vt)) || vt != VT_I4 ||
        FAILED(::SafeArrayGetLBound(arr.p, 1, &lo)) || FAILED(::SafeArrayGetUBound(arr.p, 1, &hi))) {
        return false;
    }
    void* data = nullptr;
    if (FAILED(::SafeArrayAccessData(arr.p, &data)) || !data) {
        return false;
    }
    const auto* ints = static_cast<const int*>(data);
    out.assign(ints, ints + (hi - lo + 1));
    ::SafeArrayUnaccessData(arr.p);
    return true;
}

AnchorCacheKey ComputeAnchorKey(const ChainCandidate* winner, IUIAutomationElement* root, HWND target,
                                POINT pt) {
    AnchorCacheKey key;
    key.valid = true;
    key.hwnd = target;
    const std::vector<ElementRect>* rects = winner ? &winner->rects : nullptr;
    const int anchorIdx = rects ? SnapshotAnchorIndex(*rects) : -1;
    if (rects && anchorIdx >= 0) {
        key.anchorPath.assign(rects->begin(), rects->begin() + anchorIdx + 1);
        key.anchorRect = (*rects)[static_cast<size_t>(anchorIdx)].rect;
        key.anchorKind = (*rects)[static_cast<size_t>(anchorIdx)].kind;
    } else {
        key.anchorKind = ElementKind::Window;
        if (!::GetWindowRect(target, &key.anchorRect)) {
            key.anchorRect = RECT{pt.x, pt.y, pt.x + 1, pt.y + 1};
        }
    }
    // Runtime id of the anchor element itself: the winner's UIA element at the anchor
    // level, or the window root for a window anchor. MSAA-only anchors have none.
    IUIAutomationElement* anchorEl = nullptr;
    if (winner && anchorIdx >= 0 && anchorIdx < static_cast<int>(winner->uiaElements.size())) {
        anchorEl = winner->uiaElements[static_cast<size_t>(anchorIdx)].p;
    } else if (anchorIdx < 0) {
        anchorEl = root;
    }
    key.hasRuntimeId = TryGetRuntimeId(anchorEl, key.runtimeId);
    return key;
}

// Anchor-only snapshot (path + the single anchor entry): what a skipped re-collection
// sends, and the head CollectSnapshot extends when it really walks the subtree.
ElementSnapshot AnchorOnlySnapshot(const ChainCandidate* winner, HWND target, POINT pt) {
    ElementSnapshot snap;
    const AnchorCacheKey key = ComputeAnchorKey(winner, nullptr, target, pt);
    snap.anchorPath = key.anchorPath;
    snap.entries.push_back(SnapshotEntry{key.anchorRect, key.anchorKind, -1});
    return snap;
}

// First-query global point lookup result (thread defined below).
struct PointLookupState {
    std::atomic<bool> done{false};
    std::atomic<bool> finished{false};
    std::mutex mutex;
    bool succeeded = false;
    std::vector<ElementRect> rects;
};

long EnvMsOr(const wchar_t* name, long fallback, long maxValue) {
    wchar_t buf[16]{};
    const DWORD n = ::GetEnvironmentVariableW(name, buf, 16);
    if (n == 0 || n >= 16) {
        return fallback;
    }
    const long v = std::wcstol(buf, nullptr, 10);
    return v < 0 ? fallback : (v > maxValue ? maxValue : v);
}

ElementSnapshot CollectSnapshot(const ChainCandidate* winner, IUIAutomationElement* root, HWND target,
                                IUIAutomationCacheRequest* cache, IUIAutomationCondition* all, POINT pt,
                                std::chrono::steady_clock::time_point queryDeadline,
                                const std::function<bool()>* abortPred = nullptr) {
    const std::vector<ElementRect>* rects = winner ? &winner->rects : nullptr;
    const int anchorIdx = rects ? SnapshotAnchorIndex(*rects) : -1;
    ElementSnapshot snap = AnchorOnlySnapshot(winner, target, pt);
    const RECT anchorRect = snap.entries[0].rect;
    // Test-only injection: simulate a slow snapshot walk (the e2e interruption
    // test). Sleeps in slices so a queued real request still cuts it short.
    const long sleepMs = EnvMsOr(L"PELLIC_ELEMENT_PROBE_SNAPSHOT_SLEEP_MS", 0, 5000);
    {
        const auto sleepStart = std::chrono::steady_clock::now();
        while (std::chrono::duration_cast<std::chrono::milliseconds>(std::chrono::steady_clock::now() -
                                                                     sleepStart)
                   .count() < sleepMs) {
            if (abortPred && *abortPred && (*abortPred)()) {
                break;
            }
            ::Sleep(5);
        }
    }
    const auto now = std::chrono::steady_clock::now();
    const auto hardDeadline = queryDeadline + kSnapshotDeadlineSlack;
    if (now > hardDeadline && sleepMs == 0) {
        return snap;  // anchor only: protects the tray's reply timeout on slow chains
    }
    const auto budget = std::chrono::milliseconds(
        EnvMsOr(L"PELLIC_ELEMENT_PROBE_SNAPSHOT_BUDGET_MS", static_cast<long>(kSnapshotBudget.count()), 10000));
    const auto snapDeadline = (std::min)(now + budget, hardDeadline);
    const RECT hood = SnapshotNeighbourhood(pt, anchorRect);
    bool triedMsaaAnchor = false;
    if (winner && anchorIdx >= 0 && anchorIdx < static_cast<int>(winner->uiaElements.size()) &&
        winner->uiaElements[static_cast<size_t>(anchorIdx)] && cache && all) {
        CollectSnapshotViaUia(winner->uiaElements[static_cast<size_t>(anchorIdx)].p, cache, all,
                              anchorRect, hood, pt, snapDeadline, kMaxSnapshotEntries, nullptr,
                              snap.entries, abortPred);
    } else if (winner && anchorIdx >= 0 && anchorIdx < static_cast<int>(winner->msaaElements.size()) &&
               winner->msaaElements[static_cast<size_t>(anchorIdx)]) {
        triedMsaaAnchor = true;
        CollectSnapshotViaMsaa(winner->msaaElements[static_cast<size_t>(anchorIdx)].p, anchorRect,
                               hood, pt, snapDeadline, kMaxSnapshotEntries, nullptr, snap.entries, abortPred);
    } else if (anchorIdx < 0 && winner && !winner->msaaElements.empty() && winner->msaaElements[0]) {
        triedMsaaAnchor = true;
        CollectSnapshotViaMsaa(winner->msaaElements[0].p, anchorRect, hood, pt, snapDeadline,
                               kMaxSnapshotEntries, nullptr, snap.entries, abortPred);
    } else if (root && cache && all) {
        CollectSnapshotViaUia(root, cache, all, anchorRect, hood, pt, snapDeadline,
                              kMaxSnapshotEntries, nullptr, snap.entries, abortPred);
    }
    // Generic OLEACC anchor objects (classic Win32 panes) often enumerate no children at
    // all. When the MSAA walk found nothing below the anchor, retry from the UIA window
    // root with a fresh slice of the remaining overall budget: its HWND-proxy tree still
    // lists the child controls.
    if (triedMsaaAnchor && snap.entries.size() < 2 && root && cache && all) {
        const auto fbNow = std::chrono::steady_clock::now();
        if (fbNow < hardDeadline) {
            const auto fbDeadline = (std::min)(fbNow + kSnapshotBudget, hardDeadline);
            CollectSnapshotViaUia(root, cache, all, anchorRect, hood, pt, fbDeadline,
                                  kMaxSnapshotEntries, nullptr, snap.entries, abortPred);
        }
    }
    return snap;
}

// Chain-only phase of a query: everything needed for the first real answer,
// no snapshot walk. The helper sends this chain at once and collects the
// snapshot afterwards as its own frame, so the answer never waits for the
// subtree walk. Order: fast MSAA chains first (early stop when usable, no
// second anchor walked); the global point lookup only when MSAA did not
// settle the point; one bounded Chromium retry waiting for focus
// registration when the result is shallow because the web tree may not exist
// yet; then the scoped descent, and finally the UIA conversion walk where
// MSAA cannot describe the point at all.
struct ChainBuildResult {
    ChainCandidate winner;
    bool hasWinner = false;
    ComPtr<IUIAutomationElement> root;
    AnchorCacheKey anchorKey;
    bool retryUsed = false;
};

ChainBuildResult BuildChainOnly(IUIAutomation* uia, IUIAutomationCacheRequest* cache,
                                IUIAutomationCondition* all, IUIAutomationTreeWalker* walker,
                                HWND target, POINT pt,
                                std::chrono::steady_clock::time_point deadline,
                                const ProgressFn* progress = nullptr, PointLookupState* pointLookup = nullptr,
                                std::chrono::steady_clock::time_point pointGraceDeadline =
                                    std::chrono::steady_clock::time_point{},
                                const std::atomic<bool>* regDone = nullptr,
                                const std::atomic<bool>* regFinished = nullptr,
                                std::chrono::steady_clock::time_point requestStart =
                                    std::chrono::steady_clock::time_point{},
                                IUIAutomationCacheRequest* descentCache = nullptr,
                                std::shared_ptr<DescentPublish> publish = nullptr,
                                const std::function<void(const std::vector<ElementRect>&, uint32_t,
                                                         uint32_t, uint32_t, uint32_t, uint32_t)>*
                                    onEarly = nullptr,
                                bool includeSmallElements = true) {
    ChainBuildResult result;
    if (progress) {
        (*progress)(kStageWindowLookup);
    }
    if (FAILED(uia->ElementFromHandle(target, result.root.put())) || !result.root) {
        result.anchorKey = ComputeAnchorKey(nullptr, nullptr, target, pt);
        return result;
    }
    RECT windowRect{};
    ::GetWindowRect(target, &windowRect);
    std::optional<ChainCandidate> winner;
    const bool chromium = IsChromiumWindow(target, pt);
    // Descent candidate, run first for Chromium windows (below) or later as
    // the fallback; kept so neither path pays for it twice.
    std::optional<ChainCandidate> descentCand;
    // Descent diagnostics across every attempt of this query: the slowest
    // single call seen, and the ms spent in attempts that were discarded
    // (a shallow first descent replaced after registration, the wait for
    // registration, a descent/MSAA chain that lost to another source).
    uint32_t slowestMs = 0;
    uint32_t slowestChildren = 0;
    uint32_t slowestDepth = 0;
    uint32_t rejectedMs = 0;
    const RECT virtualRect = VirtualScreenRect();
    const int minSizePx = MinElementSizePx(MonitorDpiForRect(windowRect));
    const auto noteDescentRejected = [&]() {
        if (descentCand) {
            rejectedMs += descentCand->rectMs;
        }
    };
    const auto runDescent = [&]() {
        if (descentCand) {
            return;
        }
        if (progress) {
            (*progress)(kStageDescent);
        }
        DescentState st;
        // The descent reads only bounding rectangle, offscreen and control
        // type (see InitUiaSession's minimal descent cache): fetching the
        // native handle for every child of a wide level (hundreds of
        // children on a long page) is wasted provider work before the
        // first answer. The full cache still serves the parent walk.
        st.cache = descentCache ? descentCache : cache;
        st.all = all;
        st.pt = pt;
        st.deadline = deadline;
        st.windowRect = windowRect;
        st.virtualRect = virtualRect;
        st.minSizePx = minSizePx;
        st.includeSmallElements = includeSmallElements;
        st.publish = publish;
        st.onEarly = onEarly ? *onEarly : decltype(st.onEarly){};
        PublishDescentContext(st);
        PublishDescentPath(st);
        Descend(result.root.p, st);
        if (static_cast<uint32_t>(st.slowestMs) > slowestMs) {
            slowestMs = static_cast<uint32_t>(st.slowestMs);
            slowestChildren = static_cast<uint32_t>(st.slowestChildren);
            slowestDepth = static_cast<uint32_t>(st.slowestDepth);
        }
        ChainCandidate cand;
        cand.rects = st.best;
        cand.uiaElements = std::move(st.bestElements);
        cand.source = kSrcDescent;
        cand.rectMs = static_cast<uint32_t>(st.rectMs);
        cand.rectCalls = static_cast<uint32_t>(st.calls);
        cand.slowestRectMs = slowestMs;
        cand.slowestRectChildren = slowestChildren;
        cand.slowestRectDepth = slowestDepth;
        descentCand = std::move(cand);
    };
    // A descent chain settles the point when its leaf is a control or covers
    // at most 70% of the window (the MsaaChainUsable rule, minus its
    // window-level requirement: descent rects stop below the window root).
    const auto descentUsable = [&]() {
        if (!descentCand || descentCand->rects.empty() || RectArea(windowRect) <= 0) {
            return false;
        }
        const ElementRect& leaf = descentCand->rects.back();
        if (::PtInRect(&leaf.rect, pt) == FALSE || RectArea(leaf.rect) <= 0) {
            return false;
        }
        return IsControlElementKind(leaf.kind) ||
               RectArea(leaf.rect) * 10 <= RectArea(windowRect) * 7;
    };
    if (chromium) {
        // Chromium first answer: never walk accLocation per level (30-45 ms
        // per level on a slow notebook, 780-1160 ms for a deep page chain).
        // The UIA descent reads cached rectangles from FindAllBuildCache --
        // the whole chain measured 154-238 ms on that machine -- and follows
        // every child containing the point (at most 3 per level, deepest /
        // smallest leaf wins), so overlapping siblings resolve to what is
        // really under the cursor, not merely the first containing child.
        // A shallow descent (tree not materialized yet) falls through to the
        // bounded MSAA/point/retry paths below, which is also where a slow
        // accLocation provider is cut off and lands back here.
        runDescent();
        if (descentUsable()) {
            winner = std::move(*descentCand);
        }
    }
    MsaaFastResult fast;
    if (!winner) {
        fast = QueryChainViaMsaaFast(target, pt, deadline, progress);
    }
    if (fast.usable && fast.best) {
        noteDescentRejected();  // a shallow Chromium descent ran first and lost
        winner = std::move(*fast.best);
    }
    const auto takePointLookup = [&]() {
        if (winner || pointLookup == nullptr || !pointLookup->done.load()) {
            return;
        }
        std::lock_guard<std::mutex> lock(pointLookup->mutex);
        if (pointLookup->succeeded && !pointLookup->rects.empty()) {
            // The rejected attempts' cost belongs in the log: the shallow
            // descent (and a non-winning MSAA walk) already ran.
            noteDescentRejected();
            if (fast.best && !fast.slowRect) {
                rejectedMs += fast.best->rectMs;
            }
            ChainCandidate fromPoint;
            fromPoint.rects = pointLookup->rects;
            fromPoint.source = kSrcPoint;
            fromPoint.slowestRectMs = slowestMs;
            fromPoint.slowestRectChildren = slowestChildren;
            fromPoint.slowestRectDepth = slowestDepth;
            winner = std::move(fromPoint);
        }
    };
    if (!winner && pointLookup != nullptr) {
        // Only an unsettled answer waits for the global lookup (bounded grace);
        // a complete MSAA answer above never waits at all.
        while (!pointLookup->done.load() && std::chrono::steady_clock::now() < pointGraceDeadline &&
               std::chrono::steady_clock::now() < deadline) {
            ::Sleep(5);
        }
        takePointLookup();
    }
    if (!winner && regDone != nullptr && !regDone->load() && IsChromiumWindow(target, pt)) {
        // Shallow Chromium result while focus registration is still pending:
        // the web accessibility tree may simply not exist yet. Wait bounded
        // (inside the tray's ~400 ms interim timing from the request) for
        // registration, then retry the fast MSAA path once. The global point
        // lookup thread is waiting for the same registration and may finish
        // first: poll it during the wait and take its chain instead of then
        // paying for a second descent plus MSAA walk sequentially (that
        // sequence was the 530-620 ms source=point answers: descent, wait,
        // descent again, with the rejected costs invisible in the log).
        const auto waitStart = std::chrono::steady_clock::now();
        const auto waitDeadline =
            (std::min)(requestStart + std::chrono::milliseconds(400), deadline);
        while (std::chrono::steady_clock::now() < waitDeadline && !regDone->load() &&
               !(regFinished && regFinished->load())) {
            takePointLookup();
            if (winner) {
                break;
            }
            ::Sleep(5);
        }
        rejectedMs += static_cast<uint32_t>(
            std::chrono::duration_cast<std::chrono::milliseconds>(std::chrono::steady_clock::now() -
                                                                  waitStart)
                .count());
        if (!winner && regDone->load()) {
            // Registration just landed: give the point lookup (also unblocked
            // by it) a short bounded chance before re-walking the descent.
            while (!winner && pointLookup != nullptr && !pointLookup->done.load() &&
                   std::chrono::steady_clock::now() < waitDeadline) {
                takePointLookup();
                if (!winner) {
                    ::Sleep(5);
                }
            }
            takePointLookup();
        }
        if (!winner && regDone->load() && std::chrono::steady_clock::now() < deadline) {
            result.retryUsed = true;
            // The earlier descent saw the tree before it existed: walk it again.
            noteDescentRejected();
            descentCand.reset();
            runDescent();
            if (descentUsable()) {
                winner = std::move(*descentCand);
            }
            MsaaFastResult retry;
            if (!winner) {
                retry = QueryChainViaMsaaFast(target, pt, deadline, progress);
            }
            if (retry.usable && retry.best) {
                winner = std::move(*retry.best);
            } else if (retry.best && !fast.best) {
                fast = std::move(retry);
            }
        }
        takePointLookup();
    }
    if (!winner) {
        // The descent may already have run (Chromium first path above);
        // reuse it instead of paying for the same walk twice. When the
        // MSAA walk was cut off for slow rectangles, its partial chain is
        // not a candidate, so the descent answers on its own.
        runDescent();
        const bool fastUsable = fast.best && !fast.best->rects.empty() && !fast.slowRect;
        if (fastUsable && descentCand && !descentCand->rects.empty()) {
            // The descent wins when it reached a strictly smaller leaf (raw
            // depth alone is misleading: MSAA chains carry duplicate pairs).
            const long long fastLeafArea = RectArea(fast.best->rects.back().rect);
            const long long descentLeafArea = RectArea(descentCand->rects.back().rect);
            const bool descentWins = descentLeafArea < fastLeafArea ||
                                     (descentLeafArea == fastLeafArea &&
                                      descentCand->rects.size() > fast.best->rects.size());
            if (!descentWins) {
                noteDescentRejected();
            }
            winner = descentWins ? std::move(*descentCand) : std::move(*fast.best);
        } else if (fastUsable) {
            winner = std::move(*fast.best);
        } else if (descentCand && !descentCand->rects.empty()) {
            // Report the aborted MSAA attempt's rectangle cost too, so the
            // timing log shows why this answer came from the descent.
            if (fast.slowRect && fast.best) {
                descentCand->rectMs += fast.best->rectMs;
                descentCand->rectCalls += fast.best->rectCalls;
            }
            winner = std::move(*descentCand);
        }
    }
    if (!winner) {
        if (auto converted = QueryChainViaUiaConversion(uia, walker, cache, result.root.p, target, pt,
                                                        deadline, fast.hits, progress)) {
            noteDescentRejected();
            if (fast.best && !fast.slowRect) {
                rejectedMs += fast.best->rectMs;
            }
            winner = std::move(*converted);
        }
    }
    takePointLookup();
    if (winner && !winner->rects.empty()) {
        winner->rejectedMs += rejectedMs;
        if (slowestMs > winner->slowestRectMs) {
            winner->slowestRectMs = slowestMs;
            winner->slowestRectChildren = slowestChildren;
            winner->slowestRectDepth = slowestDepth;
        }
        result.winner = std::move(*winner);
        result.hasWinner = true;
    }
    result.anchorKey =
        ComputeAnchorKey(result.hasWinner ? &result.winner : nullptr, result.root.p, target, pt);
    return result;
}

// Chromium-based browsers (Chrome, Edge, Electron) only build the web-content accessibility tree
// once a UI Automation client is listening for events. A no-op focus handler is that signal; it
// lives only as long as the helper process.
class NoopFocusHandler final : public IUIAutomationFocusChangedEventHandler {
public:
    HRESULT STDMETHODCALLTYPE QueryInterface(REFIID riid, void** ppv) override {
        if (!ppv) {
            return E_POINTER;
        }
        if (riid == __uuidof(IUnknown) || riid == __uuidof(IUIAutomationFocusChangedEventHandler)) {
            *ppv = static_cast<IUIAutomationFocusChangedEventHandler*>(this);
            AddRef();
            return S_OK;
        }
        *ppv = nullptr;
        return E_NOINTERFACE;
    }
    ULONG STDMETHODCALLTYPE AddRef() override { return static_cast<ULONG>(++refs_); }
    ULONG STDMETHODCALLTYPE Release() override {
        const LONG n = --refs_;
        if (n == 0) {
            delete this;
        }
        return static_cast<ULONG>(n);
    }
    HRESULT STDMETHODCALLTYPE HandleFocusChangedEvent(IUIAutomationElement*) override { return S_OK; }

private:
    ~NoopFocusHandler() = default;
    std::atomic<LONG> refs_{1};
};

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

// One helper-side UIA session on the calling thread (its own MTA apartment): the
// request loop and the prefetch thread each own one, created through separate
// CUIAutomation8 instances, so a prefetch walk never shares cache requests with a real
// query. `comOk` tells the owner to CoUninitialize when the session dies.
struct UiaSession {
    bool comOk = false;
    ComPtr<IUIAutomation> uia;
    ComPtr<IUIAutomationCacheRequest> cache;
    // Minimal cache for the descent's FindAllBuildCache: bounding rectangle,
    // offscreen and control type only (no native handle), so a wide level
    // does not pay to cache a property the descent never reads.
    ComPtr<IUIAutomationCacheRequest> descentCache;
    ComPtr<IUIAutomationCondition> all;
    ComPtr<IUIAutomationTreeWalker> walker;

    bool Usable() const { return uia && cache && all; }
};

void InitUiaSession(UiaSession& s, const TimeoutFailedFn& onTimeoutFailed = {}) {
    // Serialized: several helper threads (request loop, registration, point
    // lookup, prefetch) create sessions concurrently, and concurrent first
    // CUIAutomation8 creations in a fresh helper process intermittently fail
    // (measured: the session came up unusable on roughly half of fresh
    // helpers). The lock covers creation only (tens of ms), never queries or
    // the registration call itself.
    static std::mutex initMutex;
    std::lock_guard<std::mutex> lock(initMutex);
    s.comOk = SUCCEEDED(::CoInitializeEx(nullptr, COINIT_MULTITHREADED));
    if (!s.comOk) {
        return;
    }
    // CUIAutomation8, not the legacy CUIAutomation: only the new coclass
    // exposes IUIAutomation6, and on the legacy class the QI below returns
    // E_NOINTERFACE, so the 150/300 ms connection/transaction timeouts were
    // silently never applied. Without them a call into a provider whose UI
    // thread stopped pumping can block for ~100 s (measured: ElementFromHandle
    // on such a window 113 s with CUIAutomation, 170 ms with CUIAutomation8),
    // which also stalls focus registration. The legacy class is only a
    // fallback for a creation failure (e.g. an older Windows build).
    HRESULT createHr = ::CoCreateInstance(__uuidof(CUIAutomation8), nullptr, CLSCTX_INPROC_SERVER,
                                          __uuidof(IUIAutomation), reinterpret_cast<void**>(s.uia.put()));
    if (FAILED(createHr) || !s.uia) {
        s.uia.reset();
        createHr = ::CoCreateInstance(__uuidof(CUIAutomation), nullptr, CLSCTX_INPROC_SERVER,
                                      __uuidof(IUIAutomation), reinterpret_cast<void**>(s.uia.put()));
        if (FAILED(createHr) || !s.uia) {
            s.uia.reset();
            return;
        }
    }
    ComPtr<IUIAutomation6> uia6;
    const HRESULT qiHr =
        s.uia->QueryInterface(__uuidof(IUIAutomation6), reinterpret_cast<void**>(uia6.put()));
    if (FAILED(qiHr) || !uia6) {
        if (onTimeoutFailed) {
            onTimeoutFailed(qiHr);
        }
    } else {
        const HRESULT connectionHr = uia6->put_ConnectionTimeout(150);
        const HRESULT transactionHr = uia6->put_TransactionTimeout(300);
        if (FAILED(connectionHr)) {
            if (onTimeoutFailed) {
                onTimeoutFailed(connectionHr);
            }
        } else if (FAILED(transactionHr)) {
            if (onTimeoutFailed) {
                onTimeoutFailed(transactionHr);
            }
        }
    }
    if (FAILED(s.uia->CreateCacheRequest(s.cache.put())) || !s.cache ||
        FAILED(s.uia->CreateTrueCondition(s.all.put())) || !s.all) {
        s.cache.reset();
        s.all.reset();
        s.uia.reset();
        return;
    }
    s.cache->AddProperty(UIA_BoundingRectanglePropertyId);
    s.cache->AddProperty(UIA_IsOffscreenPropertyId);
    s.cache->AddProperty(UIA_ControlTypePropertyId);
    s.cache->AddProperty(UIA_NativeWindowHandlePropertyId);
    if (SUCCEEDED(s.uia->CreateCacheRequest(s.descentCache.put())) && s.descentCache) {
        s.descentCache->AddProperty(UIA_BoundingRectanglePropertyId);
        s.descentCache->AddProperty(UIA_IsOffscreenPropertyId);
        s.descentCache->AddProperty(UIA_ControlTypePropertyId);
    } else {
        s.descentCache.reset();  // the descent falls back to the full cache
    }
    // The parent-walk walker (a true condition traverses every element).
    s.uia->CreateTreeWalker(s.all.p, s.walker.put());
    // No focus-event registration here: it runs once per helper process on its
    // own registration thread (see RegistrationMain), never on the path to the
    // first answer. This session and the prefetch session serve queries only.
}

void ReleaseUiaSession(UiaSession& s, bool removeHandlers = false) {
    if (removeHandlers && s.uia) {
        s.uia->RemoveAllEventHandlers();
    }
    s.walker.reset();
    s.all.reset();
    s.descentCache.reset();
    s.cache.reset();
    s.uia.reset();
    if (s.comOk) {
        ::CoUninitialize();
        s.comOk = false;
    }
}

// Serializes tagged reply frames onto the reply pipe: the request loop writes real
// answers while the prefetch thread writes snapshot frames, and a frame must never
// interleave byte-wise with another.
struct OutFrames {
    HANDLE out = nullptr;
    std::mutex mutex;

    // One frame: header (tag + target HWND), chain entries, snapshot entries. The
    // snapshot is truncated to the tag's entry cap; a real answer whose anchor fell
    // outside the truncated chain sends no snapshot (the tray keeps its previous one).
    bool Write(uint32_t tag, HWND hwnd, const std::vector<ElementRect>& chain,
               const ElementSnapshot& snapshotIn, int32_t anchorIndex, uint32_t chainMs = 0,
               uint32_t helperStartMs = 0, uint32_t source = 0, uint32_t flags = 0,
               uint32_t rectMs = 0, uint32_t rectCalls = 0, uint32_t slowestRectMs = 0,
               uint32_t slowestRectChildren = 0, uint32_t slowestRectDepth = 0,
               uint32_t rejectedMs = 0, uint32_t preliminaryMs = 0) {
        ElementSnapshot snapshot = snapshotIn;
        const size_t cap = IsPrefetchSnapshotTag(tag) ? kMaxPrefetchSnapshotEntries : kMaxSnapshotEntries;
        if (snapshot.entries.size() > cap) {
            snapshot.entries.resize(cap);
        }
        if (tag == kWireReplyReal && anchorIndex >= static_cast<int32_t>(chain.size())) {
            snapshot.entries.clear();
        }
        std::vector<WireElement> wire(chain.size());
        for (size_t i = 0; i < chain.size(); ++i) {
            wire[i].rc = chain[i].rect;
            wire[i].kind = static_cast<int32_t>(chain[i].kind);
        }
        std::vector<WireSnapshotElement> snapWire(snapshot.entries.size());
        for (size_t i = 0; i < snapshot.entries.size(); ++i) {
            snapWire[i].rc = snapshot.entries[i].rect;
            snapWire[i].kind = static_cast<int32_t>(snapshot.entries[i].kind) |
                               (snapshot.entries[i].frontier ? kWireKindFrontier : 0);
            snapWire[i].parent = snapshot.entries[i].parent;
        }
        WireReplyHeader header;
        header.chainCount = static_cast<uint32_t>(wire.size());
        header.snapshotCount = static_cast<uint32_t>(snapWire.size());
        header.anchorIndex = anchorIndex;
        header.reserved = tag;
        header.hwnd = static_cast<uint64_t>(reinterpret_cast<uintptr_t>(hwnd));
        header.chainMs = chainMs;
        header.helperStartMs = helperStartMs;
        header.source = source;
        header.flags = flags;
        header.rectMs = rectMs;
        header.rectCalls = rectCalls;
        header.sentTickMs = ::GetTickCount64();
        header.slowestRectMs = slowestRectMs;
        header.slowestRectChildren = slowestRectChildren;
        header.slowestRectDepth = slowestRectDepth;
        header.rejectedMs = rejectedMs;
        header.preliminaryMs = preliminaryMs;
        std::lock_guard<std::mutex> lock(mutex);
        return WriteExact(out, &header, sizeof(header)) &&
               (wire.empty() ||
                WriteExact(out, wire.data(), static_cast<DWORD>(wire.size() * sizeof(WireElement)))) &&
               (snapWire.empty() ||
                WriteExact(out, snapWire.data(),
                           static_cast<DWORD>(snapWire.size() * sizeof(WireSnapshotElement))));
    }

    // Header-only progress frame (see kWireReplyProgress). Best effort: a
    // failed write only loses diagnostics.
    void WriteProgress(uint32_t stage, uint32_t elapsedMs, HWND hwnd) {
        if (!out) {
            return;
        }
        WireReplyHeader header;
        header.chainCount = stage;
        header.snapshotCount = elapsedMs;
        header.anchorIndex = -1;
        header.reserved = kWireReplyProgress;
        header.hwnd = static_cast<uint64_t>(reinterpret_cast<uintptr_t>(hwnd));
        std::lock_guard<std::mutex> lock(mutex);
        WriteExact(out, &header, sizeof(header));
    }
};

// Reports a session timeout failure to the tray as a progress frame (the
// helper never writes the log file itself; the tray logs one WARN per capture).
TimeoutFailedFn TimeoutFailedReporter(std::shared_ptr<OutFrames> frames) {
    return [frames](HRESULT hr) {
        frames->WriteProgress(kStageUiaTimeoutFailed, static_cast<uint32_t>(hr), nullptr);
    };
}

// Focus-event registration, once per helper process on its own thread with its
// own MTA apartment and its own CUIAutomation8 object: AddFocusChangedEventHandler
// is synchronous and contacts providers across the desktop, so on a desktop with
// a hung provider it can block for seconds. It must never delay real requests,
// prefetch or helper exit. The no-op handler is the signal that makes Chromium
// build its web accessibility tree; this thread keeps its session (and thus the
// registration) alive until shutdown is signalled, then unregisters on its own
// thread. If it is blocked inside the registration (or the unregister) at
// shutdown, HelperLoop leaves instead of joining it (ExitProcess).
struct RegistrationState {
    std::atomic<bool> done{false};
    std::atomic<bool> finished{false};
    HANDLE wake = nullptr;  // manual-reset event, signalled at shutdown
};

void RegistrationMain(std::shared_ptr<OutFrames> frames, std::shared_ptr<RegistrationState> st) {
    frames->WriteProgress(kStageRegistrationPending, 0, nullptr);
    UiaSession session;
    InitUiaSession(session, TimeoutFailedReporter(frames));
    if (!session.Usable()) {
        st->finished.store(true);
        return;
    }
    const auto regStart = std::chrono::steady_clock::now();
    // Test-only injection (PELLIC_ELEMENT_PROBE_REG_DELAY_MS): simulates a
    // registration that blocks for seconds. The e2e suite sets it to prove a
    // slow registration cannot delay the first answer.
    wchar_t delayBuf[16]{};
    const DWORD delayLen = ::GetEnvironmentVariableW(L"PELLIC_ELEMENT_PROBE_REG_DELAY_MS", delayBuf, 16);
    if (delayLen > 0 && delayLen < 16) {
        const long ms = std::wcstol(delayBuf, nullptr, 10);
        if (ms > 0 && ms <= 30000) {
            ::Sleep(static_cast<DWORD>(ms));
        }
    }
    bool registered = false;
    if (auto* handler = new (std::nothrow) NoopFocusHandler()) {
        registered = SUCCEEDED(session.uia->AddFocusChangedEventHandler(nullptr, handler));
        handler->Release();
    }
    const auto elapsed = static_cast<uint32_t>(
        std::chrono::duration_cast<std::chrono::milliseconds>(std::chrono::steady_clock::now() - regStart).count());
    if (registered) {
        st->done.store(true);
        frames->WriteProgress(kStageRegistrationDone, elapsed, nullptr);
        // Stay alive holding the registration until shutdown.
        if (st->wake) {
            ::WaitForSingleObject(st->wake, INFINITE);
        }
    }
    ReleaseUiaSession(session, registered);
    st->finished.store(true);
}

// First-query global point lookup on its own thread/session (see the comment
// at ChainFromElementToTarget): the request loop spawns it once per helper
// session and waits only a bounded grace for its rectangle chain; the anchored
// MSAA/descent answer stands if the lookup is still running then. The thread
// waits (bounded, off the request path) for focus registration so Chromium's
// tree is signalled before the global hit test, exactly as the old synchronous
// ordering did. Only rectangles cross back; the snapshot walk stays on the
// request thread's session (root fallback for a rectangle-only winner).
void PointLookupMain(std::shared_ptr<PointLookupState> st, HWND target, POINT pt,
                     std::shared_ptr<RegistrationState> reg, ProgressFn progress,
                     std::shared_ptr<OutFrames> frames) {
    for (int waited = 0; waited < 1000 && reg && !reg->done.load() && !reg->finished.load(); waited += 5) {
        ::Sleep(5);
    }
    UiaSession session;
    InitUiaSession(session, TimeoutFailedReporter(frames));
    if (!session.Usable()) {
        st->done.store(true);
        st->finished.store(true);
        return;
    }
    std::optional<std::vector<ElementRect>> rects;
    ComPtr<IUIAutomationElement> root;
    if (SUCCEEDED(session.uia->ElementFromHandle(target, root.put())) && root) {
        progress(kStagePointLookup);
        ComPtr<IUIAutomationElement> cur;
        if (SUCCEEDED(session.uia->ElementFromPointBuildCache(pt, session.cache.p, cur.put())) && cur) {
            if (auto cand = ChainFromElementToTarget(session.walker ? session.walker.p : nullptr,
                                                     session.cache.p, root.p, target, pt, cur.p,
                                                     std::chrono::steady_clock::now() + kQueryBudget, &progress)) {
                rects = cand->rects;
            }
        }
    }
    ReleaseUiaSession(session);
    {
        std::lock_guard<std::mutex> lock(st->mutex);
        st->succeeded = rects.has_value();
        if (rects) {
            st->rects = std::move(*rects);
        }
    }
    st->done.store(true);
    st->finished.store(true);
}

struct PrefetchJob {
    HWND hwnd = nullptr;
    RECT rect{};
};

// Pause/resume state for one prefetch batch, shared between the request loop
// (which serves real requests first and calls BeginReal/EndReal) and the
// prefetch thread (which collects windows). A real request sets stopCollect so
// the walk in progress stops at its next container (it keeps its state and resumes
// where it stopped); the batch resumes only once no real request is pending and
// kPrefetchResumeIdleGap has passed since the last real reply was written
// (WaitResumed). Abort is the terminal state (new batch or shutdown/EOF): it
// wakes the waiter at once and collectors stop via the same stopCollect flag,
// so joins stay bounded by one in-flight provider call.
struct PrefetchControl {
    std::mutex mutex;
    std::condition_variable cv;
    bool abort = false;
    bool pauseRequested = false;
    bool realPending = false;
    bool hasLastReal = false;
    std::chrono::steady_clock::time_point lastRealServed{};
    int consecutiveCuts = 0;
    std::chrono::milliseconds requiredIdle{kPrefetchResumeIdleGap};
    // Lock-free mirror of (abort || pauseRequested) for the collectors' polling.
    std::atomic<bool> stopCollect{false};

    // A collection was cut short by a real request: widen the idle gap required
    // before the next resume (doubled per consecutive cut, capped).
    void NoteCut() {
        std::lock_guard<std::mutex> lock(mutex);
        ++consecutiveCuts;
        const int shift = consecutiveCuts < 3 ? consecutiveCuts : 3;
        requiredIdle = kPrefetchResumeIdleGap * (1 << shift);
        if (requiredIdle > kPrefetchResumeMaxIdleGap) {
            requiredIdle = kPrefetchResumeMaxIdleGap;
        }
    }
    void ResetIdle() {
        std::lock_guard<std::mutex> lock(mutex);
        consecutiveCuts = 0;
        requiredIdle = kPrefetchResumeIdleGap;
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
    bool StopRequested() const { return stopCollect.load(); }

    // Blocks until the batch may resume (idle gap elapsed, clearing the pause)
    // or the batch is aborted. False means aborted: the caller must end.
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

// Resumable whole-window walk for one prefetched window. The anchor entry is the
// (frozen) window rect; the walk is best-first: unexpanded containers wait in `pending`
// ordered by distance to the cursor point (ties: shallower first), so the neighbourhood
// the user is hovering is known first and the rest fills in outward. Expanding one
// container (one FindAllBuildCache + its entries) is atomic with respect to a pause, so
// a real request cuts the walk only between expansions and the state (entries, pending
// containers, spent time) is kept: the walk resumes where it stopped instead of
// restarting, and the entries collected so far can be sent as a partial snapshot.
// Every entry whose children were not collected yet carries `frontier`; the flag is
// cleared once it is expanded and stays set when the walk ends first (budget, entry cap,
// a stale or failing provider), so a consumer never resolves a point to a rectangle the
// missing subtree could refine. Entries that are final by design (controls not under the
// cursor point, the depth cap) are not frontier. Parents always precede their children.
struct PrefetchWalk {
    PrefetchJob job;
    ElementSnapshot snap;
    POINT insidePt{};
    struct Pending {
        ComPtr<IUIAutomationElement> el;
        int idx = 0;
        int depth = 0;
        long long dist = 0;
    };
    std::vector<Pending> pending;
    bool started = false;
    int msaaAttempts = 0;
    std::chrono::milliseconds spent{0};  // cumulative active walking time
    size_t sentEntries = 0;              // entry count of the last frame written for it
};

enum class WalkState { Finished, Cut, OutOfBudget };

// Expands one pending UIA container into `w.snap`. A failing provider call leaves the
// entry flagged frontier (and unqueued).
void ExpandPrefetchNode(const UiaSession& s, PrefetchWalk& w, PrefetchWalk::Pending& node) {
    std::vector<SnapshotEntry>& entries = w.snap.entries;
    ComPtr<IUIAutomationElementArray> kids;
    if (FAILED(node.el->FindAllBuildCache(TreeScope_Children, s.all.p, s.cache.p, kids.put())) || !kids) {
        return;
    }
    int count = 0;
    kids->get_Length(&count);
    if (count > 4096) {
        count = 4096;
    }
    struct Hit {
        ComPtr<IUIAutomationElement> el;
        ElementRect er{};
        long long dist = 0;
    };
    std::vector<Hit> hits;
    for (int i = 0; i < count; ++i) {
        ComPtr<IUIAutomationElement> kid;
        if (FAILED(kids->GetElement(i, kid.put())) || !kid) {
            continue;
        }
        BOOL offscreen = FALSE;
        kid->get_CachedIsOffscreen(&offscreen);
        RECT rc{};
        if (offscreen || FAILED(kid->get_CachedBoundingRectangle(&rc)) || RectArea(rc) <= 0 ||
            !RectsIntersect(rc, w.job.rect)) {
            continue;
        }
        CONTROLTYPEID controlType = 0;
        kid->get_CachedControlType(&controlType);
        Hit h;
        h.el = std::move(kid);
        h.er = ElementRect{rc, MapControlType(controlType)};
        h.dist = DistanceSqToRect(w.insidePt, rc);
        hits.push_back(std::move(h));
    }
    std::sort(hits.begin(), hits.end(), [](const Hit& a, const Hit& b) {
        if (a.dist != b.dist) {
            return a.dist < b.dist;
        }
        return RectArea(a.er.rect) < RectArea(b.er.rect);
    });
    entries[static_cast<size_t>(node.idx)].frontier = false;
    for (Hit& h : hits) {
        if (entries.size() >= kMaxPrefetchSnapshotEntries) {
            entries[static_cast<size_t>(node.idx)].frontier = true;  // children cut off by the cap
            return;
        }
        const int idx = static_cast<int>(entries.size());
        entries.push_back(SnapshotEntry{h.er.rect, h.er.kind, node.idx});
        // Same descent rule as the anchor walk: containers and the hit containing the
        // point; a sibling control's own children cannot change sibling hit-testing.
        if (node.depth + 1 < kSnapshotMaxDepth &&
            (IsRegionElementKind(h.er.kind) || ::PtInRect(&h.er.rect, w.insidePt) != FALSE)) {
            entries.back().frontier = true;
            w.pending.push_back(PrefetchWalk::Pending{std::move(h.el), idx, node.depth + 1, h.dist});
        }
    }
}

// Runs the walk until it finishes, `cancel` is raised (a real request: Cut) or the
// deadline passes (OutOfBudget). Resumable: call again with the same `w`.
WalkState AdvancePrefetchWalk(const UiaSession& s, PrefetchWalk& w,
                              std::chrono::steady_clock::time_point deadline,
                              const std::atomic<bool>* cancel) {
    const auto cancelled = [&] { return cancel && cancel->load(); };
    if (!w.started) {
        w.started = true;
        w.snap.entries.push_back(SnapshotEntry{w.job.rect, ElementKind::Window, -1});
        w.insidePt = POINT{(std::min)((std::max)(w.insidePt.x, w.job.rect.left), w.job.rect.right - 1),
                           (std::min)((std::max)(w.insidePt.y, w.job.rect.top), w.job.rect.bottom - 1)};
        if (RectArea(w.job.rect) > 0 && s.Usable()) {
            ComPtr<IUIAutomationElement> root;
            if (SUCCEEDED(s.uia->ElementFromHandle(w.job.hwnd, root.put())) && root) {
                w.pending.push_back(PrefetchWalk::Pending{std::move(root), 0, 0, 0});
            }
        }
    }
    while (!w.pending.empty()) {
        if (cancelled()) {
            return WalkState::Cut;
        }
        if (std::chrono::steady_clock::now() >= deadline) {
            return WalkState::OutOfBudget;
        }
        if (w.snap.entries.size() >= kMaxPrefetchSnapshotEntries) {
            w.pending.clear();  // entry cap: the remaining containers stay frontier
            break;
        }
        size_t best = 0;
        for (size_t i = 1; i < w.pending.size(); ++i) {
            const PrefetchWalk::Pending& a = w.pending[i];
            const PrefetchWalk::Pending& b = w.pending[best];
            if (a.dist < b.dist || (a.dist == b.dist && a.depth < b.depth)) {
                best = i;
            }
        }
        PrefetchWalk::Pending node = std::move(w.pending[best]);
        if (best + 1 != w.pending.size()) {
            w.pending[best] = std::move(w.pending.back());
        }
        w.pending.pop_back();
        ExpandPrefetchNode(s, w, node);
    }
    // UIA enumerated nothing below the window (generic OLEACC windows): MSAA from the
    // window's client object. That walk is one atomic call (its result is dropped
    // when cut, and retried a bounded number of times).
    if (w.snap.entries.size() < 2 && w.msaaAttempts < kMaxPrefetchMsaaAttempts) {
        if (cancelled()) {
            return WalkState::Cut;
        }
        if (std::chrono::steady_clock::now() >= deadline) {
            return WalkState::OutOfBudget;
        }
        ComPtr<IAccessible> acc;
        if (SUCCEEDED(::AccessibleObjectFromWindow(w.job.hwnd, static_cast<DWORD>(OBJID_CLIENT),
                                                   __uuidof(IAccessible),
                                                   reinterpret_cast<void**>(acc.put()))) &&
            acc) {
            CollectSnapshotViaMsaa(acc.p, w.job.rect, w.job.rect, w.insidePt, deadline,
                                   kMaxPrefetchSnapshotEntries, cancel, w.snap.entries);
            if (cancelled()) {
                // Keep what was already fetched (nearest first): mark the
                // containers unexpanded instead of throwing the walk away.
                for (size_t i = 1; i < w.snap.entries.size(); ++i) {
                    if (IsRegionElementKind(w.snap.entries[i].kind)) {
                        w.snap.entries[i].frontier = true;
                    }
                }
                w.msaaAttempts = kMaxPrefetchMsaaAttempts;
                return WalkState::Cut;
            }
            // A deadline- or cap-truncated MSAA walk does not say which containers
            // were expanded: treat every container as unexpanded.
            if (std::chrono::steady_clock::now() >= deadline ||
                w.snap.entries.size() >= kMaxPrefetchSnapshotEntries) {
                for (size_t i = 1; i < w.snap.entries.size(); ++i) {
                    if (IsRegionElementKind(w.snap.entries[i].kind)) {
                        w.snap.entries[i].frontier = true;
                    }
                }
            }
        }
        w.msaaAttempts = kMaxPrefetchMsaaAttempts;
    }
    return WalkState::Finished;
}

void PrefetchMain(std::shared_ptr<OutFrames> frames, std::vector<PrefetchJob> jobs, POINT cursorPt,
                  std::shared_ptr<PrefetchControl> ctrl) {
    UiaSession session;
    InitUiaSession(session, TimeoutFailedReporter(frames));
    const std::vector<ElementRect> noChain;
    // Remaining windows in batch order. The walk of the front window keeps its state
    // across real-request pauses (see PrefetchWalk); a window ends when its walk
    // finishes or its cumulative active budget is spent, never because the cursor
    // keeps moving.
    std::deque<PrefetchWalk> queue;
    for (const PrefetchJob& job : jobs) {
        queue.emplace_back();
        queue.back().job = job;
        queue.back().insidePt = cursorPt;
    }
    bool writeFailed = false;
    while (!queue.empty() && !writeFailed) {
        if (!ctrl->WaitResumed()) {
            break;  // aborted (new batch / shutdown): terminator still goes out below
        }
        PrefetchWalk& w = queue.front();
        const auto begin = std::chrono::steady_clock::now();
        const auto remaining = kPrefetchWindowBudget - w.spent;
        const WalkState state = AdvancePrefetchWalk(
            session, w, begin + (remaining > std::chrono::milliseconds(0) ? remaining : std::chrono::milliseconds(0)),
            &ctrl->stopCollect);
        w.spent += std::chrono::duration_cast<std::chrono::milliseconds>(std::chrono::steady_clock::now() - begin);
        if (ctrl->Aborted()) {
            break;  // superseded/shutting down: drop the walk
        }
        if (state == WalkState::Cut) {
            // Cut short by a real request: keep the walk, share what it has so far (a
            // cumulative partial frame) and resume after the idle gap. stopCollect is
            // still set here because only WaitResumed clears a pause.
            ctrl->NoteCut();
            if (w.snap.entries.size() >= 2 && w.snap.entries.size() >= w.sentEntries + kPrefetchPartialMinNewEntries) {
                if (!frames->Write(kWireReplyPrefetchPartial, w.job.hwnd, noChain, w.snap, -1)) {
                    writeFailed = true;
                    break;
                }
                w.sentEntries = w.snap.entries.size();
            }
            continue;
        }
        // Finished, or the active budget is spent (unexpanded containers stay frontier).
        if (!frames->Write(kWireReplyPrefetch, w.job.hwnd, noChain, w.snap, -1)) {
            writeFailed = true;  // tray gone: the request loop sees EOF and exits too
            break;
        }
        ctrl->ResetIdle();  // a completed window resets the resume-gap ladder
        queue.pop_front();
    }
    // Exactly one terminator, when the batch really ends for whatever reason.
    frames->Write(kWireReplyPrefetchEnd, nullptr, noChain, ElementSnapshot{}, -1);
    // The pending UIA elements belong to this session: release them before it.
    queue.clear();
    ReleaseUiaSession(session);
}

void HelperLoop(HANDLE in, HANDLE out) {
    const auto helperStart = std::chrono::steady_clock::now();
    // Test-only: PELLIC_ELEMENT_PROBE_START_DELAY_MS sleeps before any session
    // work, simulating a helper process that only becomes ready hundreds of
    // ms after capture start (cold, loaded notebook). The tray-side spawned
    // tick is recorded at CreateProcess, so ready lags by this delay.
    {
        wchar_t buf[16]{};
        const DWORD n = ::GetEnvironmentVariableW(L"PELLIC_ELEMENT_PROBE_START_DELAY_MS", buf, 16);
        long delayMs = 0;
        if (n > 0 && n < 16) {
            delayMs = std::wcstol(buf, nullptr, 10);
        }
        if (delayMs > 0) {
            ::Sleep(static_cast<DWORD>(delayMs > 10000 ? 10000 : delayMs));
        }
    }
    auto frames = std::make_shared<OutFrames>();
    frames->out = out;
    frames->WriteProgress(kStageProcessCreated, 0, nullptr);
    auto regState = std::make_shared<RegistrationState>();
    regState->wake = ::CreateEventW(nullptr, TRUE, FALSE, nullptr);
    // The request session is created first: session creation is serialized
    // (concurrent first CUIAutomation8 creations intermittently fail), so
    // spawning the registration thread first made helper-ready wait for two
    // creations. The registration thread starts right after, still off the
    // path to the first answer, and its own creation queues behind this one.
    UiaSession session;
    InitUiaSession(session, TimeoutFailedReporter(frames));
    frames->WriteProgress(
        kStageUiaCreated,
        static_cast<uint32_t>(
            std::chrono::duration_cast<std::chrono::milliseconds>(std::chrono::steady_clock::now() - helperStart)
                .count()),
        nullptr);
    // Focus registration on its own thread, so healthy Chromium behaviour
    // (the web accessibility tree building promptly) is unchanged, but never
    // on the path to the first answer.
    try {
        std::thread(RegistrationMain, frames, regState).detach();
    } catch (...) {
        regState->finished.store(true);
    }
    std::shared_ptr<PrefetchControl> prefetchCtrl;
    std::thread prefetchThread;
    bool firstRealQueryServed = false;
    std::shared_ptr<PointLookupState> pointState;
    AnchorCacheKey lastSent;
    for (;;) {
        WireRequest req;
        if (!ReadExact(in, &req, sizeof(req)) || req.magic != kWireMagic) {
            break;  // parent closed the pipe (or is gone)
        }
        if ((req.reserved & kWireRequestPrefetchBatch) != 0) {
            uint32_t count = 0;
            if (!ReadExact(in, &count, sizeof(count)) || count > kMaxPrefetchedWindows) {
                break;
            }
            std::vector<WirePrefetchWindow> wire(count);
            if (count > 0 && !ReadExact(in, wire.data(), static_cast<DWORD>(count * sizeof(WirePrefetchWindow)))) {
                break;
            }
            // A new batch supersedes any still-running one: abort and join it (the
            // join is bounded: Abort wakes its idle wait at once and collectors
            // stop at their next child check, one in-flight provider call aside)
            // before spawning the new batch with a fresh control.
            if (prefetchCtrl) {
                prefetchCtrl->Abort();
            }
            if (prefetchThread.joinable()) {
                prefetchThread.join();
            }
            prefetchCtrl = std::make_shared<PrefetchControl>();
            std::vector<PrefetchJob> jobs;
            jobs.reserve(wire.size());
            for (const WirePrefetchWindow& w : wire) {
                jobs.push_back(PrefetchJob{reinterpret_cast<HWND>(static_cast<uintptr_t>(w.hwnd)), w.rc});
            }
            try {
                prefetchThread = std::thread(PrefetchMain, frames, std::move(jobs),
                                             POINT{req.x, req.y}, prefetchCtrl);
            } catch (...) {
                break;
            }
            continue;  // frames arrive asynchronously; the loop keeps serving real requests
        }
        // A real request pauses any running prefetch batch immediately (real
        // requests are always served first): the walk in progress stops at its
        // next container and keeps its state, and the batch resumes
        // after the idle gap once this reply is written and no further real
        // request is pending. Only a new batch or shutdown aborts it for good.
        std::shared_ptr<PrefetchControl> pauseCtrl = prefetchCtrl;
        if (pauseCtrl) {
            pauseCtrl->BeginReal();
        }
        // Real answer first, snapshot afterwards. A queued real request
        // interrupts the snapshot walk between cross-process calls (peeked
        // without consuming; a prefetch batch does not interrupt).
        const auto realRequestPending = [&in]() {
            WireRequest peeked{};
            DWORD avail = 0;
            if (!::PeekNamedPipe(in, &peeked, sizeof(peeked), nullptr, &avail, nullptr) ||
                avail < sizeof(WireRequest) || peeked.magic != kWireMagic) {
                return false;
            }
            return (peeked.reserved & kWireRequestPrefetchBatch) == 0;
        };
        const std::function<bool()> abortSnapshot = [&realRequestPending]() {
            return realRequestPending();
        };
        ChainBuildResult chainResult;
        const HWND reqHwnd = reinterpret_cast<HWND>(static_cast<uintptr_t>(req.hwnd));
        const POINT reqPt{req.x, req.y};
        const auto requestStart = std::chrono::steady_clock::now();
        if (session.Usable()) {
            ProgressFn progress0 = [&frames, requestStart, reqHwnd](uint32_t stage) {
                frames->WriteProgress(
                    stage,
                    static_cast<uint32_t>(std::chrono::duration_cast<std::chrono::milliseconds>(
                                              std::chrono::steady_clock::now() - requestStart)
                                              .count()),
                    reqHwnd);
            };
            // First query only: start the global point lookup on its own
            // thread now (it waits for registration itself), concurrently with
            // the anchored paths. It is consulted only when the anchored
            // answer is not already complete, and never waited on otherwise.
            const bool usePointLookup = !firstRealQueryServed;
            if (usePointLookup) {
                pointState = std::make_shared<PointLookupState>();
                try {
                    std::thread(PointLookupMain, pointState, reqHwnd, reqPt, regState, progress0, frames)
                        .detach();
                } catch (...) {
                    pointState->done.store(true);
                    pointState->finished.store(true);
                }
            }
            firstRealQueryServed = true;
            // No fixed wait for focus registration: query at once. A shallow
            // Chromium result retries after registration inside BuildChainOnly.
            ProgressFn progress = [&frames, requestStart, reqHwnd](uint32_t stage) {
                frames->WriteProgress(
                    stage,
                    static_cast<uint32_t>(std::chrono::duration_cast<std::chrono::milliseconds>(
                                              std::chrono::steady_clock::now() - requestStart)
                                              .count()),
                    reqHwnd);
            };
            // Preliminary frames for this request: the early answer fires
            // synchronously from inside the descent the moment its prefix
            // proves the default fixed; the watcher thread sends the
            // time-based partial answer from the published descent path if
            // a call is still in flight at kPartialAnswerAfter. Exactly one
            // preliminary frame per request (first one wins), and none once
            // the complete answer is on its way.
            auto publish = std::make_shared<DescentPublish>();
            auto prelimSent = std::make_shared<std::atomic<bool>>(false);
            auto completeSent = std::make_shared<std::atomic<bool>>(false);
            const bool includeSmallElements = (req.reserved & kWireRequestLargeOnly) == 0;
            std::function<void(const std::vector<ElementRect>&, uint32_t, uint32_t, uint32_t,
                               uint32_t, uint32_t)>
                onEarly = [frames, prelimSent, completeSent, reqHwnd, requestStart,
                           helperStart](const std::vector<ElementRect>& prefix, uint32_t rectMs,
                                        uint32_t rectCalls, uint32_t slowestMs,
                                        uint32_t slowestChildren, uint32_t slowestDepth) {
                    if (completeSent->load() || prelimSent->exchange(true)) {
                        return;
                    }
                    const uint32_t prelimMs = static_cast<uint32_t>(
                        std::chrono::duration_cast<std::chrono::milliseconds>(
                            std::chrono::steady_clock::now() - requestStart)
                            .count());
                    const uint32_t helperStartMsInner = static_cast<uint32_t>(
                        std::chrono::duration_cast<std::chrono::milliseconds>(requestStart -
                                                                              helperStart)
                            .count());
                    std::vector<ElementRect> elements = prefix;
                    if (elements.size() > kMaxWireRects) {
                        elements.resize(kMaxWireRects);
                    }
                    frames->Write(kWireReplyEarly, reqHwnd, elements, ElementSnapshot{},
                                  SnapshotAnchorIndex(elements), prelimMs, helperStartMsInner,
                                  kSrcDescent, 0, rectMs, rectCalls, slowestMs, slowestChildren,
                                  slowestDepth, 0, prelimMs);
                };
            // Test-only: PELLIC_ELEMENT_PROBE_NO_PARTIAL_WATCHER=1 disables the
            // watcher so the early-answer test is deterministic on slow harnesses.
            wchar_t noWatcherBuf[4]{};
            const bool watcherDisabled =
                ::GetEnvironmentVariableW(L"PELLIC_ELEMENT_PROBE_NO_PARTIAL_WATCHER", noWatcherBuf, 4) == 1 &&
                noWatcherBuf[0] == L'1';
            // Partial-answer deadline. Pre-reveal requests anchor at the
            // capture start carried in the request (capture + 400 ms, but at
            // least ~120 ms after this helper received the request); anything
            // else -- post-reveal requests, or a missing/implausible tick --
            // keeps the plain receipt-relative 300 ms rule. The watcher keeps
            // polling past the deadline until a usable prefix exists.
            auto partialDeadline = requestStart + kPartialAnswerAfter;
            if ((req.reserved & kWireRequestPreReveal) != 0 && req.captureStartTickMs != 0) {
                const uint64_t receiptTick = ::GetTickCount64();
                const uint64_t capTick = req.captureStartTickMs;
                if (capTick <= receiptTick && receiptTick - capTick <= 10000) {
                    const uint64_t targetTick = capTick + static_cast<uint64_t>(kPartialAnswerCaptureAnchorMs.count());
                    const uint64_t earliestTick =
                        receiptTick + static_cast<uint64_t>(kPartialAnswerMinAfterReceiptMs.count());
                    const uint64_t deadlineTick = targetTick > earliestTick ? targetTick : earliestTick;
                    partialDeadline = requestStart +
                                      std::chrono::milliseconds(static_cast<long long>(deadlineTick - receiptTick));
                }
            }
            try {
                if (!watcherDisabled) {
                std::thread([frames, publish, prelimSent, completeSent, reqHwnd, requestStart,
                             helperStart, partialDeadline]() {
                    while (!publish->done.load() && !completeSent->load()) {
                        if (prelimSent->load()) {
                            return;
                        }
                        if (std::chrono::steady_clock::now() >= partialDeadline) {
                            std::vector<ElementRect> path;
                            RECT win{}, virt{};
                            int minSize = kMinElementSizeDip;
                            bool inclSmall = true;
                            {
                                std::lock_guard<std::mutex> lock(publish->mutex);
                                path = publish->path;
                                win = publish->windowRect;
                                virt = publish->virtualRect;
                                minSize = publish->minSizePx;
                                inclSmall = publish->includeSmallElements;
                            }
                            if (!path.empty() && !completeSent->load()) {
                                const ElementChain chain = BuildElementChainLevels(
                                    win, path, virt, minSize, inclSmall);
                                bool hasLarge = false;
                                for (size_t i = 1; i < chain.size(); ++i) {
                                    hasLarge = hasLarge || chain[i].mayBeDefault;
                                }
                                if (hasLarge && !prelimSent->exchange(true)) {
                                    const uint32_t prelimMs = static_cast<uint32_t>(
                                        std::chrono::duration_cast<std::chrono::milliseconds>(
                                            std::chrono::steady_clock::now() - requestStart)
                                            .count());
                                    const uint32_t helperStartMsInner = static_cast<uint32_t>(
                                        std::chrono::duration_cast<std::chrono::milliseconds>(
                                            requestStart - helperStart)
                                            .count());
                                    if (path.size() > kMaxWireRects) {
                                        path.resize(kMaxWireRects);
                                    }
                                    frames->Write(kWireReplyDescentPartial, reqHwnd, path,
                                                  ElementSnapshot{}, SnapshotAnchorIndex(path),
                                                  prelimMs, helperStartMsInner, kSrcDescent, 0, 0, 0,
                                                  0, 0, 0, 0, prelimMs);
                                    return;
                                }
                            }
                            // No usable prefix yet (the first call is still
                            // in flight): keep polling -- a level landing at
                            // 350 ms still beats the reveal cap, and the
                            // done/complete checks above end the wait when
                            // the complete answer goes out.
                        }
                        ::Sleep(5);
                    }
                }).detach();
                }
            } catch (...) {
                // No watcher: the early answer and the complete answer still work.
            }
            chainResult = BuildChainOnly(session.uia.p, session.cache.p, session.all.p,
                                         session.walker ? session.walker.p : nullptr, reqHwnd, reqPt,
                                         requestStart + kQueryBudget, &progress,
                                         usePointLookup ? pointState.get() : nullptr,
                                         requestStart + std::chrono::milliseconds(180), &regState->done,
                                         &regState->finished, requestStart, session.descentCache.p,
                                         publish, &onEarly, includeSmallElements);
            publish->done.store(true);
            completeSent->store(true);
        }
        const uint32_t chainMs = static_cast<uint32_t>(
            std::chrono::duration_cast<std::chrono::milliseconds>(std::chrono::steady_clock::now() -
                                                                  requestStart)
                .count());
        const uint32_t helperStartMs = static_cast<uint32_t>(
            std::chrono::duration_cast<std::chrono::milliseconds>(requestStart - helperStart).count());
        const uint32_t source = chainResult.hasWinner ? chainResult.winner.source : kSrcNone;
        const uint32_t flags = chainResult.retryUsed ? kWireFlagRetry : 0;
        std::vector<ElementRect> elements =
            chainResult.hasWinner ? chainResult.winner.rects : std::vector<ElementRect>{};
        const int anchorIndex = SnapshotAnchorIndex(elements);
        if (elements.size() > kMaxWireRects) {
            elements.resize(kMaxWireRects);
        }
        if (!frames->Write(kWireReplyReal, reqHwnd, elements, ElementSnapshot{}, anchorIndex, chainMs,
                           helperStartMs, source, flags,
                           chainResult.hasWinner ? chainResult.winner.rectMs : 0,
                           chainResult.hasWinner ? chainResult.winner.rectCalls : 0,
                           chainResult.hasWinner ? chainResult.winner.slowestRectMs : 0,
                           chainResult.hasWinner ? chainResult.winner.slowestRectChildren : 0,
                           chainResult.hasWinner ? chainResult.winner.slowestRectDepth : 0,
                           chainResult.hasWinner ? chainResult.winner.rejectedMs : 0)) {
            break;
        }
        // Reply written: the idle gap for resuming prefetch runs from here.
        if (pauseCtrl) {
            pauseCtrl->EndReal();
        }
        if (!chainResult.root) {
            continue;  // no window element: no snapshot to collect
        }
        // Snapshot skip rule (unchanged): same anchor, tray did not force a
        // fresh snapshot, point inside the collected neighbourhood.
        const bool forceSnapshot = (req.reserved & kWireRequestWantSnapshot) != 0;
        const bool sameAnchor =
            lastSent.valid && AnchorKeysEqual(lastSent, chainResult.anchorKey);
        const RECT collectedHood =
            SnapshotNeighbourhood(lastSent.valid ? lastSent.collectPt : reqPt,
                                  chainResult.anchorKey.anchorRect);
        const bool inCollectedHood =
            sameAnchor && lastSent.hasCollectPt && ::PtInRect(&collectedHood, reqPt) != FALSE;
        if (!forceSnapshot && inCollectedHood) {
            continue;  // tray keeps its previous snapshot; send no frame
        }
        if (abortSnapshot()) {
            // A newer real request is already queued: serve it next instead of
            // collecting a snapshot the cursor has left behind.
            if (chainResult.anchorKey.valid && !AnchorKeysEqual(lastSent, chainResult.anchorKey)) {
                lastSent = chainResult.anchorKey;
            }
            continue;
        }
        {
            frames->WriteProgress(kStageSnapshotWalk,
                                  static_cast<uint32_t>(std::chrono::duration_cast<std::chrono::milliseconds>(
                                                            std::chrono::steady_clock::now() - requestStart)
                                                            .count()),
                                  reqHwnd);
        }
        const auto snapStart = std::chrono::steady_clock::now();
        ElementSnapshot snapshot = CollectSnapshot(chainResult.hasWinner ? &chainResult.winner : nullptr,
                                                   chainResult.root.p, reqHwnd, session.cache.p,
                                                   session.all.p, reqPt, requestStart + kQueryBudget,
                                                   &abortSnapshot);
        const uint32_t snapMs = static_cast<uint32_t>(
            std::chrono::duration_cast<std::chrono::milliseconds>(std::chrono::steady_clock::now() - snapStart)
                .count());
        std::vector<ElementRect> anchorPath = chainResult.anchorKey.anchorPath;
        if (anchorPath.size() > kMaxWireRects) {
            anchorPath.resize(kMaxWireRects);
        }
        const int32_t snapAnchorIndex =
            anchorPath.empty() ? -1 : static_cast<int32_t>(anchorPath.size()) - 1;
        if (!frames->Write(kWireReplySnapshot, reqHwnd, anchorPath, snapshot, snapAnchorIndex, snapMs,
                           helperStartMs, source, flags)) {
            break;
        }
        if (chainResult.anchorKey.valid) {
            lastSent = chainResult.anchorKey;
            lastSent.hasCollectPt = true;
            lastSent.collectPt = reqPt;
        }
    }

    // Shutdown (pipe EOF / write failure): abort promptly; Abort wakes any
    // idle-gap wait and collectors stop at their next check, so the join is
    // bounded the same way as for a superseding batch.
    if (prefetchCtrl) {
        prefetchCtrl->Abort();
    }
    if (prefetchThread.joinable()) {
        prefetchThread.join();
    }
    ReleaseUiaSession(session);
    // Registration thread: signal it to unregister on its own thread and give
    // it a short bounded moment. A registration blocked inside the provider
    // call must never delay exit: once the pipes are done (the prefetch
    // terminator was written by the joined thread above), leave with
    // ExitProcess instead of joining or unregistering on a blocked thread.
    if (regState->wake) {
        ::SetEvent(regState->wake);
    }
    for (int i = 0; i < 25; ++i) {
        if (regState->finished.load() && (!pointState || pointState->finished.load())) {
            break;
        }
        ::Sleep(10);
    }
    if (!regState->finished.load() || (pointState && !pointState->finished.load())) {
        ::ExitProcess(0);
    }
    if (regState->wake) {
        ::CloseHandle(regState->wake);
    }
}

// ---- tray side: helper process session -------------------------------------------------------

struct HelperSession {
    HANDLE process = nullptr;
    HANDLE toChild = nullptr;    // child's stdin (write end)
    HANDLE fromChild = nullptr;  // child's stdout (read end)
    bool firstReplyDone = false;

    bool Alive() const { return process && ::WaitForSingleObject(process, 0) == WAIT_TIMEOUT; }

    void Close() {
        if (toChild) {
            ::CloseHandle(toChild);  // EOF makes the child leave its loop and exit
            toChild = nullptr;
        }
        if (process) {
            if (::WaitForSingleObject(process, static_cast<DWORD>(kChildExitWait.count())) != WAIT_OBJECT_0) {
                ::TerminateProcess(process, 1);  // the helper this session started
            }
            ::CloseHandle(process);
            process = nullptr;
        }
        if (fromChild) {
            ::CloseHandle(fromChild);
            fromChild = nullptr;
        }
    }
};

bool SpawnHelper(HelperSession& s) {
    wchar_t guard[4]{};
    if (::GetEnvironmentVariableW(kChildGuardEnv, guard, 4) > 0) {
        return false;  // never start a helper from a helper (or from a mis-pointed test binary)
    }
    std::wstring exe = g_helperExeOverride;
    if (exe.empty()) {
        wchar_t path[MAX_PATH]{};
        const DWORD n = ::GetModuleFileNameW(nullptr, path, MAX_PATH);
        if (n == 0 || n >= MAX_PATH) {
            return false;
        }
        exe = path;
    }

    SECURITY_ATTRIBUTES sa{sizeof(sa), nullptr, TRUE};
    HANDLE inRead = nullptr, inWrite = nullptr, outRead = nullptr, outWrite = nullptr;
    if (!::CreatePipe(&inRead, &inWrite, &sa, 0)) {
        return false;
    }
    // The reply pipe is a uniquely named pipe whose tray read end (the server) is opened
    // FILE_FLAG_OVERLAPPED: ReadWithTimeout's deadline, stop check and CancelIoEx can only
    // work on an overlapped handle (a synchronous anonymous pipe blocks in ReadFile until
    // the bytes arrive, however long that takes). The helper's write end is a plain
    // synchronous client handle, inheritable like the request pipe's read end.
    static std::atomic<uint32_t> pipeCounter{0};
    for (int attempt = 0; attempt < 8 && outRead == nullptr; ++attempt) {
        const std::wstring name = L"\\\\.\\pipe\\PellicElementProbe-" +
                                  std::to_wstring(::GetCurrentProcessId()) + L"-" +
                                  std::to_wstring(::GetTickCount64()) + L"-" +
                                  std::to_wstring(pipeCounter.fetch_add(1));
        outRead = ::CreateNamedPipeW(name.c_str(),
                                     PIPE_ACCESS_INBOUND | FILE_FLAG_OVERLAPPED |
                                         FILE_FLAG_FIRST_PIPE_INSTANCE,
                                     PIPE_TYPE_BYTE | PIPE_READMODE_BYTE | PIPE_WAIT | PIPE_REJECT_REMOTE_CLIENTS, 1, 65536, 65536, 0,
                                     nullptr);
        if (outRead != nullptr && outRead != INVALID_HANDLE_VALUE) {
            outWrite = ::CreateFileW(name.c_str(), GENERIC_WRITE, 0, &sa, OPEN_EXISTING,
                                     FILE_ATTRIBUTE_NORMAL, nullptr);
            if (outWrite == INVALID_HANDLE_VALUE) {
                outWrite = nullptr;
            }
            break;
        }
        outRead = nullptr;
        if (::GetLastError() != ERROR_ACCESS_DENIED) {
            break;  // not a name collision: retrying cannot help
        }
    }
    if (!outRead || !outWrite) {
        ::CloseHandle(inRead);
        ::CloseHandle(inWrite);
        if (outRead) {
            ::CloseHandle(outRead);
        }
        if (outWrite) {
            ::CloseHandle(outWrite);
        }
        return false;
    }
    ::SetHandleInformation(inWrite, HANDLE_FLAG_INHERIT, 0);
    ::SetHandleInformation(outRead, HANDLE_FLAG_INHERIT, 0);

    // Only the two pipe ends are inherited.
    SIZE_T attrSize = 0;
    ::InitializeProcThreadAttributeList(nullptr, 1, 0, &attrSize);
    std::vector<uint8_t> attrBuf(attrSize);
    auto* attrs = reinterpret_cast<LPPROC_THREAD_ATTRIBUTE_LIST>(attrBuf.data());
    HANDLE inherit[2] = {inRead, outWrite};
    bool ok = ::InitializeProcThreadAttributeList(attrs, 1, 0, &attrSize) != FALSE;
    if (ok) {
        ok = ::UpdateProcThreadAttribute(attrs, 0, PROC_THREAD_ATTRIBUTE_HANDLE_LIST, inherit, sizeof(inherit),
                                         nullptr, nullptr) != FALSE;
    }

    PROCESS_INFORMATION pi{};
    if (ok) {
        STARTUPINFOEXW si{};
        si.StartupInfo.cb = sizeof(si);
        si.StartupInfo.dwFlags = STARTF_USESTDHANDLES;
        si.StartupInfo.hStdInput = inRead;
        si.StartupInfo.hStdOutput = outWrite;
        si.StartupInfo.hStdError = outWrite;
        si.lpAttributeList = attrs;
        std::wstring cmd = L"\"" + exe + L"\" " + kElementProbeSwitch;
        // The child's environment is ours plus the guard that stops a helper from spawning helpers.
        std::wstring env;
        if (LPWCH block = ::GetEnvironmentStringsW()) {
            const wchar_t* q = block;
            while (*q) {
                const size_t len = std::wcslen(q) + 1;
                env.append(q, len);
                q += len;
            }
            ::FreeEnvironmentStringsW(block);
        }
        env += std::wstring(kChildGuardEnv) + L"=1";
        env.push_back(L'\0');
        env.push_back(L'\0');
        ok = ::CreateProcessW(nullptr, cmd.data(), nullptr, nullptr, TRUE,
                              EXTENDED_STARTUPINFO_PRESENT | CREATE_NO_WINDOW |
                                  CREATE_UNICODE_ENVIRONMENT,
                              env.data(), nullptr, &si.StartupInfo, &pi) != FALSE;
    }
    if (attrSize) {
        ::DeleteProcThreadAttributeList(attrs);
    }
    ::CloseHandle(inRead);
    ::CloseHandle(outWrite);
    if (!ok) {
        LogError(L"probe", L"element helper could not start: " + FormatErrorCode(::GetLastError()));
        ::CloseHandle(inWrite);
        ::CloseHandle(outRead);
        return false;
    }
    ::CloseHandle(pi.hThread);
    s.process = pi.hProcess;
    s.toChild = inWrite;
    s.fromChild = outRead;
    return true;
}

}  // namespace

struct ElementProbe::State {
    std::mutex mutex;
    std::condition_variable cv;
    struct PendingRequest {
        HWND hwnd = nullptr;
        POINT pt{};
        bool wantSnapshot = false;
        bool includeSmallElements = true;
        uint64_t captureStartTickMs = 0;
        bool preReveal = false;
    };
    struct PendingPrefetch {
        std::vector<WindowSnapRect> windows;
        POINT pt{};
    };
    std::optional<PendingRequest> pending;
    std::optional<PendingPrefetch> pendingPrefetch;
    // Deliveries queue here (not a single slot): a prefetch frame and the batch
    // terminator can land back-to-back, and a single slot would silently drop the
    // snapshot when the terminator overwrites it before the overlay pumps.
    std::queue<ElementProbeResult> results;
    // Set from RequestPrefetch until the worker takes the batch (or drops it with a
    // dead/absent helper), so duplicate batch requests cannot queue behind a running one.
    std::atomic<bool> prefetchRequested{false};
    std::atomic<bool> stop{false};
    // Helper progress tracking (updated by the worker as progress frames are
    // demultiplexed; read by the timeout/cancel logs and Stop()).
    std::atomic<bool> helperSpawned{false};
    // Live-session / outstanding-request state for the overlay's reveal-cap
    // decision (see HasLiveOutstandingRequest). Written only by the worker
    // and by Request()/Stop() on the tray thread, read lock-free.
    std::atomic<bool> helperAlive{false};
    std::atomic<bool> requestOutstanding{false};
    // Prewarm() asks the worker to spawn the helper before any request.
    std::atomic<bool> wantHelper{false};
    std::atomic<uint64_t> helperSpawnedTickMs{0};
    std::atomic<uint64_t> helperReadyTickMs{0};
    std::atomic<bool> regDone{false};
    std::atomic<bool> progressSeen{false};
    std::atomic<int> lastStage{-1};
    std::atomic<long long> lastProgressElapsedMs{-1};
    // One WARN per capture session when a helper session could not apply the
    // UIA connection/transaction timeouts (see kStageUiaTimeoutFailed).
    std::atomic<bool> uiaTimeoutWarned{false};
    bool done = false;
    HWND notify = nullptr;
    UINT resultMsg = 0;
};

namespace {

// One decoded reply frame from the helper's tagged frame stream.
struct HelperFrame {
    uint32_t tag = kWireReplyReal;
    HWND hwnd = nullptr;
    std::vector<ElementRect> elements;
    ElementSnapshot snapshot;
    int32_t anchorIndex = -1;
    // Progress frames only: stage id + helper-reported elapsed ms.
    bool isProgress = false;
    uint32_t stage = 0;
    uint32_t progressElapsedMs = 0;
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

// Buffered reader for the overlapped reply pipe. Frames arrive as a stream (a real
// answer, prefetch snapshots and the batch terminator interleaved by tag), possibly
// split across reads, so bytes accumulate here and whole frames are cut out as they
// complete. FillSlice is one overlapped read waited on for a short slice: an
// overlapped read wakes the instant bytes land (no 15.6 ms timer-tick quantization,
// measured ~7-14 ms per answer with polling), while the short slice lets the caller
// poll its deadline/stop/pending flags between reads. The handle must be opened
// FILE_FLAG_OVERLAPPED (SpawnHelper): on a synchronous handle ReadFile ignores the
// OVERLAPPED and blocks past every deadline, so a hung helper would wedge the worker.
class FrameReader {
public:
    void Reset(HANDLE h) {
        handle_ = h;
        buffer_.clear();
    }

    // Appends whatever arrives within `sliceMs`; false on slice expiry, stop, or EOF.
    bool FillSlice(ElementProbe::State& st, int sliceMs) {
        if (!handle_ || st.stop.load()) {
            return false;
        }
        HANDLE ev = ::CreateEventW(nullptr, TRUE, FALSE, nullptr);
        if (!ev) {
            return false;
        }
        uint8_t tmp[16384];
        OVERLAPPED ov{};
        ov.hEvent = ev;
        DWORD got = 0;
        const BOOL rd = ::ReadFile(handle_, tmp, sizeof(tmp), &got, &ov);
        bool appended = false;
        if (rd) {
            appended = got > 0;
            if (got > 0) {
                buffer_.insert(buffer_.end(), tmp, tmp + got);
            }
        } else if (::GetLastError() == ERROR_IO_PENDING) {
            if (::WaitForSingleObject(ev, static_cast<DWORD>(sliceMs)) == WAIT_OBJECT_0 &&
                ::GetOverlappedResult(handle_, &ov, &got, TRUE) && got > 0) {
                buffer_.insert(buffer_.end(), tmp, tmp + got);
                appended = true;
            } else {
                // Slice expired: cancel, then harvest the read if it completed
                // concurrently. Discarding a completed read's bytes would
                // desynchronize the frame stream (the next header would be
                // misaligned and rejected as malformed, losing the frame).
                // The wait for the cancelled operation must not be bounded: tmp, ov
                // and ev are locals the pending read still writes into, so this
                // function may not return (or close ev) until the kernel has
                // completed it. A slow cancel only delays this worker; Stop() closes
                // the pipe, which also completes the read.
                ::CancelIoEx(handle_, &ov);
                if (::GetOverlappedResult(handle_, &ov, &got, TRUE) && got > 0) {
                    buffer_.insert(buffer_.end(), tmp, tmp + got);
                    appended = true;
                }
            }
        }
        ::CloseHandle(ev);
        return appended;
    }

    // The next complete frame, or nullopt when the buffer holds only a prefix of one.
    // *malformed is set when a header violates the wire caps for its tag (the stream
    // is desynchronized; the caller closes the helper).
    std::optional<HelperFrame> TryExtract(bool& malformed) {
        malformed = false;
        if (buffer_.size() < sizeof(WireReplyHeader)) {
            return std::nullopt;
        }
        WireReplyHeader header;
        std::memcpy(&header, buffer_.data(), sizeof(header));
        if (header.reserved == kWireReplyProgress) {
            // Header only: chainCount is the stage id, snapshotCount the elapsed ms.
            if (header.chainCount > kStageMax) {
                LogWarning(L"probe", L"malformed helper progress frame: stage=" +
                                         std::to_wstring(header.chainCount));
                malformed = true;
                return std::nullopt;
            }
            HelperFrame progress;
            progress.tag = header.reserved;
            progress.isProgress = true;
            progress.stage = header.chainCount;
            progress.progressElapsedMs = header.snapshotCount;
            progress.hwnd = reinterpret_cast<HWND>(static_cast<uintptr_t>(header.hwnd));
            buffer_.erase(buffer_.begin(), buffer_.begin() + static_cast<std::ptrdiff_t>(sizeof(WireReplyHeader)));
            return progress;
        }
        const size_t snapCap =
            IsPrefetchSnapshotTag(header.reserved) ? kMaxPrefetchSnapshotEntries : kMaxSnapshotEntries;
        if ((header.reserved > kWireReplyPrefetchPartial && header.reserved != kWireReplySnapshot &&
             header.reserved != kWireReplyEarly && header.reserved != kWireReplyDescentPartial) ||
            header.chainCount > kMaxWireRects ||
            header.snapshotCount > snapCap ||
            (header.reserved == kWireReplyPrefetchEnd && (header.chainCount > 0 || header.snapshotCount > 0))) {
            LogWarning(L"probe", L"malformed helper frame: tag=" + std::to_wstring(header.reserved) +
                                     L" chain=" + std::to_wstring(header.chainCount) +
                                     L" snap=" + std::to_wstring(header.snapshotCount) +
                                     L" anchor=" + std::to_wstring(header.anchorIndex));
            malformed = true;
            return std::nullopt;
        }
        const size_t frameSize = sizeof(WireReplyHeader) +
                                 header.chainCount * sizeof(WireElement) +
                                 header.snapshotCount * sizeof(WireSnapshotElement);
        if (buffer_.size() < frameSize) {
            return std::nullopt;
        }
        const auto* wire = reinterpret_cast<const WireElement*>(buffer_.data() + sizeof(WireReplyHeader));
        const auto* snapWire =
            reinterpret_cast<const WireSnapshotElement*>(buffer_.data() + sizeof(WireReplyHeader) +
                                                         header.chainCount * sizeof(WireElement));
        HelperFrame frame;
        frame.tag = header.reserved;
        frame.hwnd = reinterpret_cast<HWND>(static_cast<uintptr_t>(header.hwnd));
        frame.anchorIndex = header.anchorIndex;
        frame.chainMs = header.chainMs;
        frame.helperStartMs = header.helperStartMs;
        frame.source = header.source;
        frame.flags = header.flags;
        frame.rectMs = header.rectMs;
        frame.rectCalls = header.rectCalls;
        frame.sentTickMs = header.sentTickMs;
        frame.slowestRectMs = header.slowestRectMs;
        frame.slowestRectChildren = header.slowestRectChildren;
        frame.slowestRectDepth = header.slowestRectDepth;
        frame.rejectedMs = header.rejectedMs;
        frame.preliminaryMs = header.preliminaryMs;
        frame.elements.reserve(header.chainCount);
        for (uint32_t i = 0; i < header.chainCount; ++i) {
            frame.elements.push_back(ElementRect{wire[i].rc, KindFromWire(wire[i].kind)});
        }
        // Rebuild the snapshot (anchor path is the chain prefix up to the anchor);
        // drop it whole when the wire shape is not a preorder tree under a
        // parentless anchor.
        if (header.snapshotCount > 0 && header.anchorIndex >= -1 &&
            (header.anchorIndex < 0 || header.anchorIndex < static_cast<int>(frame.elements.size()))) {
            bool shapeOk = snapWire[0].parent == -1;
            for (uint32_t i = 1; shapeOk && i < header.snapshotCount; ++i) {
                shapeOk = snapWire[i].parent >= 0 && snapWire[i].parent < static_cast<int>(i);
            }
            if (shapeOk) {
                ElementSnapshot& snap = frame.snapshot;
                if (header.anchorIndex >= 0) {
                    snap.anchorPath.assign(frame.elements.begin(),
                                           frame.elements.begin() + header.anchorIndex + 1);
                }
                snap.entries.reserve(header.snapshotCount);
                for (uint32_t i = 0; i < header.snapshotCount; ++i) {
                    snap.entries.push_back(SnapshotEntry{snapWire[i].rc,
                                                         KindFromWire(snapWire[i].kind & ~kWireKindFrontier),
                                                         static_cast<int>(snapWire[i].parent),
                                                         (snapWire[i].kind & kWireKindFrontier) != 0});
                }
            }
        }
        buffer_.erase(buffer_.begin(), buffer_.begin() + static_cast<std::ptrdiff_t>(frameSize));
        return frame;
    }

private:
    HANDLE handle_ = nullptr;
    std::vector<uint8_t> buffer_;
};

enum class FrameReadStatus { Frame, Timeout, Failed };

// Waits until `deadline` for the next complete frame (any tag; demultiplexing is the
// caller's job). Failed covers stop, EOF, a malformed header and a dead pipe.
FrameReadStatus ReadNextFrame(FrameReader& reader, ElementProbe::State& st,
                              std::chrono::steady_clock::time_point deadline, HelperFrame& out) {
    while (!st.stop.load()) {
        bool malformed = false;
        if (auto frame = reader.TryExtract(malformed)) {
            out = std::move(*frame);
            return FrameReadStatus::Frame;
        }
        if (malformed) {
            return FrameReadStatus::Failed;
        }
        if (std::chrono::steady_clock::now() >= deadline) {
            return FrameReadStatus::Timeout;
        }
        reader.FillSlice(st, 10);
    }
    return FrameReadStatus::Failed;
}


// Tray-side snapshot for the Win32 fallback path (helper dead or UIA empty): the anchor
// child's descendant windows near the point, so classic dialogs stay instant even then.
// Descent windows are all Pane kind, mirroring QueryWin32ChildChain.
struct Win32SnapshotCtx {
    HWND anchor = nullptr;
    RECT hood{};
    ElementSnapshot* snap = nullptr;
    size_t capEntries = kMaxSnapshotEntries;
    std::vector<std::pair<HWND, int>> byHwnd;
};

BOOL CALLBACK Win32SnapshotEnumCb(HWND h, LPARAM lp) {
    auto* ctx = reinterpret_cast<Win32SnapshotCtx*>(lp);
    if (ctx->snap->entries.size() >= ctx->capEntries) {
        return FALSE;
    }
    if (!::IsWindowVisible(h)) {
        return TRUE;
    }
    RECT rc{};
    if (!::GetWindowRect(h, &rc) || RectArea(rc) <= 0 || !RectsIntersect(rc, ctx->hood)) {
        return TRUE;
    }
    // Nearest kept ancestor (the direct parent may have been filtered out).
    int parentIdx = 0;
    for (HWND p = ::GetParent(h); p && p != ctx->anchor; p = ::GetParent(p)) {
        bool found = false;
        for (const auto& [hw, idx] : ctx->byHwnd) {
            if (hw == p) {
                parentIdx = idx;
                found = true;
                break;
            }
        }
        if (found) {
            break;
        }
    }
    const int idx = static_cast<int>(ctx->snap->entries.size());
    ctx->snap->entries.push_back(SnapshotEntry{rc, ElementKind::Pane, parentIdx});
    ctx->byHwnd.push_back({h, idx});
    return TRUE;
}

ElementSnapshot BuildWin32Snapshot(HWND target, POINT pt, const std::vector<ElementRect>& chainRects) {
    ElementSnapshot snap;
    if (!target || !::IsWindow(target)) {
        return snap;
    }
    std::vector<HWND> pathHwnds;
    std::vector<RECT> pathRects;
    HWND parent = target;
    for (int depth = 0; depth < kMaxDepth; ++depth) {
        POINT client = pt;
        if (!::ScreenToClient(parent, &client)) {
            break;
        }
        HWND child = ::ChildWindowFromPointEx(parent, client, CWP_SKIPINVISIBLE | CWP_SKIPTRANSPARENT);
        if (!child || child == parent) {
            break;
        }
        RECT rc{};
        if (!::GetWindowRect(child, &rc)) {
            break;
        }
        pathHwnds.push_back(child);
        pathRects.push_back(rc);
        parent = child;
    }
    const int anchorIdx = SnapshotAnchorIndex(chainRects);
    const bool hasAnchor = anchorIdx >= 0 && anchorIdx < static_cast<int>(pathHwnds.size());
    const HWND anchorHwnd = hasAnchor ? pathHwnds[static_cast<size_t>(anchorIdx)] : target;
    RECT anchorRect{};
    if (hasAnchor) {
        anchorRect = pathRects[static_cast<size_t>(anchorIdx)];
    } else if (!::GetWindowRect(anchorHwnd, &anchorRect)) {
        return snap;
    }
    if (hasAnchor) {
        const int keep = (std::min)(anchorIdx + 1, static_cast<int>(chainRects.size()));
        snap.anchorPath.assign(chainRects.begin(), chainRects.begin() + keep);
    }
    snap.entries.push_back(
        SnapshotEntry{anchorRect, hasAnchor ? ElementKind::Pane : ElementKind::Window, -1});
    Win32SnapshotCtx ctx;
    ctx.anchor = anchorHwnd;
    ctx.hood = SnapshotNeighbourhood(pt, anchorRect);
    ctx.snap = &snap;
    ctx.byHwnd.push_back({anchorHwnd, 0});
    ::EnumChildWindows(anchorHwnd, Win32SnapshotEnumCb, reinterpret_cast<LPARAM>(&ctx));
    return snap;
}

// Whole-window Win32 snapshot for the prefetch path: the window itself as anchor and
// every visible descendant window inside it (EnumChildWindows is preorder, so parents
// precede children), capped at the prefetch entry cap. Used when the helper's snapshot
// for a window stayed anchor-only (classic Win32 windows UIA/MSAA enumerate poorly).
ElementSnapshot BuildWin32WindowSnapshot(HWND target, const RECT& windowRect) {
    ElementSnapshot snap;
    if (!target || !::IsWindow(target) || RectArea(windowRect) <= 0) {
        return snap;
    }
    snap.entries.push_back(SnapshotEntry{windowRect, ElementKind::Window, -1});
    Win32SnapshotCtx ctx;
    ctx.anchor = target;
    ctx.hood = windowRect;
    ctx.snap = &snap;
    ctx.capEntries = kMaxPrefetchSnapshotEntries;
    ctx.byHwnd.push_back({target, 0});
    ::EnumChildWindows(target, Win32SnapshotEnumCb, reinterpret_cast<LPARAM>(&ctx));
    return snap;
}

void WorkerMain(std::shared_ptr<ElementProbe::State> st) {
    HelperSession session;
    FrameReader reader;
    bool helperTried = false;
    // A batch was sent whose terminator frame has not been read yet. Late frames
    // (after a watchdog abandonment or a preemption) are still drained while idle
    // below and demultiplexed during real reads; the overlay caches them as usual.
    bool framesOutstanding = false;
    HWND lastHwnd = nullptr;
    // First-answer / first-snapshot diagnostics, once per probe session (one
    // capture): logged when the first real answer and its snapshot frame land.
    bool firstAnswerLogged = false;
    bool snapshotLogged = false;
    // A real answer was delivered; its snapshot frame may follow. The idle
    // drain keeps reading until it lands (cleared on arrival, on helper close,
    // or superseded by the next answer) -- a slow snapshot walk on a loaded
    // machine can outlast any fixed drain deadline, and the frame must not
    // wait for a later request to be demultiplexed. When the helper skips
    // re-collection for an unchanged anchor it sends no frame; the drain then
    // simply stays armed for the rest of the capture (30 ms slices, like the
    // outstanding-prefetch drain).
    bool snapshotPending = false;

    const auto ensureHelper = [&]() {
        if (!helperTried) {
            helperTried = true;
            if (!SpawnHelper(session)) {
                session = HelperSession{};
                st->helperAlive.store(false);
            } else {
                st->helperAlive.store(true);
                reader.Reset(session.fromChild);
                st->helperSpawnedTickMs.store(::GetTickCount64());
                st->helperSpawned.store(true);
                st->regDone.store(false);
                st->progressSeen.store(false);
                st->lastStage.store(static_cast<int>(kStageProcessCreated));
                st->lastProgressElapsedMs.store(-1);
                st->uiaTimeoutWarned.store(false);
            }
        }
    };
    // Records one progress frame for the timeout/cancel logs. A registration
    // that took over kRegistrationSlowMs is logged once (INFO) here.
    const auto noteProgress = [&](const HelperFrame& frame) {
        if (frame.stage == kStageUiaTimeoutFailed) {
            // The elapsed field carries the failing HRESULT, not a duration;
            // warn once per capture and keep the query stage untouched.
            st->progressSeen.store(true);
            if (!st->uiaTimeoutWarned.exchange(true)) {
                LogWarning(L"probe",
                           L"UI Automation connection/transaction timeouts could not be applied (" +
                               FormatErrorCode(frame.progressElapsedMs) +
                               L"); element queries may block on a hung app");
            }
            return;
        }
        st->progressSeen.store(true);
        if (frame.stage == kStageUiaCreated) {
            uint64_t expected = 0;
            if (st->helperReadyTickMs.compare_exchange_strong(expected, ::GetTickCount64())) {
                // first ready report wins
            }
        }
        st->lastStage.store(static_cast<int>(frame.stage));
        st->lastProgressElapsedMs.store(static_cast<long long>(frame.progressElapsedMs));
        if (frame.stage == kStageRegistrationDone) {
            const bool wasDone = st->regDone.exchange(true);
            if (!wasDone && frame.progressElapsedMs > kRegistrationSlowMs) {
                LogInfo(L"probe", L"focus registration took " +
                                      std::to_wstring(frame.progressElapsedMs) + L" ms");
            }
        }
    };
    const auto stageSummary = [&](long long requestElapsedMs) {
        const int stage = st->lastStage.load();
        const wchar_t* reg = st->regDone.load() ? L"done" : (st->progressSeen.load() ? L"pending" : L"unknown");
        return std::wstring(L"stage=") + StageName(static_cast<uint32_t>(stage < 0 ? kStageMax + 1 : stage)) +
               L", registration=" + reg + L", request=" + std::to_wstring(requestElapsedMs) +
               L" ms, helper progress=" + std::to_wstring(st->lastProgressElapsedMs.load()) + L" ms";
    };
    const auto closeHelper = [&]() {
        st->helperAlive.store(false);
        session.Close();
        reader.Reset(nullptr);
        framesOutstanding = false;
        snapshotPending = false;
    };
    const auto deliver = [&](ElementProbeResult res) {
        HWND notify = nullptr;
        UINT msg = 0;
        {
            std::lock_guard<std::mutex> lock(st->mutex);
            if (st->stop.load()) {
                return;
            }
            st->results.push(std::move(res));
            notify = st->notify;
            msg = st->resultMsg;
        }
        if (notify) {
            ::PostMessageW(notify, msg, 0, 0);
        }
    };
    // One prefetched window frame -> overlay result. An anchor-only helper snapshot
    // (classic Win32 windows enumerate nothing via UIA/MSAA) is Win32-filled locally
    // so the cache still covers the window; the overlay drops anything under 2 entries.
    const auto deliverPrefetchFrame = [&](const HelperFrame& frame) {
        ElementProbeResult res;
        res.isPrefetch = true;
        res.isPartial = frame.tag == kWireReplyPrefetchPartial;
        res.hwnd = frame.hwnd;
        res.snapshot = frame.snapshot;
        res.windowRect = !res.snapshot.entries.empty() ? res.snapshot.entries[0].rect : RECT{};
        if (!res.isPartial && res.snapshot.entries.size() < 2 && res.hwnd && RectArea(res.windowRect) > 0) {
            ElementSnapshot winSnap = BuildWin32WindowSnapshot(res.hwnd, res.windowRect);
            if (winSnap.entries.size() >= 2) {
                res.snapshot = std::move(winSnap);
            }
        }
        deliver(std::move(res));
    };
    const auto deliverEndFrame = [&]() {
        framesOutstanding = false;
        ElementProbeResult res;
        res.isPrefetchEnd = true;
        deliver(std::move(res));
    };
    // Late snapshot frame for a delivered real answer. An anchor-only snapshot
    // is Win32-filled locally when it provably describes the same subtree (the
    // old answer-time fill, now on the snapshot frame so the answer itself
    // never waits for it). The overlay only stores it; it never moves the
    // shown highlight.
    const auto deliverSnapshotFrame = [&](const HelperFrame& frame, POINT knownPt) {
        snapshotPending = false;
        ElementProbeResult res;
        res.isSnapshotFrame = true;
        res.hwnd = frame.hwnd;
        res.point = knownPt;
        res.snapshot = frame.snapshot;
        res.source = frame.source;
        res.chainMs = frame.chainMs;
        res.helperStartMs = frame.helperStartMs;
        res.retryUsed = (frame.flags & kWireFlagRetry) != 0;
        if (res.snapshot.entries.size() < 2 && res.hwnd && !res.snapshot.anchorPath.empty()) {
            POINT pt = knownPt;
            if (pt.x == 0 && pt.y == 0 && !res.snapshot.entries.empty()) {
                const RECT& a = res.snapshot.entries[0].rect;
                pt = POINT{(a.left + a.right) / 2, (a.top + a.bottom) / 2};
            }
            ElementSnapshot winSnap = BuildWin32Snapshot(res.hwnd, pt, frame.elements);
            bool anchorMatches = !winSnap.anchorPath.empty() &&
                                 ::EqualRect(&winSnap.anchorPath.back().rect,
                                             &res.snapshot.anchorPath.back().rect) != FALSE;
            if (winSnap.entries.size() >= 2 && anchorMatches) {
                res.snapshot = std::move(winSnap);
            }
        }
        if (!snapshotLogged) {
            snapshotLogged = true;
            LogInfo(L"probe", L"element snapshot: " + std::to_wstring(frame.chainMs) +
                                  L" ms, entries=" +
                                  std::to_wstring(res.snapshot.entries.size()));
        }
        deliver(std::move(res));
    };
    // Early/partial descent frame for a request still in flight: delivered
    // as a preliminary result (the complete answer follows as a normal real
    // frame). The point is the request's point when known (the performReal
    // path); demultiplexed late frames fall back to the leaf centre.
    const auto deliverPreliminaryFrame = [&](const HelperFrame& frame, POINT knownPt) {
        ElementProbeResult res;
        res.hwnd = frame.hwnd;
        res.point = knownPt;
        if ((res.point.x == 0 && res.point.y == 0) && !frame.elements.empty()) {
            const RECT& leaf = frame.elements.back().rect;
            res.point = POINT{(leaf.left + leaf.right) / 2, (leaf.top + leaf.bottom) / 2};
        }
        res.isEarlyAnswer = frame.tag == kWireReplyEarly;
        res.isPartialAnswer = frame.tag == kWireReplyDescentPartial;
        res.elements = frame.elements;
        res.source = frame.source;
        res.chainMs = frame.chainMs;
        res.helperStartMs = frame.helperStartMs;
        res.retryUsed = (frame.flags & kWireFlagRetry) != 0;
        res.rectQueryMs = frame.rectMs;
        res.rectQueryCalls = frame.rectCalls;
        res.answerSentTickMs = frame.sentTickMs;
        res.answerReceivedTickMs = ::GetTickCount64();
        res.helperSpawnedTickMs = st->helperSpawnedTickMs.load();
        res.helperReadyTickMs = st->helperReadyTickMs.load();
        res.slowestRectMs = frame.slowestRectMs;
        res.slowestRectChildren = frame.slowestRectChildren;
        res.slowestRectDepth = frame.slowestRectDepth;
        res.rejectedMs = frame.rejectedMs;
        res.preliminaryMs = frame.preliminaryMs;
        deliver(std::move(res));
    };
    const auto isPreliminaryTag = [](uint32_t tag) {
        return tag == kWireReplyEarly || tag == kWireReplyDescentPartial;
    };

    // Takes the pending real request (adjusting the fresh-snapshot rule) or nullopt.
    // Caller must hold st->mutex. A new target window always wants a fresh snapshot
    // (the helper's cache is keyed by window, and the overlay dropped the previous
    // window's snapshot); the overlay additionally asks whenever it holds no usable
    // snapshot for the point.
    const auto takeRealLocked = [&]() -> std::optional<ElementProbe::State::PendingRequest> {
        if (!st->pending) {
            return std::nullopt;
        }
        ElementProbe::State::PendingRequest req = *st->pending;
        req.wantSnapshot = req.wantSnapshot || req.hwnd != lastHwnd;
        lastHwnd = req.hwnd;
        st->pending.reset();
        return req;
    };

    // One real round trip: writes the request, then reads tagged frames until the
    // matching real answer lands (prefetch frames arriving meanwhile are delivered
    // to the overlay cache and the terminator is consumed). On any helper failure
    // the session is closed and the Win32 child chain is the answer, as before.
    const auto performReal = [&](const ElementProbe::State::PendingRequest& req) {
        ensureHelper();
        ElementProbeResult res;
        res.hwnd = req.hwnd;
        res.point = req.pt;
        bool answered = false;
        bool requestSent = false;
        auto requestStart = std::chrono::steady_clock::now();
        if (session.process) {
            WireRequest wire;
            wire.reserved = (req.wantSnapshot ? kWireRequestWantSnapshot : 0) |
                            (req.includeSmallElements ? 0 : kWireRequestLargeOnly) |
                            (req.preReveal ? kWireRequestPreReveal : 0);
            wire.captureStartTickMs = req.captureStartTickMs;
            wire.hwnd = static_cast<uint64_t>(reinterpret_cast<uintptr_t>(req.hwnd));
            wire.x = req.pt.x;
            wire.y = req.pt.y;
            bool sent = WriteExact(session.toChild, &wire, sizeof(wire));
            requestSent = sent;
            requestStart = std::chrono::steady_clock::now();
            if (sent) {
                const auto deadline = requestStart +
                                      (session.firstReplyDone ? kReplyTimeout : kFirstReplyTimeout);
                const auto interimAt = requestStart + kInterimFallbackDelay;
                bool interimDelivered = false;
                // A preliminary (early/partial) frame may already have been
                // delivered for this request; the Win32 interim fallback
                // still follows at the interim point -- the overlay
                // widen-blocks it when it is coarser than the prefix and
                // applies it when it is finer.
                while (!st->stop.load() && std::chrono::steady_clock::now() < deadline) {
                    // Slice the wait at the interim point so the Win32 fallback
                    // can be delivered on time without closing the helper.
                    const auto sliceDeadline = (!interimDelivered && interimAt < deadline) ? interimAt : deadline;
                    HelperFrame frame;
                    const FrameReadStatus status = ReadNextFrame(reader, *st, sliceDeadline, frame);
                    if (status != FrameReadStatus::Frame) {
                        if (status == FrameReadStatus::Timeout && !interimDelivered &&
                            std::chrono::steady_clock::now() >= interimAt && !st->stop.load()) {
                            // No real answer yet ~400 ms after the request:
                            // deliver the Win32 fallback as an interim result
                            // (helper stays open) and keep waiting for the
                            // real answer until the normal deadline.
                            ElementProbeResult interim;
                            interim.hwnd = req.hwnd;
                            interim.point = req.pt;
                            interim.isInterim = true;
                            interim.elements = QueryWin32ChildChain(req.hwnd, req.pt);
                            interim.snapshot = BuildWin32Snapshot(req.hwnd, req.pt, interim.elements);
                            deliver(std::move(interim));
                            interimDelivered = true;
                            continue;
                        }
                        break;
                    }
                    if (frame.isProgress) {
                        noteProgress(frame);
                        continue;
                    }
                    if (IsPrefetchSnapshotTag(frame.tag)) {
                        deliverPrefetchFrame(frame);
                        continue;
                    }
                    if (frame.tag == kWireReplyPrefetchEnd) {
                        deliverEndFrame();
                        continue;
                    }
                    if (isPreliminaryTag(frame.tag)) {
                        // Early/partial prefix for this very request: deliver
                        // it and keep waiting for the complete answer.
                        deliverPreliminaryFrame(frame, req.pt);
                        continue;
                    }
                    if (frame.tag == kWireReplySnapshot) {
                        // The previous answer's late snapshot, interrupted or not.
                        deliverSnapshotFrame(frame, req.pt);
                        continue;
                    }
                    session.firstReplyDone = true;
                    res.elements = std::move(frame.elements);
                    res.source = frame.source;
                    res.chainMs = frame.chainMs;
                    res.helperStartMs = frame.helperStartMs;
                    res.retryUsed = (frame.flags & kWireFlagRetry) != 0;
                    res.rectQueryMs = frame.rectMs;
                    res.rectQueryCalls = frame.rectCalls;
                    res.slowestRectMs = frame.slowestRectMs;
                    res.slowestRectChildren = frame.slowestRectChildren;
                    res.slowestRectDepth = frame.slowestRectDepth;
                    res.rejectedMs = frame.rejectedMs;
                    res.answerSentTickMs = frame.sentTickMs;
                    res.answerReceivedTickMs = ::GetTickCount64();
                    res.helperSpawnedTickMs = st->helperSpawnedTickMs.load();
                    res.helperReadyTickMs = st->helperReadyTickMs.load();
                    if (!firstAnswerLogged) {
                        firstAnswerLogged = true;
                        const long long totalMs = static_cast<long long>(
                            std::chrono::duration_cast<std::chrono::milliseconds>(
                                std::chrono::steady_clock::now() - requestStart)
                                .count());
                        LogInfo(L"probe", L"first element answer: total=" + std::to_wstring(totalMs) +
                                              L" ms, helperStart=" +
                                              std::to_wstring(frame.helperStartMs) +
                                              L" ms, source=" + SourceName(frame.source) +
                                              L", chain=" + std::to_wstring(frame.chainMs) +
                                              L" ms, levels=" +
                                              std::to_wstring(res.elements.size()) +
                                              L", rectCalls=" +
                                              std::to_wstring(frame.rectCalls) +
                                              L", rectMs=" + std::to_wstring(frame.rectMs) +
                                              L", retry=" + std::to_wstring(res.retryUsed ? 1 : 0) +
                                              L", slowest=" + std::to_wstring(frame.slowestRectMs) +
                                              L"ms/" + std::to_wstring(frame.slowestRectChildren) +
                                              L"children@d" +
                                              std::to_wstring(frame.slowestRectDepth) +
                                              L", rejected=" + std::to_wstring(frame.rejectedMs) +
                                              L"ms, snapshot=pending");
                    }
                    answered = true;
                    break;
                }
            }
            if (!answered && !st->stop.load()) {
                const long long elapsedMs = static_cast<long long>(
                    std::chrono::duration_cast<std::chrono::milliseconds>(std::chrono::steady_clock::now() -
                                                                          requestStart)
                        .count());
                LogWarning(L"probe", L"element helper gave no answer in time; using window snapping for this capture (" +
                                         stageSummary(elapsedMs) + L")");
                closeHelper();  // hung, crashed or unreadable: Win32 children only from now on
            }
        }
        if (st->stop.load()) {
            if (!answered && requestSent) {
                const long long elapsedMs = static_cast<long long>(
                    std::chrono::duration_cast<std::chrono::milliseconds>(std::chrono::steady_clock::now() -
                                                                          requestStart)
                        .count());
                LogInfo(L"probe", L"probe wait ended before a real answer (capture cancelled): " +
                                      stageSummary(elapsedMs));
            }
            st->requestOutstanding.store(false);
            return;
        }
        if (answered) {
            // The snapshot follows as its own frame; keep draining for it while idle.
            snapshotPending = true;
        }
        if (res.elements.empty()) {
            res.elements = QueryWin32ChildChain(req.hwnd, req.pt);
            res.snapshot = BuildWin32Snapshot(req.hwnd, req.pt, res.elements);
        }
        deliver(std::move(res));
        // The complete answer (or the Win32 fallback) is delivered: nothing
        // for this request is outstanding any more, unless a newer request
        // was queued while this one was in flight (latest-wins keeps it
        // outstanding). Preliminary and interim deliveries deliberately do
        // not clear this: the complete answer is still to come.
        {
            std::lock_guard<std::mutex> lock(st->mutex);
            if (!st->pending.has_value()) {
                st->requestOutstanding.store(false);
            }
        }
    };

    // One prefetch batch: writes the work list, then streams tagged frames as the
    // helper's prefetch thread finishes each window. A pending real request is
    // served first (the request bytes go out now; the helper pauses its batch
    // thread for this reply and resumes it after an idle gap, so this function
    // returning here does not end the batch: the prefetch/terminator frames that
    // follow are demultiplexed by performReal and by the idle drain below via
    // framesOutstanding, and a long pause during continuous movement simply
    // keeps that drain waiting until the capture ends). A batch that makes no
    // progress for kPrefetchNoProgressTimeout is abandoned without closing the
    // helper: late frames are still demultiplexed by the next real read, and a
    // window that never answers simply keeps the normal probe path.
    const auto performPrefetch = [&](ElementProbe::State::PendingPrefetch batch) {
        ensureHelper();
        if (!session.process || st->stop.load()) {
            return;
        }
        WireRequest wire;
        wire.reserved = kWireRequestPrefetchBatch;
        wire.x = batch.pt.x;
        wire.y = batch.pt.y;
        std::vector<WirePrefetchWindow> jobs;
        jobs.reserve(batch.windows.size());
        for (const WindowSnapRect& w : batch.windows) {
            jobs.push_back(WirePrefetchWindow{static_cast<uint64_t>(reinterpret_cast<uintptr_t>(w.hwnd)), w.rect});
        }
        const uint32_t count = static_cast<uint32_t>(jobs.size());
        if (!WriteExact(session.toChild, &wire, sizeof(wire)) || !WriteExact(session.toChild, &count, sizeof(count)) ||
            (!jobs.empty() && !WriteExact(session.toChild, jobs.data(), static_cast<DWORD>(jobs.size() * sizeof(WirePrefetchWindow))))) {
            LogWarning(L"probe", L"prefetch request could not be sent; element helper closed");
            closeHelper();
            return;
        }
        framesOutstanding = true;
        auto lastProgress = std::chrono::steady_clock::now();
        const auto absoluteDeadline = lastProgress + kPrefetchAbsoluteTimeout;
        while (!st->stop.load()) {
            const auto now = std::chrono::steady_clock::now();
            if (now >= absoluteDeadline || now - lastProgress >= kPrefetchNoProgressTimeout) {
                return;  // abandoned waiting; framesOutstanding keeps the idle drain on it
            }
            {
                std::optional<ElementProbe::State::PendingRequest> req;
                {
                    std::lock_guard<std::mutex> lock(st->mutex);
                    req = takeRealLocked();
                }  // performReal re-locks the mutex in deliver(); never call it under the lock
                if (req) {
                    performReal(*req);  // preemption: the real answer goes first
                    return;
                }
            }
            HelperFrame frame;
            auto sliceDeadline = now + std::chrono::milliseconds(20);
            if (sliceDeadline > absoluteDeadline) {
                sliceDeadline = absoluteDeadline;
            }
            const FrameReadStatus status = ReadNextFrame(reader, *st, sliceDeadline, frame);
            if (status == FrameReadStatus::Failed) {
                if (!st->stop.load()) {  // stop also reads as Failed: the overlay closed, not an error
                    LogWarning(L"probe", L"element helper pipe failed during prefetch; helper closed");
                }
                closeHelper();
                return;
            }
            if (status == FrameReadStatus::Timeout) {
                continue;
            }
            lastProgress = std::chrono::steady_clock::now();
            if (frame.isProgress) {
                noteProgress(frame);
            } else if (IsPrefetchSnapshotTag(frame.tag)) {
                deliverPrefetchFrame(frame);
            } else if (frame.tag == kWireReplyPrefetchEnd) {
                deliverEndFrame();
                return;
            } else if (frame.tag == kWireReplySnapshot) {
                deliverSnapshotFrame(frame, POINT{});
            } else if (isPreliminaryTag(frame.tag)) {
                deliverPreliminaryFrame(frame, POINT{});
            } else {
                // A real answer with no request outstanding cannot happen (real
                // frames only follow real requests); deliver it rather than lose it.
                ElementProbeResult res;
                res.hwnd = frame.hwnd;
                res.elements = std::move(frame.elements);
                res.snapshot = std::move(frame.snapshot);
                deliver(std::move(res));
                return;
            }
        }
    };

    for (;;) {
        std::optional<ElementProbe::State::PendingRequest> realReq;
        std::optional<ElementProbe::State::PendingPrefetch> batch;
        bool drain = false;
        {
            std::unique_lock<std::mutex> lock(st->mutex);
            // With a batch's frames still outstanding (abandoned by the watchdog or
            // preempted) the wait is bounded so late frames drain even while idle;
            // real/prefetch requests still wake it immediately. Without outstanding
            // frames the worker sleeps until signalled (no idle polling).
            const bool snapPending = snapshotPending;
            const auto wakeWanted = [&] {
                return st->stop.load() || st->pending.has_value() || st->pendingPrefetch.has_value() ||
                       (st->wantHelper.load() && !st->helperSpawned.load());
            };
            if (framesOutstanding || snapPending) {
                st->cv.wait_for(lock, std::chrono::milliseconds(30), wakeWanted);
            } else {
                st->cv.wait(lock, wakeWanted);
            }
            if (st->stop.load()) {
                break;
            }
            if (st->wantHelper.load() && !st->helperSpawned.load() && !helperTried && !session.process) {
                // Prewarm: spawn the helper now (process start + COM/UIA init
                // overlap the tray's screen grab and buffer build).
                // Not under the lock: Start/Request on the tray thread take it.
                st->wantHelper.store(false);
                lock.unlock();
                ensureHelper();
                continue;
            }
            if (st->pending.has_value()) {
                realReq = takeRealLocked();
            } else if (st->pendingPrefetch.has_value()) {
                batch = std::move(*st->pendingPrefetch);
                st->pendingPrefetch.reset();
                st->prefetchRequested.store(false);
            } else if (framesOutstanding || snapPending) {
                drain = true;
            }
        }
        if (realReq) {
            performReal(*realReq);
        } else if (batch) {
            performPrefetch(std::move(*batch));
        } else if (drain) {
            HelperFrame frame;
            const FrameReadStatus status =
                ReadNextFrame(reader, *st, std::chrono::steady_clock::now() + std::chrono::milliseconds(30), frame);
            if (status == FrameReadStatus::Failed) {
                if (!st->stop.load()) {
                    LogWarning(L"probe", L"element helper pipe failed; helper closed");
                }
                closeHelper();
            } else if (status == FrameReadStatus::Frame) {
                if (frame.isProgress) {
                    noteProgress(frame);
                } else if (IsPrefetchSnapshotTag(frame.tag)) {
                    deliverPrefetchFrame(frame);
                } else if (frame.tag == kWireReplyPrefetchEnd) {
                    deliverEndFrame();
                } else if (frame.tag == kWireReplySnapshot) {
                    deliverSnapshotFrame(frame, POINT{});
                } else if (isPreliminaryTag(frame.tag)) {
                    deliverPreliminaryFrame(frame, POINT{});
                } else {
                    ElementProbeResult res;
                    res.hwnd = frame.hwnd;
                    res.elements = std::move(frame.elements);
                    res.snapshot = std::move(frame.snapshot);
                    deliver(std::move(res));
                }
            }
        }
    }

    closeHelper();
    {
        std::lock_guard<std::mutex> lock(st->mutex);
        st->done = true;
    }
    st->cv.notify_all();
}

}  // namespace

std::vector<ElementRect> QueryWin32ChildChain(HWND targetWindow, POINT screenPt) {
    std::vector<ElementRect> rects;
    if (!targetWindow || !::IsWindow(targetWindow)) {
        return rects;
    }
    HWND parent = targetWindow;
    for (int depth = 0; depth < kMaxDepth; ++depth) {
        POINT client = screenPt;
        if (!::ScreenToClient(parent, &client)) {
            break;
        }
        HWND child = ::ChildWindowFromPointEx(parent, client, CWP_SKIPINVISIBLE | CWP_SKIPTRANSPARENT);
        if (!child || child == parent) {
            break;
        }
        RECT rc{};
        if (!::GetWindowRect(child, &rc)) {
            break;
        }
        rects.push_back(ElementRect{rc, ElementKind::Pane});
        parent = child;
    }
    return rects;
}

int RunElementProbeHelper() {
    HANDLE in = ::GetStdHandle(STD_INPUT_HANDLE);
    HANDLE out = ::GetStdHandle(STD_OUTPUT_HANDLE);
    if (!in || in == INVALID_HANDLE_VALUE || !out || out == INVALID_HANDLE_VALUE) {
        return 1;
    }
    // A fresh thread gives UI Automation a plain MTA apartment (the main thread is an STA).
    std::thread worker(HelperLoop, in, out);
    worker.join();
    return 0;
}

void SetElementProbeHelperExeForTest(const std::wstring& exePath) {
    g_helperExeOverride = exePath;
}

ElementProbe::ElementProbe() = default;

ElementProbe::~ElementProbe() {
    Stop();
}

bool ElementProbe::Start(HWND notify, UINT resultMsg) {
    if (state_) {
        // A prewarmed session adopts its notify target here; the helper it
        // already spawned (and its registration) keeps running.
        std::lock_guard<std::mutex> lock(state_->mutex);
        if (!state_->stop.load()) {
            state_->notify = notify;
            state_->resultMsg = resultMsg;
            return true;
        }
    }
    Stop();
    auto st = std::make_shared<State>();
    st->notify = notify;
    st->resultMsg = resultMsg;
    try {
        std::thread(WorkerMain, st).detach();
    } catch (...) {
        return false;
    }
    state_ = std::move(st);
    return true;
}

bool ElementProbe::Prewarm() {
    if (state_) {
        return true;
    }
    auto st = std::make_shared<State>();
    st->wantHelper.store(true);
    try {
        std::thread(WorkerMain, st).detach();
    } catch (...) {
        return false;
    }
    state_ = std::move(st);
    state_->cv.notify_all();
    return true;
}

void ElementProbe::Request(HWND targetWindow, POINT screenPt, bool wantSnapshot,
                           bool includeSmallElements, uint64_t captureStartTickMs, bool preReveal) {
    if (!state_ || !targetWindow) {
        return;
    }
    {
        std::lock_guard<std::mutex> lock(state_->mutex);
        if (state_->stop.load()) {
            return;
        }
        state_->pending = State::PendingRequest{targetWindow, screenPt, wantSnapshot,
                                                 includeSmallElements, captureStartTickMs, preReveal};
        state_->requestOutstanding.store(true);
    }
    state_->cv.notify_all();
}

int ElementProbe::RequestPrefetch(const std::vector<WindowSnapRect>& windows, POINT cursorPt,
                                  HWND excludeHwnd, HWND firstHwnd) {
    if (!state_) {
        return 0;
    }
    // One batch at a time: a second request while one is pending or being taken is
    // dropped (the overlay asks once per capture, after the first real answer).
    bool expected = false;
    if (!state_->prefetchRequested.compare_exchange_strong(expected, true)) {
        return 0;
    }
    State::PendingPrefetch batch;
    batch.windows = OrderPrefetchWindows(windows, cursorPt, excludeHwnd, firstHwnd);
    batch.pt = cursorPt;
    if (batch.windows.size() > kMaxPrefetchedWindows) {
        batch.windows.resize(kMaxPrefetchedWindows);
    }
    const int requested = static_cast<int>(batch.windows.size());
    if (batch.windows.empty()) {
        state_->prefetchRequested.store(false);
        return 0;
    }
    {
        std::lock_guard<std::mutex> lock(state_->mutex);
        if (state_->stop.load()) {
            state_->prefetchRequested.store(false);
            return 0;
        }
        state_->pendingPrefetch = std::move(batch);
    }
    state_->cv.notify_all();
    return requested;
}

bool ElementProbe::TakeResult(ElementProbeResult& out) {
    if (!state_) {
        return false;
    }
    std::lock_guard<std::mutex> lock(state_->mutex);
    if (state_->results.empty()) {
        return false;
    }
    out = std::move(state_->results.front());
    state_->results.pop();
    return true;
}

void ElementProbe::Stop() {
    if (!state_) {
        return;
    }
    std::shared_ptr<State> st = std::move(state_);
    std::unique_lock<std::mutex> lock(st->mutex);
    st->stop.store(true);
    st->requestOutstanding.store(false);
    st->helperAlive.store(false);
    st->pending.reset();
    st->notify = nullptr;
    st->cv.notify_all();
    // Short bounded wait so closing the overlay never stalls: the worker closes the helper's pipe (it exits) and finishes alone if
    // it is slower than this.
    st->cv.wait_for(lock, kStopWait, [&] { return st->done; });
    lock.unlock();
    if (st->helperSpawned.load() && !st->regDone.load()) {
        const int stage = st->lastStage.load();
        LogInfo(L"probe", L"focus registration had not finished when the capture ended (stage=" +
                              std::wstring(StageName(static_cast<uint32_t>(stage < 0 ? kStageMax + 1 : stage))) +
                              L")");
    }
}

bool ElementProbe::IsRunning() const noexcept {
    return state_ != nullptr;
}

bool ElementProbe::HasLiveOutstandingRequest() const noexcept {
    return state_ && state_->helperAlive.load() && state_->requestOutstanding.load() &&
           !state_->stop.load();
}

}  // namespace pellic

