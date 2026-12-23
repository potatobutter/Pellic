#include "ui/settings_window.h"

#include <windows.h>
#include <objidl.h>
#include <gdiplus.h>
#include <windowsx.h>

#include <algorithm>
#include <array>
#include <cmath>
#include <cstdint>
#include <string>
#include <optional>
#include <utility>

#include "core/package_identity.h"
#include "core/gdiplus_scope.h"
#include "core/guide_color.h"
#include "core/hotkeys.h"
#include "core/image_buffer.h"
#include "core/ui_text.h"
#include "ui/settings_layout.h"
#include "ui/theme.h"
#include "util/win_utils.h"

namespace pellic {

namespace {

using namespace settings_layout;

constexpr wchar_t kSettingsWindowClass[] = L"Pellic_Settings_Wnd";
constexpr DWORD kWindowStyle =
    WS_OVERLAPPED | WS_CAPTION | WS_SYSMENU | WS_THICKFRAME | WS_CLIPCHILDREN;

constexpr int kToggleWidthDip = 44;
constexpr int kToggleHeightDip = 24;
constexpr int kToggleKnobInsetDip = 3;

constexpr int kPillWidthDip = 52;
constexpr int kPillTextPadDip = 16;
constexpr int kPillHeightDip = 22;
constexpr int kPillGapDip = 10;

// Shortcut block: one card under the setting rows, one compact row per action.
constexpr int kHotkeyFieldWidthDip = 150;
constexpr int kHotkeyFieldHeightDip = 24;
constexpr int kHotkeyResetSizeDip = 24;
constexpr int kHotkeyResetGapDip = 6;
constexpr int kScrollbarWidthDip = 6;
constexpr int kScrollbarInsetDip = 4;
constexpr int kScrollbarMinThumbDip = 24;

constexpr UINT_PTR kTimerFeedbackExpire = 1;
constexpr UINT_PTR kTimerCaptureTimeout = 2;
constexpr UINT kFeedbackMs = 1800;
constexpr UINT kCaptureTimeoutMs = 10000;

constexpr std::array<UiTextId, kHotkeyActionCount> kHotkeyLabelIds = {
    UiTextId::SettingsHotkeyCaptureRegion,
    UiTextId::SettingsHotkeyCaptureActiveDisplay,
    UiTextId::SettingsHotkeyCaptureAllDisplays,
    UiTextId::SettingsHotkeyRecordRegion,
    UiTextId::SettingsHotkeyRecordActiveDisplay,
    UiTextId::SettingsHotkeyRecordAllDisplays,
};

constexpr int kSegmentCount = 4;
constexpr int kSegmentItemWidthDip = 42;
constexpr int kSegmentHeightDip = 26;
constexpr int kSegmentInsetDip = 3;
constexpr int kSegmentGapDip = 2;

constexpr std::array<uint32_t, kSegmentCount> kAutoHideValuesMs = {5000u, 7000u, 10000u, 0u};
constexpr std::array<UiTextId, kSegmentCount> kAutoHideLabelIds = {
    UiTextId::SettingsAutoHide5s,
    UiTextId::SettingsAutoHide7s,
    UiTextId::SettingsAutoHide10s,
    UiTextId::SettingsAutoHideOff,
};

// Language row: `auto` follows the Windows display language, `ja` and `en` force one.
constexpr std::array<UiLanguagePreference, kLanguageSegmentCount> kLanguageValues = {
    UiLanguagePreference::Auto,
    UiLanguagePreference::Japanese,
    UiLanguagePreference::English,
};

// A language names itself: 「日本語」 and "English" read the same in both interface languages, so only
// "Auto" comes from the translated table.
const wchar_t* LanguageSegmentLabel(int index) noexcept {
    if (index == 0) {
        return UiText(UiTextId::SettingsLanguageAuto);
    }
    return index == 1 ? L"\u65e5\u672c\u8a9e" : L"English";
}

// One segmented control: the setting row it sits in, its item count and its DIP metrics.
struct SegmentMetrics {
    int row;
    int count;
    int itemWidthDip;
    int itemHeightDip;
    int gapDip;
    int insetDip;
};

constexpr SegmentMetrics kAutoHideSegments{
    2, kSegmentCount, kSegmentItemWidthDip, kSegmentHeightDip, kSegmentGapDip, kSegmentInsetDip};
constexpr SegmentMetrics kLanguageSegments{
    4,
    kLanguageSegmentCount,
    kLanguageSegmentWidthDip,
    kLanguageSegmentHeightDip,
    kLanguageSegmentGapDip,
    kLanguageSegmentInsetDip};

enum class HitControl {
    None = 0,
    ElevationToggle,
    AutoHideSeg0,
    AutoHideSeg1,
    AutoHideSeg2,
    AutoHideSeg3,
    LanguageSeg0,
    LanguageSeg1,
    LanguageSeg2,
    StartupToggle,
    GalleryAutoShowToggle,
    LosslessToggle,
    SnapEnabledToggle,
    SnapRegionsToggle,
    SmallElementsToggle,
    GuideSwatch0,
    GuideSwatch1,
    GuideSwatch2,
    GuideSwatch3,
    GuideSwatch4,
    GuideSwatch5,
    GuideSwatch6,
    HotkeyField0,
    HotkeyField1,
    HotkeyField2,
    HotkeyField3,
    HotkeyField4,
    HotkeyField5,
    HotkeyReset0,
    HotkeyReset1,
    HotkeyReset2,
    HotkeyReset3,
    HotkeyReset4,
    HotkeyReset5,
};

bool IsHotkeyFieldControl(HitControl ctrl) noexcept {
    return ctrl >= HitControl::HotkeyField0 && ctrl <= HitControl::HotkeyField5;
}

bool IsHotkeyResetControl(HitControl ctrl) noexcept {
    return ctrl >= HitControl::HotkeyReset0 && ctrl <= HitControl::HotkeyReset5;
}

HitControl HotkeyFieldControl(int index) noexcept {
    return static_cast<HitControl>(static_cast<int>(HitControl::HotkeyField0) + index);
}

HitControl HotkeyResetControl(int index) noexcept {
    return static_cast<HitControl>(static_cast<int>(HitControl::HotkeyReset0) + index);
}

int HotkeyIndexFromControl(HitControl ctrl) noexcept {
    return IsHotkeyFieldControl(ctrl)
        ? static_cast<int>(ctrl) - static_cast<int>(HitControl::HotkeyField0)
        : static_cast<int>(ctrl) - static_cast<int>(HitControl::HotkeyReset0);
}

bool IsSegmentControl(HitControl ctrl) noexcept {
    return ctrl >= HitControl::AutoHideSeg0 && ctrl <= HitControl::AutoHideSeg3;
}

int SegmentIndexFromControl(HitControl ctrl) noexcept {
    return static_cast<int>(ctrl) - static_cast<int>(HitControl::AutoHideSeg0);
}

HitControl ControlFromSegmentIndex(int idx) noexcept {
    return static_cast<HitControl>(static_cast<int>(HitControl::AutoHideSeg0) + idx);
}

bool IsLanguageSegmentControl(HitControl ctrl) noexcept {
    return ctrl >= HitControl::LanguageSeg0 && ctrl <= HitControl::LanguageSeg2;
}

int LanguageSegmentIndexFromControl(HitControl ctrl) noexcept {
    return static_cast<int>(ctrl) - static_cast<int>(HitControl::LanguageSeg0);
}

HitControl ControlFromLanguageSegmentIndex(int idx) noexcept {
    return static_cast<HitControl>(static_cast<int>(HitControl::LanguageSeg0) + idx);
}

static_assert(kGuideColorModeCount == 7, "one guide swatch hit control per preset");

bool IsGuideSwatchControl(HitControl ctrl) noexcept {
    return ctrl >= HitControl::GuideSwatch0 && ctrl <= HitControl::GuideSwatch6;
}

int GuideSwatchIndexFromControl(HitControl ctrl) noexcept {
    return static_cast<int>(ctrl) - static_cast<int>(HitControl::GuideSwatch0);
}

HitControl ControlFromGuideSwatchIndex(int idx) noexcept {
    return static_cast<HitControl>(static_cast<int>(HitControl::GuideSwatch0) + idx);
}

void ComputeWindowSizeForClient(int clientW, int clientH, UINT dpi, int& outWinW, int& outWinH) noexcept {
    RECT rc{0, 0, clientW, clientH};
    if (::AdjustWindowRectExForDpi(&rc, kWindowStyle, FALSE, 0, dpi)) {
        outWinW = rc.right - rc.left;
        outWinH = rc.bottom - rc.top;
    } else {
        outWinW = clientW;
        outWinH = clientH;
    }
}

void DrawToggleSwitch(
    Gdiplus::Graphics& g,
    const Gdiplus::RectF& rect,
    bool checked,
    bool hovered,
    bool pressed,
    float dpiScale,
    bool disabled = false) {
    const float radius = rect.Height * 0.5f;
    Gdiplus::GraphicsPath trackPath;
    theme::AddRoundedRect(trackPath, rect, radius);

    Gdiplus::Color trackFill;
    Gdiplus::Color trackBorder;
    if (checked) {
        if (pressed) {
            trackFill = theme::ToGdiplusColor(theme::RgbHex(0x25, 0x63, 0xEB));
        } else if (hovered) {
            trackFill = theme::ToGdiplusColor(theme::kAccentHover);
        } else {
            trackFill = theme::ToGdiplusColor(theme::kAccent);
        }
        trackBorder = trackFill;
    } else {
        if (pressed) {
            trackFill = theme::ToGdiplusColor(theme::RgbHex(0x36, 0x3F, 0x52));
        } else if (hovered) {
            trackFill = theme::ToGdiplusColor(theme::RgbHex(0x30, 0x38, 0x48));
        } else {
            trackFill = theme::ToGdiplusColor(theme::RgbHex(0x26, 0x2C, 0x38));
        }
        trackBorder = theme::ToGdiplusColor(theme::RgbHex(0x3D, 0x46, 0x58));
    }
    if (disabled) {
        // Nested snap toggle whose parent is off: dimmed track regardless of its value,
        // knob still shows the stored setting.
        trackFill = theme::ToGdiplusColor(theme::RgbHex(0x1E, 0x24, 0x30));
        trackBorder = theme::ToGdiplusColor(theme::RgbHex(0x3D, 0x46, 0x58));
    }

    Gdiplus::SolidBrush fillBrush(trackFill);
    g.FillPath(&fillBrush, &trackPath);

    if (!checked) {
        Gdiplus::Pen borderPen(trackBorder, 1.0f * dpiScale);
        g.DrawPath(&borderPen, &trackPath);
    }

    const float inset = static_cast<float>(kToggleKnobInsetDip) * dpiScale;
    const float knobSize = rect.Height - inset * 2.0f;
    const float knobX = checked ? (rect.X + rect.Width - inset - knobSize) : (rect.X + inset);
    const float knobY = rect.Y + inset;

    Gdiplus::SolidBrush shadowBrush(Gdiplus::Color(48, 0, 0, 0));
    g.FillEllipse(&shadowBrush, knobX, knobY + 1.0f * dpiScale, knobSize, knobSize);

    Gdiplus::SolidBrush knobBrush(theme::ToGdiplusColor(theme::RgbHex(0xF8, 0xFA, 0xFC)));
    g.FillEllipse(&knobBrush, knobX, knobY, knobSize, knobSize);
}

}  // namespace

struct SettingsWindow::Impl {
    SettingsWindow* owner = nullptr;
    HINSTANCE hInst = nullptr;
    HWND hwnd = nullptr;
    SettingsCallbacks callbacks;
    AppSettings settings;
    bool isCurrentlyElevated = false;
    // Resolved when the window is created; selects the layout without the elevation row.
    bool packaged = false;
    // Windows accent resolved once when the window opens, for the `system` swatch fill.
    GuideColors systemGuideColors = DefaultGuideColors();

