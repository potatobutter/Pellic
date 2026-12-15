#pragma once

#include <windows.h>

#include <vector>

#include "core/window_snap.h"

namespace pellic {

// Pure rules for element-level snapping (no UI Automation here, so tests inject the data).
// A "chain" is the nesting of rectangles under the cursor, outermost (the whole display when
// the chain carries the display level, otherwise the window) first and innermost (the smallest
// kept region element) last. Every rectangle is in virtual-screen pixels.

// Coarse element kind carried per rectangle from the probe helper (the tray never loads UI
// Automation). The container/region kinds may become the default highlight (when large);
// every other known kind is an individual control: kept in the chain and reachable by the
// wheel only, never the default, however large it is. Unknown never counts.
enum class ElementKind : int {
    Unknown = 0,
    Window,
    Pane,
    Document,
    Group,
    List,
    Tree,
    DataGrid,
    Table,
    Custom,
    Other,
    Button,
    CheckBox,
    RadioButton,
    Edit,
    ComboBox,
    Hyperlink,
    ListItem,
    TreeItem,
    MenuItem,
    TabItem,
    Text,
    Image,
    ToolBar,
    Tab,
    Menu,
    MenuBar,
    StatusBar,
    Header,
    HeaderItem,
    TitleBar,
    AppBar,
    Calendar,
    ProgressBar,
    ScrollBar,
    Slider,
    Spinner,
    SplitButton,
    Thumb,
    DataItem,
    ToolTip,
    Separator,
    SemanticZoom,
    Display,
};

struct ElementRect {
    RECT rect{};
    ElementKind kind = ElementKind::Unknown;
};

inline bool IsRegionElementKind(ElementKind kind) noexcept {
    switch (kind) {
    case ElementKind::Window:
    case ElementKind::Pane:
    case ElementKind::Document:
    case ElementKind::Group:
    case ElementKind::List:
    case ElementKind::Tree:
    case ElementKind::DataGrid:
    case ElementKind::Table:
    case ElementKind::Custom:
        return true;
    default:
        return false;
    }
}

// An individual control kind (button, edit, tab item, text, ...): a wheel-only snap
// target, never the default highlight. Other is the catch-all control kind for UIA
// control types without a dedicated entry above.
inline bool IsControlElementKind(ElementKind kind) noexcept {
    switch (kind) {
    case ElementKind::Other:
    case ElementKind::Button:
    case ElementKind::CheckBox:
    case ElementKind::RadioButton:
    case ElementKind::Edit:
    case ElementKind::ComboBox:
    case ElementKind::Hyperlink:
    case ElementKind::ListItem:
    case ElementKind::TreeItem:
    case ElementKind::MenuItem:
    case ElementKind::TabItem:
    case ElementKind::Text:
    case ElementKind::Image:
    case ElementKind::ToolBar:
    case ElementKind::Tab:
    case ElementKind::Menu:
    case ElementKind::MenuBar:
    case ElementKind::StatusBar:
    case ElementKind::Header:
    case ElementKind::HeaderItem:
    case ElementKind::TitleBar:
    case ElementKind::AppBar:
    case ElementKind::Calendar:
    case ElementKind::ProgressBar:
    case ElementKind::ScrollBar:
    case ElementKind::Slider:
    case ElementKind::Spinner:
    case ElementKind::SplitButton:
    case ElementKind::Thumb:
    case ElementKind::DataItem:
    case ElementKind::ToolTip:
    case ElementKind::Separator:
    case ElementKind::SemanticZoom:
        return true;
    default:
        return false;
    }
}

// Any kind that may appear in a chain: region kinds and controls. Unknown (and the
// display kind, only synthesized by WithDisplayLevel) never comes from a probe reply.
inline bool IsSnapElementKind(ElementKind kind) noexcept {
    return IsRegionElementKind(kind) || IsControlElementKind(kind);
}

// One kept chain level: its rectangle, its kind, and whether it may be picked by the
// default rule (the window, or a large region element). Controls and small regions
// carry mayBeDefault == false and are reached by the wheel / sticky target only.
struct ElementLevel {
    RECT rect{};
    ElementKind kind = ElementKind::Unknown;
    bool mayBeDefault = false;
};

using ElementChain = std::vector<ElementLevel>;

// An element is "large" when both sides are at least this many DIP (scaled with the DPI of the
// monitor the window is on). Only large elements can become the default highlight (see
// DefaultLevelsUp), so the highlight is not split into many small pieces; smaller region
// elements stay in the chain below the large ones and are reached by wheel-down only.
inline constexpr int kMinElementSizeDip = 120;
// An element is a near-duplicate of its kept parent only when every edge is within this many
// DIP of the parent's edge. A browser content area (some 180 px shorter than the window) is
// far more than that and stays a snap target.
inline constexpr int kNearDuplicateToleranceDip = 8;
// Large kept levels below the window: at most this many levels that reach the minimum size.
// Extra large levels are skipped (the default stays the innermost of these), while smaller
// region elements below them are still kept.
inline constexpr size_t kMaxElementLevelsBelowWindow = 3;
// Total kept levels below the window (large and small together): a sane bound on wheel steps.
inline constexpr size_t kMaxTotalElementLevelsBelowWindow = 12;
// A kept level needs at least this many physical pixels on each side after clipping;
// degenerate slivers (a 1-3 px text run, a scrollbar thumb edge) are dropped.
inline constexpr int kMinSnappableSidePx = 4;

// kMinElementSizeDip in physical pixels for a monitor DPI (96 = 100%); a bad dpi counts as 96.
int MinElementSizePx(unsigned dpi);

// Builds the typed chain from the window rectangle and the raw element rectangles (outer to
// inner). Each rectangle is clipped to the previous kept one (so to the window and the virtual
// screen); dropped are: unknown kinds, empty or under kMinSnappableSidePx on a side after
// clipping, unchanged from the parent, near-duplicates (every edge within the scaled
// kNearDuplicateToleranceDip of the parent), large region levels beyond
// kMaxElementLevelsBelowWindow below the window (skipped; deeper small levels are still kept)
// and anything beyond kMaxTotalElementLevelsBelowWindow kept levels in total. Region elements
// and individual controls are both kept; minSizePx only marks a region level large (both sides
// at least minSizePx) for the cap above and for mayBeDefault -- a control is never large for
// these purposes and never mayBeDefault, however big it is. The result is empty when the window
// itself is empty after clipping, otherwise chain[0] is the window (mayBeDefault == true).
// With includeSmallElements == false the pre-small-elements cut-off applies instead (the chain
// as it was before 8cef067 / cae144f): only region kinds are kept, and only when both sides
// reach minSizePx after clipping, so at most kMaxElementLevelsBelowWindow levels sit below the
// window and wheel-down stops at the innermost large region. The default highlight is the same
// rectangle in both modes (innermost large region containing the cursor, else the window).
ElementChain BuildElementChainLevels(
    const RECT& window,
    const std::vector<ElementRect>& rawInnerRects,
    const RECT& virtualRect,
    int minSizePx = kMinElementSizeDip,
    bool includeSmallElements = true);

// Rectangle-only view of BuildElementChainLevels (kept for callers that do not need kinds).
std::vector<RECT> BuildElementChain(
    const RECT& window,
    const std::vector<ElementRect>& rawInnerRects,
    const RECT& virtualRect,
    int minSizePx = kMinElementSizeDip,
    bool includeSmallElements = true);

// Adds the whole display (the monitor rect containing the cursor, clipped to the virtual
// screen like every other rect) as the outermost level above the window, so wheel-up from the
// window reaches the display and wheel-down comes back. Skipped when the clipped display
// equals the window (maximized borderless/fullscreen), is empty, or is already the outermost
// level. The input is a window chain from BuildElementChain; an empty chain stays empty.
std::vector<RECT> WithDisplayLevel(
    std::vector<RECT> chain, const RECT& displayRect, const RECT& virtualRect);

// Typed-chain form of WithDisplayLevel (the display level carries kind Display and
// mayBeDefault == false).
ElementChain WithDisplayLevel(
    ElementChain chain, const RECT& displayRect, const RECT& virtualRect);

// Selection level (counted outward from the innermost, see RectForLevelsUp) shown by default:
// the innermost chain level containing pt that is at least minSizePx on both sides (a large
// region element), or the whole window when none qualifies (cursor over the tabs/toolbar,
// over a small region element only, or outside the window). Levels below the minimum size are
// reached by wheel-down only. The display level is never the default: with hasDisplayLevel
// the fallback is the window level, one below the display.
int DefaultLevelsUp(const std::vector<RECT>& chain, POINT pt);
int DefaultLevelsUp(const std::vector<RECT>& chain, POINT pt, bool hasDisplayLevel,
                    int minSizePx = kMinElementSizeDip);
// Typed-chain default: the innermost level containing pt whose mayBeDefault is set
// (the window or a large region element; never a control, never the display), else
// the window level.
int DefaultLevelsUp(const ElementChain& chain, POINT pt);
int DefaultLevelsUp(const ElementChain& chain, POINT pt, bool hasDisplayLevel,
                    int minSizePx = kMinElementSizeDip);

// True when the raw prefix (outer to inner, the levels a top-down descent has
// already walked) already determines the default highlight, so no deeper level
// can change it. The default is the innermost kept large region (at most
// kMaxElementLevelsBelowWindow below the window), so it is fixed once the
// built chain holds that many large region levels: a further large region is
// skipped by the builder and a small region or control is never the default.
// It is likewise fixed when the built chain already holds
// kMaxTotalElementLevelsBelowWindow kept levels (the builder stops there), or
// when pt is outside the window (every deeper level clips inside the window,
// so the default stays the window). `unambiguous` must be false whenever any
// level walked so far had more than one containing child: another branch
// could still produce a different chain, so the prefix proves nothing then.
bool DefaultFixedByPrefix(const RECT& window, const RECT& virtualRect, POINT pt,
                          const std::vector<ElementRect>& rawPrefix, int minSizePx,
                          bool includeSmallElements, bool unambiguous);

// UI Automation reports physical pixels. Converts a (left, top, width, height) bounding box into a
// RECT (rounded outward) and rejects non-positive or absurd sizes.
bool ElementBoundsToRect(double left, double top, double width, double height, RECT& out);

// Index (from the outermost) of the innermost rectangle that contains pt, or -1.
int InnermostLevelContaining(const std::vector<RECT>& chain, POINT pt);
int InnermostLevelContaining(const ElementChain& chain, POINT pt);

// Selection level counted outward from the innermost rectangle: 0 = smallest element,
// count-1 = the outermost level (the display when the chain carries it, else the window).
// Clamped, so the wheel can keep turning at either end.
int StepLevelsUp(int levelsUp, int chainSize, int delta);

// The rectangle shown for a level (clamped); empty RECT when the chain is empty.
RECT RectForLevelsUp(const std::vector<RECT>& chain, int levelsUp);
RECT RectForLevelsUp(const ElementChain& chain, int levelsUp);

// Sticky wheel target: once the user wheels to a level that is not the default at that
// point, that choice is remembered. There are two kinds:
// - Size: at every later hover point (and when a new probe result arrives) the selection
//   is the chain level containing the cursor whose size is closest to the remembered
//   size, comparing width and height on a log scale (so 2x and 1/2x are equidistant);
//   ties prefer the inner level.
// - Window: when the wheel lands on the Window level (the ElementKind::Window entry,
//   directly below the Display level when present), every later hover point selects
//   that chain's Window level regardless of size, so a large inner region of another
//   window that happens to be closer in size never wins. Fallback when a chain has no
//   Window level containing the point (a display-only chain, or the point outside the
//   window level): the default rule, exactly as with no target. The desktop has no
//   chain at all (the overlay shows the whole display) and a taskbar chain carries its
//   rect as the Window level, which is also its default, so neither changes.
// The target survives leaving the rectangle, the window and the display; it is
// kept across captures while the tray runs, and cleared only when a wheel step lands
// back on the default level at the wheel point. Without a target, ResolveLevelsUp is the default rule above.
// width/height keep the size of the rectangle the wheel landed on in both kinds (for
// Window they are informational only and may be 0, e.g. a persisted window target).
enum class StickyTargetKind : int {
    Size = 0,
    Window = 1,
};

struct StickySizeTarget {
    bool active = false;
    int width = 0;
    int height = 0;
    StickyTargetKind kind = StickyTargetKind::Size;
};

StickySizeTarget StickyTargetForRect(const RECT& rc) noexcept;

// The target usable for resolution and persistence: inactive unless active; a Size
// target also needs both sides positive, while a Window target is kept even with a
// zero size (persisted values that are missing or garbage sanitize to none).
StickySizeTarget SanitizeStickySizeTarget(const StickySizeTarget& target) noexcept;

// |log(w/targetW)| + |log(h/targetH)|; a huge value when any side is not positive.
double SizeLogDistance(int width, int height, int targetWidth, int targetHeight) noexcept;

// Level (counted outward from the innermost) whose size is closest to the target among
// the levels containing pt (the whole chain when no pt form is used); on ties the inner
// level wins. -1 when the chain is empty, no level contains pt, or the target is not
// positive.
int ClosestLevelsUpToSize(const std::vector<RECT>& chain, POINT pt, int targetWidth, int targetHeight);
int ClosestLevelsUpToSize(const ElementChain& chain, POINT pt, int targetWidth, int targetHeight);
int ClosestLevelsUpToSize(const std::vector<RECT>& chain, int targetWidth, int targetHeight);
int ClosestLevelsUpToSize(const ElementChain& chain, int targetWidth, int targetHeight);

// Sticky resolution: a Window target selects the chain's Window level (typed chains:
// the first ElementKind::Window entry containing pt; rectangle-only chains: the level
// at the window position, index 1 below a display level else 0, containing pt), a
// Size target selects the closest level to its size, and otherwise (no target, or no
// Window level containing pt) the default level for pt applies.
int ResolveLevelsUp(const ElementChain& chain, POINT pt, bool hasDisplayLevel, int minSizePx,
                    const StickySizeTarget& target);
int ResolveLevelsUp(const std::vector<RECT>& chain, POINT pt, bool hasDisplayLevel, int minSizePx,
                    const StickySizeTarget& target);

// Applies the wheel outcome to the target: cleared when newLevelsUp equals the default
// level at pt, otherwise set from the level newLevelsUp now selects -- a Window
// target when that level is the Window level, a Size target for every other level
// (inner levels and the Display level included).
void UpdateStickyTargetAfterWheel(const ElementChain& chain, POINT pt, bool hasDisplayLevel,
                                  int minSizePx, int newLevelsUp, StickySizeTarget& target);
void UpdateStickyTargetAfterWheel(const std::vector<RECT>& chain, POINT pt, bool hasDisplayLevel,
                                  int minSizePx, int newLevelsUp, StickySizeTarget& target);

// Snapshot of one anchor subtree, carried with a probe answer so the overlay can resolve
// moves between sibling controls locally while the next real probe answer is in flight.
// The anchor is the innermost region level of the answer's raw chain whose rectangle
// differs from the leaf's (MSAA window+client duplicate pairs share one rectangle), or
// that region's parent when the chain ends at the region itself (so the region's siblings
// are included), or the window when no such region exists. Entries form a tree (anchor snapshots in preorder, whole-window prefetch snapshots best-first; either way a parent index is always smaller than its children's):
// entries[0] is the anchor (parent -1) and every other entry's parent is an earlier index.
// Rectangles are raw screen pixels. A snapshot lives only while the overlay is open.
inline constexpr size_t kMaxSnapshotEntries = 384;
// A whole-window prefetch snapshot (anchor = the window itself, entries covering the
// entire window rather than one 600 px neighbourhood) may hold more entries than an
// anchor snapshot, bounded by the per-window helper time budget. The overlay cache
// additionally caps the total across windows (kMaxPrefetchCacheEntries).
inline constexpr size_t kMaxPrefetchSnapshotEntries = 1024;
// Windows per prefetch batch. Only windows that are at least partly visible in the frozen
// screenshot are listed (FilterOccludedWindows), so 32 covers a busy desktop; the helper
// walks them nearest-first and the batch ends when each is done, so a large cap costs
// nothing unless the windows exist. The cache total below bounds the tray's memory
// (28 bytes per entry, freed with the overlay): 16384 entries = under half a megabyte.
inline constexpr size_t kMaxPrefetchedWindows = 32;
inline constexpr size_t kMaxPrefetchCacheEntries = 16384;

struct SnapshotEntry {
    RECT rect{};
    ElementKind kind = ElementKind::Unknown;
    int parent = -1;
    // This entry's children were not (all) collected: the walk was paused, interrupted by a
    // newer request, or ran out of budget or entries, so the real subtree below it is
    // unknown. A point whose resolution would depend on such an entry is a miss
    // (FindSnapshotEntryAt returns -1), never a coarse rectangle. Set by the prefetch walk
    // and the answer's anchor snapshot alike; on entry 0 it means the anchor's own listing
    // was cut short. False for entries that are final by design (controls, depth cap).
    bool frontier = false;
};

struct ElementSnapshot {
    // Raw answer chain outer -> anchor (empty when the anchor is the window itself).
    std::vector<ElementRect> anchorPath;
    std::vector<SnapshotEntry> entries;
};

// Index into a raw inner chain of the snapshot anchor level, or -1 for the window anchor.
int SnapshotAnchorIndex(const std::vector<ElementRect>& rawInnerRects);

// Deepest entry below the anchor whose rectangle contains pt, or -1 when none does (or the
// snapshot is malformed: wrong entry count, anchor not parentless, a parent index that is
// not earlier than its child, or an empty/unknown-kind entry on the winning path). Depth
// (ancestors below the anchor) wins first, then the smaller rectangle, then the later entry.
// -1 also when an unexpanded (frontier) entry containing pt could still hold a child at
// least as deep as the winner: a partial snapshot never yields a coarser rectangle than the
// complete one would, the point simply stays on the normal probe path.
int FindSnapshotEntryAt(const ElementSnapshot& snapshot, POINT pt);

// Window chain (no display level) for pt from a snapshot: the anchor path plus the winning
// entry's ancestry below the anchor, run through BuildElementChainLevels like a probe answer.
// Empty when no entry below the anchor contains pt or the snapshot is malformed.
ElementChain BuildElementChainFromSnapshot(const RECT& window, const ElementSnapshot& snapshot,
                                           POINT pt, const RECT& virtualRect,
                                           int minSizePx = kMinElementSizeDip,
                                           bool includeSmallElements = true);

// ---- whole-window prefetch (background snapshot collection for the capture) ------------------
// While a capture overlay is open the frozen screenshot never changes, so a snapshot
// collected for another visible window stays valid for the whole capture. After the first
// probe answer the helper collects whole-window snapshots of the other visible windows
// (nearest to the cursor first) in the background, and the overlay keeps them in a
// per-HWND cache: crossing into a prefetched window then resolves its chain instantly
// from the cache (the confirming probe request still goes out). Windows that exceed the
// helper's per-window time/entry caps simply never enter the cache and keep the normal
// probe path. All of this is pure tray-side logic over rects/HWNDs (no UI Automation, so
// the tray stays clean of UIAutomationCore.dll) and is freed at capture end.

// Squared distance from a point to a rectangle (0 when the point is inside or on it);
// the distance the overlay uses only to order prefetch work (nearest window first).
long long DistanceSqPointToRect(POINT pt, const RECT& rc) noexcept;

// The prefetch work list for a capture: the given visible top-level windows minus
// taskbars (they have no inner regions), empty rects, HWND-less entries and
// excludeHwnd, ordered by distance from cursorPt (stable for ties, so equal distances
// keep the frozen z-order), capped at kMaxPrefetchedWindows. firstHwnd (the window the
// cursor is in, whose narrowing matters most) leads the list whatever its distance.
std::vector<WindowSnapRect> OrderPrefetchWindows(const std::vector<WindowSnapRect>& windows,
                                                 POINT cursorPt, HWND excludeHwnd,
                                                 HWND firstHwnd = nullptr);

// Drops the windows that are completely covered by the windows above them in the list
// (front-to-back z-order, as CaptureVisibleWindowRects returns them): their visible part
// -- the rectangle clipped to virtualRect -- is empty once every earlier rectangle is
// subtracted, so FindWindowSnapAtPoint can never pick them and a snapshot of them would
// be wasted work. Partly visible windows stay, the order is kept, and every entry
// (taskbars included) occludes the ones behind it.
std::vector<WindowSnapRect> FilterOccludedWindows(const std::vector<WindowSnapRect>& windows,
                                                  const RECT& virtualRect);

// One window's prefetched whole-window snapshot (anchor entry is the window itself).
struct PrefetchedWindowSnapshot {
    HWND hwnd = nullptr;
    RECT windowRect{};
    ElementSnapshot snapshot;
};

// Bounded per-capture cache of prefetched snapshots, keyed by HWND. Put rejects null
// HWNDs, snapshots with fewer than 2 entries or more than
// kMaxPrefetchSnapshotEntries entries, malformed shapes (anchor not
// parentless, a parent index not earlier than its child), more than
// kMaxPrefetchedWindows windows, and inserts that would push the total entry count
// past kMaxPrefetchCacheEntries (replacing a window's snapshot re-counts only its own
// entries). BuildChain is the cache-hit resolution the overlay applies on a window
// change: empty on a miss or a point no entry below the anchor contains, otherwise the
// snapshot chain run through BuildElementChainLevels (so the snap_small_elements
// cut-off and the DPI minimum size apply exactly as on the probe path).
class PrefetchSnapshotCache {
public:
    bool Put(HWND hwnd, const RECT& windowRect, ElementSnapshot snapshot);
    bool Contains(HWND hwnd) const noexcept;
    const PrefetchedWindowSnapshot* Find(HWND hwnd) const noexcept;
    ElementChain BuildChain(HWND hwnd, POINT pt, const RECT& virtualRect, int minSizePx,
                            bool includeSmallElements) const;
    size_t WindowCount() const noexcept { return items_.size(); }
    size_t TotalEntries() const noexcept { return totalEntries_; }
    void Clear() noexcept;

private:
    std::vector<PrefetchedWindowSnapshot> items_;
    size_t totalEntries_ = 0;
};

}  // namespace pellic
