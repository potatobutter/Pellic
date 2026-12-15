#include "core/element_snap.h"

#include <algorithm>
#include <cmath>
#include <cstdint>
#include <utility>

namespace pellic {

namespace {

bool IsEmpty(const RECT& rc) noexcept {
    return rc.right <= rc.left || rc.bottom <= rc.top;
}

bool SameRect(const RECT& a, const RECT& b) noexcept {
    return a.left == b.left && a.top == b.top && a.right == b.right && a.bottom == b.bottom;
}

int AbsDiff(LONG a, LONG b) noexcept {
    const LONG d = a - b;
    return d < 0 ? -static_cast<int>(d) : static_cast<int>(d);
}

// kNearDuplicateToleranceDip in physical pixels; minSizePx is the DPI-scaled
// kMinElementSizeDip, so the tolerance scales with the same factor.
int NearDuplicateTolerancePx(int minSizePx) noexcept {
    const int scaled = (minSizePx * kNearDuplicateToleranceDip) / kMinElementSizeDip;
    return (std::max)(1, scaled);
}

bool IsNearDuplicate(const RECT& child, const RECT& parent, int tolerancePx) noexcept {
    return AbsDiff(child.left, parent.left) <= tolerancePx && AbsDiff(child.top, parent.top) <= tolerancePx &&
           AbsDiff(child.right, parent.right) <= tolerancePx && AbsDiff(child.bottom, parent.bottom) <= tolerancePx;
}

// A level is large when both sides reach the minimum size (the same rule the default
// highlight uses). Small levels stay in the chain below the large ones (wheel-down only).
bool IsLargeLevel(const RECT& rc, int minSizePx) noexcept {
    return (rc.right - rc.left) >= minSizePx && (rc.bottom - rc.top) >= minSizePx;
}

int RectWidthPx(const RECT& rc) noexcept {
    return static_cast<int>(rc.right - rc.left);
}

int RectHeightPx(const RECT& rc) noexcept {
    return static_cast<int>(rc.bottom - rc.top);
}

// Closest level to a target size among the levels getRect(i) supplies. requirePoint
// restricts to levels containing pt. Scanning innermost-first and replacing only on a
// strictly smaller distance makes ties keep the inner level.
template <typename GetRect>
int ClosestLevelsUpToSizeImpl(int count, GetRect getRect, const POINT* pt, int targetWidth,
                              int targetHeight) noexcept {
    if (count <= 0 || targetWidth <= 0 || targetHeight <= 0) {
        return -1;
    }
    const double logTargetW = std::log(static_cast<double>(targetWidth));
    const double logTargetH = std::log(static_cast<double>(targetHeight));
    double best = 0.0;
    int bestIdx = -1;
    for (int i = count - 1; i >= 0; --i) {
        const RECT& rc = getRect(i);
        const int w = RectWidthPx(rc);
        const int h = RectHeightPx(rc);
        if (w <= 0 || h <= 0) {
            continue;
        }
        if (pt && ::PtInRect(&rc, *pt) == FALSE) {
            continue;
        }
        const double d = std::fabs(std::log(static_cast<double>(w)) - logTargetW) +
                         std::fabs(std::log(static_cast<double>(h)) - logTargetH);
        if (bestIdx < 0 || d < best - 1e-12) {
            best = d;
            bestIdx = i;
        }
    }
    return bestIdx < 0 ? -1 : count - 1 - bestIdx;
}

}  // namespace

int MinElementSizePx(unsigned dpi) {
    const unsigned d = dpi == 0 ? 96u : dpi;
    return static_cast<int>((static_cast<int64_t>(kMinElementSizeDip) * d + 48) / 96);
}

ElementChain BuildElementChainLevels(
    const RECT& window,
    const std::vector<ElementRect>& rawInnerRects,
    const RECT& virtualRect,
    int minSizePx,
    bool includeSmallElements) {
    ElementChain chain;
    RECT outer{};
    if (!::IntersectRect(&outer, &window, &virtualRect) || IsEmpty(outer)) {
        return chain;
    }
    chain.push_back(ElementLevel{outer, ElementKind::Window, true});

    const int tolerancePx = NearDuplicateTolerancePx(minSizePx);
    size_t largeBelowWindow = 0;
    for (const ElementRect& raw : rawInnerRects) {
        if (chain.size() - 1 >= kMaxTotalElementLevelsBelowWindow) {
            break;  // window + at most kMaxTotalElementLevelsBelowWindow kept levels in total
        }
        if (!IsSnapElementKind(raw.kind)) {
            continue;
        }
        RECT clipped{};
        if (!::IntersectRect(&clipped, &raw.rect, &chain.back().rect) || IsEmpty(clipped)) {
            continue;
        }
        if (RectWidthPx(clipped) < kMinSnappableSidePx || RectHeightPx(clipped) < kMinSnappableSidePx) {
            continue;
        }
        if (SameRect(clipped, chain.back().rect)) {
            continue;
        }
        if (IsNearDuplicate(clipped, chain.back().rect, tolerancePx)) {
            continue;
        }
        // Only large region levels count toward kMaxElementLevelsBelowWindow, and an excess
        // large region is skipped rather than ending the scan: smaller elements below it are
        // still kept (clipped to the last kept level), so they stay reachable by wheel-down.
        // Controls never count as large and never mayBeDefault, however big they are.
        const bool region = IsRegionElementKind(raw.kind);
        // Small elements off: the pre-8cef067 cut-off -- region kinds only, and only when both
        // sides reach the minimum size, so wheel-down stops at the innermost large region.
        if (!includeSmallElements && (!region || !IsLargeLevel(clipped, minSizePx))) {
            continue;
        }
        const bool largeRegion = region && IsLargeLevel(clipped, minSizePx);
        if (largeRegion && largeBelowWindow >= kMaxElementLevelsBelowWindow) {
            continue;
        }
        if (largeRegion) {
            ++largeBelowWindow;
        }
        chain.push_back(ElementLevel{clipped, raw.kind, largeRegion});
    }
    return chain;
}

std::vector<RECT> BuildElementChain(
    const RECT& window,
    const std::vector<ElementRect>& rawInnerRects,
    const RECT& virtualRect,
    int minSizePx,
    bool includeSmallElements) {
    const ElementChain levels =
        BuildElementChainLevels(window, rawInnerRects, virtualRect, minSizePx, includeSmallElements);
    std::vector<RECT> chain;
    chain.reserve(levels.size());
    for (const ElementLevel& level : levels) {
        chain.push_back(level.rect);
    }
    return chain;
}

std::vector<RECT> WithDisplayLevel(
    std::vector<RECT> chain, const RECT& displayRect, const RECT& virtualRect) {
    if (chain.empty()) {
        return chain;
    }
    RECT clipped{};
    if (!::IntersectRect(&clipped, &displayRect, &virtualRect) || IsEmpty(clipped)) {
        return chain;
    }
    // Already the outermost level, or equal to the window at chain[0] (maximized/fullscreen):
    // a duplicate top level would only make the wheel step to the same rectangle twice.
    if (SameRect(clipped, chain.front())) {
        return chain;
    }
    chain.insert(chain.begin(), clipped);
    return chain;
}

ElementChain WithDisplayLevel(
    ElementChain chain, const RECT& displayRect, const RECT& virtualRect) {
    if (chain.empty()) {
        return chain;
    }
    RECT clipped{};
    if (!::IntersectRect(&clipped, &displayRect, &virtualRect) || IsEmpty(clipped)) {
        return chain;
    }
    if (SameRect(clipped, chain.front().rect)) {
        return chain;
    }
    chain.insert(chain.begin(), ElementLevel{clipped, ElementKind::Display, false});
    return chain;
}

int DefaultLevelsUp(const std::vector<RECT>& chain, POINT pt) {
    return DefaultLevelsUp(chain, pt, false);
}

int DefaultLevelsUp(const std::vector<RECT>& chain, POINT pt, bool hasDisplayLevel, int minSizePx) {
    if (chain.empty()) {
        return 0;
    }
    // The window sits at index 1 when the display level leads the chain, else at index 0.
    // It is the default fallback; the display (index 0) is only reached by the wheel.
    const int windowIdx = (hasDisplayLevel && chain.size() > 1) ? 1 : 0;
    // Small levels below the minimum size are wheel-down only: the default is the innermost
    // large level containing the cursor, else the window.
    for (int i = static_cast<int>(chain.size()) - 1; i >= windowIdx; --i) {
        const RECT& rc = chain[static_cast<size_t>(i)];
        if (::PtInRect(&rc, pt) != FALSE && IsLargeLevel(rc, minSizePx)) {
            return static_cast<int>(chain.size()) - 1 - i;
        }
    }
    return static_cast<int>(chain.size()) - 1 - windowIdx;  // the window
}

int DefaultLevelsUp(const ElementChain& chain, POINT pt) {
    return DefaultLevelsUp(chain, pt, false);
}

int DefaultLevelsUp(const ElementChain& chain, POINT pt, bool hasDisplayLevel, int minSizePx) {
    (void)minSizePx;  // largeness is already folded into mayBeDefault by the builder
    if (chain.empty()) {
        return 0;
    }
    const int windowIdx = (hasDisplayLevel && chain.size() > 1) ? 1 : 0;
    for (int i = static_cast<int>(chain.size()) - 1; i >= windowIdx; --i) {
        const ElementLevel& level = chain[static_cast<size_t>(i)];
        if (level.mayBeDefault && ::PtInRect(&level.rect, pt) != FALSE) {
            return static_cast<int>(chain.size()) - 1 - i;
        }
    }
    return static_cast<int>(chain.size()) - 1 - windowIdx;  // the window
}

bool DefaultFixedByPrefix(const RECT& window, const RECT& virtualRect, POINT pt,
                          const std::vector<ElementRect>& rawPrefix, int minSizePx,
                          bool includeSmallElements, bool unambiguous) {
    if (!unambiguous) {
        return false;
    }
    const ElementChain chain =
        BuildElementChainLevels(window, rawPrefix, virtualRect, minSizePx, includeSmallElements);
    if (chain.empty()) {
        return false;
    }
    if (::PtInRect(&chain.front().rect, pt) == FALSE) {
        return true;  // the default is the window; deeper levels clip inside it
    }
    if (chain.size() - 1 >= kMaxTotalElementLevelsBelowWindow) {
        return true;  // the builder keeps nothing deeper
    }
    size_t largeBelowWindow = 0;
    for (size_t i = 1; i < chain.size(); ++i) {
        if (chain[i].mayBeDefault) {
            ++largeBelowWindow;
        }
    }
    return largeBelowWindow >= kMaxElementLevelsBelowWindow;
}

bool ElementBoundsToRect(double left, double top, double width, double height, RECT& out) {
    if (!(width > 0.0) || !(height > 0.0) || !std::isfinite(left) || !std::isfinite(top) ||
        !std::isfinite(width) || !std::isfinite(height) || std::fabs(left) > 1e7 || std::fabs(top) > 1e7 ||
        width > 1e7 || height > 1e7) {
        return false;
    }
    out.left = static_cast<LONG>(std::floor(left));
    out.top = static_cast<LONG>(std::floor(top));
    out.right = static_cast<LONG>(std::ceil(left + width));
    out.bottom = static_cast<LONG>(std::ceil(top + height));
    return !IsEmpty(out);
}

int InnermostLevelContaining(const std::vector<RECT>& chain, POINT pt) {
    for (int i = static_cast<int>(chain.size()) - 1; i >= 0; --i) {
        if (::PtInRect(&chain[static_cast<size_t>(i)], pt)) {
            return i;
        }
    }
    return -1;
}

int InnermostLevelContaining(const ElementChain& chain, POINT pt) {
    for (int i = static_cast<int>(chain.size()) - 1; i >= 0; --i) {
        if (::PtInRect(&chain[static_cast<size_t>(i)].rect, pt)) {
            return i;
        }
    }
    return -1;
}

int StepLevelsUp(int levelsUp, int chainSize, int delta) {
    if (chainSize <= 0) {
        return 0;
    }
    return std::clamp(levelsUp + delta, 0, chainSize - 1);
}

RECT RectForLevelsUp(const std::vector<RECT>& chain, int levelsUp) {
    if (chain.empty()) {
        return RECT{};
    }
    const int up = std::clamp(levelsUp, 0, static_cast<int>(chain.size()) - 1);
    return chain[chain.size() - 1 - static_cast<size_t>(up)];
}

RECT RectForLevelsUp(const ElementChain& chain, int levelsUp) {
    if (chain.empty()) {
        return RECT{};
    }
    const int up = std::clamp(levelsUp, 0, static_cast<int>(chain.size()) - 1);
    return chain[chain.size() - 1 - static_cast<size_t>(up)].rect;
}

StickySizeTarget StickyTargetForRect(const RECT& rc) noexcept {
    const int w = RectWidthPx(rc);
    const int h = RectHeightPx(rc);
    if (w <= 0 || h <= 0) {
        return StickySizeTarget{};
    }
    return StickySizeTarget{true, w, h};
}

StickySizeTarget SanitizeStickySizeTarget(const StickySizeTarget& target) noexcept {
    if (!target.active) {
        return StickySizeTarget{};
    }
    if (target.kind == StickyTargetKind::Window) {
        // The size is informational only; keep positive sides, drop garbage to 0.
        return StickySizeTarget{true, target.width > 0 ? target.width : 0,
                                target.height > 0 ? target.height : 0, StickyTargetKind::Window};
    }
    if (target.kind != StickyTargetKind::Size || target.width <= 0 || target.height <= 0) {
        return StickySizeTarget{};
    }
    return target;
}

double SizeLogDistance(int width, int height, int targetWidth, int targetHeight) noexcept {
    if (width <= 0 || height <= 0 || targetWidth <= 0 || targetHeight <= 0) {
        return 1e30;
    }
    return std::fabs(std::log(static_cast<double>(width)) - std::log(static_cast<double>(targetWidth))) +
           std::fabs(std::log(static_cast<double>(height)) - std::log(static_cast<double>(targetHeight)));
}

int ClosestLevelsUpToSize(const std::vector<RECT>& chain, POINT pt, int targetWidth, int targetHeight) {
    return ClosestLevelsUpToSizeImpl(static_cast<int>(chain.size()),
                                     [&chain](int i) -> const RECT& { return chain[static_cast<size_t>(i)]; },
                                     &pt, targetWidth, targetHeight);
}

int ClosestLevelsUpToSize(const ElementChain& chain, POINT pt, int targetWidth, int targetHeight) {
    return ClosestLevelsUpToSizeImpl(static_cast<int>(chain.size()),
                                     [&chain](int i) -> const RECT& { return chain[static_cast<size_t>(i)].rect; },
                                     &pt, targetWidth, targetHeight);
}

int ClosestLevelsUpToSize(const std::vector<RECT>& chain, int targetWidth, int targetHeight) {
    return ClosestLevelsUpToSizeImpl(static_cast<int>(chain.size()),
                                     [&chain](int i) -> const RECT& { return chain[static_cast<size_t>(i)]; },
                                     nullptr, targetWidth, targetHeight);
}

int ClosestLevelsUpToSize(const ElementChain& chain, int targetWidth, int targetHeight) {
    return ClosestLevelsUpToSizeImpl(static_cast<int>(chain.size()),
                                     [&chain](int i) -> const RECT& { return chain[static_cast<size_t>(i)].rect; },
                                     nullptr, targetWidth, targetHeight);
}

int ResolveLevelsUp(const ElementChain& chain, POINT pt, bool hasDisplayLevel, int minSizePx,
                    const StickySizeTarget& target) {
    if (target.active && target.kind == StickyTargetKind::Window) {
        // The outermost (first) Window-kind entry is the top-level window; it wins at
        // every point inside it, whatever inner level is closer in size. No such entry
        // containing pt (display-only chain, point outside the window): the default.
        for (size_t i = 0; i < chain.size(); ++i) {
            if (chain[i].kind == ElementKind::Window) {
                if (::PtInRect(&chain[i].rect, pt) != FALSE) {
                    return static_cast<int>(chain.size()) - 1 - static_cast<int>(i);
                }
                break;
            }
        }
    } else if (target.active) {
        const int closest = ClosestLevelsUpToSize(chain, pt, target.width, target.height);
        if (closest >= 0) {
            return closest;
        }
    }
    return DefaultLevelsUp(chain, pt, hasDisplayLevel, minSizePx);
}

int ResolveLevelsUp(const std::vector<RECT>& chain, POINT pt, bool hasDisplayLevel, int minSizePx,
                    const StickySizeTarget& target) {
    if (target.active && target.kind == StickyTargetKind::Window) {
        if (!chain.empty()) {
            // Rectangle-only chains carry no kinds: the window sits at index 1 below a
            // display level, else at index 0 (the same position DefaultLevelsUp uses).
            const int windowIdx = (hasDisplayLevel && chain.size() > 1) ? 1 : 0;
            if (::PtInRect(&chain[static_cast<size_t>(windowIdx)], pt) != FALSE) {
                return static_cast<int>(chain.size()) - 1 - windowIdx;
            }
        }
    } else if (target.active) {
        const int closest = ClosestLevelsUpToSize(chain, pt, target.width, target.height);
        if (closest >= 0) {
            return closest;
        }
    }
    return DefaultLevelsUp(chain, pt, hasDisplayLevel, minSizePx);
}

void UpdateStickyTargetAfterWheel(const ElementChain& chain, POINT pt, bool hasDisplayLevel,
                                  int minSizePx, int newLevelsUp, StickySizeTarget& target) {
    if (chain.empty()) {
        target = StickySizeTarget{};
        return;
    }
    const int clamped = std::clamp(newLevelsUp, 0, static_cast<int>(chain.size()) - 1);
    const size_t idx = chain.size() - 1 - static_cast<size_t>(clamped);
    // The window level is the first Window-kind entry (directly below the display
    // level when present): remember "window", not this window's size, so the choice
    // follows the window level on every later point and window. This wins even where
    // the window is also the default (a taskbar, a window without a large region):
    // one step below the display always means window mode.
    for (size_t i = 0; i < chain.size(); ++i) {
        if (chain[i].kind == ElementKind::Window) {
            if (idx == i) {
                target = StickyTargetForRect(chain[idx].rect);
                target.kind = StickyTargetKind::Window;
                return;
            }
            break;
        }
    }
    if (clamped == DefaultLevelsUp(chain, pt, hasDisplayLevel, minSizePx)) {
        target = StickySizeTarget{};  // wheeled back to the default at this point
        return;
    }
    target = StickyTargetForRect(chain[idx].rect);
}

void UpdateStickyTargetAfterWheel(const std::vector<RECT>& chain, POINT pt, bool hasDisplayLevel,
                                  int minSizePx, int newLevelsUp, StickySizeTarget& target) {
    if (chain.empty()) {
        target = StickySizeTarget{};
        return;
    }
    const int clamped = std::clamp(newLevelsUp, 0, static_cast<int>(chain.size()) - 1);
    target = StickyTargetForRect(RectForLevelsUp(chain, clamped));
    // Rectangle-only chains: the window level is the one below a display level (index
    // 1) or the outermost level (index 0); wheeling onto it always sets a Window
    // target, even where it is also the default.
    const int idx = static_cast<int>(chain.size()) - 1 - clamped;
    const int windowIdx = (hasDisplayLevel && chain.size() > 1) ? 1 : 0;
    if (idx == windowIdx) {
        target.kind = StickyTargetKind::Window;
        return;
    }
    if (clamped == DefaultLevelsUp(chain, pt, hasDisplayLevel, minSizePx)) {
        target = StickySizeTarget{};
    }
}

int SnapshotAnchorIndex(const std::vector<ElementRect>& rawInnerRects) {
    const int last = static_cast<int>(rawInnerRects.size()) - 1;
    if (last < 0) {
        return -1;
    }
    const auto sameRect = [](const RECT& a, const RECT& b) noexcept {
        return a.left == b.left && a.top == b.top && a.right == b.right && a.bottom == b.bottom;
    };
    int innermostRegion = -1;
    for (int i = 0; i <= last; ++i) {
        if (IsRegionElementKind(rawInnerRects[static_cast<size_t>(i)].kind)) {
            innermostRegion = i;
        }
    }
    if (innermostRegion < 0) {
        return -1;  // no region below the window: the window is the anchor
    }
    if (innermostRegion == last) {
        // The chain ends at the region itself: anchor at the parent, skipping any
        // duplicate-rectangle levels (the tray builder drops those too).
        for (int j = last - 1; j >= 0; --j) {
            if (!sameRect(rawInnerRects[static_cast<size_t>(j)].rect,
                          rawInnerRects[static_cast<size_t>(last)].rect)) {
                return j;
            }
        }
        return -1;
    }
    if (!sameRect(rawInnerRects[static_cast<size_t>(innermostRegion)].rect,
                  rawInnerRects[static_cast<size_t>(last)].rect)) {
        return innermostRegion;
    }
    // The innermost region duplicates the leaf rectangle (MSAA window+client level pairs
    // for one HWND): its subtree is just the leaf, so anchor at the next region up whose
    // rectangle actually contains the leaf, or the window when there is none.
    for (int j = innermostRegion - 1; j >= 0; --j) {
        const ElementRect& cand = rawInnerRects[static_cast<size_t>(j)];
        if (IsRegionElementKind(cand.kind) &&
            !sameRect(cand.rect, rawInnerRects[static_cast<size_t>(last)].rect)) {
            return j;
        }
    }
    return -1;
}

namespace {

// Structural validity shared by the snapshot lookups: a bounded preorder tree rooted at a
// parentless anchor entry. Per-entry rectangle/kind sanity is checked where entries are used.
bool SnapshotShapeValid(const ElementSnapshot& snapshot) noexcept {
    const std::vector<SnapshotEntry>& e = snapshot.entries;
    if (e.empty() || e.size() > kMaxPrefetchSnapshotEntries || e[0].parent != -1) {
        return false;
    }
    for (size_t i = 1; i < e.size(); ++i) {
        if (e[i].parent < 0 || e[i].parent >= static_cast<int>(i)) {
            return false;
        }
    }
    return true;
}

bool SnapshotEntryUsable(const SnapshotEntry& entry) noexcept {
    return !IsEmpty(entry.rect) && IsSnapElementKind(entry.kind);
}

// Ancestors below the anchor for entry `idx`, counting parent links (parent indices are
// validated earlier than the child, so the walk always ends at the anchor).
int SnapshotDepthBelowAnchor(const std::vector<SnapshotEntry>& entries, int idx) noexcept {
    int depth = 0;
    for (int cur = idx; cur > 0; cur = entries[static_cast<size_t>(cur)].parent) {
        ++depth;
        if (depth > static_cast<int>(entries.size())) {
            return -1;  // unreachable with validated parents; never loop forever
        }
    }
    return depth;
}

bool SnapshotPathUsable(const std::vector<SnapshotEntry>& entries, int idx) noexcept {
    for (int cur = idx; cur > 0; cur = entries[static_cast<size_t>(cur)].parent) {
        if (!SnapshotEntryUsable(entries[static_cast<size_t>(cur)])) {
            return false;
        }
    }
    return true;
}

}  // namespace

int FindSnapshotEntryAt(const ElementSnapshot& snapshot, POINT pt) {
    if (!SnapshotShapeValid(snapshot)) {
        return -1;
    }
    const std::vector<SnapshotEntry>& entries = snapshot.entries;
    int bestIdx = -1;
    int bestDepth = -1;
    long long bestArea = 0;
    // Depth of the deepest unexpanded entry containing pt (0 = the anchor's own listing
    // was cut short).
    int deepestFrontier = entries[0].frontier ? 0 : -1;
    for (int i = 1; i < static_cast<int>(entries.size()); ++i) {
        const SnapshotEntry& entry = entries[static_cast<size_t>(i)];
        if (!SnapshotEntryUsable(entry) || ::PtInRect(&entry.rect, pt) == FALSE) {
            continue;
        }
        const int depth = SnapshotDepthBelowAnchor(entries, i);
        if (depth < 0 || !SnapshotPathUsable(entries, i)) {
            continue;
        }
        if (entry.frontier && depth > deepestFrontier) {
            deepestFrontier = depth;
        }
        const long long area = static_cast<long long>(RectWidthPx(entry.rect)) * RectHeightPx(entry.rect);
        if (bestIdx < 0 || depth > bestDepth || (depth == bestDepth && area <= bestArea)) {
            bestIdx = i;
            bestDepth = depth;
            bestArea = area;
        }
    }
    // An unexpanded entry's children are unknown: one of them could contain pt at a depth
    // at least equal to the winner's, so the complete snapshot might resolve elsewhere.
    if (bestIdx >= 0 && deepestFrontier >= 0 && deepestFrontier + 1 >= bestDepth) {
        return -1;
    }
    return bestIdx;
}

ElementChain BuildElementChainFromSnapshot(const RECT& window, const ElementSnapshot& snapshot,
                                           POINT pt, const RECT& virtualRect, int minSizePx,
                                           bool includeSmallElements) {
    const int best = FindSnapshotEntryAt(snapshot, pt);
    if (best < 0) {
        return {};
    }
    std::vector<ElementRect> raw = snapshot.anchorPath;
    std::vector<ElementRect> ancestry;
    for (int cur = best; cur > 0; cur = snapshot.entries[static_cast<size_t>(cur)].parent) {
        const SnapshotEntry& entry = snapshot.entries[static_cast<size_t>(cur)];
        ancestry.push_back(ElementRect{entry.rect, entry.kind});
    }
    std::reverse(ancestry.begin(), ancestry.end());
    raw.insert(raw.end(), ancestry.begin(), ancestry.end());
    return BuildElementChainLevels(window, raw, virtualRect, minSizePx, includeSmallElements);
}

long long DistanceSqPointToRect(POINT pt, const RECT& rc) noexcept {
    const long long dx = pt.x < rc.left ? static_cast<long long>(rc.left - pt.x)
                                        : (pt.x >= rc.right ? static_cast<long long>(pt.x - rc.right + 1) : 0);
    const long long dy = pt.y < rc.top ? static_cast<long long>(rc.top - pt.y)
                                       : (pt.y >= rc.bottom ? static_cast<long long>(pt.y - rc.bottom + 1) : 0);
    return dx * dx + dy * dy;
}

std::vector<WindowSnapRect> OrderPrefetchWindows(const std::vector<WindowSnapRect>& windows,
                                                 POINT cursorPt, HWND excludeHwnd, HWND firstHwnd) {
    std::vector<WindowSnapRect> ordered;
    ordered.reserve(windows.size());
    for (const WindowSnapRect& w : windows) {
        if (!w.hwnd || w.hwnd == excludeHwnd || w.isTaskbar || IsEmpty(w.rect)) {
            continue;
        }
        ordered.push_back(w);
    }
    std::stable_sort(ordered.begin(), ordered.end(), [cursorPt, firstHwnd](const WindowSnapRect& a,
                                                                          const WindowSnapRect& b) {
        const bool aFirst = firstHwnd != nullptr && a.hwnd == firstHwnd;
        const bool bFirst = firstHwnd != nullptr && b.hwnd == firstHwnd;
        if (aFirst != bFirst) {
            return aFirst;
        }
        return DistanceSqPointToRect(cursorPt, a.rect) < DistanceSqPointToRect(cursorPt, b.rect);
    });
    if (ordered.size() > kMaxPrefetchedWindows) {
        ordered.resize(kMaxPrefetchedWindows);
    }
    return ordered;
}

namespace {

// `region` minus `cover`: up to four rectangles appended to out (region itself when they
// do not overlap).
void SubtractRectInto(const RECT& region, const RECT& cover, std::vector<RECT>& out) {
    RECT inter{};
    if (!::IntersectRect(&inter, &region, &cover)) {
        out.push_back(region);
        return;
    }
    if (inter.top > region.top) {
        out.push_back(RECT{region.left, region.top, region.right, inter.top});
    }
    if (inter.bottom < region.bottom) {
        out.push_back(RECT{region.left, inter.bottom, region.right, region.bottom});
    }
    if (inter.left > region.left) {
        out.push_back(RECT{region.left, inter.top, inter.left, inter.bottom});
    }
    if (inter.right < region.right) {
        out.push_back(RECT{inter.right, inter.top, region.right, inter.bottom});
    }
}

}  // namespace

std::vector<WindowSnapRect> FilterOccludedWindows(const std::vector<WindowSnapRect>& windows,
                                                  const RECT& virtualRect) {
    std::vector<WindowSnapRect> kept;
    kept.reserve(windows.size());
    std::vector<RECT> visible;
    std::vector<RECT> next;
    for (size_t i = 0; i < windows.size(); ++i) {
        visible.clear();
        RECT clipped{};
        if (::IntersectRect(&clipped, &windows[i].rect, &virtualRect) && !IsEmpty(clipped)) {
            visible.push_back(clipped);
            for (size_t j = 0; j < i && !visible.empty(); ++j) {
                next.clear();
                for (const RECT& region : visible) {
                    SubtractRectInto(region, windows[j].rect, next);
                }
                visible.swap(next);
            }
        }
        if (!visible.empty()) {
            kept.push_back(windows[i]);
        }
    }
    return kept;
}

namespace {

// The cache applies the same preorder-shape rule as the snapshot lookups, plus the
// prefetch entry bounds (a cache entry must be able to resolve at least one point).
bool PrefetchSnapshotShapeUsable(const ElementSnapshot& snapshot) noexcept {
    const std::vector<SnapshotEntry>& e = snapshot.entries;
    if (e.size() < 2 || e.size() > kMaxPrefetchSnapshotEntries || e[0].parent != -1) {
        return false;
    }
    for (size_t i = 1; i < e.size(); ++i) {
        if (e[i].parent < 0 || e[i].parent >= static_cast<int>(i)) {
            return false;
        }
    }
    return true;
}

}  // namespace

bool PrefetchSnapshotCache::Put(HWND hwnd, const RECT& windowRect, ElementSnapshot snapshot) {
    if (!hwnd || IsEmpty(windowRect) || !PrefetchSnapshotShapeUsable(snapshot)) {
        return false;
    }
    size_t existingEntries = 0;
    bool replacing = false;
    for (const PrefetchedWindowSnapshot& item : items_) {
        if (item.hwnd == hwnd) {
            existingEntries = item.snapshot.entries.size();
            replacing = true;
            break;
        }
    }
    if (!replacing && items_.size() >= kMaxPrefetchedWindows) {
        return false;
    }
    if (totalEntries_ - existingEntries + snapshot.entries.size() > kMaxPrefetchCacheEntries) {
        return false;
    }
    PrefetchedWindowSnapshot entry;
    entry.hwnd = hwnd;
    entry.windowRect = windowRect;
    entry.snapshot = std::move(snapshot);
    if (replacing) {
        for (PrefetchedWindowSnapshot& item : items_) {
            if (item.hwnd == hwnd) {
                totalEntries_ -= item.snapshot.entries.size();
                item = std::move(entry);
                break;
            }
        }
    } else {
        items_.push_back(std::move(entry));
    }
    // Recompute the running total from the stored sizes so replacement accounting can
    // never drift from the vector contents.
    totalEntries_ = 0;
    for (const PrefetchedWindowSnapshot& item : items_) {
        totalEntries_ += item.snapshot.entries.size();
    }
    return true;
}

bool PrefetchSnapshotCache::Contains(HWND hwnd) const noexcept {
    return Find(hwnd) != nullptr;
}

const PrefetchedWindowSnapshot* PrefetchSnapshotCache::Find(HWND hwnd) const noexcept {
    for (const PrefetchedWindowSnapshot& item : items_) {
        if (item.hwnd == hwnd) {
            return &item;
        }
    }
    return nullptr;
}

ElementChain PrefetchSnapshotCache::BuildChain(HWND hwnd, POINT pt, const RECT& virtualRect,
                                              int minSizePx, bool includeSmallElements) const {
    const PrefetchedWindowSnapshot* item = Find(hwnd);
    if (!item) {
        return {};
    }
    return BuildElementChainFromSnapshot(item->windowRect, item->snapshot, pt, virtualRect, minSizePx,
                                         includeSmallElements);
}

void PrefetchSnapshotCache::Clear() noexcept {
    items_.clear();
    items_.shrink_to_fit();
    totalEntries_ = 0;
}

}  // namespace pellic