    float dpiScale = 1.0f;
    int clientW = 0;
    int clientH = 0;

    std::optional<GdiplusScope> gdipScope;
    ImageBuffer backBuffer;

    UniqueHFont fontLabel;
    UniqueHFont fontPill;
    UniqueHFont fontSegment;
    // Width of the elevation status pill: the fixed DIP width unless the language needs more.
    int pillWidthPx = 0;

    HitControl hoveredControl = HitControl::None;
    HitControl pressedControl = HitControl::None;
    bool trackingMouseLeave = false;
    bool releasing = false;

    // Scroll state (pixels). All content rects are in unscrolled coordinates;
    // rendering translates by -scrollPx and hit testing adds it back.
    int scrollPx = 0;
    int wheelRemainder = 0;
    bool scrollbarDragging = false;
    bool scrollbarHovered = false;
    int scrollbarGrabOffsetPx = 0;

    int captureIndex = -1;       // shortcut field waiting for a key combination
    int feedbackIndex = -1;      // field showing a refusal message
    const wchar_t* feedbackText = nullptr;

    int Scale(int dip) const noexcept {
        return ScaleDip(dip, dpiScale);
    }

    float ScaleF(int dip) const noexcept {
        return static_cast<float>(dip) * dpiScale;
    }

    static bool RegisterWindowClass(HINSTANCE inst) noexcept {
        WNDCLASSEXW existing{};
        existing.cbSize = sizeof(existing);
        if (::GetClassInfoExW(inst, kSettingsWindowClass, &existing)) {
            return true;
        }

        WNDCLASSEXW wc{};
        wc.cbSize = sizeof(wc);
        wc.style = CS_HREDRAW | CS_VREDRAW;
        wc.lpfnWndProc = &Impl::StaticWndProc;
        wc.hInstance = inst;
        wc.hCursor = ::LoadCursorW(nullptr, IDC_ARROW);
        wc.hbrBackground = nullptr;
        wc.lpszClassName = kSettingsWindowClass;

        if (::RegisterClassExW(&wc) != 0) {
            return true;
        }
        return ::GetLastError() == ERROR_CLASS_ALREADY_EXISTS;
    }

    static LRESULT CALLBACK StaticWndProc(HWND window, UINT msg, WPARAM wParam, LPARAM lParam) {
        if (msg == WM_NCCREATE) {
            auto* cs = reinterpret_cast<CREATESTRUCTW*>(lParam);
            auto* self = static_cast<Impl*>(cs->lpCreateParams);
            if (self) {
                self->hwnd = window;
                ::SetWindowLongPtrW(window, GWLP_USERDATA, reinterpret_cast<LONG_PTR>(self));
            }
            return TRUE;
        }

        auto* self = reinterpret_cast<Impl*>(::GetWindowLongPtrW(window, GWLP_USERDATA));
        if (!self) {
            return ::DefWindowProcW(window, msg, wParam, lParam);
        }

        if (msg == WM_NCDESTROY) {
            ::SetWindowLongPtrW(window, GWLP_USERDATA, 0);
            self->hwnd = nullptr;
            return ::DefWindowProcW(window, msg, wParam, lParam);
        }

        return self->HandleMessage(msg, wParam, lParam);
    }

    void RecreateFonts() noexcept {
        fontLabel = theme::CreateUiFont(dpiScale, 13, FW_MEDIUM);
        fontPill = theme::CreateUiFont(dpiScale, 11, FW_SEMIBOLD);
        fontSegment = theme::CreateUiFont(dpiScale, 12, FW_MEDIUM);
        pillWidthPx = MeasurePillWidth();
    }

    // The status pill keeps its fixed width in Japanese and grows just enough for the English
    // "Standard"/"Admin" labels, so neither language is clipped at any DPI scale.
    int MeasurePillWidth() const noexcept {
        if (!fontPill) {
            return Scale(kPillWidthDip);
        }
        UniqueHDC dc(::CreateCompatibleDC(nullptr));
        if (!dc) {
            return Scale(kPillWidthDip);
        }
        HGDIOBJ previous = ::SelectObject(dc.get(), fontPill.get());
        int widest = 0;
        for (const UiTextId id : {UiTextId::SettingsStatusElevated, UiTextId::SettingsStatusStandard}) {
            const wchar_t* text = UiText(id);
            SIZE size{};
            if (::GetTextExtentPoint32W(dc.get(), text, static_cast<int>(::wcslen(text)), &size)) {
                widest = (std::max)(widest, static_cast<int>(size.cx));
            }
        }
        ::SelectObject(dc.get(), previous);
        return (std::max)(Scale(kPillWidthDip), widest + Scale(kPillTextPadDip));
    }

    void Invalidate() noexcept {
        if (hwnd && ::IsWindow(hwnd)) {
            ::InvalidateRect(hwnd, nullptr, FALSE);
        }
    }

    // The interface language changed under this window: rebuild the fonts and the measured status
    // pill, retitle it, drop a refusal message that was worded in the old language and repaint.
    // Nothing else here caches a string, so the rows redraw in the new language immediately.
    void ApplyLanguage() {
        RecreateFonts();
        feedbackIndex = -1;
        feedbackText = nullptr;
        if (hwnd && ::IsWindow(hwnd)) {
            ::SetWindowTextW(hwnd, UiText(UiTextId::SettingsTitle));
        }
        Invalidate();
    }

    void ArmMouseLeaveTracking() noexcept {
        if (trackingMouseLeave || !hwnd) {
            return;
        }
        TRACKMOUSEEVENT tme{};
        tme.cbSize = sizeof(tme);
        tme.dwFlags = TME_LEAVE;
        tme.hwndTrack = hwnd;
        if (::TrackMouseEvent(&tme)) {
            trackingMouseLeave = true;
        }
    }

    int ContentHeightPx() const noexcept {
        return Scale(ContentHeightDip(packaged));
    }

    int MaxScrollPxNow() const noexcept {
        return settings_layout::MaxScrollPx(ContentHeightPx(), clientH);
    }

    void ClampScroll() noexcept {
        scrollPx = settings_layout::ClampScrollPx(scrollPx, ContentHeightPx(), clientH);
    }

    // Keep the window inside its monitor's work area (with the layout margin)
    // after a DPI change moves it to another display.
    void ClampWindowToWorkArea() noexcept {
        if (!hwnd || !::IsWindow(hwnd)) {
            return;
        }
        HMONITOR monitor = ::MonitorFromWindow(hwnd, MONITOR_DEFAULTTONEAREST);
        MONITORINFO mi{};
        mi.cbSize = sizeof(mi);
        if (!monitor || !::GetMonitorInfoW(monitor, &mi)) {
            return;
        }
        RECT win{};
        if (!::GetWindowRect(hwnd, &win)) {
            return;
        }
        const int margin = Scale(kWindowMarginDip);
        const int workW = mi.rcWork.right - mi.rcWork.left;
        const int workH = mi.rcWork.bottom - mi.rcWork.top;
        int w = win.right - win.left;
        int h = win.bottom - win.top;
        w = settings_layout::FitWindowExtentPx(w, workW, margin);
        h = settings_layout::FitWindowExtentPx(h, workH, margin);
        const int x = (std::clamp)(
            win.left, mi.rcWork.left + margin, (std::max)(mi.rcWork.left + margin, mi.rcWork.right - margin - w));
        const int y = (std::clamp)(
            win.top, mi.rcWork.top + margin, (std::max)(mi.rcWork.top + margin, mi.rcWork.bottom - margin - h));
        if (x != win.left || y != win.top || w != win.right - win.left || h != win.bottom - win.top) {
            ::SetWindowPos(hwnd, nullptr, x, y, w, h, SWP_NOZORDER | SWP_NOACTIVATE);
        }
    }

    void SetScrollPx(int requestedPx) noexcept {
        const int clamped = settings_layout::ClampScrollPx(requestedPx, ContentHeightPx(), clientH);
        if (clamped != scrollPx) {
            scrollPx = clamped;
            Invalidate();
        }
    }

    bool ScrollbarVisible() const noexcept {
        return MaxScrollPxNow() > 0;
    }

    RECT GetScrollbarTrackRect() const noexcept {
        const int w = Scale(kScrollbarWidthDip);
        const int inset = Scale(kScrollbarInsetDip);
        const int top = Scale(kScrollbarInsetDip);
        const int h = (std::max)(0, clientH - top - Scale(kScrollbarInsetDip));
        const int right = clientW - inset;
        return RECT{right - w, top, right, top + h};
    }

    int ScrollbarMinThumbPx() const noexcept {
        return Scale(kScrollbarMinThumbDip);
    }

