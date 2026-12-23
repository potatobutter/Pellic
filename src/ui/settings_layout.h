#pragma once

// Pure layout and scroll math for the settings window. Positions are in DIPs;
// scroll functions take already-scaled pixel values so they stay DPI-agnostic.

#include <algorithm>

#include "core/hotkeys.h"

namespace pellic::settings_layout {

constexpr int kClientWidthDip = 500;
constexpr int kOuterPadXDip = 16;
constexpr int kOuterPadTopDip = 16;
constexpr int kOuterPadBottomDip = 16;
constexpr int kRowHeightDip = 46;
constexpr int kCardGapDip = 12;
constexpr int kCardPadXDip = 16;
constexpr int kCardRadiusDip = 10;
constexpr int kHotkeyRowDip = 34;
constexpr int kHotkeyCardPadDip = 6;
// Guide colour swatches: round, right-aligned in one row of the snapping card.
constexpr int kGuideSwatchSizeDip = 22;
constexpr int kGuideSwatchGapDip = 10;
// Language row (the last row of the general card): a three-item segmented control in the style of
// the gallery auto-hide row. The item is wide enough for "English" at 200 %.
constexpr int kLanguageSegmentCount = 3;
constexpr int kLanguageSegmentWidthDip = 58;
constexpr int kLanguageSegmentHeightDip = 26;
constexpr int kLanguageSegmentInsetDip = 3;
constexpr int kLanguageSegmentGapDip = 2;
constexpr int kSettingRowCount = 10;
constexpr int kWheelStepDip = 60;
constexpr int kWindowMarginDip = 12;

// Cards in display order: general (rows 0-4, row 4 is the interface language), saving (row 5),
// snapping (rows 6-8, nested sub-rows indented; row 9 is the guide colour), hotkeys (one row per
// action).
enum class Card { General, Saving, Snap, Hotkey };

// The packaged (Store) build cannot elevate, so it has no elevation row. Every row, card and
// content position below derives from IsSettingRowVisible: the rows after a hidden one move up
// and nothing is left behind. A hidden row has no position of its own; never draw or hit test it.
constexpr int kElevationRow = 0;

constexpr bool IsSettingRowVisible(int row, bool packaged) noexcept {
    return !(packaged && row == kElevationRow);
}

constexpr int CardFirstRow(Card card) noexcept {
    switch (card) {
        case Card::General: return 0;
        case Card::Saving: return 5;
        case Card::Snap: return 6;
        case Card::Hotkey: return 0;
    }
    return 0;
}

// Visible setting rows of `card` that come before `endRow`.
constexpr int VisibleRowsBefore(Card card, int endRow, bool packaged) noexcept {
    int count = 0;
    for (int row = CardFirstRow(card); row < endRow; ++row) {
        count += IsSettingRowVisible(row, packaged) ? 1 : 0;
    }
    return count;
}

constexpr int CardRowCount(Card card, bool packaged = false) noexcept {
    switch (card) {
        case Card::General: return VisibleRowsBefore(card, CardFirstRow(Card::Saving), packaged);
        case Card::Saving: return VisibleRowsBefore(card, CardFirstRow(Card::Snap), packaged);
        case Card::Snap: return VisibleRowsBefore(card, kSettingRowCount, packaged);
        case Card::Hotkey: return kHotkeyActionCount;
    }
    return 0;
}

constexpr int CardHeightDip(Card card, bool packaged = false) noexcept {
    if (card == Card::Hotkey) {
        return kHotkeyActionCount * kHotkeyRowDip + 2 * kHotkeyCardPadDip;
    }
    return CardRowCount(card, packaged) * kRowHeightDip;
}

constexpr int CardTopDip(Card card, bool packaged = false) noexcept {
    const int kGeneral = kOuterPadTopDip;
    const int kSaving = kGeneral + CardHeightDip(Card::General, packaged) + kCardGapDip;
    const int kSnap = kSaving + CardHeightDip(Card::Saving, packaged) + kCardGapDip;
    const int kHotkey = kSnap + CardHeightDip(Card::Snap, packaged) + kCardGapDip;
    switch (card) {
        case Card::General: return kGeneral;
        case Card::Saving: return kSaving;
        case Card::Snap: return kSnap;
        case Card::Hotkey: return kHotkey;
    }
    return kOuterPadTopDip;
}

constexpr Card CardForSettingRow(int row) noexcept {
    if (row <= 4) return Card::General;
    if (row == 5) return Card::Saving;
    return Card::Snap;
}

// Top of a visible setting row (0..kSettingRowCount-1) in content coordinates.
constexpr int SettingRowTopDip(int row, bool packaged = false) noexcept {
    const Card card = CardForSettingRow(row);
    return CardTopDip(card, packaged) + VisibleRowsBefore(card, row, packaged) * kRowHeightDip;
}

// A divider separates a visible row from the visible row above it in the same card.
constexpr bool HasRowDivider(int row, bool packaged = false) noexcept {
    return IsSettingRowVisible(row, packaged) &&
           VisibleRowsBefore(CardForSettingRow(row), row, packaged) > 0;
}

struct SwatchRect {
    int left;
    int top;
    int right;
    int bottom;
};

// Swatch `index` of `count` in a right-aligned row that is vertically centred in the row band
// [rowTop, rowTop + rowHeight). All arguments must share one unit (the caller scales the DIP
// metrics to pixels first); the last swatch ends exactly at `right`, and `index` is clamped.
inline SwatchRect SwatchRectIn(
    int rowTop,
    int rowHeight,
    int right,
    int index,
    int count,
    int size,
    int gap) noexcept {
    if (count <= 0 || size <= 0) {
        return SwatchRect{right, rowTop, right, rowTop};
    }
    const int total = count * size + (count - 1) * (std::max)(0, gap);
    const int clampedIndex = (std::clamp)(index, 0, count - 1);
    const int left = right - total + clampedIndex * (size + (std::max)(0, gap));
    const int top = rowTop + (rowHeight - size) / 2;
    return SwatchRect{left, top, left + size, top + size};
}

// Segmented control (the gallery auto-hide row and the language row): the right-aligned track
// holding `count` items, centred in the row band [rowTop, rowTop + rowHeight). All arguments must
// share one unit (the caller scales the DIP metrics to pixels first); the last item ends exactly at
// `right`. The item rects come from SegmentItemIn, which clamps its index, so a stale hit index
// cannot step outside the track.
inline SwatchRect SegmentTrackIn(
    int rowTop,
    int rowHeight,
    int right,
    int count,
    int itemWidth,
    int itemHeight,
    int gap,
    int inset) noexcept {
    if (count <= 0 || itemWidth <= 0 || itemHeight <= 0) {
        return SwatchRect{right, rowTop, right, rowTop};
    }
    const int trackW = inset * 2 + count * itemWidth + (count - 1) * (std::max)(0, gap);
    const int trackH = inset * 2 + itemHeight;
    const int left = right - trackW;
    const int top = rowTop + (rowHeight - trackH) / 2;
    return SwatchRect{left, top, left + trackW, top + trackH};
}

inline SwatchRect SegmentItemIn(
    const SwatchRect& track,
    int index,
    int count,
    int itemWidth,
    int itemHeight,
    int gap,
    int inset) noexcept {
    if (count <= 0 || itemWidth <= 0 || itemHeight <= 0) {
        return SwatchRect{track.left, track.top, track.left, track.top};
    }
    const int clampedIndex = (std::clamp)(index, 0, count - 1);
    const int left = track.left + inset + clampedIndex * (itemWidth + (std::max)(0, gap));
    const int top = track.top + inset;
    return SwatchRect{left, top, left + itemWidth, top + itemHeight};
}

constexpr int HotkeyRowTopDip(int index, bool packaged = false) noexcept {
    return CardTopDip(Card::Hotkey, packaged) + kHotkeyCardPadDip + index * kHotkeyRowDip;
}

constexpr int ContentHeightDip(bool packaged = false) noexcept {
    return CardTopDip(Card::Hotkey, packaged) + CardHeightDip(Card::Hotkey) + kOuterPadBottomDip;
}

// --- Scroll math (pixels) ---

inline int MaxScrollPx(int contentPx, int viewportPx) noexcept {
    return (std::max)(0, contentPx - viewportPx);
}

inline int ClampScrollPx(int requestedPx, int contentPx, int viewportPx) noexcept {
    return (std::clamp)(requestedPx, 0, MaxScrollPx(contentPx, viewportPx));
}

// Scale a scroll offset across a DPI change so the same content stays in view.
inline int RescaleScrollPx(int scrollPx, int oldScaleDip, int newScaleDip) noexcept {
    if (oldScaleDip <= 0) return scrollPx;
    return scrollPx * newScaleDip / oldScaleDip;
}

// Thumb size for a track of trackPx showing viewportPx of contentPx (at least minPx).
inline int ScrollThumbSizePx(int trackPx, int contentPx, int viewportPx, int minPx) noexcept {
    if (trackPx <= 0 || contentPx <= 0 || viewportPx >= contentPx) {
        return (std::max)(0, trackPx);
    }
    const int size = viewportPx * trackPx / contentPx;
    return (std::clamp)(size, (std::min)(minPx, trackPx), trackPx);
}

inline int ScrollThumbTopPx(int trackTopPx, int trackPx, int contentPx, int viewportPx, int scrollPx, int minPx) noexcept {
    const int thumb = ScrollThumbSizePx(trackPx, contentPx, viewportPx, minPx);
    const int travel = trackPx - thumb;
    const int maxScroll = MaxScrollPx(contentPx, viewportPx);
    if (travel <= 0 || maxScroll <= 0) {
        return trackTopPx;
    }
    const int clamped = ClampScrollPx(scrollPx, contentPx, viewportPx);
    return trackTopPx + clamped * travel / maxScroll;
}

// Inverse of ScrollThumbTopPx: scroll offset that puts the thumb top at thumbTopPx.
inline int ScrollForThumbTopPx(int trackTopPx, int trackPx, int contentPx, int viewportPx, int thumbTopPx, int minPx) noexcept {
    const int thumb = ScrollThumbSizePx(trackPx, contentPx, viewportPx, minPx);
    const int travel = trackPx - thumb;
    const int maxScroll = MaxScrollPx(contentPx, viewportPx);
    if (travel <= 0 || maxScroll <= 0) {
        return 0;
    }
    const int clampedTop = (std::clamp)(thumbTopPx, trackTopPx, trackTopPx + travel);
    return (clampedTop - trackTopPx) * maxScroll / travel;
}

// Largest window extent that fits a work area with a margin on both sides.
// desiredPx is the wanted full-window size; the result never exceeds the work area.
inline int FitWindowExtentPx(int desiredPx, int workPx, int marginPx) noexcept {
    const int avail = workPx - 2 * (std::max)(0, marginPx);
    if (avail <= 0) {
        return (std::max)(1, workPx);
    }
    return (std::min)(desiredPx, avail);
}

}  // namespace pellic::settings_layout