    RECT GetScrollbarThumbRect() const noexcept {
        const RECT track = GetScrollbarTrackRect();
        const int trackH = track.bottom - track.top;
        const int thumbH =
            settings_layout::ScrollThumbSizePx(trackH, ContentHeightPx(), clientH, ScrollbarMinThumbPx());
        const int thumbTop = settings_layout::ScrollThumbTopPx(
            track.top, trackH, ContentHeightPx(), clientH, scrollPx, ScrollbarMinThumbPx());
        return RECT{track.left, thumbTop, track.right, thumbTop + thumbH};
    }

    // All rects below are in unscrolled content coordinates.
    RECT GetCardRect(settings_layout::Card card) const noexcept {
        const int padX = Scale(kOuterPadXDip);
        const int top = Scale(settings_layout::CardTopDip(card, packaged));
        const int cardH = Scale(settings_layout::CardHeightDip(card, packaged));
        return RECT{padX, top, (std::max)(padX + 1, clientW - padX), top + cardH};
    }

    RECT GetRowRect(int rowIndex) const noexcept {
        const RECT card = GetCardRect(CardForSettingRow(rowIndex));
        const int top = Scale(SettingRowTopDip(rowIndex, packaged));
        const int rowH = Scale(kRowHeightDip);
        return RECT{card.left, top, card.right, top + rowH};
    }

    RECT GetToggleRectForRow(int rowIndex) const noexcept {
        const RECT row = GetRowRect(rowIndex);
        const int toggleW = Scale(kToggleWidthDip);
        const int toggleH = Scale(kToggleHeightDip);
        const int right = row.right - Scale(kCardPadXDip);
        const int left = right - toggleW;
        const int top = row.top + ((row.bottom - row.top) - toggleH) / 2;
        return RECT{left, top, right, top + toggleH};
    }

    RECT GetStatusPillRect() const noexcept {
        const RECT card = GetRowRect(0);
        const RECT toggle = GetToggleRectForRow(0);
        const int pillW = pillWidthPx > 0 ? pillWidthPx : Scale(kPillWidthDip);
        const int pillH = Scale(kPillHeightDip);
        const int right = toggle.left - Scale(kPillGapDip);
        const int left = right - pillW;
        const int top = card.top + ((card.bottom - card.top) - pillH) / 2;
        return RECT{left, top, right, top + pillH};
    }

    RECT GetSegmentTrackRect(const SegmentMetrics& metrics) const noexcept {
        const RECT row = GetRowRect(metrics.row);
        const settings_layout::SwatchRect track = settings_layout::SegmentTrackIn(
            row.top,
            row.bottom - row.top,
            row.right - Scale(kCardPadXDip),
            metrics.count,
            Scale(metrics.itemWidthDip),
            Scale(metrics.itemHeightDip),
            Scale(metrics.gapDip),
            Scale(metrics.insetDip));
        return RECT{track.left, track.top, track.right, track.bottom};
    }

    RECT GetSegmentItemRect(const SegmentMetrics& metrics, int index) const noexcept {
        const RECT trackRc = GetSegmentTrackRect(metrics);
        const settings_layout::SwatchRect item = settings_layout::SegmentItemIn(
            settings_layout::SwatchRect{trackRc.left, trackRc.top, trackRc.right, trackRc.bottom},
            index,
            metrics.count,
            Scale(metrics.itemWidthDip),
            Scale(metrics.itemHeightDip),
            Scale(metrics.gapDip),
            Scale(metrics.insetDip));
        return RECT{item.left, item.top, item.right, item.bottom};
    }

    RECT GetGuideSwatchRect(int index) const noexcept {
        const RECT row = GetRowRect(9);
        const settings_layout::SwatchRect rc = settings_layout::SwatchRectIn(
            row.top,
            row.bottom - row.top,
            row.right - Scale(kCardPadXDip),
            index,
            kGuideColorModeCount,
            Scale(kGuideSwatchSizeDip),
            Scale(kGuideSwatchGapDip));
        return RECT{rc.left, rc.top, rc.right, rc.bottom};
    }

    RECT GetHotkeyCardRect() const noexcept {
        return GetCardRect(settings_layout::Card::Hotkey);
    }

    RECT GetHotkeyRowRect(int index) const noexcept {
        const RECT card = GetHotkeyCardRect();
        const int top = card.top + Scale(kHotkeyCardPadDip) + index * Scale(kHotkeyRowDip);
        return RECT{card.left, top, card.right, top + Scale(kHotkeyRowDip)};
    }

    RECT GetHotkeyResetRect(int index) const noexcept {
        const RECT row = GetHotkeyRowRect(index);
        const int size = Scale(kHotkeyResetSizeDip);
        const int right = row.right - Scale(kCardPadXDip) + Scale(4);
        const int top = row.top + ((row.bottom - row.top) - size) / 2;
        return RECT{right - size, top, right, top + size};
    }

    RECT GetHotkeyFieldRect(int index) const noexcept {
        const RECT row = GetHotkeyRowRect(index);
        const RECT reset = GetHotkeyResetRect(index);
        const int w = Scale(kHotkeyFieldWidthDip);
        const int h = Scale(kHotkeyFieldHeightDip);
        const int right = reset.left - Scale(kHotkeyResetGapDip);
        const int top = row.top + ((row.bottom - row.top) - h) / 2;
        return RECT{right - w, top, right, top + h};
    }

    bool HotkeyIsDefault(int index) const noexcept {
        const HotkeyAction action = HotkeyActionAt(index);
        return settings.hotkeys[action] == DefaultHotkey(action);
    }

    // x/y are client (viewport) coordinates; content rects are unscrolled.
    HitControl HitTestControl(int x, int y) const noexcept {
        const POINT pt{x, y + scrollPx};

        for (int i = 0; i < kHotkeyActionCount; ++i) {
            const RECT field = GetHotkeyFieldRect(i);
            if (::PtInRect(&field, pt)) {
                return HotkeyFieldControl(i);
            }
            const RECT reset = GetHotkeyResetRect(i);
            if (!HotkeyIsDefault(i) && ::PtInRect(&reset, pt)) {
                return HotkeyResetControl(i);
            }
        }

        const RECT elevToggle = GetToggleRectForRow(kElevationRow);
        if (IsSettingRowVisible(kElevationRow, packaged) && ::PtInRect(&elevToggle, pt)) {
            return HitControl::ElevationToggle;
        }

        const RECT galleryAutoShowToggle = GetToggleRectForRow(1);
        if (::PtInRect(&galleryAutoShowToggle, pt)) {
            return HitControl::GalleryAutoShowToggle;
        }

        // The auto-hide segments are inert (not hit-tested at all) while auto-show is off.
        if (settings.galleryAutoShow) {
            for (int i = 0; i < kSegmentCount; ++i) {
                const RECT segRc = GetSegmentItemRect(kAutoHideSegments, i);
                if (::PtInRect(&segRc, pt)) {
                    return ControlFromSegmentIndex(i);
                }
            }
        }

        const RECT startupToggle = GetToggleRectForRow(3);
        if (::PtInRect(&startupToggle, pt)) {
            return HitControl::StartupToggle;
        }

        for (int i = 0; i < kLanguageSegmentCount; ++i) {
            const RECT segRc = GetSegmentItemRect(kLanguageSegments, i);
            if (::PtInRect(&segRc, pt)) {
                return ControlFromLanguageSegmentIndex(i);
            }
        }

        const RECT losslessToggle = GetToggleRectForRow(5);
        if (::PtInRect(&losslessToggle, pt)) {
            return HitControl::LosslessToggle;
        }

        const RECT snapToggle = GetToggleRectForRow(6);
        if (::PtInRect(&snapToggle, pt)) {
            return HitControl::SnapEnabledToggle;
        }

        // Nested snap toggles are inert (not hit-tested at all) while a parent is off.
        if (settings.snapEnabled) {
            const RECT snapRegionsToggle = GetToggleRectForRow(7);
            if (::PtInRect(&snapRegionsToggle, pt)) {
                return HitControl::SnapRegionsToggle;
            }
            if (settings.snapRegions) {
                const RECT smallElementsToggle = GetToggleRectForRow(8);
                if (::PtInRect(&smallElementsToggle, pt)) {
                    return HitControl::SmallElementsToggle;
                }
            }
        }

        for (int i = 0; i < kGuideColorModeCount; ++i) {
            const RECT swatch = GetGuideSwatchRect(i);
            if (::PtInRect(&swatch, pt)) {
                return ControlFromGuideSwatchIndex(i);
            }
        }

        return HitControl::None;
    }

    void NotifySettingsChanged() {
        auto changedCb = callbacks.onSettingsChanged;
        if (changedCb) {
            const AppSettings updated = settings;
            changedCb(updated);
        }
    }

    void BeginKeyCapture(int index) {
        if (!hwnd) {
            return;
        }
        captureIndex = index;
        feedbackIndex = -1;
        feedbackText = nullptr;
        if (callbacks.onKeyCaptureChanged) {
            callbacks.onKeyCaptureChanged(hwnd);
        }
        ::SetTimer(hwnd, kTimerCaptureTimeout, kCaptureTimeoutMs, nullptr);
        Invalidate();
    }

    // Releases the keyboard hook's routing; safe to call when no capture is active.
    void EndKeyCapture() {
        if (captureIndex < 0) {
            return;
        }
        captureIndex = -1;
        if (hwnd) {
            ::KillTimer(hwnd, kTimerCaptureTimeout);
        }
        if (callbacks.onKeyCaptureChanged) {
            callbacks.onKeyCaptureChanged(nullptr);
        }
        Invalidate();
    }

    void ShowFeedback(int index, const wchar_t* text) {
        feedbackIndex = index;
        feedbackText = text;
        if (hwnd) {
            ::SetTimer(hwnd, kTimerFeedbackExpire, kFeedbackMs, nullptr);
        }
        Invalidate();
    }

    void ApplyHotkey(int index, const Hotkey& hotkey) {
        const HotkeyAction action = HotkeyActionAt(index);
        HotkeyAction conflict{};
        switch (TryAssignHotkey(settings.hotkeys, action, hotkey, &conflict)) {
        case HotkeyAssignResult::Ok:
            feedbackIndex = -1;
            feedbackText = nullptr;
            Invalidate();
            NotifySettingsChanged();
            break;
        case HotkeyAssignResult::Duplicate:
            ShowFeedback(index, UiText(UiTextId::SettingsHotkeyDuplicate));
            break;
        case HotkeyAssignResult::Invalid:
            ShowFeedback(index, UiText(UiTextId::SettingsHotkeyUnavailable));
            break;
        }
    }

    void OnKeyCaptured(uint32_t vk, uint32_t mods) {
        if (captureIndex < 0) {
            return;
        }
        const int index = captureIndex;
        EndKeyCapture();
        if (vk == VK_ESCAPE && mods == 0) {
            return;  // Esc cancels the capture
        }
        ApplyHotkey(index, Hotkey{vk, mods});
    }

    void ActivateControl(HitControl ctrl) {
        const HWND selfHwnd = hwnd;
        if (!selfHwnd || !::IsWindow(selfHwnd)) {
            return;
        }

        if (IsHotkeyFieldControl(ctrl)) {
            const int index = HotkeyIndexFromControl(ctrl);
            if (captureIndex == index) {
                EndKeyCapture();
            } else {
                EndKeyCapture();
                BeginKeyCapture(index);
            }
            return;
        }
        if (IsHotkeyResetControl(ctrl)) {
            const int index = HotkeyIndexFromControl(ctrl);
            EndKeyCapture();
            ApplyHotkey(index, DefaultHotkey(HotkeyActionAt(index)));
            return;
        }

        if (ctrl == HitControl::ElevationToggle) {
            const bool targetElevated = !settings.captureElevatedApps;
            auto elevCb = callbacks.onRequestElevationChange;
            if (elevCb) {
                const bool accepted = elevCb(targetElevated);
                if (!::IsWindow(selfHwnd) || ::GetWindowLongPtrW(selfHwnd, GWLP_USERDATA) == 0) {
                    return;
                }
                if (accepted) {
                    settings.captureElevatedApps = targetElevated;
                    isCurrentlyElevated = targetElevated;
                    Invalidate();
                }
                return;
            }

            settings.captureElevatedApps = targetElevated;
            Invalidate();
            auto changedCb = callbacks.onSettingsChanged;
            if (changedCb) {
                const AppSettings updated = settings;
                changedCb(updated);
            }
            return;
        }

        if (IsSegmentControl(ctrl)) {
            if (!settings.galleryAutoShow) {
                return;  // disabled while the gallery auto-show toggle is off
            }
            const int idx = SegmentIndexFromControl(ctrl);
            if (idx < 0 || idx >= kSegmentCount) {
                return;
            }
            const uint32_t newMs = kAutoHideValuesMs[static_cast<size_t>(idx)];
            if (settings.galleryAutoHideMs == newMs) {
                return;
            }
            settings.galleryAutoHideMs = newMs;
            Invalidate();
            auto changedCb = callbacks.onSettingsChanged;
            if (changedCb) {
                const AppSettings updated = settings;
                changedCb(updated);
            }
            return;
        }

        if (IsLanguageSegmentControl(ctrl)) {
            const int idx = LanguageSegmentIndexFromControl(ctrl);
            if (idx < 0 || idx >= kLanguageSegmentCount) {
                return;
            }
            const UiLanguagePreference language = kLanguageValues[static_cast<size_t>(idx)];
            if (settings.language == language) {
                return;
            }
            settings.language = language;
            // Applied before the notification, so this window redraws in the new language even when
            // nobody listens to onSettingsChanged.
            ApplyUiLanguagePreference(language);
            ApplyLanguage();
            NotifySettingsChanged();
            return;
        }

        if (ctrl == HitControl::StartupToggle) {
            settings.launchAtStartup = !settings.launchAtStartup;
            Invalidate();
            auto changedCb = callbacks.onSettingsChanged;
            if (changedCb) {
                const AppSettings updated = settings;
                changedCb(updated);
            }
            return;
        }

        if (ctrl == HitControl::GalleryAutoShowToggle) {
            settings.galleryAutoShow = !settings.galleryAutoShow;
            Invalidate();
            auto changedCb = callbacks.onSettingsChanged;
            if (changedCb) {
                const AppSettings updated = settings;
                changedCb(updated);
            }
            return;
        }

        if (ctrl == HitControl::LosslessToggle) {
            settings.imageFormat =
                settings.imageFormat == ImageFormat::Png ? ImageFormat::Jpeg : ImageFormat::Png;
            Invalidate();
            auto changedCb = callbacks.onSettingsChanged;
            if (changedCb) {
                const AppSettings updated = settings;
                changedCb(updated);
            }
            return;
        }

        if (ctrl == HitControl::SnapEnabledToggle) {
            settings.snapEnabled = !settings.snapEnabled;
            Invalidate();
            auto changedCb = callbacks.onSettingsChanged;
            if (changedCb) {
                const AppSettings updated = settings;
                changedCb(updated);
            }
            return;
        }

        if (ctrl == HitControl::SnapRegionsToggle) {
            if (!settings.snapEnabled) {
                return;  // disabled while the master snap toggle is off
            }
            settings.snapRegions = !settings.snapRegions;
            Invalidate();
            auto changedCb = callbacks.onSettingsChanged;
            if (changedCb) {
                const AppSettings updated = settings;
                changedCb(updated);
            }
            return;
        }

        if (ctrl == HitControl::SmallElementsToggle) {
            if (!settings.snapEnabled || !settings.snapRegions) {
                return;  // disabled while a parent snap toggle is off
            }
            settings.snapSmallElements = !settings.snapSmallElements;
            Invalidate();
            auto changedCb = callbacks.onSettingsChanged;
            if (changedCb) {
                const AppSettings updated = settings;
                changedCb(updated);
            }
            return;
        }

        if (IsGuideSwatchControl(ctrl)) {
            const int idx = GuideSwatchIndexFromControl(ctrl);
            if (idx < 0 || idx >= kGuideColorModeCount) {
                return;
            }
            const GuideColorMode mode = kGuideColorModes[static_cast<size_t>(idx)];
            if (settings.guideColor == mode) {
                return;
            }
            settings.guideColor = mode;
            Invalidate();
            NotifySettingsChanged();
        }
    }

    void DrawCardFrame(
        Gdiplus::Graphics& g,
        settings_layout::Card card,
        bool cardHovered) {
        const RECT cardRc = GetCardRect(card);
        const Gdiplus::RectF cardRf = theme::ToGdiplusRectF(cardRc);
        const float radius = ScaleF(kCardRadiusDip);

        Gdiplus::GraphicsPath cardPath;
        theme::AddRoundedRect(cardPath, cardRf, radius);

        Gdiplus::SolidBrush cardBrush(theme::ToGdiplusColor(theme::kBgSurface));
        g.FillPath(&cardBrush, &cardPath);

        const Gdiplus::Color borderColor = cardHovered
            ? theme::ToGdiplusColor(theme::RgbHex(0x36, 0x3E, 0x4E))
            : theme::ToGdiplusColor(theme::kBorderSubtle);
        Gdiplus::Pen borderPen(borderColor, 1.0f);
        g.DrawPath(&borderPen, &cardPath);
    }

    void DrawRowDivider(Gdiplus::Graphics& g, settings_layout::Card card, int rowIndex) {
        const RECT cardRc = GetCardRect(card);
        const float y = static_cast<float>(GetRowRect(rowIndex).top);
        Gdiplus::Pen sep(theme::ToGdiplusColor(theme::kBorderSubtle, 150), 1.0f);
        g.DrawLine(&sep, static_cast<float>(cardRc.left) + ScaleF(kCardPadXDip), y,
                   static_cast<float>(cardRc.right) - ScaleF(kCardPadXDip), y);
    }

    void DrawRowLabel(
        Gdiplus::Graphics& g,
        HDC memDC,
        int rowIndex,
        const wchar_t* label,
        float rightContentLeft,
        int labelIndentDip = 0,
        bool labelDisabled = false) {
        const RECT rowRc = GetRowRect(rowIndex);
        const Gdiplus::RectF rowRf = theme::ToGdiplusRectF(rowRc);
        const float padLeft = ScaleF(kCardPadXDip) + ScaleF(labelIndentDip);
        const float labelRight = (std::max)(rowRf.X + padLeft + 20.0f, rightContentLeft - ScaleF(10));
        const Gdiplus::RectF labelRf(
            rowRf.X + padLeft,
            rowRf.Y,
            labelRight - (rowRf.X + padLeft),
            rowRf.Height);

        Gdiplus::Font labelFont(memDC, fontLabel.get());
        Gdiplus::SolidBrush labelBrush(
            theme::ToGdiplusColor(theme::kTextPrimary, labelDisabled ? 90 : 255));
        Gdiplus::StringFormat sf;
        sf.SetAlignment(Gdiplus::StringAlignmentNear);
        sf.SetLineAlignment(Gdiplus::StringAlignmentCenter);
        sf.SetFormatFlags(Gdiplus::StringFormatFlagsNoWrap);
        sf.SetTrimming(Gdiplus::StringTrimmingEllipsisCharacter);
        g.DrawString(label, -1, &labelFont, labelRf, &sf, &labelBrush);
    }

    // A segmented control in the style of the gallery auto-hide row: `labels` and `selected` index by
    // item, and the hit controls are contiguous from `firstControl`. A disabled track keeps the
    // stored choice visible, dimmed.
    void DrawSegmentedTrack(
        Gdiplus::Graphics& g,
        HDC memDC,
        const SegmentMetrics& metrics,
        const wchar_t* const* labels,
        const bool* selected,
        HitControl firstControl,
        bool disabled) {
        const RECT trackRc = GetSegmentTrackRect(metrics);
        const Gdiplus::RectF trackRf = theme::ToGdiplusRectF(trackRc);
        Gdiplus::GraphicsPath trackPath;
        theme::AddRoundedRect(trackPath, trackRf, ScaleF(theme::kRadiusMedium));

        Gdiplus::SolidBrush trackBg(theme::ToGdiplusColor(theme::kBgWindow));
        g.FillPath(&trackBg, &trackPath);
        Gdiplus::Pen trackBorder(theme::ToGdiplusColor(theme::kBorderSubtle), 1.0f);
        g.DrawPath(&trackBorder, &trackPath);

        Gdiplus::Font segFont(memDC, fontSegment.get());
        Gdiplus::StringFormat sf;
        sf.SetAlignment(Gdiplus::StringAlignmentCenter);
        sf.SetLineAlignment(Gdiplus::StringAlignmentCenter);
        sf.SetFormatFlags(Gdiplus::StringFormatFlagsNoWrap);

        for (int i = 0; i < metrics.count; ++i) {
            const RECT segRc = GetSegmentItemRect(metrics, i);
            const Gdiplus::RectF segRf = theme::ToGdiplusRectF(segRc);
            const auto segCtrl = static_cast<HitControl>(static_cast<int>(firstControl) + i);
            const bool active = selected[i];
            const bool hovered = !disabled && (hoveredControl == segCtrl);
            const bool pressed = !disabled && (pressedControl == segCtrl) && hovered;

            if (active || hovered || pressed) {
                Gdiplus::Color segFill;
                if (disabled) {
                    segFill = theme::ToGdiplusColor(theme::RgbHex(0x2A, 0x33, 0x42));
                } else if (active) {
                    if (pressed) {
                        segFill = theme::ToGdiplusColor(theme::RgbHex(0x25, 0x63, 0xEB));
                    } else if (hovered) {
                        segFill = theme::ToGdiplusColor(theme::kAccentHover);
                    } else {
                        segFill = theme::ToGdiplusColor(theme::kAccent);
                    }
                } else if (pressed) {
                    segFill = theme::ToGdiplusColor(theme::kBgSurfaceActive);
                } else {
                    segFill = theme::ToGdiplusColor(theme::kBgSurfaceHover);
                }

                Gdiplus::GraphicsPath segPath;
                theme::AddRoundedRect(segPath, segRf, ScaleF(theme::kRadiusSmall));
                Gdiplus::SolidBrush segBrush(segFill);
                g.FillPath(&segBrush, &segPath);
            }

            const Gdiplus::Color textColor = disabled
                ? theme::ToGdiplusColor(theme::kTextSecondary, active ? 150 : 90)
                : ((active || hovered) ? theme::ToGdiplusColor(theme::kTextPrimary)
                                       : theme::ToGdiplusColor(theme::kTextSecondary));
            Gdiplus::SolidBrush textBrush(textColor);
            g.DrawString(labels[i], -1, &segFont, segRf, &sf, &textBrush);
        }
    }

    static void DrawResetGlyph(Gdiplus::Graphics& g, const Gdiplus::RectF& box, const Gdiplus::Color& color, float dpi) {
        const float inset = box.Width * 0.27f;
        const Gdiplus::RectF arc(box.X + inset, box.Y + inset, box.Width - 2.0f * inset, box.Height - 2.0f * inset);
        Gdiplus::Pen pen(color, 1.6f * dpi);
        pen.SetStartCap(Gdiplus::LineCapRound);
        pen.SetEndCap(Gdiplus::LineCapRound);
        g.DrawArc(&pen, arc, -50.0f, 290.0f);
        // Arrow head at the arc's start (upper right).
        const float cx = arc.X + arc.Width * 0.5f;
        const float cy = arc.Y + arc.Height * 0.5f;
        const float rad = arc.Width * 0.5f;
        const float a = -50.0f * 3.14159265f / 180.0f;
        const float px = cx + rad * std::cos(a);
        const float py = cy + rad * std::sin(a);
        const float s = 3.2f * dpi;
        Gdiplus::PointF tri[3] = {
            Gdiplus::PointF(px + s * 0.9f, py - s * 0.2f),
            Gdiplus::PointF(px - s * 0.2f, py - s * 1.0f),
            Gdiplus::PointF(px - s * 0.5f, py + s * 0.9f)};
        Gdiplus::SolidBrush brush(color);
        g.FillPolygon(&brush, tri, 3);
    }

    void DrawScrollbar(Gdiplus::Graphics& g) {
        if (!ScrollbarVisible()) {
            return;
        }
        const RECT thumbRc = GetScrollbarThumbRect();
        const Gdiplus::RectF thumbRf = theme::ToGdiplusRectF(thumbRc);
        const bool active = scrollbarDragging || scrollbarHovered;
        Gdiplus::GraphicsPath thumbPath;
        theme::AddRoundedRect(thumbPath, thumbRf, thumbRf.Width * 0.5f);
        Gdiplus::SolidBrush thumbBrush(
            theme::ToGdiplusColor(theme::RgbHex(0x4B, 0x55, 0x68), active ? 255 : 170));
        g.FillPath(&thumbBrush, &thumbPath);
    }

    // Frame is drawn by DrawCardFrame; this draws the hotkey rows only.
    void DrawHotkeyCard(Gdiplus::Graphics& g, HDC memDC) {
        const RECT cardRc = GetHotkeyCardRect();
        Gdiplus::Font labelFont(memDC, fontSegment.get());
        Gdiplus::Font keyFont(memDC, fontPill.get());
        Gdiplus::StringFormat labelFmt;
        labelFmt.SetAlignment(Gdiplus::StringAlignmentNear);
        labelFmt.SetLineAlignment(Gdiplus::StringAlignmentCenter);
        labelFmt.SetFormatFlags(Gdiplus::StringFormatFlagsNoWrap);
        labelFmt.SetTrimming(Gdiplus::StringTrimmingEllipsisCharacter);
        Gdiplus::StringFormat keyFmt;
        keyFmt.SetAlignment(Gdiplus::StringAlignmentCenter);
        keyFmt.SetLineAlignment(Gdiplus::StringAlignmentCenter);
        keyFmt.SetFormatFlags(Gdiplus::StringFormatFlagsNoWrap);

        for (int i = 0; i < kHotkeyActionCount; ++i) {
            const RECT rowRc = GetHotkeyRowRect(i);
            const RECT fieldRc = GetHotkeyFieldRect(i);
            const RECT resetRc = GetHotkeyResetRect(i);
            const bool capturing = (captureIndex == i);
            const bool refused = (feedbackIndex == i && feedbackText != nullptr);
            const bool hoverField = (hoveredControl == HotkeyFieldControl(i));
            const bool hoverReset = (hoveredControl == HotkeyResetControl(i));

            if (i > 0 && i != kHotkeyActionCount / 2) {
                const float y = static_cast<float>(rowRc.top);
                Gdiplus::Pen sep(theme::ToGdiplusColor(theme::kBorderSubtle, 150), 1.0f);
                g.DrawLine(&sep, static_cast<float>(cardRc.left) + ScaleF(kCardPadXDip), y,
                           static_cast<float>(cardRc.right) - ScaleF(kCardPadXDip), y);
            } else if (i == kHotkeyActionCount / 2) {
                const float y = static_cast<float>(rowRc.top);
                Gdiplus::Pen sep(theme::ToGdiplusColor(theme::kBorderSubtle), 1.0f);
                g.DrawLine(&sep, static_cast<float>(cardRc.left) + ScaleF(kCardPadXDip) * 0.5f, y,
                           static_cast<float>(cardRc.right) - ScaleF(kCardPadXDip) * 0.5f, y);
            }

            const float labelLeft = static_cast<float>(cardRc.left) + ScaleF(kCardPadXDip);
            const Gdiplus::RectF labelRf(
                labelLeft,
                static_cast<float>(rowRc.top),
                static_cast<float>(fieldRc.left) - ScaleF(10) - labelLeft,
                static_cast<float>(rowRc.bottom - rowRc.top));
            Gdiplus::SolidBrush labelBrush(theme::ToGdiplusColor(theme::kTextPrimary));
            g.DrawString(UiText(kHotkeyLabelIds[static_cast<size_t>(i)]), -1, &labelFont, labelRf, &labelFmt, &labelBrush);

            // Key field.
            const Gdiplus::RectF fieldRf = theme::ToGdiplusRectF(fieldRc);
            Gdiplus::GraphicsPath fieldPath;
            theme::AddRoundedRect(fieldPath, fieldRf, ScaleF(theme::kRadiusSmall));
            Gdiplus::SolidBrush fieldBrush(theme::ToGdiplusColor(
                (hoverField && !capturing) ? theme::kBgSurfaceHover : theme::kBgWindow));
            g.FillPath(&fieldBrush, &fieldPath);
            Gdiplus::Color borderColor = theme::ToGdiplusColor(theme::kBorderSubtle);
            if (capturing) {
                borderColor = theme::ToGdiplusColor(theme::kAccent);
            } else if (refused) {
                borderColor = theme::ToGdiplusColor(theme::kDanger);
            } else if (hoverField) {
                borderColor = theme::ToGdiplusColor(theme::RgbHex(0x3D, 0x46, 0x58));
            }
            Gdiplus::Pen borderPen(borderColor, capturing || refused ? 1.5f : 1.0f);
            g.DrawPath(&borderPen, &fieldPath);

            std::wstring text;
            Gdiplus::Color textColor = theme::ToGdiplusColor(theme::kTextPrimary);
            if (capturing) {
                text = UiText(UiTextId::SettingsHotkeyPressKey);
                textColor = theme::ToGdiplusColor(theme::kAccentHover);
            } else if (refused) {
                text = feedbackText;
                textColor = theme::ToGdiplusColor(theme::kDanger);
            } else {
                text = FormatHotkeyWide(settings.hotkeys[HotkeyActionAt(i)]);
            }
            Gdiplus::SolidBrush textBrush(textColor);
            g.DrawString(text.c_str(), -1, &keyFont, fieldRf, &keyFmt, &textBrush);

            // Reset-to-default control (inactive while the default is already in use).
            const bool resetActive = !HotkeyIsDefault(i);
            Gdiplus::Color glyph = theme::ToGdiplusColor(theme::kTextSecondary, resetActive ? 255 : 70);
            if (resetActive && hoverReset) {
                const Gdiplus::RectF resetRf = theme::ToGdiplusRectF(resetRc);
                Gdiplus::GraphicsPath hoverPath;
                theme::AddRoundedRect(hoverPath, resetRf, ScaleF(theme::kRadiusSmall));
                Gdiplus::SolidBrush hoverBrush(theme::ToGdiplusColor(theme::kBgSurfaceActive));
                g.FillPath(&hoverBrush, &hoverPath);
                glyph = theme::ToGdiplusColor(theme::kTextPrimary);
            }
            DrawResetGlyph(g, theme::ToGdiplusRectF(resetRc), glyph, dpiScale);
        }
    }

    void RenderToBackBuffer(HDC referenceDC) {
        if (clientW <= 0 || clientH <= 0 || !gdipScope || !gdipScope->IsActive()) {
            return;
        }
        if (backBuffer.Empty() || backBuffer.Width() != clientW || backBuffer.Height() != clientH) {
            backBuffer = ImageBuffer::Create(clientW, clientH);
            if (backBuffer.Empty()) {
                return;
            }
        }

        UniqueHDC memDC(::CreateCompatibleDC(referenceDC));
        if (!memDC) {
            return;
        }
        HGDIOBJ oldBmp = ::SelectObject(memDC.get(), backBuffer.Bitmap());

        {
            Gdiplus::Bitmap canvasBmp(
                clientW,
                clientH,
                backBuffer.Stride(),
                PixelFormat32bppARGB,
                backBuffer.Pixels());
            Gdiplus::Graphics g(&canvasBmp);
            g.SetSmoothingMode(Gdiplus::SmoothingModeHighQuality);
            g.SetPixelOffsetMode(Gdiplus::PixelOffsetModeHighQuality);
            g.SetTextRenderingHint(Gdiplus::TextRenderingHintClearTypeGridFit);

            g.Clear(theme::ToGdiplusColor(theme::kBgWindow));

            // Content is drawn in unscrolled coordinates; the scrollbar is
            // drawn afterwards in viewport coordinates.
            g.TranslateTransform(0.0f, -static_cast<float>(scrollPx));

            {
                const bool hoverGeneral =
                    hoveredControl == HitControl::ElevationToggle || IsSegmentControl(hoveredControl) ||
                    hoveredControl == HitControl::LanguageSeg0 ||
                    hoveredControl == HitControl::LanguageSeg1 ||
                    hoveredControl == HitControl::LanguageSeg2 ||
                    hoveredControl == HitControl::GalleryAutoShowToggle ||
                    hoveredControl == HitControl::StartupToggle;
                const bool hoverSnap =
                    hoveredControl == HitControl::SnapEnabledToggle ||
                    hoveredControl == HitControl::SnapRegionsToggle ||
                    hoveredControl == HitControl::SmallElementsToggle ||
                    IsGuideSwatchControl(hoveredControl);
                DrawCardFrame(g, settings_layout::Card::General, hoverGeneral);
                DrawCardFrame(g, settings_layout::Card::Saving,
                              hoveredControl == HitControl::LosslessToggle);
                DrawCardFrame(g, settings_layout::Card::Snap, hoverSnap);
                DrawCardFrame(g, settings_layout::Card::Hotkey, false);
                for (int row = 0; row < kSettingRowCount; ++row) {
                    if (HasRowDivider(row, packaged)) {
                        DrawRowDivider(g, CardForSettingRow(row), row);
                    }
                }
            }

            // Row 1: Capture elevated apps (not in the packaged build)
            if (IsSettingRowVisible(kElevationRow, packaged)) {
                const RECT pillRc = GetStatusPillRect();
                const RECT toggleRc = GetToggleRectForRow(0);
                const bool hoverToggle = (hoveredControl == HitControl::ElevationToggle);
                const bool pressToggle = (pressedControl == HitControl::ElevationToggle) && hoverToggle;

                DrawRowLabel(g, memDC.get(), 0, UiText(UiTextId::SettingsCaptureElevated), static_cast<float>(pillRc.left));

                const Gdiplus::RectF pillRf = theme::ToGdiplusRectF(pillRc);
                Gdiplus::GraphicsPath pillPath;
                theme::AddRoundedRect(pillPath, pillRf, pillRf.Height * 0.5f);

                const Gdiplus::Color pillBg = isCurrentlyElevated
                    ? Gdiplus::Color(36, 34, 197, 94)
                    : Gdiplus::Color(255, 34, 40, 50);
                const Gdiplus::Color pillBorder = isCurrentlyElevated
                    ? Gdiplus::Color(115, 34, 197, 94)
                    : theme::ToGdiplusColor(theme::kBorderSubtle);
                const Gdiplus::Color pillTextColor = isCurrentlyElevated
                    ? theme::ToGdiplusColor(theme::RgbHex(0x4A, 0xDE, 0x80))
                    : theme::ToGdiplusColor(theme::kTextSecondary);

                Gdiplus::SolidBrush pillBrush(pillBg);
                g.FillPath(&pillBrush, &pillPath);
                Gdiplus::Pen pillPen(pillBorder, 1.0f);
                g.DrawPath(&pillPen, &pillPath);

                Gdiplus::Font pillFont(memDC.get(), fontPill.get());
                Gdiplus::SolidBrush pillTextBrush(pillTextColor);
                Gdiplus::StringFormat sf;
                sf.SetAlignment(Gdiplus::StringAlignmentCenter);
                sf.SetLineAlignment(Gdiplus::StringAlignmentCenter);
                sf.SetFormatFlags(Gdiplus::StringFormatFlagsNoWrap);
                g.DrawString(
                    UiText(isCurrentlyElevated ? UiTextId::SettingsStatusElevated : UiTextId::SettingsStatusStandard),
                    -1,
                    &pillFont,
                    pillRf,
                    &sf,
                    &pillTextBrush);

                DrawToggleSwitch(
                    g,
                    theme::ToGdiplusRectF(toggleRc),
                    settings.captureElevatedApps,
                    hoverToggle,
                    pressToggle,
                    dpiScale);
            }

            // Row 2: Show the gallery after a capture/recording (master toggle for row 3)
            {
                const RECT toggleRc = GetToggleRectForRow(1);
                const bool hoverToggle = (hoveredControl == HitControl::GalleryAutoShowToggle);
                const bool pressToggle = (pressedControl == HitControl::GalleryAutoShowToggle) && hoverToggle;

                DrawRowLabel(
                    g, memDC.get(), 1, UiText(UiTextId::SettingsGalleryAutoShow), static_cast<float>(toggleRc.left));

                DrawToggleSwitch(
                    g,
                    theme::ToGdiplusRectF(toggleRc),
                    settings.galleryAutoShow,
                    hoverToggle,
                    pressToggle,
                    dpiScale);
            }

            // Row 3: Gallery auto-hide segmented control (indented; disabled while row 2 is off)
            {
                const bool segDisabled = !settings.galleryAutoShow;
                const wchar_t* labels[kSegmentCount]{};
                bool selected[kSegmentCount]{};
                for (int i = 0; i < kSegmentCount; ++i) {
                    labels[i] = UiText(kAutoHideLabelIds[static_cast<size_t>(i)]);
                    selected[i] = settings.galleryAutoHideMs == kAutoHideValuesMs[static_cast<size_t>(i)];
                }

                DrawRowLabel(
                    g,
                    memDC.get(),
                    2,
                    UiText(UiTextId::SettingsGalleryAutoHide),
                    static_cast<float>(GetSegmentTrackRect(kAutoHideSegments).left),
                    18,
                    segDisabled);

                DrawSegmentedTrack(
                    g, memDC.get(), kAutoHideSegments, labels, selected, HitControl::AutoHideSeg0, segDisabled);
            }

            // Row 4: Launch at Windows startup
            {
                const RECT toggleRc = GetToggleRectForRow(3);
                const bool hoverToggle = (hoveredControl == HitControl::StartupToggle);
                const bool pressToggle = (pressedControl == HitControl::StartupToggle) && hoverToggle;

                DrawRowLabel(
                    g, memDC.get(), 3, UiText(UiTextId::SettingsLaunchAtStartup), static_cast<float>(toggleRc.left));

                DrawToggleSwitch(
                    g,
                    theme::ToGdiplusRectF(toggleRc),
                    settings.launchAtStartup,
                    hoverToggle,
                    pressToggle,
                    dpiScale);
            }

            // Row 5: Interface language (the last row of this card; applies at once, no restart)
            {
                const wchar_t* labels[kLanguageSegmentCount]{};
                bool selected[kLanguageSegmentCount]{};
                for (int i = 0; i < kLanguageSegmentCount; ++i) {
                    labels[i] = LanguageSegmentLabel(i);
                    selected[i] = settings.language == kLanguageValues[static_cast<size_t>(i)];
                }

                DrawRowLabel(
                    g,
                    memDC.get(),
                    4,
                    UiText(UiTextId::SettingsLanguage),
                    static_cast<float>(GetSegmentTrackRect(kLanguageSegments).left));

                DrawSegmentedTrack(
                    g, memDC.get(), kLanguageSegments, labels, selected, HitControl::LanguageSeg0, false);
            }

            // Row 6: Lossless (PNG) saving
            {
                const RECT toggleRc = GetToggleRectForRow(5);
                const bool hoverToggle = (hoveredControl == HitControl::LosslessToggle);
                const bool pressToggle = (pressedControl == HitControl::LosslessToggle) && hoverToggle;

                DrawRowLabel(g, memDC.get(), 5, UiText(UiTextId::SettingsLosslessPng), static_cast<float>(toggleRc.left));

                DrawToggleSwitch(
                    g,
                    theme::ToGdiplusRectF(toggleRc),
                    settings.imageFormat == ImageFormat::Png,
                    hoverToggle,
                    pressToggle,
                    dpiScale);
            }

            // Row 7: Snap on/off (master toggle for the two nested rows below)
            {
                const RECT toggleRc = GetToggleRectForRow(6);
                const bool hoverToggle = (hoveredControl == HitControl::SnapEnabledToggle);
                const bool pressToggle = (pressedControl == HitControl::SnapEnabledToggle) && hoverToggle;

                DrawRowLabel(g, memDC.get(), 6, UiText(UiTextId::SettingsSnapping), static_cast<float>(toggleRc.left));

                DrawToggleSwitch(
                    g,
                    theme::ToGdiplusRectF(toggleRc),
                    settings.snapEnabled,
                    hoverToggle,
                    pressToggle,
                    dpiScale);
            }

            // Row 8: Snap element regions (indented; disabled while the master toggle is off)
            {
                const RECT toggleRc = GetToggleRectForRow(7);
                const bool disabled = !settings.snapEnabled;
                const bool hoverToggle = !disabled && (hoveredControl == HitControl::SnapRegionsToggle);
                const bool pressToggle = !disabled && (pressedControl == HitControl::SnapRegionsToggle) && hoverToggle;

                DrawRowLabel(
                    g, memDC.get(), 7, UiText(UiTextId::SettingsSnapRegions), static_cast<float>(toggleRc.left), 18, disabled);

                DrawToggleSwitch(
                    g,
                    theme::ToGdiplusRectF(toggleRc),
                    settings.snapRegions,
                    hoverToggle,
                    pressToggle,
                    dpiScale,
                    disabled);
            }

            // Row 9: Snap small elements (indented further; disabled while a parent is off)
            {
                const RECT toggleRc = GetToggleRectForRow(8);
                const bool disabled = !settings.snapEnabled || !settings.snapRegions;
                const bool hoverToggle = !disabled && (hoveredControl == HitControl::SmallElementsToggle);
                const bool pressToggle = !disabled && (pressedControl == HitControl::SmallElementsToggle) && hoverToggle;

                DrawRowLabel(
                    g, memDC.get(), 8, UiText(UiTextId::SettingsSnapSmallElements), static_cast<float>(toggleRc.left), 36, disabled);

                DrawToggleSwitch(
                    g,
                    theme::ToGdiplusRectF(toggleRc),
                    settings.snapSmallElements,
                    hoverToggle,
                    pressToggle,
                    dpiScale,
                    disabled);
            }

            // Row 10: Guide line colour swatches (right-aligned; `system` shows the live accent)
            {
                DrawRowLabel(
                    g,
                    memDC.get(),
                    9,
                    UiText(UiTextId::SettingsGuideColor),
                    static_cast<float>(GetGuideSwatchRect(0).left));

                for (int i = 0; i < kGuideColorModeCount; ++i) {
                    const GuideColorMode mode = kGuideColorModes[static_cast<size_t>(i)];
                    const Gdiplus::RectF rf = theme::ToGdiplusRectF(GetGuideSwatchRect(i));
                    const HitControl swatchCtrl = ControlFromGuideSwatchIndex(i);
                    const bool selected = (settings.guideColor == mode);
                    const bool hovered = (hoveredControl == swatchCtrl);
                    const bool pressed = (pressedControl == swatchCtrl) && hovered;

                    if (hovered || pressed) {
                        const float grow = ScaleF(4);
                        Gdiplus::SolidBrush haloBrush(theme::ToGdiplusColor(
                            theme::kBgSurfaceActive, pressed ? 235 : 170));
                        g.FillEllipse(
                            &haloBrush, rf.X - grow, rf.Y - grow, rf.Width + grow * 2.0f, rf.Height + grow * 2.0f);
                    }

                    const COLORREF fill = (mode == GuideColorMode::System)
                        ? systemGuideColors.accent
                        : GuideColorPresetAccent(mode);
                    Gdiplus::SolidBrush fillBrush(theme::ToGdiplusColor(fill));
                    g.FillEllipse(&fillBrush, rf);

                    if (selected) {
                        const float gap = ScaleF(3);
                        Gdiplus::Pen ringPen(
                            theme::ToGdiplusColor(theme::kTextPrimary, hovered ? 255 : 220), 1.5f * dpiScale);
                        g.DrawEllipse(
                            &ringPen, rf.X - gap, rf.Y - gap, rf.Width + gap * 2.0f, rf.Height + gap * 2.0f);
                    }
                }
            }

            DrawHotkeyCard(g, memDC.get());

            g.ResetTransform();
            DrawScrollbar(g);
        }

        ::SelectObject(memDC.get(), oldBmp);
    }

    LRESULT HandleMessage(UINT msg, WPARAM wParam, LPARAM lParam) {
        switch (msg) {
            case WM_ERASEBKGND:
                return 1;

            case WM_PAINT: {
                PAINTSTRUCT ps{};
                HDC hdc = ::BeginPaint(hwnd, &ps);
                RenderToBackBuffer(hdc);
                if (!backBuffer.Empty()) {
                    UniqueHDC memDC(::CreateCompatibleDC(hdc));
                    if (memDC) {
                        HGDIOBJ old = ::SelectObject(memDC.get(), backBuffer.Bitmap());
                        ::BitBlt(hdc, 0, 0, clientW, clientH, memDC.get(), 0, 0, SRCCOPY);
                        ::SelectObject(memDC.get(), old);
                    }
                }
                ::EndPaint(hwnd, &ps);
                return 0;
            }

            case WM_SIZE: {
                clientW = LOWORD(lParam);
                clientH = HIWORD(lParam);
                ClampScroll();
                backBuffer.Reset();
                Invalidate();
                return 0;
            }

            case WM_GETMINMAXINFO: {
                auto* mmi = reinterpret_cast<MINMAXINFO*>(lParam);
                UINT dpi = ::GetDpiForWindow(hwnd);
                int minWinW = 0;
                int minWinH = 0;
                ComputeWindowSizeForClient(
                    ScaleDip(340, dpiScale), ScaleDip(280, dpiScale), dpi > 0 ? dpi : 96u, minWinW, minWinH);
                mmi->ptMinTrackSize.x = minWinW;
                mmi->ptMinTrackSize.y = minWinH;
                return 0;
            }

            case WM_MOUSEWHEEL: {
                if (scrollbarDragging) {
                    return 0;
                }
                const int delta = GET_WHEEL_DELTA_WPARAM(wParam);
                wheelRemainder += delta;
                const int stepPx = Scale(kWheelStepDip);
                while (wheelRemainder >= 120) {
                    wheelRemainder -= 120;
                    SetScrollPx(scrollPx - stepPx);
                }
                while (wheelRemainder <= -120) {
                    wheelRemainder += 120;
                    SetScrollPx(scrollPx + stepPx);
                }
                POINT screenPt{GET_X_LPARAM(lParam), GET_Y_LPARAM(lParam)};
                if (::ScreenToClient(hwnd, &screenPt)) {
                    hoveredControl = HitTestControl(screenPt.x, screenPt.y);
                }
                Invalidate();
                return 0;
            }

            case WM_DPICHANGED: {
                const UINT newDpi = HIWORD(wParam);
                const float oldScale = dpiScale;
                dpiScale = (newDpi > 0) ? (static_cast<float>(newDpi) / 96.0f) : GetWindowDpiScale(hwnd);
                if (dpiScale != oldScale && oldScale > 0.0f) {
                    scrollPx = settings_layout::RescaleScrollPx(
                        scrollPx, static_cast<int>(oldScale * 100.0f), static_cast<int>(dpiScale * 100.0f));
                }
                RecreateFonts();

                const auto* suggested = reinterpret_cast<const RECT*>(lParam);
                if (suggested) {
                    ::SetWindowPos(
                        hwnd,
                        nullptr,
                        suggested->left,
                        suggested->top,
                        suggested->right - suggested->left,
                        suggested->bottom - suggested->top,
                        SWP_NOZORDER | SWP_NOACTIVATE);
                }
                ClampWindowToWorkArea();
                ClampScroll();
                Invalidate();
                return 0;
            }

            case WM_SETCURSOR: {
                if (LOWORD(lParam) == HTCLIENT) {
                    const wchar_t* cursorId = (hoveredControl != HitControl::None || pressedControl != HitControl::None)
                        ? IDC_HAND
                        : IDC_ARROW;
                    ::SetCursor(::LoadCursorW(nullptr, cursorId));
                    return TRUE;
                }
                break;
            }

            case WM_MOUSEMOVE: {
                const int x = GET_X_LPARAM(lParam);
                const int y = GET_Y_LPARAM(lParam);
                ArmMouseLeaveTracking();

                if (scrollbarDragging) {
                    const RECT track = GetScrollbarTrackRect();
                    const int wantedThumbTop = y - scrollbarGrabOffsetPx;
                    const int newScroll = settings_layout::ScrollForThumbTopPx(
                        track.top,
                        track.bottom - track.top,
                        ContentHeightPx(),
                        clientH,
                        wantedThumbTop,
                        ScrollbarMinThumbPx());
                    SetScrollPx(newScroll);
                    return 0;
                }

                bool hoverBar = false;
                if (ScrollbarVisible()) {
                    const RECT track = GetScrollbarTrackRect();
                    hoverBar = ::PtInRect(&track, POINT{x, y}) != FALSE;
                }
                if (hoverBar != scrollbarHovered) {
                    scrollbarHovered = hoverBar;
                    Invalidate();
                }
                const HitControl hit = HitTestControl(x, y);
                if (hit != hoveredControl) {
                    hoveredControl = hit;
                    Invalidate();
                }
                return 0;
            }

            case WM_MOUSELEAVE: {
                trackingMouseLeave = false;
                if (hoveredControl != HitControl::None || scrollbarHovered) {
                    hoveredControl = HitControl::None;
                    scrollbarHovered = false;
                    Invalidate();
                }
                return 0;
            }

            case kMsgSettingsKeyCapture:
                OnKeyCaptured(static_cast<uint32_t>(wParam), static_cast<uint32_t>(lParam));
                return 0;

            case WM_TIMER:
                if (wParam == kTimerFeedbackExpire) {
                    ::KillTimer(hwnd, kTimerFeedbackExpire);
                    feedbackIndex = -1;
                    feedbackText = nullptr;
                    Invalidate();
                } else if (wParam == kTimerCaptureTimeout) {
                    EndKeyCapture();
                }
                return 0;

            case WM_ACTIVATE:
                if (LOWORD(wParam) == WA_INACTIVE) {
                    EndKeyCapture();  // never leave the keyboard hook routing keys to a window out of focus
                }
                break;

            case WM_KILLFOCUS:
                EndKeyCapture();
                break;

            case WM_LBUTTONDOWN: {
                ::SetFocus(hwnd);
                const int x = GET_X_LPARAM(lParam);
                const int y = GET_Y_LPARAM(lParam);

                if (ScrollbarVisible()) {
                    const RECT track = GetScrollbarTrackRect();
                    if (::PtInRect(&track, POINT{x, y})) {
                        EndKeyCapture();  // a scrollbar grab abandons a key capture, like any click
                        scrollbarDragging = true;
                        ::SetCapture(hwnd);
                        const RECT thumb = GetScrollbarThumbRect();
                        if (::PtInRect(&thumb, POINT{x, y})) {
                            scrollbarGrabOffsetPx = y - thumb.top;
                        } else {
                            // Center the thumb on the click, then keep that grab offset.
                            const int thumbH = thumb.bottom - thumb.top;
                            const int newScroll = settings_layout::ScrollForThumbTopPx(
                                track.top,
                                track.bottom - track.top,
                                ContentHeightPx(),
                                clientH,
                                y - thumbH / 2,
                                ScrollbarMinThumbPx());
                            SetScrollPx(newScroll);
                            scrollbarGrabOffsetPx = y - GetScrollbarThumbRect().top;
                        }
                        Invalidate();
                        return 0;
                    }
                }

                const HitControl hit = HitTestControl(x, y);
                if (captureIndex >= 0 && !(IsHotkeyFieldControl(hit) && HotkeyIndexFromControl(hit) == captureIndex)) {
                    EndKeyCapture();  // a click anywhere else abandons the capture
                }
                if (hit != HitControl::None) {
                    pressedControl = hit;
                    ::SetCapture(hwnd);
                    Invalidate();
                }
                return 0;
            }

            case WM_LBUTTONUP: {
                const int x = GET_X_LPARAM(lParam);
                const int y = GET_Y_LPARAM(lParam);

                if (scrollbarDragging) {
                    scrollbarDragging = false;
                    if (::GetCapture() == hwnd) {
                        ::ReleaseCapture();
                    }
                    Invalidate();
                    return 0;
                }

                // Copy pressed state and clear member BEFORE ReleaseCapture() so WM_CAPTURECHANGED never swallows clicks.
                const HitControl releasedControl = pressedControl;
                pressedControl = HitControl::None;

                if (::GetCapture() == hwnd) {
                    ::ReleaseCapture();
                }

                Invalidate();
                if (releasedControl != HitControl::None && HitTestControl(x, y) == releasedControl) {
                    ActivateControl(releasedControl);
                }
                return 0;
            }

            case WM_CAPTURECHANGED: {
                if (pressedControl != HitControl::None || scrollbarDragging) {
                    pressedControl = HitControl::None;
                    scrollbarDragging = false;
                    Invalidate();
                }
                return 0;
            }

            case WM_KEYDOWN: {
                if (wParam == VK_ESCAPE) {
                    if (captureIndex >= 0) {
                        EndKeyCapture();
                        return 0;
                    }
                    if (owner) {
                        owner->CloseAndRelease();
                    }
                    return 0;
                }
                // While recording a shortcut every key belongs to the capture.
                if (captureIndex < 0) {
                    const int pagePx = (std::max)(Scale(kRowHeightDip), clientH - Scale(kRowHeightDip));
                    switch (wParam) {
                        case VK_NEXT:
                            SetScrollPx(scrollPx + pagePx);
                            return 0;
                        case VK_PRIOR:
                            SetScrollPx(scrollPx - pagePx);
                            return 0;
                        case VK_HOME:
                            SetScrollPx(0);
                            return 0;
                        case VK_END:
                            SetScrollPx(MaxScrollPxNow());
                            return 0;
                        case VK_DOWN:
                            SetScrollPx(scrollPx + Scale(kRowHeightDip));
                            return 0;
                        case VK_UP:
                            SetScrollPx(scrollPx - Scale(kRowHeightDip));
                            return 0;
                        default:
                            break;
                    }
                }
                break;
            }

            case WM_CLOSE: {
                if (owner) {
                    owner->CloseAndRelease();
                }
                return 0;
            }

            default:
                break;
        }
        return ::DefWindowProcW(hwnd, msg, wParam, lParam);
    }
};

SettingsWindow::SettingsWindow() = default;

SettingsWindow::~SettingsWindow() {
    if (!impl_) {
        return;
    }
    impl_->releasing = true;
    impl_->EndKeyCapture();
    if (impl_->hwnd && ::IsWindow(impl_->hwnd)) {
        ::DestroyWindow(impl_->hwnd);
        impl_->hwnd = nullptr;
    }
    impl_->backBuffer.Reset();
    impl_->fontLabel.reset();
    impl_->fontPill.reset();
    impl_->fontSegment.reset();
    impl_->gdipScope.reset();
    impl_.reset();
}

bool SettingsWindow::Open(
    HINSTANCE hInst,
    HWND ownerHwnd,
    const AppSettings& currentSettings,
    bool isCurrentlyElevated,
    const SettingsCallbacks& callbacks) {
    if (impl_ && impl_->hwnd && ::IsWindow(impl_->hwnd)) {
        impl_->settings = currentSettings;
        impl_->isCurrentlyElevated = isCurrentlyElevated;
        impl_->callbacks = callbacks;
        impl_->systemGuideColors = ResolveGuideColors(GuideColorMode::System);
        impl_->hoveredControl = HitControl::None;
        impl_->pressedControl = HitControl::None;
        impl_->scrollPx = 0;
        impl_->wheelRemainder = 0;
        impl_->scrollbarDragging = false;
        impl_->EndKeyCapture();
        impl_->Invalidate();
        ::ShowWindow(impl_->hwnd, SW_SHOW);
        ::SetForegroundWindow(impl_->hwnd);
        ::UpdateWindow(impl_->hwnd);
        return true;
    }

    if (!hInst) {
        hInst = ::GetModuleHandleW(nullptr);
    }
    if (!Impl::RegisterWindowClass(hInst)) {
        return false;
    }

    auto state = std::make_unique<Impl>();
    state->owner = this;
    state->hInst = hInst;
    state->settings = currentSettings;
    state->isCurrentlyElevated = isCurrentlyElevated;
    state->packaged = IsPackagedApp();
    state->systemGuideColors = ResolveGuideColors(GuideColorMode::System);
    state->callbacks = callbacks;
    state->gdipScope.emplace();
    if (!state->gdipScope->IsActive()) {
        return false;
    }

    HMONITOR monitor = nullptr;
    if (ownerHwnd && ::IsWindow(ownerHwnd) && ::IsWindowVisible(ownerHwnd)) {
        monitor = ::MonitorFromWindow(ownerHwnd, MONITOR_DEFAULTTOPRIMARY);
    }
    if (!monitor) {
        POINT cursorPt{};
        if (::GetCursorPos(&cursorPt)) {
            monitor = ::MonitorFromPoint(cursorPt, MONITOR_DEFAULTTOPRIMARY);
        }
    }
    if (!monitor) {
        monitor = ::MonitorFromWindow(::GetForegroundWindow(), MONITOR_DEFAULTTOPRIMARY);
    }

    MONITORINFO mi{};
    mi.cbSize = sizeof(mi);
    if (!::GetMonitorInfoW(monitor, &mi)) {
        mi.rcWork = RECT{0, 0, ::GetSystemMetrics(SM_CXSCREEN), ::GetSystemMetrics(SM_CYSCREEN)};
    }

    const int probeX = static_cast<int>((mi.rcWork.left + mi.rcWork.right) / 2);
    const int probeY = static_cast<int>((mi.rcWork.top + mi.rcWork.bottom) / 2);

    HWND created = ::CreateWindowExW(
        0,
        kSettingsWindowClass,
        UiText(UiTextId::SettingsTitle),
        kWindowStyle,
        probeX,
        probeY,
        100,
        100,
        ownerHwnd,
        nullptr,
        hInst,
        state.get());
    if (!created) {
        return false;
    }

    EnableDarkRoundedWindow(created, true);

    const UINT dpi = ::GetDpiForWindow(created);
    state->dpiScale = GetWindowDpiScale(created);
    state->RecreateFonts();

    const int desiredClientW = ScaleDip(kClientWidthDip, state->dpiScale);
    const int desiredClientH = ScaleDip(ContentHeightDip(state->packaged), state->dpiScale);
    int winW = desiredClientW;
    int winH = desiredClientH;
    ComputeWindowSizeForClient(desiredClientW, desiredClientH, dpi > 0 ? dpi : 96u, winW, winH);

    const int workW = static_cast<int>(mi.rcWork.right - mi.rcWork.left);
    const int workH = static_cast<int>(mi.rcWork.bottom - mi.rcWork.top);
    const int marginPx = ScaleDip(kWindowMarginDip, state->dpiScale);
    const int finalW = settings_layout::FitWindowExtentPx(winW, workW, marginPx);
    const int finalH = settings_layout::FitWindowExtentPx(winH, workH, marginPx);
    const int finalX = static_cast<int>(mi.rcWork.left) + (workW - finalW) / 2;
    const int finalY = static_cast<int>(mi.rcWork.top) + (workH - finalH) / 2;

    ::SetWindowPos(
        created,
        nullptr,
        finalX,
        finalY,
        finalW,
        finalH,
        SWP_NOZORDER | SWP_NOACTIVATE);

    RECT clientRc{};
    ::GetClientRect(created, &clientRc);
    state->clientW = clientRc.right - clientRc.left;
    state->clientH = clientRc.bottom - clientRc.top;

    impl_ = std::move(state);

    ::ShowWindow(impl_->hwnd, SW_SHOW);
    ::SetForegroundWindow(impl_->hwnd);
    ::UpdateWindow(impl_->hwnd);
    return true;
}

void SettingsWindow::CloseAndRelease() {
    if (!impl_ || impl_->releasing) {
        return;
    }
    impl_->releasing = true;

    std::unique_ptr<Impl> doomed = std::move(impl_);
    doomed->EndKeyCapture();
    auto onClosed = std::move(doomed->callbacks.onClosed);

    if (doomed->hwnd && ::IsWindow(doomed->hwnd)) {
        ::DestroyWindow(doomed->hwnd);
        doomed->hwnd = nullptr;
    }

    doomed->backBuffer.Reset();
    doomed->fontLabel.reset();
    doomed->fontPill.reset();
    doomed->fontSegment.reset();
    doomed->gdipScope.reset();
    doomed.reset();

    if (onClosed) {
        onClosed();
    }
}

void SettingsWindow::SetLaunchAtStartup(bool enabled) {
    if (impl_ && impl_->hwnd && ::IsWindow(impl_->hwnd)) {
        impl_->settings.launchAtStartup = enabled;
        impl_->Invalidate();
    }
}

bool SettingsWindow::IsOpen() const noexcept {
    return impl_ != nullptr && impl_->hwnd != nullptr && ::IsWindow(impl_->hwnd) != FALSE;
}

HWND SettingsWindow::Handle() const noexcept {
    return IsOpen() ? impl_->hwnd : nullptr;
}

}  // namespace pellic
