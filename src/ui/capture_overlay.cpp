#include "ui/capture_overlay.h"

#include <windowsx.h>
#include <objidl.h>
#include <gdiplus.h>

#include <algorithm>
#include <cmath>
#include <cstdint>
#include <cstdio>
#include <cstring>
#include <iterator>
#include <utility>

#include "core/log.h"
#include "ui/theme.h"
#include "util/win_utils.h"

namespace pellic {

namespace {

constexpr wchar_t kOverlayClassName[] = L"Pellic_CaptureOverlay_Wnd";
constexpr int kDragThresholdPx = 4;
constexpr int kMinSelectionSizePx = 2;
constexpr int kLoupeDip = 112;
constexpr int kLoupeSourceSidePx = 28;
constexpr int kLoupeOffsetDip = 18;
constexpr int kLoupeMarginDip = 10;
constexpr int kLoupeMaskPadPx = 2;
constexpr int kBorderStripThicknessPx = 3;
constexpr UINT_PTR kTimerFramePace = 1;
constexpr UINT_PTR kTimerHighlightHold = 2;
constexpr UINT_PTR kTimerRevealCap = 3;
constexpr UINT_PTR kTimerHiddenPoll = 4;
// Bounded hidden wait for the first applied probe answer before the overlay is shown at
// all. 500 ms, as a safety net behind the interim fallback: healthy first answers take
// about 95-300 ms on real machines (real app windows measured 94-204 ms), so an answer
// inside the cap reveals directly with the resolved element highlight as the first
// visible frame -- never a window-level frame before it. If no real answer has arrived
// by about 400 ms, the probe worker's interim fallback (kInterimFallbackDelay in
// element_probe.cpp) reveals the overlay instead. This cap timer therefore only fires
// when that interim path cannot deliver (the helper cannot start or hangs before its
// interim slice): at the cap the overlay shows with the logical window-level highlight
// (fully usable: drag, click, Esc) and refines when an answer arrives. The deadline is
// absolute from capture start (see PollCursorWhileHidden): a re-request while hidden
// never restarts it. When a live helper still has the current point's
// request outstanding at the cap, the wait extends once to 750 ms from
// capture start (kRevealCapExtendedMs) so the element-level answer wins the
// first frame; nothing keeps the overlay hidden longer than about 800 ms.
// The 319-838 ms "cold first replies" once quoted here came from a test window whose
// owner thread sleeps between messages; real app windows answer far sooner. A late
// answer is still applied after the cap (highlight hold / sticky targets included)
// and still starts the prefetch exactly as an on-time answer does.
constexpr UINT kRevealCapMs = 500;
// Absolute outer bound of the hidden wait: when the probe session is alive
// with the current point's request still outstanding at the 500 ms cap, the
// wait extends to 750 ms from capture start so a region-level answer that
// is genuinely under way (a late-ready helper, a slow deep FindAll) reveals
// with the element instead of the window. The first early/partial/complete
// (or region-level interim) answer inside the extension reveals at once;
// at 750 ms the logical window highlight shows as before. A helper that
// could not start, died, or has nothing outstanding never extends: the
// plain 500 ms cap applies.
constexpr UINT kRevealCapExtendedMs = 750;
// While the overlay is hidden it receives no mouse messages, so the real cursor is
// polled on a timer and the hover point re-resolved when the cursor physically moves.
constexpr UINT kHiddenPollMs = 20;
// Across a window change (sticky target or an inner previous highlight), keep the highlight
// suppressed for at most this long waiting for the new window's first answer; warm probe
// round trips measured 47-94 ms here, so normal movement is not delayed.
constexpr UINT kWindowTransitionHoldMs = 150;
constexpr UINT kMsgElementResult = WM_APP + 50;
// Posted by the activation grace period (never activate from inside WM_ACTIVATEAPP itself).
constexpr UINT kMsgReassertActivation = WM_APP + 51;
// After the overlay was shown, another process can take activation straight back (the previous
// app re-grabbing focus, a helper window): a WM_ACTIVATEAPP(FALSE) this soon is not the user
// leaving, so it re-activates the overlay instead of cancelling it, at most
// kMaxGraceReactivations times per capture. Later ones (Alt+Tab away) still cancel.
constexpr ULONGLONG kActivationGraceMs = 500;
constexpr int kMaxGraceReactivations = 3;
constexpr int kProbeMoveThresholdPx = 3;
constexpr int kProbeStaleSlackPx = 12;
constexpr double kMinFrameIntervalSec = 1.0 / 300.0;

int RectWidth(const RECT& rc) noexcept {
    return (std::max)(0, static_cast<int>(rc.right - rc.left));
}

int RectHeight(const RECT& rc) noexcept {
    return (std::max)(0, static_cast<int>(rc.bottom - rc.top));
}

int64_t RectArea(const RECT& rc) noexcept {
    return static_cast<int64_t>(RectWidth(rc)) * static_cast<int64_t>(RectHeight(rc));
}

RECT ClampRectToCanvas(const RECT& rc, int canvasW, int canvasH) noexcept {
    const int left = (std::max)(0, static_cast<int>(rc.left));
    const int top = (std::max)(0, static_cast<int>(rc.top));
    const int right = (std::min)(canvasW, static_cast<int>(rc.right));
    const int bottom = (std::min)(canvasH, static_cast<int>(rc.bottom));
    if (right <= left || bottom <= top) {
        return RECT{};
    }
    return RECT{left, top, right, bottom};
}

constexpr uint8_t ColorR(COLORREF color) noexcept {
    return static_cast<uint8_t>(color & 0xFFu);
}

constexpr uint8_t ColorG(COLORREF color) noexcept {
    return static_cast<uint8_t>((color >> 8) & 0xFFu);
}

constexpr uint8_t ColorB(COLORREF color) noexcept {
    return static_cast<uint8_t>((color >> 16) & 0xFFu);
}

constexpr uint32_t PackBgra(uint8_t r, uint8_t g, uint8_t b, uint8_t a = 255) noexcept {
    return static_cast<uint32_t>(b) |
           (static_cast<uint32_t>(g) << 8) |
           (static_cast<uint32_t>(r) << 16) |
           (static_cast<uint32_t>(a) << 24);
}

constexpr uint32_t ColorRefToBgra(COLORREF color, uint8_t alpha = 255) noexcept {
    return PackBgra(ColorR(color), ColorG(color), ColorB(color), alpha);
}

inline void BlendOverOpaque(uint8_t* dst, uint8_t r, uint8_t g, uint8_t b, uint8_t a) noexcept {
    if (a == 0) {
        return;
    }
    if (a == 255) {
        dst[0] = b;
        dst[1] = g;
        dst[2] = r;
        dst[3] = 255u;
        return;
    }
    const uint32_t alpha = a;
    const uint32_t invAlpha = 255u - alpha;
    dst[0] = static_cast<uint8_t>((static_cast<uint32_t>(b) * alpha + static_cast<uint32_t>(dst[0]) * invAlpha + 127u) / 255u);
    dst[1] = static_cast<uint8_t>((static_cast<uint32_t>(g) * alpha + static_cast<uint32_t>(dst[1]) * invAlpha + 127u) / 255u);
    dst[2] = static_cast<uint8_t>((static_cast<uint32_t>(r) * alpha + static_cast<uint32_t>(dst[2]) * invAlpha + 127u) / 255u);
    dst[3] = 255u;
}

inline void BlendChannelOverOpaque(
    uint8_t& dstR,
    uint8_t& dstG,
    uint8_t& dstB,
    uint8_t srcR,
    uint8_t srcG,
    uint8_t srcB,
    uint8_t alpha) noexcept {
    const uint32_t a = alpha;
    const uint32_t invA = 255u - a;
    dstB = static_cast<uint8_t>((static_cast<uint32_t>(srcB) * a + static_cast<uint32_t>(dstB) * invA + 127u) / 255u);
    dstG = static_cast<uint8_t>((static_cast<uint32_t>(srcG) * a + static_cast<uint32_t>(dstG) * invA + 127u) / 255u);
    dstR = static_cast<uint8_t>((static_cast<uint32_t>(srcR) * a + static_cast<uint32_t>(dstR) * invA + 127u) / 255u);
}

void CopyBufferRect(const ImageBuffer& src, ImageBuffer& dst, const RECT& rc) noexcept {
    if (src.Empty() || dst.Empty()) {
        return;
    }

    const int left = (std::max)(0, static_cast<int>(rc.left));
    const int top = (std::max)(0, static_cast<int>(rc.top));
    const int right = (std::min)({src.Width(), dst.Width(), static_cast<int>(rc.right)});
    const int bottom = (std::min)({src.Height(), dst.Height(), static_cast<int>(rc.bottom)});
    if (right <= left || bottom <= top) {
        return;
    }

    const size_t rowBytes = static_cast<size_t>(right - left) * 4u;
    const size_t srcStride = static_cast<size_t>(src.Stride());
    const size_t dstStride = static_cast<size_t>(dst.Stride());
    const uint8_t* srcPtr =
        src.Pixels() + static_cast<size_t>(top) * srcStride + static_cast<size_t>(left) * 4u;
    uint8_t* dstPtr =
        dst.Pixels() + static_cast<size_t>(top) * dstStride + static_cast<size_t>(left) * 4u;

    if (left == 0 && right == dst.Width() && srcStride == dstStride && rowBytes == srcStride) {
        std::memcpy(dstPtr, srcPtr, rowBytes * static_cast<size_t>(bottom - top));
        return;
    }

    for (int y = top; y < bottom; ++y) {
        std::memcpy(dstPtr, srcPtr, rowBytes);
        srcPtr += srcStride;
        dstPtr += dstStride;
    }
}

void SubtractRectStrips(const RECT& a, const RECT& b, std::vector<RECT>& outStrips) {
    if (RectWidth(a) <= 0 || RectHeight(a) <= 0) {
        return;
    }
    if (RectWidth(b) <= 0 || RectHeight(b) <= 0) {
        outStrips.push_back(a);
        return;
    }

    RECT inter{};
    if (!::IntersectRect(&inter, &a, &b)) {
        outStrips.push_back(a);
        return;
    }

    if (inter.top > a.top) {
        outStrips.push_back(RECT{a.left, a.top, a.right, inter.top});
    }
    if (a.bottom > inter.bottom) {
        outStrips.push_back(RECT{a.left, inter.bottom, a.right, a.bottom});
    }
    if (inter.left > a.left) {
        outStrips.push_back(RECT{a.left, inter.top, inter.left, inter.bottom});
    }
    if (a.right > inter.right) {
        outStrips.push_back(RECT{inter.right, inter.top, a.right, inter.bottom});
    }
}

void AddBorderStrips(const RECT& outer, std::vector<RECT>& outStrips) {
    const int w = RectWidth(outer);
    const int h = RectHeight(outer);
    if (w <= 0 || h <= 0) {
        return;
    }
    if (w <= kBorderStripThicknessPx * 2 || h <= kBorderStripThicknessPx * 2) {
        outStrips.push_back(outer);
        return;
    }
    outStrips.push_back(RECT{outer.left, outer.top, outer.right, outer.top + kBorderStripThicknessPx});
    outStrips.push_back(RECT{outer.left, outer.bottom - kBorderStripThicknessPx, outer.right, outer.bottom});
    outStrips.push_back(RECT{
        outer.left,
        outer.top + kBorderStripThicknessPx,
        outer.left + kBorderStripThicknessPx,
        outer.bottom - kBorderStripThicknessPx});
    outStrips.push_back(RECT{
        outer.right - kBorderStripThicknessPx,
        outer.top + kBorderStripThicknessPx,
        outer.right,
        outer.bottom - kBorderStripThicknessPx});
}

void RestoreRectFromBackground(
    const ImageBuffer& dimmedBg,
    const ImageBuffer& frozenCopy,
    ImageBuffer& backBuffer,
    const RECT& rc,
    const RECT& currSelLocal,
    std::vector<RECT>& dirtyRects) {
    if (RectWidth(rc) <= 0 || RectHeight(rc) <= 0) {
        return;
    }
    CopyBufferRect(dimmedBg, backBuffer, rc);
    if (RectWidth(currSelLocal) > 0 && RectHeight(currSelLocal) > 0) {
        RECT inter{};
        if (::IntersectRect(&inter, &rc, &currSelLocal)) {
            CopyBufferRect(frozenCopy, backBuffer, inter);
        }
    }
    dirtyRects.push_back(rc);
}

void RestoreBorderStripsFromBackground(
    const ImageBuffer& dimmedBg,
    const ImageBuffer& frozenCopy,
    ImageBuffer& backBuffer,
    const RECT& borderOuter,
    const RECT& currSelLocal,
    std::vector<RECT>& dirtyRects) {
    const int w = RectWidth(borderOuter);
    const int h = RectHeight(borderOuter);
    if (w <= 0 || h <= 0) {
        return;
    }
    if (w <= kBorderStripThicknessPx * 2 || h <= kBorderStripThicknessPx * 2) {
        RestoreRectFromBackground(dimmedBg, frozenCopy, backBuffer, borderOuter, currSelLocal, dirtyRects);
        return;
    }

    const RECT strips[4] = {
        RECT{borderOuter.left, borderOuter.top, borderOuter.right, borderOuter.top + kBorderStripThicknessPx},
        RECT{borderOuter.left, borderOuter.bottom - kBorderStripThicknessPx, borderOuter.right, borderOuter.bottom},
        RECT{
            borderOuter.left,
            borderOuter.top + kBorderStripThicknessPx,
            borderOuter.left + kBorderStripThicknessPx,
            borderOuter.bottom - kBorderStripThicknessPx},
        RECT{
            borderOuter.right - kBorderStripThicknessPx,
            borderOuter.top + kBorderStripThicknessPx,
            borderOuter.right,
            borderOuter.bottom - kBorderStripThicknessPx},
    };
    for (const RECT& strip : strips) {
        RestoreRectFromBackground(dimmedBg, frozenCopy, backBuffer, strip, currSelLocal, dirtyRects);
    }
}

// DPI of the monitor holding most of rc (96 when unknown). shcore is loaded only for the call.
UINT MonitorDpiAt(const RECT& rc) {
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

void CoalesceDirtyRects(std::vector<RECT>& rects) {
    rects.erase(
        std::remove_if(
            rects.begin(),
            rects.end(),
            [](const RECT& rc) noexcept { return RectWidth(rc) <= 0 || RectHeight(rc) <= 0; }),
        rects.end());

    if (rects.size() <= 1) {
        return;
    }

    constexpr int64_t kMergeSlackPixels = 256;
    bool merged = true;
    while (merged) {
        merged = false;
        for (size_t i = 0; i < rects.size(); ++i) {
            for (size_t j = i + 1; j < rects.size(); ++j) {
                const RECT uni{
                    (std::min)(rects[i].left, rects[j].left),
                    (std::min)(rects[i].top, rects[j].top),
                    (std::max)(rects[i].right, rects[j].right),
                    (std::max)(rects[i].bottom, rects[j].bottom)};
                const int64_t unionArea = RectArea(uni);
                const int64_t sumArea = RectArea(rects[i]) + RectArea(rects[j]);
                if (unionArea <= sumArea + kMergeSlackPixels) {
                    rects[i] = uni;
                    rects[j] = rects.back();
                    rects.pop_back();
                    merged = true;
                    break;
                }
            }
            if (merged) {
                break;
            }
        }
    }
}

ImageBuffer CreateDimmedBuffer(const ImageBuffer& src) {
    if (src.Empty()) {
        return {};
    }

    const int width = src.Width();
    const int height = src.Height();
    ImageBuffer dimmed = ImageBuffer::Create(width, height);
    if (dimmed.Empty()) {
        return {};
    }

    const uint8_t* srcPixels = src.Pixels();
    uint8_t* dstPixels = dimmed.Pixels();
    const size_t srcStride = static_cast<size_t>(src.Stride());
    const size_t dstStride = static_cast<size_t>(dimmed.Stride());

    // ~45% dark overlay => keep ~55% (141 / 256) of source brightness via 32-bit SWAR.
    for (int y = 0; y < height; ++y) {
        const auto* __restrict sRow =
            reinterpret_cast<const uint32_t*>(srcPixels + static_cast<size_t>(y) * srcStride);
        auto* __restrict dRow =
            reinterpret_cast<uint32_t*>(dstPixels + static_cast<size_t>(y) * dstStride);
        for (int x = 0; x < width; ++x) {
            const uint32_t p = sRow[x];
            const uint32_t rb = (((p & 0x00FF00FFu) * 141u) >> 8) & 0x00FF00FFu;
            const uint32_t g = (((p & 0x0000FF00u) >> 8) * 141u) & 0x0000FF00u;
            dRow[x] = rb | g | 0xFF000000u;
        }
    }

    return dimmed;
}

// The overlay is shown from the low-level keyboard hook flow, so foreground-lock rules can keep
// it from becoming the foreground window (and keyboard input goes to the previous app). Attach
// to the foreground thread for the activation attempt so SetForegroundWindow/SetFocus succeed.
void TryActivateOverlayWindow(HWND hwnd) noexcept {
    if (!hwnd || !::IsWindow(hwnd)) {
        return;
    }
    ::AllowSetForegroundWindow(::GetCurrentProcessId());
    if (::GetForegroundWindow() == hwnd) {
        ::SetFocus(hwnd);
        return;
    }
    ::BringWindowToTop(hwnd);
    HWND foreground = ::GetForegroundWindow();
    DWORD foregroundThread = foreground ? ::GetWindowThreadProcessId(foreground, nullptr) : 0;
    const DWORD selfThread = ::GetCurrentThreadId();
    const bool attached = foregroundThread != 0 && foregroundThread != selfThread &&
                          ::AttachThreadInput(selfThread, foregroundThread, TRUE) != FALSE;
    ::SetForegroundWindow(hwnd);
    ::SetFocus(hwnd);
    if (attached) {
        ::AttachThreadInput(selfThread, foregroundThread, FALSE);
    }
}

// "pid 1234 chrome.exe" for the process owning a thread (diagnostics only; file name, no path).
std::wstring DescribeThreadOwner(DWORD threadId) {
    if (threadId == 0) {
        return L"unknown thread";
    }
    std::wstring out = L"thread " + std::to_wstring(threadId);
    HANDLE thread = ::OpenThread(THREAD_QUERY_LIMITED_INFORMATION, FALSE, threadId);
    if (!thread) {
        return out + L" (not openable)";
    }
    const DWORD pid = ::GetProcessIdOfThread(thread);
    ::CloseHandle(thread);
    if (pid == 0) {
        return out;
    }
    out += L", pid " + std::to_wstring(pid);
    if (HANDLE process = ::OpenProcess(PROCESS_QUERY_LIMITED_INFORMATION, FALSE, pid)) {
        wchar_t path[MAX_PATH]{};
        DWORD len = static_cast<DWORD>(std::size(path));
        if (::QueryFullProcessImageNameW(process, 0, path, &len) && len > 0) {
            out += L" " + LogFileNameOf(std::wstring(path, len));
        }
        ::CloseHandle(process);
    }
    return out;
}

bool EnsureOverlayClassRegistered(HINSTANCE hInst, WNDPROC wndProc) noexcept {
    WNDCLASSEXW existing{};
    existing.cbSize = sizeof(existing);
    if (::GetClassInfoExW(hInst, kOverlayClassName, &existing)) {
        return true;
    }

    WNDCLASSEXW wc{};
    wc.cbSize = sizeof(wc);
    wc.style = CS_HREDRAW | CS_VREDRAW;
    wc.lpfnWndProc = wndProc;
    wc.hInstance = hInst;
    wc.hCursor = ::LoadCursorW(nullptr, IDC_CROSS);
    wc.hbrBackground = nullptr;
    wc.lpszClassName = kOverlayClassName;

    if (::RegisterClassExW(&wc) == 0) {
        return ::GetLastError() == ERROR_CLASS_ALREADY_EXISTS;
    }
    return true;
}

void DrawSolidOutlinePixels(
    ImageBuffer& buf,
    int x,
    int y,
    int w,
    int h,
    uint32_t bgra) noexcept {
    if (buf.Empty() || w <= 0 || h <= 0) {
        return;
    }

    const int canvasW = buf.Width();
    const int canvasH = buf.Height();
    const int stride = buf.Stride();
    uint8_t* base = buf.Pixels();

    const int left = x;
    const int top = y;
    const int right = x + w - 1;
    const int bottom = y + h - 1;

    const int hStart = (std::max)(0, left);
    const int hEnd = (std::min)(canvasW - 1, right);
    if (hEnd >= hStart) {
        if (top >= 0 && top < canvasH) {
            auto* row = reinterpret_cast<uint32_t*>(base + static_cast<size_t>(top) * static_cast<size_t>(stride));
            for (int px = hStart; px <= hEnd; ++px) {
                row[px] = bgra;
            }
        }
        if (bottom != top && bottom >= 0 && bottom < canvasH) {
            auto* row = reinterpret_cast<uint32_t*>(base + static_cast<size_t>(bottom) * static_cast<size_t>(stride));
            for (int px = hStart; px <= hEnd; ++px) {
                row[px] = bgra;
            }
        }
    }

    const int vStart = (std::max)(0, top + 1);
    const int vEnd = (std::min)(canvasH - 1, bottom - 1);
    if (vEnd >= vStart) {
        if (left >= 0 && left < canvasW) {
            uint8_t* ptr = base + static_cast<size_t>(vStart) * static_cast<size_t>(stride) + static_cast<size_t>(left) * 4u;
            for (int py = vStart; py <= vEnd; ++py) {
                *reinterpret_cast<uint32_t*>(ptr) = bgra;
                ptr += stride;
            }
        }
        if (right != left && right >= 0 && right < canvasW) {
            uint8_t* ptr = base + static_cast<size_t>(vStart) * static_cast<size_t>(stride) + static_cast<size_t>(right) * 4u;
            for (int py = vStart; py <= vEnd; ++py) {
                *reinterpret_cast<uint32_t*>(ptr) = bgra;
                ptr += stride;
            }
        }
    }
}

void DrawSelectionBorderPixels(
    ImageBuffer& backBuffer,
    int selX,
    int selY,
    int selW,
    int selH,
    COLORREF accent) noexcept {
    if (backBuffer.Empty() || selW <= 0 || selH <= 0) {
        return;
    }

    const int canvasW = backBuffer.Width();
    const int canvasH = backBuffer.Height();
    const int stride = backBuffer.Stride();
    uint8_t* base = backBuffer.Pixels();

    // Subtle 1px outer white highlight (alpha=168) clamped inside the virtual canvas.
    const int outerLeft = (std::max)(0, selX - 1);
    const int outerTop = (std::max)(0, selY - 1);
    const int outerRight = (std::min)(canvasW - 1, selX + selW);
    const int outerBottom = (std::min)(canvasH - 1, selY + selH);
    if (outerRight > outerLeft && outerBottom > outerTop) {
        constexpr uint8_t kHighlightAlpha = 168;
        uint8_t* topRow = base + static_cast<size_t>(outerTop) * static_cast<size_t>(stride);
        for (int px = outerLeft; px <= outerRight; ++px) {
            BlendOverOpaque(topRow + static_cast<size_t>(px) * 4u, 255, 255, 255, kHighlightAlpha);
        }
        uint8_t* bottomRow = base + static_cast<size_t>(outerBottom) * static_cast<size_t>(stride);
        for (int px = outerLeft; px <= outerRight; ++px) {
            BlendOverOpaque(bottomRow + static_cast<size_t>(px) * 4u, 255, 255, 255, kHighlightAlpha);
        }
        for (int py = outerTop + 1; py < outerBottom; ++py) {
            uint8_t* row = base + static_cast<size_t>(py) * static_cast<size_t>(stride);
            BlendOverOpaque(row + static_cast<size_t>(outerLeft) * 4u, 255, 255, 255, kHighlightAlpha);
            BlendOverOpaque(row + static_cast<size_t>(outerRight) * 4u, 255, 255, 255, kHighlightAlpha);
        }
    }

    // Crisp 2px accent border along the inside boundary of the selection.
    const uint32_t accentBgra = ColorRefToBgra(accent, 255);
    DrawSolidOutlinePixels(backBuffer, selX, selY, selW, selH, accentBgra);
    if (selW >= 4 && selH >= 4) {
        DrawSolidOutlinePixels(backBuffer, selX + 1, selY + 1, selW - 2, selH - 2, accentBgra);
    }
}

void BlitPremultipliedRect(
    const ImageBuffer& src,
    ImageBuffer& dst,
    int dstX,
    int dstY) noexcept {
    if (src.Empty() || dst.Empty()) {
        return;
    }

    const int clipLeft = (std::max)(0, dstX);
    const int clipTop = (std::max)(0, dstY);
    const int clipRight = (std::min)(dst.Width(), dstX + src.Width());
    const int clipBottom = (std::min)(dst.Height(), dstY + src.Height());
    if (clipRight <= clipLeft || clipBottom <= clipTop) {
        return;
    }

    const int srcStartX = clipLeft - dstX;
    const int srcStartY = clipTop - dstY;
    const int copyW = clipRight - clipLeft;
    const int copyH = clipBottom - clipTop;

    const size_t srcStride = static_cast<size_t>(src.Stride());
    const size_t dstStride = static_cast<size_t>(dst.Stride());

    for (int row = 0; row < copyH; ++row) {
        const uint8_t* __restrict sPtr =
            src.Pixels() + static_cast<size_t>(srcStartY + row) * srcStride + static_cast<size_t>(srcStartX) * 4u;
        uint8_t* __restrict dPtr =
            dst.Pixels() + static_cast<size_t>(clipTop + row) * dstStride + static_cast<size_t>(clipLeft) * 4u;

        for (int col = 0; col < copyW; ++col) {
            const uint8_t sA = sPtr[3];
            if (sA == 255u) {
                dPtr[0] = sPtr[0];
                dPtr[1] = sPtr[1];
                dPtr[2] = sPtr[2];
                dPtr[3] = 255u;
            } else if (sA != 0u) {
                const uint32_t invA = 255u - sA;
                dPtr[0] = static_cast<uint8_t>((std::min)(
                    255u,
                    static_cast<uint32_t>(sPtr[0]) + (static_cast<uint32_t>(dPtr[0]) * invA + 127u) / 255u));
                dPtr[1] = static_cast<uint8_t>((std::min)(
                    255u,
                    static_cast<uint32_t>(sPtr[1]) + (static_cast<uint32_t>(dPtr[1]) * invA + 127u) / 255u));
                dPtr[2] = static_cast<uint8_t>((std::min)(
                    255u,
                    static_cast<uint32_t>(sPtr[2]) + (static_cast<uint32_t>(dPtr[2]) * invA + 127u) / 255u));
                dPtr[3] = 255u;
            }
            sPtr += 4;
            dPtr += 4;
        }
    }
}

POINT ComputePillOrigin(
    int pillW,
    int pillH,
    float dpiScale,
    int selX,
    int selY,
    int selH,
    const RECT& monLocal,
    const RECT& virtualLocal) noexcept {
    const int gap = ScaleDip(8, dpiScale);
    const int boundsLeft = (std::max)(static_cast<int>(virtualLocal.left), static_cast<int>(monLocal.left)) + 4;
    const int boundsTop = (std::max)(static_cast<int>(virtualLocal.top), static_cast<int>(monLocal.top)) + 4;
    const int boundsRight = (std::min)(static_cast<int>(virtualLocal.right), static_cast<int>(monLocal.right)) - 4;
    const int boundsBottom = (std::min)(static_cast<int>(virtualLocal.bottom), static_cast<int>(monLocal.bottom)) - 4;

    int pillX = selX;
    int pillY = selY - pillH - gap;

    if (pillY < boundsTop) {
        const int belowY = selY + selH + gap;
        if (belowY + pillH <= boundsBottom) {
            pillY = belowY;
        } else {
            pillX = selX + gap;
            pillY = selY + gap;
        }
    }

    if (pillX + pillW > boundsRight) {
        pillX = boundsRight - pillW;
    }
    if (pillX < boundsLeft) {
        pillX = boundsLeft;
    }
    if (pillY + pillH > boundsBottom) {
        pillY = boundsBottom - pillH;
    }
    if (pillY < boundsTop) {
        pillY = boundsTop;
    }

    return POINT{pillX, pillY};
}

bool ComputeLoupeOrigin(
    float dpiScale,
    POINT cursorLocalPt,
    const RECT& monLocal,
    const RECT& virtualLocal,
    int& outX,
    int& outY,
    int& outSize) noexcept {
    const int loupeSize = ScaleDip(kLoupeDip, dpiScale);
    const int offset = ScaleDip(kLoupeOffsetDip, dpiScale);
    const int margin = ScaleDip(kLoupeMarginDip, dpiScale);

    const int boundLeft = (std::max)(static_cast<int>(virtualLocal.left), static_cast<int>(monLocal.left)) + margin;
    const int boundTop = (std::max)(static_cast<int>(virtualLocal.top), static_cast<int>(monLocal.top)) + margin;
    const int boundRight = (std::min)(static_cast<int>(virtualLocal.right), static_cast<int>(monLocal.right)) - margin;
    const int boundBottom = (std::min)(static_cast<int>(virtualLocal.bottom), static_cast<int>(monLocal.bottom)) - margin;

    if (boundRight - boundLeft < loupeSize || boundBottom - boundTop < loupeSize) {
        return false;
    }

    int loupeX = cursorLocalPt.x + offset;
    if (loupeX + loupeSize > boundRight) {
        loupeX = cursorLocalPt.x - offset - loupeSize;
    }
    loupeX = std::clamp(loupeX, boundLeft, boundRight - loupeSize);

    int loupeY = cursorLocalPt.y + offset;
    if (loupeY + loupeSize > boundBottom) {
        loupeY = cursorLocalPt.y - offset - loupeSize;
    }
    loupeY = std::clamp(loupeY, boundTop, boundBottom - loupeSize);

    outX = loupeX;
    outY = loupeY;
    outSize = loupeSize;
    return true;
}

}  // namespace

CaptureOverlay::~CaptureOverlay() {
    onFinish_ = nullptr;
    if (hwnd_ || active_) {
        finishing_ = true;
        active_ = false;
        mouseDown_ = false;
        dragging_ = false;
        if (hwnd_ && ::GetCapture() == hwnd_) {
            ::ReleaseCapture();
        }
        if (hwnd_) {
            if (timerArmed_) {
                ::KillTimer(hwnd_, kTimerFramePace);
                timerArmed_ = false;
            }
            HWND hwndToDestroy = hwnd_;
            hwnd_ = nullptr;
            ::SetWindowLongPtrW(hwndToDestroy, GWLP_USERDATA, 0);
            ::DestroyWindow(hwndToDestroy);
        }
        CleanupResources();
        finishing_ = false;
    } else {
        CleanupResources();
    }
}

void CaptureOverlay::PrewarmProbe() {
    if (snapEnabled_ && snapRegions_) {
        probe_.Prewarm();
    }
}

bool CaptureOverlay::Start(
    HINSTANCE hInst,
    HWND notifyHwnd,
    const ImageBuffer& frozenScreen,
    RECT virtualRect,
    std::vector<WindowSnapRect> windows,
    std::function<void(CaptureResult)> onFinish) {
    if (active_ || finishing_) {
        return false;
    }

    guideColors_ = ResolveGuideColors(guideMode_);

    const int vw = RectWidth(virtualRect);
    const int vh = RectHeight(virtualRect);
    if (!hInst || frozenScreen.Empty() || vw <= 0 || vh <= 0) {
        return false;
    }

    if (!EnsureOverlayClassRegistered(hInst, &CaptureOverlay::WndProc)) {
        return false;
    }

    gdiplusScope_.emplace();

    LARGE_INTEGER freq{};
    ::QueryPerformanceFrequency(&freq);
    qpcFreq_ = freq.QuadPart > 0 ? freq.QuadPart : 10000000LL;
    lastPresentQpc_ = 0;

    notifyHwnd_ = notifyHwnd;
    virtualRect_ = virtualRect;
    windows_ = std::move(windows);
    onFinish_ = std::move(onFinish);
    mouseDown_ = false;
    dragging_ = false;
    hasPrevFrame_ = false;
    dirtyPending_ = false;
    timerArmed_ = false;
    anchorScreenPt_ = {};
    hoverRect_ = {};
    chainHwnd_ = nullptr;
    chain_.clear();
    chainHasDisplay_ = false;
    levelsUp_ = 0;
    defaultLevelsUp_ = 0;
    snapshot_ = ElementSnapshot{};
    snapshotHwnd_ = nullptr;
    prefetchCache_.Clear();
    prefetchRequested_ = false;
    stats_ = HoverStats{};
    lastRequestAtMs_ = 0;
    probeRequested_ = false;
    highlightHold_ = false;
    holdTimerArmed_ = false;
    firstProbeAnswerApplied_ = false;
    chainFromInterim_ = false;
    revealed_ = true;
    awaitingReveal_ = false;
    revealTimerArmed_ = false;
    pollTimerArmed_ = false;
    hasLastPolledCursor_ = false;
    startedAtMs_ = NowMs();
    shownAtMs_ = 0;
    deferredReveal_ = false;
    graceReactivations_ = 0;
    loggedSelfDeactivation_ = false;
    hoverHwnd_ = nullptr;
    loggedKeptInner_ = false;
    // Timing-log state for this capture (the hotkey/grabbed anchor ticks are
    // set by the app before Start and deliberately survive this reset).
    bufferPrepMs_ = 0;
    revealCalledTickMs_ = 0;
    setPosTickMs_ = 0;
    activatedTickMs_ = 0;
    firstPaintTickMs_ = 0;
    timingLogged_ = false;
    firstAnswerSpawnedTickMs_ = 0;
    firstAnswerReadyTickMs_ = 0;
    firstAnswerSentTickMs_ = 0;
    firstAnswerReceivedTickMs_ = 0;
    firstAnswerSource_ = 0;
    firstAnswerLevels_ = 0;
    firstAnswerRectCalls_ = 0;
    firstAnswerRectMs_ = 0;
    firstAnswerSlowestMs_ = 0;
    firstAnswerSlowestChildren_ = 0;
    firstAnswerSlowestDepth_ = 0;
    firstAnswerRejectedMs_ = 0;
    preliminaryApplied_ = false;
    firstFrameKind_ = L"none";
    firstFrameSentTickMs_ = 0;
    firstFramePrelimMs_ = 0;
    firstFrameLevels_ = 0;
    firstFrameElement_ = false;
    capExtended_ = false;
    prelimSentTickMs_ = 0;
    completeChangedHighlight_ = false;
    completeChangedKnown_ = false;
    dragRect_ = {};
    prevSelLocal_ = {};
    prevBorderOuter_ = {};
    prevPillLocal_ = {};
    prevLoupeLocal_ = {};

    POINT initialPt{};
    if (initialCursorOverrideForTest_) {
        initialPt = *initialCursorOverrideForTest_;
        initialCursorOverrideForTest_.reset();
        // Synthetic point: no baseline here; ArmRevealTimers takes the real cursor as its own.
        hasLastPolledCursor_ = false;
    } else if (::GetCursorPos(&initialPt)) {
        // The real cursor the first query below is issued for: ArmRevealTimers follows
        // any physical move from here instead of missing it.
        lastPolledCursor_ = initialPt;
        hasLastPolledCursor_ = true;
    } else {
        initialPt.x = virtualRect_.left + vw / 2;
        initialPt.y = virtualRect_.top + vh / 2;
        hasLastPolledCursor_ = false;
    }
    cursorScreenPt_ = ClampScreenPoint(initialPt);

    // The window is created hidden. With element regions on and the cursor over a probed
    // window it stays hidden until the first probe answer covering the cursor is applied
    // (deferred reveal), so the screen never switches to a dimmed overlay without the
    // resolved highlight. Every other initial target (desktop, taskbar, a window without
    // an HWND, regions off) needs no probe answer and is shown at the end of Start.
    active_ = true;
    previousForeground_ = ::GetForegroundWindow();
    hwnd_ = ::CreateWindowExW(
        WS_EX_TOPMOST | WS_EX_TOOLWINDOW,
        kOverlayClassName,
        L"Pellic Capture",
        WS_POPUP,
        virtualRect_.left,
        virtualRect_.top,
        vw,
        vh,
        nullptr,
        nullptr,
        hInst,
        this);

    if (!hwnd_) {
        active_ = false;
        onFinish_ = nullptr;
        CleanupResources();
        return false;
    }

    auto failStart = [&]() {
        DisarmRevealTimers();
        if (holdTimerArmed_ && hwnd_) {
            ::KillTimer(hwnd_, kTimerHighlightHold);
            holdTimerArmed_ = false;
        }
        HWND hwndToDestroy = hwnd_;
        hwnd_ = nullptr;
        ::SetWindowLongPtrW(hwndToDestroy, GWLP_USERDATA, 0);
        ::DestroyWindow(hwndToDestroy);
        active_ = false;
        onFinish_ = nullptr;
        CleanupResources();
        return false;
    };

    // Start the probe helper and issue the first query before building the frozen/dimmed
    // buffers below, so the (cold, hundreds of ms) first round trip overlaps the
    // full-screen clone + dim pass instead of following it. The probe runs while the
    // overlay is not yet covering the target, so its ElementFromPoint path may answer
    // directly; once revealed, later queries use the anchored MSAA/descent paths.
    bool initialNeedsProbe = false;
    if (snapEnabled_ && snapRegions_) {
        if (const WindowSnapRect* snap = FindWindowSnapAtPoint(windows_, cursorScreenPt_)) {
            const RECT clamped = ClampToVirtualRect(snap->rect);
            initialNeedsProbe = snap->hwnd != nullptr && !snap->isTaskbar &&
                                RectWidth(clamped) >= kMinSelectionSizePx &&
                                RectHeight(clamped) >= kMinSelectionSizePx;
        }
    }
    const bool probeStarted = snapEnabled_ && snapRegions_ && probe_.Start(hwnd_, kMsgElementResult);
    awaitingReveal_ = probeStarted && initialNeedsProbe;
    deferredReveal_ = awaitingReveal_;
    revealed_ = !awaitingReveal_;
    UpdateHoverAt(cursorScreenPt_);  // issues the first element query for the initial position
    if (awaitingReveal_) {
        ArmRevealTimers();
    }

    const ULONGLONG bufferStartTick = NowMs();
    frozenCopy_ = frozenScreen.Clone();
    dimmedBg_ = CreateDimmedBuffer(frozenCopy_);
    backBuffer_ = ImageBuffer::Create(vw, vh);

    if (frozenCopy_.Empty() || dimmedBg_.Empty() || backBuffer_.Empty()) {
        return failStart();
    }

    HDC screenDc = ::GetDC(nullptr);
    backDc_.reset(::CreateCompatibleDC(screenDc));
    frozenDc_.reset(::CreateCompatibleDC(screenDc));
    dimmedDc_.reset(::CreateCompatibleDC(screenDc));
    if (screenDc) {
        ::ReleaseDC(nullptr, screenDc);
    }
    if (!backDc_ || !frozenDc_ || !dimmedDc_) {
        return failStart();
    }

    oldBackBmp_ = ::SelectObject(backDc_.get(), backBuffer_.Bitmap());
    oldFrozenBmp_ = ::SelectObject(frozenDc_.get(), frozenCopy_.Bitmap());
    oldDimmedBmp_ = ::SelectObject(dimmedDc_.get(), dimmedBg_.Bitmap());
    if (!oldBackBmp_ || oldBackBmp_ == HGDI_ERROR ||
        !oldFrozenBmp_ || oldFrozenBmp_ == HGDI_ERROR ||
        !oldDimmedBmp_ || oldDimmedBmp_ == HGDI_ERROR) {
        if (oldBackBmp_ == HGDI_ERROR) {
            oldBackBmp_ = nullptr;
        }
        if (oldFrozenBmp_ == HGDI_ERROR) {
            oldFrozenBmp_ = nullptr;
        }
        if (oldDimmedBmp_ == HGDI_ERROR) {
            oldDimmedBmp_ = nullptr;
        }
        return failStart();
    }

    // Initialize backBuffer_ once from dimmedBg_ (single contiguous memcpy when widths match).
    CopyBufferRect(dimmedBg_, backBuffer_, RECT{0, 0, vw, vh});

    // Prepare everything the first frame needs while still hidden: rendering
    // the size pill now pays the first GDI+ font load/measure here (overlapped
    // with the helper's answer) instead of inside the reveal, so an arriving
    // answer only has to compose the highlight, show, and paint. The cached
    // pill is for the current logical size; the element-level pill reuses the
    // warmed font path when it is composed at reveal time.
    if (snapEnabled_ && RectWidth(hoverRect_) > 0 && RectHeight(hoverRect_) > 0) {
        EnsurePillCache(RectWidth(hoverRect_), RectHeight(hoverRect_), GetWindowDpiScale(hwnd_));
    }
    bufferPrepMs_ = NowMs() - bufferStartTick;

    if (revealed_) {
        ShowOverlayWindow(RevealReason::Immediate);
    }
    // Otherwise the window stays hidden: RevealOverlay shows it with the resolved
    // highlight as its first frame (or the reveal cap timer shows the logical rect).
    return true;
}

void CaptureOverlay::Cancel() {
    Finish(CaptureResult{false, RECT{}});
}

bool CaptureOverlay::IsActive() const noexcept {
    return active_;
}

HWND CaptureOverlay::Handle() const noexcept {
    return hwnd_;
}

LRESULT CALLBACK CaptureOverlay::WndProc(HWND hwnd, UINT msg, WPARAM wParam, LPARAM lParam) {
    CaptureOverlay* self = nullptr;
    if (msg == WM_NCCREATE) {
        const auto* cs = reinterpret_cast<const CREATESTRUCTW*>(lParam);
        self = static_cast<CaptureOverlay*>(cs->lpCreateParams);
        ::SetWindowLongPtrW(hwnd, GWLP_USERDATA, reinterpret_cast<LONG_PTR>(self));
    } else {
        self = reinterpret_cast<CaptureOverlay*>(::GetWindowLongPtrW(hwnd, GWLP_USERDATA));
    }

    if (msg == WM_NCDESTROY) {
        ::SetWindowLongPtrW(hwnd, GWLP_USERDATA, 0);
    }

    if (self) {
        return self->HandleMessage(hwnd, msg, wParam, lParam);
    }
    return ::DefWindowProcW(hwnd, msg, wParam, lParam);
}

LRESULT CaptureOverlay::HandleMessage(HWND hwnd, UINT msg, WPARAM wParam, LPARAM lParam) {
    switch (msg) {
        case WM_ERASEBKGND:
            return 1;

        case WM_SETCURSOR:
            if (LOWORD(lParam) == HTCLIENT) {
                ::SetCursor(::LoadCursorW(nullptr, IDC_CROSS));
                return TRUE;
            }
            break;

        case WM_PAINT:
            OnPaint();
            return 0;

        case WM_PRINTCLIENT: {
            if (!hasPrevFrame_ || dirtyPending_) {
                if (timerArmed_) {
                    ::KillTimer(hwnd, kTimerFramePace);
                    timerArmed_ = false;
                }
                std::vector<RECT> dummyDirty;
                ComposeBackBuffer(dummyDirty);
                LARGE_INTEGER now{};
                ::QueryPerformanceCounter(&now);
                lastPresentQpc_ = now.QuadPart;
                dirtyPending_ = false;
            }
            HDC targetDc = reinterpret_cast<HDC>(wParam);
            if (targetDc && backDc_ && !backBuffer_.Empty()) {
                ::BitBlt(
                    targetDc,
                    0,
                    0,
                    backBuffer_.Width(),
                    backBuffer_.Height(),
                    backDc_.get(),
                    0,
                    0,
                    SRCCOPY);
            }
            return 0;
        }

        case WM_TIMER:
            if (wParam == kTimerRevealCap) {
                // A Win32 timer repeats until KillTimer: clearing the flag alone would
                // leave it firing every interval. Re-arming (TryExtendRevealCap) sets it again.
                ::KillTimer(hwnd, kTimerRevealCap);
                revealTimerArmed_ = false;
                if (awaitingReveal_) {
                    // Prefer a queued preliminary/complete answer over the
                    // window level: drain pending results first (an early or
                    // partial frame reveals with its region-level prefix).
                    while (awaitingReveal_ && ApplyElementResultFollowingCursor()) {
                    }
                }
                if (awaitingReveal_) {
                    // At the 500 ms cap with a live helper answer still under
                    // way, extend once to the absolute 750 ms bound; the
                    // re-armed timer (or the poll) fires the cap there.
                    if (TryExtendRevealCap()) {
                        return 0;
                    }
                    // Bounded hidden wait expired with no applied answer (slow/hung
                    // helper): show the overlay with the best chain in hand
                    // (the logical window level when nothing better landed).
                    // RevealOverlay forces the first frame.
                    RevealAtCapExpiry();
                }
                return 0;
            }
            if (wParam == kTimerHiddenPoll) {
                PollCursorWhileHidden();
                return 0;
            }
            if (wParam == kTimerHighlightHold) {
                ::KillTimer(hwnd, kTimerHighlightHold);  // one-shot: stop it before the flag is cleared
                holdTimerArmed_ = false;
                if (highlightHold_) {
                    // Bounded wait expired with no applied answer (slow/hung helper):
                    // show the current window-level highlight instead of waiting longer.
                    highlightHold_ = false;
                    RequestFrameUpdate();
                }
                return 0;
            }
            if (wParam == kTimerFramePace) {
                ::KillTimer(hwnd, kTimerFramePace);
                timerArmed_ = false;
                if (dirtyPending_ && active_ && !finishing_) {
                    ComposeAndPresent();
                }
                return 0;
            }
            break;

        case WM_MOUSEMOVE: {
            const POINT screenPt = ClampScreenPoint(ClientToScreenPoint(lParam));
            cursorScreenPt_ = screenPt;
            if (mouseDown_) {
                if (!dragging_) {
                    const int dx = std::abs(screenPt.x - anchorScreenPt_.x);
                    const int dy = std::abs(screenPt.y - anchorScreenPt_.y);
                    if (dx * dx + dy * dy >= kDragThresholdPx * kDragThresholdPx) {
                        dragging_ = true;
                    }
                }
                if (dragging_) {
                    UpdateDragRect(screenPt);
                    RequestFrameUpdate();
                }
            } else {
                const RECT prevHover = hoverRect_;
                const bool prevHold = highlightHold_;
                const bool prevAwaiting = awaitingReveal_;
                UpdateHoverAt(screenPt);
                // Repaint when the rectangle changed, when a hold cleared at the same
                // rectangle (the painted selection goes from suppressed to shown), or
                // when this move revealed the overlay (its first frame is forced by
                // RevealOverlay; RequestFrameUpdate is then a harmless no-change pass).
                if (prevAwaiting != awaitingReveal_ || prevHold != highlightHold_ ||
                    !::EqualRect(&prevHover, &hoverRect_)) {
                    RequestFrameUpdate();
                }
            }
            return 0;
        }

        case kMsgElementResult:
            if (active_ && !finishing_ && !mouseDown_) {
                const RECT prevHover = hoverRect_;
                const bool prevHold = highlightHold_;
                const bool prevAwaiting = awaitingReveal_;
                const bool applied = ApplyElementResultFollowingCursor();
                // An applied answer must repaint even when the resolved rectangle equals
                // the logical one already held during the hold (e.g. the window level):
                // clearing the hold changes the painted selection from nothing to that
                // rectangle, which a rectangle-only comparison would miss and leave the
                // highlight invisible until the next mouse move.
                if (applied || prevAwaiting != awaitingReveal_ || prevHold != highlightHold_ ||
                    !::EqualRect(&prevHover, &hoverRect_)) {
                    RequestFrameUpdate();
                }
            }
            return 0;

        case WM_MOUSEWHEEL:
            // Wheel up = the parent element (ends at the whole display), wheel down = back inward.
            if (active_ && !finishing_ && !mouseDown_ && revealed_ && snapEnabled_ && !highlightHold_ && chain_.size() > 1) {
                // Stale-chain guard: the chain in hand must describe the point
                // under the cursor. If its innermost level does not contain the
                // cursor (the move to this point has not landed its answer or
                // snapshot yet), re-resolve locally; without a local hit, ignore
                // the step instead of stepping the previous point's chain.
                if (::PtInRect(&chain_.back().rect, cursorScreenPt_) == FALSE &&
                    !TryApplySnapshot(cursorScreenPt_)) {
                    return 0;
                }
                const int delta = GET_WHEEL_DELTA_WPARAM(wParam);
                if (delta != 0) {
                    const RECT prevHover = hoverRect_;
                    levelsUp_ = StepLevelsUp(levelsUp_, static_cast<int>(chain_.size()), delta > 0 ? 1 : -1);
                    // Remember the wheel choice (cleared when wheeling back to the
                    // default level at the cursor): a window target when the wheel
                    // lands on the Window level, a size target otherwise, so later
                    // hover points keep that level kind/size without more wheel input.
                    UpdateStickyTargetAfterWheel(chain_, cursorScreenPt_, chainHasDisplay_,
                                                 ChainMinSizePx(), levelsUp_, stickyTarget_);
                    RefreshHoverFromChain();
                    if (!::EqualRect(&prevHover, &hoverRect_)) {
                        RequestFrameUpdate();
                    }
                }
            }
            return 0;

        case WM_LBUTTONDOWN: {
            const POINT screenPt = ClampScreenPoint(ClientToScreenPoint(lParam));
            cursorScreenPt_ = screenPt;
            anchorScreenPt_ = screenPt;
            mouseDown_ = true;
            dragging_ = false;
            dragRect_ = RECT{screenPt.x, screenPt.y, screenPt.x, screenPt.y};
            ::SetCapture(hwnd);
            return 0;
        }

        case WM_LBUTTONUP: {
            if (!mouseDown_) {
                return 0;
            }
            const POINT screenPt = ClampScreenPoint(ClientToScreenPoint(lParam));
            cursorScreenPt_ = screenPt;
            const bool wasDragging = dragging_;
            if (wasDragging) {
                UpdateDragRect(screenPt);
            }
            mouseDown_ = false;
            dragging_ = false;
            if (::GetCapture() == hwnd) {
                ::ReleaseCapture();
            }

            if (!wasDragging && !snapEnabled_) {
                // Snapping off: there is no visible highlight to capture and no logical
                // rectangle either. A click without drag does nothing and the overlay
                // stays up (drag-select, Esc or right-click still work). During a
                // transition hold (or before the deferred reveal, where real clicks
                // cannot reach the hidden window) a click instead captures the logical
                // rectangle, as a click before the first probe answer always did; only
                // the painted highlight and the wheel wait for the answer.
                return 0;
            }
            const RECT candidate = wasDragging ? dragRect_ : hoverRect_;
            if (RectWidth(candidate) >= kMinSelectionSizePx &&
                RectHeight(candidate) >= kMinSelectionSizePx) {
                Finish(CaptureResult{true, candidate});
            } else {
                Cancel();
            }
            return 0;
        }

        // Right-click cancels on release, not on press: cancelling on the press closed
        // the overlay before the button came up, so the release reached the window
        // below and opened its context menu. The press is swallowed here.
        case WM_RBUTTONDOWN:
            return 0;

        case WM_RBUTTONUP:
            Cancel();
            return 0;

        case WM_KEYDOWN:
            if (wParam == VK_ESCAPE) {
                Cancel();
                return 0;
            }
            if (wParam == VK_RETURN || wParam == VK_SPACE) {
                POINT pt{};
                if (!::GetCursorPos(&pt)) {
                    pt = cursorScreenPt_;
                }
                const RECT monitorRect = GetMonitorRectAtPoint(ClampScreenPoint(pt));
                if (RectWidth(monitorRect) >= kMinSelectionSizePx &&
                    RectHeight(monitorRect) >= kMinSelectionSizePx) {
                    Finish(CaptureResult{true, monitorRect});
                } else {
                    Cancel();
                }
                return 0;
            }
            break;

        case WM_CAPTURECHANGED:
            if (mouseDown_ && !finishing_ && reinterpret_cast<HWND>(lParam) != hwnd) {
                mouseDown_ = false;
                dragging_ = false;
                LogOverlayEnd(L"mouse capture taken", L"new capture owner " + std::to_wstring(static_cast<unsigned long long>(lParam)));
                Cancel();
                return 0;
            }
            break;

        case WM_ACTIVATEAPP:
            if (wParam == FALSE && active_ && !finishing_) {
                // lParam is the thread that got the activation. Hidden (awaiting the probe
                // answer) or just shown: stay, see HandleAppDeactivated.
                if (HandleAppDeactivated(lParam)) {
                    return 0;
                }
                Cancel();
                return 0;
            }
            break;

        case kMsgReassertActivation:
            if (active_ && !finishing_ && revealed_ && hwnd_) {
                ::SetWindowPos(hwnd_, HWND_TOPMOST, 0, 0, 0, 0, SWP_NOMOVE | SWP_NOSIZE | SWP_NOACTIVATE);
                TryActivateOverlayWindow(hwnd_);
            }
            return 0;

        case WM_CLOSE:
            if (active_ && !finishing_) {
                LogOverlayEnd(L"WM_CLOSE", std::wstring());
            }
            Cancel();
            return 0;

        case WM_DESTROY:
            if (active_ && !finishing_) {
                LogOverlayEnd(L"window destroyed", std::wstring());
                if (timerArmed_) {
                    ::KillTimer(hwnd, kTimerFramePace);
                    timerArmed_ = false;
                }
                hwnd_ = nullptr;
                Cancel();
                return 0;
            }
            break;

        default:
            break;
    }

    return ::DefWindowProcW(hwnd, msg, wParam, lParam);
}

void CaptureOverlay::OnPaint() {
    if (dirtyPending_ && hasPrevFrame_) {
        if (timerArmed_) {
            ::KillTimer(hwnd_, kTimerFramePace);
            timerArmed_ = false;
        }
        ComposeAndPresent();
    }

    PAINTSTRUCT ps{};
    HDC hdc = ::BeginPaint(hwnd_, &ps);
    if (!hdc || !backDc_ || backBuffer_.Empty()) {
        ::EndPaint(hwnd_, &ps);
        return;
    }

    if (!hasPrevFrame_) {
        std::vector<RECT> dummyDirty;
        ComposeBackBuffer(dummyDirty);
        LARGE_INTEGER now{};
        ::QueryPerformanceCounter(&now);
        lastPresentQpc_ = now.QuadPart;
        dirtyPending_ = false;
    }

    const int vw = backBuffer_.Width();
    const int vh = backBuffer_.Height();
    const int paintX = (std::max)(0, static_cast<int>(ps.rcPaint.left));
    const int paintY = (std::max)(0, static_cast<int>(ps.rcPaint.top));
    const int paintR = (std::min)(vw, static_cast<int>(ps.rcPaint.right));
    const int paintB = (std::min)(vh, static_cast<int>(ps.rcPaint.bottom));
    if (paintR > paintX && paintB > paintY) {
        ::BitBlt(
            hdc,
            paintX,
            paintY,
            paintR - paintX,
            paintB - paintY,
            backDc_.get(),
            paintX,
            paintY,
            SRCCOPY);
    }

    if (revealed_ && firstPaintTickMs_ == 0 && paintR > paintX && paintB > paintY) {
        firstPaintTickMs_ = NowMs();
        LogCaptureTiming();
    }
    ::EndPaint(hwnd_, &ps);
}

void CaptureOverlay::RequestFrameUpdate() {
    if (!hwnd_ || !active_ || finishing_) {
        return;
    }
    if (!revealed_) {
        // Still hidden waiting for the first probe answer: nothing to present. The
        // reveal itself forces a full first frame (see RevealOverlay).
        dirtyPending_ = true;
        return;
    }

    LARGE_INTEGER now{};
    ::QueryPerformanceCounter(&now);
    const double elapsedSec =
        (lastPresentQpc_ == 0)
            ? kMinFrameIntervalSec
            : static_cast<double>(now.QuadPart - lastPresentQpc_) / static_cast<double>(qpcFreq_);

    if (elapsedSec >= kMinFrameIntervalSec) {
        if (timerArmed_) {
            ::KillTimer(hwnd_, kTimerFramePace);
            timerArmed_ = false;
        }
        ComposeAndPresent();
    } else {
        dirtyPending_ = true;
        if (!timerArmed_) {
            ::SetTimer(hwnd_, kTimerFramePace, 4, nullptr);
            timerArmed_ = true;
        }
    }
}

void CaptureOverlay::ComposeAndPresent() {
    if (!hwnd_ || !backDc_ || dimmedBg_.Empty() || frozenCopy_.Empty() || backBuffer_.Empty()) {
        return;
    }

    std::vector<RECT> dirtyRects;
    dirtyRects.reserve(24);
    ComposeBackBuffer(dirtyRects);

    LARGE_INTEGER now{};
    ::QueryPerformanceCounter(&now);
    lastPresentQpc_ = now.QuadPart;
    dirtyPending_ = false;

    if (dirtyRects.empty()) {
        return;
    }

    CoalesceDirtyRects(dirtyRects);

    HDC wndDc = ::GetDC(hwnd_);
    if (!wndDc) {
        return;
    }

    for (const RECT& rc : dirtyRects) {
        const int w = RectWidth(rc);
        const int h = RectHeight(rc);
        if (w > 0 && h > 0) {
            ::BitBlt(wndDc, rc.left, rc.top, w, h, backDc_.get(), rc.left, rc.top, SRCCOPY);
        }
    }
    ::ReleaseDC(hwnd_, wndDc);
    if (revealed_ && firstPaintTickMs_ == 0) {
        firstPaintTickMs_ = NowMs();
        LogCaptureTiming();
    }
}

bool CaptureOverlay::EnsurePillCache(int selW, int selH, float dpiScale) {
    if (selW <= 0 || selH <= 0) {
        return false;
    }
    if (!pillCache_.Empty() &&
        cachedPillW_ == selW &&
        cachedPillH_ == selH &&
        std::abs(cachedPillDpi_ - dpiScale) < 1e-4f) {
        return true;
    }

    wchar_t text[64]{};
    ::swprintf_s(text, std::size(text), L"%d \u00D7 %d", selW, selH);

    const float fontPx = static_cast<float>(ScaleDip(12, dpiScale));
    Gdiplus::FontFamily preferredFamily(theme::ResolvePreferredUiFontName());
    Gdiplus::FontFamily fallbackFamily(L"Segoe UI");
    const Gdiplus::FontFamily* activeFamily =
        preferredFamily.IsAvailable() ? &preferredFamily : &fallbackFamily;
    Gdiplus::Font font(activeFamily, fontPx, Gdiplus::FontStyleBold, Gdiplus::UnitPixel);

    Gdiplus::StringFormat fmt;
    fmt.SetAlignment(Gdiplus::StringAlignmentCenter);
    fmt.SetLineAlignment(Gdiplus::StringAlignmentCenter);

    Gdiplus::RectF measured{};
    {
        Gdiplus::Bitmap measureBmp(1, 1, PixelFormat32bppPARGB);
        Gdiplus::Graphics measureG(&measureBmp);
        measureG.SetTextRenderingHint(Gdiplus::TextRenderingHintAntiAliasGridFit);
        measureG.MeasureString(text, -1, &font, Gdiplus::PointF(0.0f, 0.0f), &fmt, &measured);
    }

    const float padX = static_cast<float>(ScaleDip(9, dpiScale));
    const float padY = static_cast<float>(ScaleDip(4, dpiScale));
    const int pillW = (std::max)(1, static_cast<int>(std::ceil(measured.Width + padX * 2.0f)));
    const int pillH = (std::max)(1, static_cast<int>(std::ceil(measured.Height + padY * 2.0f)));

    ImageBuffer cache = ImageBuffer::Create(pillW, pillH);
    if (cache.Empty()) {
        return false;
    }

    {
        Gdiplus::Bitmap bmp(
            pillW,
            pillH,
            cache.Stride(),
            PixelFormat32bppPARGB,
            cache.Pixels());
        if (bmp.GetLastStatus() != Gdiplus::Ok) {
            return false;
        }

        Gdiplus::Graphics graphics(&bmp);
        graphics.SetSmoothingMode(Gdiplus::SmoothingModeAntiAlias);
        graphics.SetTextRenderingHint(Gdiplus::TextRenderingHintAntiAliasGridFit);

        const Gdiplus::RectF pillRect(
            0.5f,
            0.5f,
            (std::max)(1.0f, static_cast<float>(pillW) - 1.0f),
            (std::max)(1.0f, static_cast<float>(pillH) - 1.0f));
        const float radius = static_cast<float>(ScaleDip(theme::kRadiusSmall, dpiScale));

        Gdiplus::GraphicsPath path;
        theme::AddRoundedRect(path, pillRect, radius);

        Gdiplus::SolidBrush bgBrush(theme::ToGdiplusColor(theme::kBgWindow, 232));
        graphics.FillPath(&bgBrush, &path);

        Gdiplus::Pen borderPen(theme::ToGdiplusColor(theme::kBorderSubtle, 240), 1.0f);
        graphics.DrawPath(&borderPen, &path);

        Gdiplus::SolidBrush textBrush(theme::ToGdiplusColor(theme::kTextPrimary, 255));
        const Gdiplus::RectF textRect(0.0f, 0.0f, static_cast<float>(pillW), static_cast<float>(pillH));
        graphics.DrawString(text, -1, &font, textRect, &fmt, &textBrush);
    }

    pillCache_ = std::move(cache);
    cachedPillW_ = selW;
    cachedPillH_ = selH;
    cachedPillDpi_ = dpiScale;
    return true;
}

void CaptureOverlay::EnsureLoupeMask(int loupeSize, float radius) {
    if (!loupeMask_.empty() &&
        loupeMaskSize_ == loupeSize &&
        std::abs(loupeMaskRadius_ - radius) < 1e-4f) {
        return;
    }

    const int maskSide = loupeSize + kLoupeMaskPadPx * 2;
    loupeMask_.assign(static_cast<size_t>(maskSide) * static_cast<size_t>(maskSide), LoupeMaskPixel{});

    const float half = static_cast<float>(loupeSize) * 0.5f;
    const float clampedR = (std::min)(radius, half);
    const float innerHalfExtent = half - clampedR;

    const float accentR = static_cast<float>(ColorR(guideColors_.accent));
    const float accentG = static_cast<float>(ColorG(guideColors_.accent));
    const float accentB = static_cast<float>(ColorB(guideColors_.accent));

    for (int my = 0; my < maskSide; ++my) {
        const int ly = my - kLoupeMaskPadPx;
        const float py = static_cast<float>(ly) + 0.5f;
        const float cy = py - half;
        const float qy = std::abs(cy) - innerHalfExtent;

        for (int mx = 0; mx < maskSide; ++mx) {
            const int lx = mx - kLoupeMaskPadPx;
            const float px = static_cast<float>(lx) + 0.5f;
            const float cx = px - half;
            const float qx = std::abs(cx) - innerHalfExtent;

            const float outDist = std::hypot((std::max)(qx, 0.0f), (std::max)(qy, 0.0f));
            const float inDist = (std::min)((std::max)(qx, qy), 0.0f);
            const float sdf = outDist + inDist - clampedR;

            const float clipCov = std::clamp(0.5f - sdf, 0.0f, 1.0f);
            const float outerCov =
                std::clamp(1.0f - std::abs(sdf - 0.35f) / 0.95f, 0.0f, 1.0f) * (200.0f / 255.0f);
            const float innerCov =
                std::clamp(1.0f - std::abs(sdf + 0.6f) / 0.85f, 0.0f, 1.0f) * (240.0f / 255.0f);

            const float outAlpha = innerCov + outerCov * (1.0f - innerCov);
            LoupeMaskPixel& cell = loupeMask_[static_cast<size_t>(my) * static_cast<size_t>(maskSide) + static_cast<size_t>(mx)];
            cell.clipAlpha = static_cast<uint8_t>(std::lround(clipCov * 255.0f));

            if (outAlpha > 0.002f) {
                const float invOutA = 1.0f / outAlpha;
                const float outerWeight = outerCov * (1.0f - innerCov);
                cell.frameR = static_cast<uint8_t>(std::clamp(
                    std::lround((accentR * innerCov + 10.0f * outerWeight) * invOutA), 0L, 255L));
                cell.frameG = static_cast<uint8_t>(std::clamp(
                    std::lround((accentG * innerCov + 12.0f * outerWeight) * invOutA), 0L, 255L));
                cell.frameB = static_cast<uint8_t>(std::clamp(
                    std::lround((accentB * innerCov + 16.0f * outerWeight) * invOutA), 0L, 255L));
                cell.frameAlpha = static_cast<uint8_t>(std::clamp(
                    std::lround(outAlpha * 255.0f), 0L, 255L));
            }
        }
    }

    loupeMaskSize_ = loupeSize;
    loupeMaskRadius_ = radius;
}

void CaptureOverlay::ComposeBackBuffer(std::vector<RECT>& outDirtyRects) {
    const int vw = backBuffer_.Width();
    const int vh = backBuffer_.Height();
    const RECT virtualLocal{0, 0, vw, vh};

    // While the transition hold is active (and the user is not dragging) nothing is
    // highlighted: the frozen dimmed screen only, until the first applied probe answer
    // reveals the resolved level in one step. While still hidden no frame is presented
    // at all; suppressing here keeps any forced compose (WM_PRINTCLIENT) highlight-free.
    const RECT activeScreenRect =
        dragging_ ? dragRect_ : ((!revealed_ || highlightHold_) ? RECT{} : hoverRect_);
    const int selX = activeScreenRect.left - virtualRect_.left;
    const int selY = activeScreenRect.top - virtualRect_.top;
    const int selW = RectWidth(activeScreenRect);
    const int selH = RectHeight(activeScreenRect);

    const RECT currSelLocal =
        (selW > 0 && selH > 0)
            ? ClampRectToCanvas(RECT{selX, selY, selX + selW, selY + selH}, vw, vh)
            : RECT{};
    const RECT currBorderOuter =
        (selW > 0 && selH > 0)
            ? ClampRectToCanvas(RECT{selX - 1, selY - 1, selX + selW + 1, selY + selH + 1}, vw, vh)
            : RECT{};

    const float dpiScale = GetWindowDpiScale(hwnd_);
    const RECT monScreen = GetMonitorRectAtPoint(cursorScreenPt_);
    const RECT monLocal{
        monScreen.left - virtualRect_.left,
        monScreen.top - virtualRect_.top,
        monScreen.right - virtualRect_.left,
        monScreen.bottom - virtualRect_.top};

    POINT pillOrigin{};
    RECT currPillLocal{};
    bool hasPill = false;
    if (selW > 0 && selH > 0 && EnsurePillCache(selW, selH, dpiScale)) {
        pillOrigin = ComputePillOrigin(
            pillCache_.Width(),
            pillCache_.Height(),
            dpiScale,
            selX,
            selY,
            selH,
            monLocal,
            virtualLocal);
        currPillLocal = ClampRectToCanvas(
            RECT{
                pillOrigin.x,
                pillOrigin.y,
                pillOrigin.x + pillCache_.Width(),
                pillOrigin.y + pillCache_.Height()},
            vw,
            vh);
        hasPill = RectWidth(currPillLocal) > 0 && RectHeight(currPillLocal) > 0;
    }

    int loupeX = 0;
    int loupeY = 0;
    int loupeSize = 0;
    RECT currLoupeLocal{};
    bool hasLoupe = false;
    const POINT cursorLocal{
        cursorScreenPt_.x - virtualRect_.left,
        cursorScreenPt_.y - virtualRect_.top};
    if (dragging_ && ComputeLoupeOrigin(dpiScale, cursorLocal, monLocal, virtualLocal, loupeX, loupeY, loupeSize)) {
        currLoupeLocal = ClampRectToCanvas(
            RECT{
                loupeX - kLoupeMaskPadPx,
                loupeY - kLoupeMaskPadPx,
                loupeX + loupeSize + kLoupeMaskPadPx,
                loupeY + loupeSize + kLoupeMaskPadPx},
            vw,
            vh);
        hasLoupe = RectWidth(currLoupeLocal) > 0 && RectHeight(currLoupeLocal) > 0;
    }

    if (hasPrevFrame_ &&
        !dragging_ &&
        ::EqualRect(&currSelLocal, &prevSelLocal_) &&
        ::EqualRect(&currBorderOuter, &prevBorderOuter_) &&
        ::EqualRect(&currPillLocal, &prevPillLocal_) &&
        ::EqualRect(&currLoupeLocal, &prevLoupeLocal_)) {
        return;
    }

    if (!hasPrevFrame_) {
        // backBuffer_ was initialized from dimmedBg_ in Start(); apply initial bright cutout.
        if (RectWidth(currSelLocal) > 0 && RectHeight(currSelLocal) > 0) {
            CopyBufferRect(frozenCopy_, backBuffer_, currSelLocal);
        }
        outDirtyRects.push_back(virtualLocal);
    } else {
        // Step A: Restore previously-drawn HUD overlays (pill, loupe, 3px border strips).
        RestoreRectFromBackground(dimmedBg_, frozenCopy_, backBuffer_, prevPillLocal_, currSelLocal, outDirtyRects);
        RestoreRectFromBackground(dimmedBg_, frozenCopy_, backBuffer_, prevLoupeLocal_, currSelLocal, outDirtyRects);
        RestoreBorderStripsFromBackground(
            dimmedBg_,
            frozenCopy_,
            backBuffer_,
            prevBorderOuter_,
            currSelLocal,
            outDirtyRects);

        // Step B: Update only the brightness delta between prevSelLocal_ and currSelLocal.
        if (!::EqualRect(&currSelLocal, &prevSelLocal_)) {
            std::vector<RECT> brightStrips;
            brightStrips.reserve(4);
            SubtractRectStrips(currSelLocal, prevSelLocal_, brightStrips);
            for (const RECT& strip : brightStrips) {
                CopyBufferRect(frozenCopy_, backBuffer_, strip);
                outDirtyRects.push_back(strip);
            }

            std::vector<RECT> dimStrips;
            dimStrips.reserve(4);
            SubtractRectStrips(prevSelLocal_, currSelLocal, dimStrips);
            for (const RECT& strip : dimStrips) {
                CopyBufferRect(dimmedBg_, backBuffer_, strip);
                outDirtyRects.push_back(strip);
            }
        }
    }

    // Step C: Direct pixel rendering of selection border, cached size pill, and magnifier loupe.
    if (selW > 0 && selH > 0) {
        DrawSelectionBorderPixels(backBuffer_, selX, selY, selW, selH, guideColors_.accent);
        if (hasPrevFrame_) {
            AddBorderStrips(currBorderOuter, outDirtyRects);
        }

        if (hasPill) {
            BlitPremultipliedRect(pillCache_, backBuffer_, pillOrigin.x, pillOrigin.y);
            if (hasPrevFrame_) {
                outDirtyRects.push_back(currPillLocal);
            }
        }
    }

    if (hasLoupe) {
        const float loupeRadius = static_cast<float>(ScaleDip(theme::kRadiusLarge, dpiScale));
        EnsureLoupeMask(loupeSize, loupeRadius);

        const int maskStride = loupeSize + kLoupeMaskPadPx * 2;
        const int halfSrc = kLoupeSourceSidePx / 2;
        const int cx = loupeSize / 2;
        const int cy = loupeSize / 2;

        const uint8_t bgR = ColorR(theme::kBgWindow);
        const uint8_t bgG = ColorG(theme::kBgWindow);
        const uint8_t bgB = ColorB(theme::kBgWindow);
        const uint8_t accentHoverR = ColorR(guideColors_.hover);
        const uint8_t accentHoverG = ColorG(guideColors_.hover);
        const uint8_t accentHoverB = ColorB(guideColors_.hover);

        const int frozenW = frozenCopy_.Width();
        const int frozenH = frozenCopy_.Height();
        const size_t frozenStride = static_cast<size_t>(frozenCopy_.Stride());
        const uint8_t* frozenPixels = frozenCopy_.Pixels();

        const size_t backStride = static_cast<size_t>(backBuffer_.Stride());
        uint8_t* backPixels = backBuffer_.Pixels();

        const int lyBegin = (std::max)(-kLoupeMaskPadPx, -loupeY);
        const int lyEnd = (std::min)(loupeSize + kLoupeMaskPadPx, vh - loupeY);
        const int lxBegin = (std::max)(-kLoupeMaskPadPx, -loupeX);
        const int lxEnd = (std::min)(loupeSize + kLoupeMaskPadPx, vw - loupeX);

        for (int ly = lyBegin; ly < lyEnd; ++ly) {
            const int dstY = loupeY + ly;
            uint8_t* __restrict dRow = backPixels + static_cast<size_t>(dstY) * backStride;
            const int my = ly + kLoupeMaskPadPx;
            const LoupeMaskPixel* __restrict maskRow =
                loupeMask_.data() + static_cast<size_t>(my) * static_cast<size_t>(maskStride);

            const bool insideY = (ly >= 0 && ly < loupeSize);
            const int sy = insideY ? (cursorLocal.y - halfSrc + (ly * kLoupeSourceSidePx) / loupeSize) : -1;
            const bool validSrcY = insideY && (sy >= 0 && sy < frozenH);
            const uint8_t* __restrict sRow =
                validSrcY ? (frozenPixels + static_cast<size_t>(sy) * frozenStride) : nullptr;
            const bool crossDarkY = insideY && (std::abs(ly - cy) <= 1);
            const bool crossAccentY = insideY && (ly == cy);

            for (int lx = lxBegin; lx < lxEnd; ++lx) {
                const LoupeMaskPixel& mask = maskRow[lx + kLoupeMaskPadPx];
                if (mask.clipAlpha == 0 && mask.frameAlpha == 0) {
                    continue;
                }

                const int dstX = loupeX + lx;
                uint8_t* dPx = dRow + static_cast<size_t>(dstX) * 4u;

                if (mask.clipAlpha > 0) {
                    uint8_t r = bgR;
                    uint8_t g = bgG;
                    uint8_t b = bgB;

                    if (lx >= 0 && lx < loupeSize && sRow) {
                        const int sx = cursorLocal.x - halfSrc + (lx * kLoupeSourceSidePx) / loupeSize;
                        if (sx >= 0 && sx < frozenW) {
                            const uint8_t* sPx = sRow + static_cast<size_t>(sx) * 4u;
                            b = sPx[0];
                            g = sPx[1];
                            r = sPx[2];
                        }
                    }

                    if (lx >= 0 && lx < loupeSize && insideY) {
                        if (crossDarkY || std::abs(lx - cx) <= 1) {
                            BlendChannelOverOpaque(r, g, b, 15, 23, 42, 150);
                        }
                        if (crossAccentY || lx == cx) {
                            BlendChannelOverOpaque(r, g, b, accentHoverR, accentHoverG, accentHoverB, 235);
                        }
                    }

                    BlendOverOpaque(dPx, r, g, b, mask.clipAlpha);
                }

                if (mask.frameAlpha > 0) {
                    BlendOverOpaque(dPx, mask.frameR, mask.frameG, mask.frameB, mask.frameAlpha);
                }
            }
        }

        if (hasPrevFrame_) {
            outDirtyRects.push_back(currLoupeLocal);
        }
    }

    hasPrevFrame_ = true;
    prevSelLocal_ = currSelLocal;
    prevBorderOuter_ = currBorderOuter;
    prevPillLocal_ = currPillLocal;
    prevLoupeLocal_ = currLoupeLocal;
}

void CaptureOverlay::Finish(CaptureResult result) {
    if (finishing_ || !active_) {
        return;
    }

    finishing_ = true;
    active_ = false;
    mouseDown_ = false;
    dragging_ = false;
    probe_.Stop();
    LogCaptureTiming(true);
    LogHoverSummary();

    if (hwnd_ && ::GetCapture() == hwnd_) {
        ::ReleaseCapture();
    }

    auto callback = std::move(onFinish_);
    onFinish_ = nullptr;

    if (hwnd_) {
        if (timerArmed_) {
            ::KillTimer(hwnd_, kTimerFramePace);
            timerArmed_ = false;
        }
        HWND hwndToDestroy = hwnd_;
        hwnd_ = nullptr;
        ::SetWindowLongPtrW(hwndToDestroy, GWLP_USERDATA, 0);
        // Destroying the active overlay lets Windows pick a window to activate on its own
        // (seen: the window that was active before the previous one, e.g. Explorer jumping
        // in front). Hand the focus back to the window that had it before the capture
        // while the overlay is still the foreground window (so the call is allowed), then
        // destroy the then-inactive overlay, which no longer triggers that fallback.
        HWND prev = previousForeground_;
        const bool prevUsable = prev && prev != hwndToDestroy && ::IsWindow(prev) &&
                                ::IsWindowVisible(prev) && !::IsIconic(prev);
        if (prevUsable && ::GetForegroundWindow() == hwndToDestroy) {
            ::SetForegroundWindow(prev);
        }
        ::DestroyWindow(hwndToDestroy);
        if (prevUsable && ::GetForegroundWindow() != prev) {
            ::SetForegroundWindow(prev);
        }
    }
    previousForeground_ = nullptr;

    CleanupResources();
    finishing_ = false;

    if (callback) {
        callback(result);
    }
}

void CaptureOverlay::CleanupResources() noexcept {
    if (hwnd_ && timerArmed_) {
        ::KillTimer(hwnd_, kTimerFramePace);
    }
    timerArmed_ = false;
    if (hwnd_ && holdTimerArmed_) {
        ::KillTimer(hwnd_, kTimerHighlightHold);
    }
    holdTimerArmed_ = false;
    if (hwnd_ && revealTimerArmed_) {
        ::KillTimer(hwnd_, kTimerRevealCap);
    }
    revealTimerArmed_ = false;
    if (hwnd_ && pollTimerArmed_) {
        ::KillTimer(hwnd_, kTimerHiddenPoll);
    }
    pollTimerArmed_ = false;
    awaitingReveal_ = false;
    revealed_ = true;
    hasLastPolledCursor_ = false;
    initialCursorOverrideForTest_.reset();
    startedAtMs_ = 0;
    shownAtMs_ = 0;
    deferredReveal_ = false;
    graceReactivations_ = 0;
    loggedSelfDeactivation_ = false;
    hoverHwnd_ = nullptr;
    loggedKeptInner_ = false;
    clockForTest_ = nullptr;
    beforeActivateHookForTest_ = nullptr;
    highlightHold_ = false;
    firstProbeAnswerApplied_ = false;
    chainFromInterim_ = false;
    dirtyPending_ = false;

    if (backDc_) {
        if (oldBackBmp_) {
            ::SelectObject(backDc_.get(), oldBackBmp_);
            oldBackBmp_ = nullptr;
        }
        backDc_.reset();
    }
    if (frozenDc_) {
        if (oldFrozenBmp_) {
            ::SelectObject(frozenDc_.get(), oldFrozenBmp_);
            oldFrozenBmp_ = nullptr;
        }
        frozenDc_.reset();
    }
    if (dimmedDc_) {
        if (oldDimmedBmp_) {
            ::SelectObject(dimmedDc_.get(), oldDimmedBmp_);
            oldDimmedBmp_ = nullptr;
        }
        dimmedDc_.reset();
    }

    pillCache_.Reset();
    cachedPillW_ = 0;
    cachedPillH_ = 0;
    cachedPillDpi_ = 0.0f;

    loupeMask_.clear();
    loupeMask_.shrink_to_fit();
    loupeMaskSize_ = 0;
    loupeMaskRadius_ = 0.0f;

    hasPrevFrame_ = false;
    prevSelLocal_ = {};
    prevBorderOuter_ = {};
    prevPillLocal_ = {};
    prevLoupeLocal_ = {};
    qpcFreq_ = 0;
    lastPresentQpc_ = 0;

    frozenCopy_.Reset();
    dimmedBg_.Reset();
    backBuffer_.Reset();
    windows_.clear();
    windows_.shrink_to_fit();
    probe_.Stop();
    hotkeyTickMs_ = 0;
    grabbedTickMs_ = 0;
    bufferPrepMs_ = 0;
    revealCalledTickMs_ = 0;
    setPosTickMs_ = 0;
    activatedTickMs_ = 0;
    firstPaintTickMs_ = 0;
    timingLogged_ = false;
    firstAnswerSpawnedTickMs_ = 0;
    firstAnswerReadyTickMs_ = 0;
    firstAnswerSentTickMs_ = 0;
    firstAnswerReceivedTickMs_ = 0;
    firstAnswerSource_ = 0;
    firstAnswerLevels_ = 0;
    firstAnswerRectCalls_ = 0;
    firstAnswerRectMs_ = 0;
    firstAnswerSlowestMs_ = 0;
    firstAnswerSlowestChildren_ = 0;
    firstAnswerSlowestDepth_ = 0;
    firstAnswerRejectedMs_ = 0;
    preliminaryApplied_ = false;
    firstFrameKind_ = L"none";
    firstFrameSentTickMs_ = 0;
    firstFramePrelimMs_ = 0;
    firstFrameLevels_ = 0;
    firstFrameElement_ = false;
    capExtended_ = false;
    prelimSentTickMs_ = 0;
    completeChangedHighlight_ = false;
    completeChangedKnown_ = false;
    chain_.clear();
    chain_.shrink_to_fit();
    chainHasDisplay_ = false;
    snapshot_ = ElementSnapshot{};
    snapshot_.entries.shrink_to_fit();
    snapshot_.anchorPath.shrink_to_fit();
    snapshotHwnd_ = nullptr;
    // Prefetch cache lives only for the capture (the frozen screenshot it describes
    // dies with the overlay); freeing it here keeps idle tray RAM unchanged.
    prefetchCache_.Clear();
    prefetchRequested_ = false;
    stats_ = HoverStats{};
    // stickyTarget_ is kept: the wheel target carries over to the next capture.
    chainHwnd_ = nullptr;
    notifyHwnd_ = nullptr;
    gdiplusScope_.reset();
}

void CaptureOverlay::UpdateHoverAt(POINT screenPt) {
    if (!snapEnabled_) {
        // Level 1 off: no highlight anywhere (not even the desktop display), no chain for
        // the wheel, and the probe worker was never started. Drag-select still works:
        // it paints from dragRect_, never from hoverRect_.
        chainHwnd_ = nullptr;
        chain_.clear();
        chainFromInterim_ = false;
        preliminaryApplied_ = false;
        snapshot_ = ElementSnapshot{};
        snapshotHwnd_ = nullptr;
        chainHasDisplay_ = false;
        levelsUp_ = 0;
        hoverRect_ = {};
        return;
    }
    const WindowSnapRect* snap = FindWindowSnapAtPoint(windows_, screenPt);
    if (snap) {
        const RECT clamped = ClampToVirtualRect(snap->rect);
        if (RectWidth(clamped) >= kMinSelectionSizePx &&
            RectHeight(clamped) >= kMinSelectionSizePx) {
            // Taskbars have no inner regions: they snap to the taskbar alone (plus the display
            // level above it), so no element probe is issued for them. Their XAML islands and
            // tray sub-windows must not shrink the highlight.
            const bool probePath =
                snapEnabled_ && snapRegions_ && snap->hwnd && probe_.IsRunning() && !snap->isTaskbar;
            if (probePath) {
                bool windowChanged = false;
                bool prevInner = false;
                bool resolvedFromPrefetch = false;
                bool resolvedLocally = false;
                if (chainHwnd_ != snap->hwnd) {
                    const int prevOuterLevels = (chainHasDisplay_ && chain_.size() > 1) ? 2 : 1;
                    prevInner = chainHwnd_ != nullptr && !chain_.empty() &&
                                static_cast<int>(chain_.size()) > prevOuterLevels;
                    windowChanged = true;
                    chainHwnd_ = snap->hwnd;
                    chainFromInterim_ = false;
                    preliminaryApplied_ = false;
                    snapshot_ = ElementSnapshot{};
                    snapshotHwnd_ = nullptr;
                    chain_ = WithDisplayLevel(
                        ElementChain{ElementLevel{clamped, ElementKind::Window, true}},
                        GetMonitorRectAtPoint(screenPt), virtualRect_);
                    chainHasDisplay_ = chain_.size() > 1;
                    levelsUp_ = DefaultLevelsUp(chain_, screenPt, chainHasDisplay_, ChainMinSizePx());
                    defaultLevelsUp_ = levelsUp_;
                    ApplyStickySelection(screenPt);  // the target also applies across windows
                    probeRequested_ = false;
                    // Prefetched whole-window snapshot for this window (collected in the
                    // background after the first answer): resolve the chain locally right
                    // here, exactly like a same-window snapshot move -- sticky targets,
                    // the snap_small_elements cut-off and the display level included --
                    // so crossing into the window needs no transition hold. The
                    // confirming probe request below still goes out as usual. On a miss
                    // the snapshot stays adopted: later points in this window may hit it
                    // (and the confirming answer replaces it when it collects its own).
                    if (const PrefetchedWindowSnapshot* prefetched = prefetchCache_.Find(snap->hwnd)) {
                        snapshot_ = prefetched->snapshot;
                        snapshotHwnd_ = snap->hwnd;
                        resolvedFromPrefetch = TryApplySnapshot(screenPt);
                    }
                    resolvedLocally = resolvedFromPrefetch;
                } else if (TryApplySnapshot(screenPt)) {
                    resolvedLocally = true;
                } else {
                    // Same window, no local snapshot hit: the display level follows the
                    // monitor under the cursor (a window can span displays) before the
                    // wheel level is reconsidered.
                    RebuildChainDisplayLevel(screenPt);
                    if (stickyTarget_.active) {
                        ApplyStickySelection(screenPt);
                    } else if (chain_.size() > 1) {
                        // Until the new answer arrives keep the known chain; if the rectangle
                        // the wheel settled on no longer holds the cursor, fall back to the
                        // default for this point (innermost large region containing it, else
                        // the window; never the display).
                        const RECT selected = RectForLevelsUp(chain_, levelsUp_);
                        if (!::PtInRect(&selected, screenPt)) {
                            levelsUp_ = DefaultLevelsUp(chain_, screenPt, chainHasDisplay_, ChainMinSizePx());
                        }
                    }
                }
                if (!probeRequested_ ||
                    std::abs(screenPt.x - lastRequestPt_.x) >= kProbeMoveThresholdPx ||
                    std::abs(screenPt.y - lastRequestPt_.y) >= kProbeMoveThresholdPx) {
                    probeRequested_ = true;
                    lastRequestPt_ = screenPt;
                    // Ask for a fresh snapshot whenever this point was not resolved
                    // locally: no usable snapshot for the window (dropped on a window
                    // change or a desktop gap) or a snapshot miss (anchor transition /
                    // outside the collected neighbourhood). On a local hit the helper
                    // skips re-collection and the confirming reply stays fast.
                    const bool snapHit = LocalSnapshotHit(snap->hwnd, screenPt);
                    // Latest-wins re-request (also while hidden, via the poll timer):
                    // this replaces the pending probe point but deliberately does NOT
                    // re-arm the reveal cap -- its deadline stays absolute from Start.
                    lastRequestAtMs_ = NowMs();
                    if (!resolvedLocally) {
                        ++stats_.probeRequests;
                    }
                    // Pre-reveal requests carry the capture-start tick so the
                    // helper's partial-answer deadline anchors at capture
                    // start (see element_probe.cpp); after the reveal the
                    // plain receipt-relative rule applies. A re-request
                    // while still hidden carries the same absolute tick.
                    const ULONGLONG captureAnchorTick = hotkeyTickMs_ != 0 ? hotkeyTickMs_ : startedAtMs_;
                    probe_.Request(snap->hwnd, screenPt, !snapHit, snapSmallElements_,
                                   static_cast<uint64_t>(captureAnchorTick), awaitingReveal_);
                }
                if (resolvedLocally) {
                    ++stats_.localResolutions;
                }
                // No-jump transition hold: across a window change the highlight stays
                // suppressed briefly when the previous highlight was an inner level or a
                // sticky target is active (the new window's window-level flash would jump
                // again); BeginHighlightHold never extends an already-running hold. The
                // initial wait needs no hold: while awaiting the first reveal the window
                // itself is hidden, so nothing is painted at all. A window sticky target needs
                // no hold: the window level it selects is already final in the local chain.
                const bool stickySize = stickyTarget_.active && stickyTarget_.kind != StickyTargetKind::Window;
                if (revealed_ && windowChanged && !resolvedFromPrefetch && (prevInner || stickySize)) {
                    BeginHighlightHold(kWindowTransitionHoldMs);
                }
                RefreshHoverFromChain();
                return;
            }
            // No probe result will arrive (regions level off, probe not running, a window
            // without an HWND, or a taskbar): the chain is the window plus the display level,
            // so the wheel still steps window <-> display. The Win32 child fallback arrives
            // through the probe path above and gets the same display level in ApplyElementResult.
            const int windowIdx = (chainHasDisplay_ && chain_.size() > 1) ? 1 : 0;
            const bool sameWindow = chainHwnd_ == snap->hwnd && !chain_.empty() &&
                                    ::EqualRect(&chain_[static_cast<size_t>(windowIdx)].rect, &clamped) != FALSE;
            if (!sameWindow) {
                chainHwnd_ = snap->hwnd;
                chainFromInterim_ = false;
                preliminaryApplied_ = false;
                snapshot_ = ElementSnapshot{};
                snapshotHwnd_ = nullptr;
                chain_ = WithDisplayLevel(
                    ElementChain{ElementLevel{clamped, ElementKind::Window, true}},
                    GetMonitorRectAtPoint(screenPt), virtualRect_);
                chainHasDisplay_ = chain_.size() > 1;
                levelsUp_ = DefaultLevelsUp(chain_, screenPt, chainHasDisplay_, ChainMinSizePx());
                defaultLevelsUp_ = levelsUp_;
                ApplyStickySelection(screenPt);  // the target also applies across windows
            } else {
                // Same window: keep the wheel level while its rectangle still holds the
                // cursor (the display level follows the monitor, as on the probe path),
                // unless a sticky target resolves the level here (window or closest size).
                RebuildChainDisplayLevel(screenPt);
                if (stickyTarget_.active) {
                    ApplyStickySelection(screenPt);
                } else {
                    const RECT selected = RectForLevelsUp(chain_, levelsUp_);
                    if (!::PtInRect(&selected, screenPt)) {
                        levelsUp_ = DefaultLevelsUp(chain_, screenPt, chainHasDisplay_, ChainMinSizePx());
                    }
                }
            }
            // The window/taskbar level is final here (no probe answer is coming for this
            // point), so any hold from the previous window ends and this highlight shows.
            ClearHighlightHold();
            RefreshHoverFromChain();
            if (awaitingReveal_) {
                RevealOverlay(RevealReason::FinalTarget);  // final without a probe answer: show it right away
            }
            return;
        }
    }
    // Over the desktop (no window) the whole display is highlighted, as before; likewise
    // final without a probe answer, so it also ends any hold.
    ClearHighlightHold();
    chainHwnd_ = nullptr;
    chain_.clear();
    chainFromInterim_ = false;
    preliminaryApplied_ = false;
    snapshot_ = ElementSnapshot{};
    snapshotHwnd_ = nullptr;
    chainHasDisplay_ = false;
    hoverRect_ = GetMonitorRectAtPoint(screenPt);
    hoverHwnd_ = nullptr;
    if (awaitingReveal_) {
        RevealOverlay(RevealReason::FinalTarget);  // final without a probe answer: show it right away
    }
}

void CaptureOverlay::BeginHighlightHold(UINT durationMs) {
    if (highlightHold_ || !hwnd_) {
        return;  // an already-running hold keeps its earlier deadline; never extend it
    }
    highlightHold_ = true;
    if (::SetTimer(hwnd_, kTimerHighlightHold, durationMs, nullptr) != 0) {
        holdTimerArmed_ = true;
    }
}

void CaptureOverlay::ClearHighlightHold() noexcept {
    highlightHold_ = false;
    if (hwnd_ && holdTimerArmed_) {
        ::KillTimer(hwnd_, kTimerHighlightHold);
        holdTimerArmed_ = false;
    }
}

void CaptureOverlay::RefreshHoverFromChain() {
    const RECT rc = RectForLevelsUp(chain_, levelsUp_);
    if (RectWidth(rc) >= kMinSelectionSizePx && RectHeight(rc) >= kMinSelectionSizePx) {
        hoverRect_ = rc;
        hoverHwnd_ = chainHwnd_;
    }
}

// Highlight stability. The screen is frozen while the overlay is up, so the element under a
// point never changes, yet the sources that set the level disagree about which chain a point
// has: a window-level / Win32-fallback answer without the content region, a full answer,
// a snapshot-built chain, a stale answer. Each one overwrites the level with its own default,
// so the highlight alternated between the window and the content element on every answer
// while the cursor stayed inside that element (fullscreen browsers: window == display, the
// content area is the only inner level). A source that would only widen the highlight to an
// ancestor while the cursor is still inside the shown rectangle is therefore not applied;
// leaving the shown rectangle, entering an inner level, another window and a sticky wheel
// target all resolve as before.
bool CaptureOverlay::WouldWidenHighlight(const RECT& next) const noexcept {
    if (chainFromInterim_ || stickyTarget_.active || highlightHold_ || awaitingReveal_ || !revealed_ ||
        hoverHwnd_ == nullptr || hoverHwnd_ != chainHwnd_) {
        return false;
    }
    const RECT& cur = hoverRect_;
    if (RectWidth(cur) < kMinSelectionSizePx || RectHeight(cur) < kMinSelectionSizePx ||
        ::PtInRect(&cur, cursorScreenPt_) == FALSE) {
        return false;
    }
    const bool contains = next.left <= cur.left && next.top <= cur.top && next.right >= cur.right &&
                          next.bottom >= cur.bottom;
    return contains && ::EqualRect(&next, &cur) == FALSE;
}

void CaptureOverlay::LogKeptInnerHighlight(const wchar_t* source, const RECT& kept, const RECT& wider) {
    if (loggedKeptInner_) {
        return;
    }
    loggedKeptInner_ = true;
    LogInfo(
        L"overlay",
        std::wstring(L"kept the inner highlight ") + std::to_wstring(RectWidth(kept)) + L"x" +
            std::to_wstring(RectHeight(kept)) + L" over a wider " + source + L" level " +
            std::to_wstring(RectWidth(wider)) + L"x" + std::to_wstring(RectHeight(wider)) +
            L" (cursor still inside it; logged once per capture)");
}

void CaptureOverlay::ApplyStickySelection(POINT screenPt) {
    if (!stickyTarget_.active || chain_.empty()) {
        return;
    }
    levelsUp_ = ResolveLevelsUp(chain_, screenPt, chainHasDisplay_, ChainMinSizePx(), stickyTarget_);
}

bool CaptureOverlay::LocalSnapshotHit(HWND hwnd, POINT screenPt) const {
    if (snapshotHwnd_ == hwnd && snapshot_.entries.size() >= 2 &&
        FindSnapshotEntryAt(snapshot_, screenPt) >= 0) {
        return true;
    }
    const PrefetchedWindowSnapshot* cached = prefetchCache_.Find(hwnd);
    return cached != nullptr && FindSnapshotEntryAt(cached->snapshot, screenPt) >= 0;
}

bool CaptureOverlay::TryApplySnapshot(POINT screenPt) {
    if (chainHwnd_ == nullptr || chain_.empty()) {
        return false;
    }
    if (snapshotHwnd_ == chainHwnd_ && TryApplySnapshotFrom(snapshot_, screenPt)) {
        return true;
    }
    // The held snapshot (the answer's 600 px neighbourhood, or a partial prefetch)
    // does not resolve this point: the window's prefetched snapshot (its own cache
    // entry, a whole-window one for the current window too) may. A miss in both
    // keeps the normal probe path; snapshot_ itself is never replaced here.
    const PrefetchedWindowSnapshot* cached = prefetchCache_.Find(chainHwnd_);
    if (cached != nullptr) {
        return TryApplySnapshotFrom(cached->snapshot, screenPt);
    }
    return false;
}

bool CaptureOverlay::TryApplySnapshotFrom(const ElementSnapshot& snapshot, POINT screenPt) {
    if (snapshot.entries.size() < 2 || FindSnapshotEntryAt(snapshot, screenPt) < 0) {
        return false;
    }
    const int windowIdx = (chainHasDisplay_ && chain_.size() > 1) ? 1 : 0;
    const RECT windowRect = chain_[static_cast<size_t>(windowIdx)].rect;
    const int minSize = ChainMinSizePx();
    ElementChain windowChain =
        BuildElementChainFromSnapshot(windowRect, snapshot, screenPt, virtualRect_, minSize, snapSmallElements_);
    if (windowChain.empty()) {
        return false;
    }
    ElementChain full = WithDisplayLevel(windowChain, GetMonitorRectAtPoint(screenPt), virtualRect_);
    {
        const bool fullHasDisplay = full.size() > windowChain.size();
        const RECT resolved = RectForLevelsUp(full, DefaultLevelsUp(full, screenPt, fullHasDisplay, minSize));
        if (WouldWidenHighlight(resolved)) {
            LogKeptInnerHighlight(L"snapshot", hoverRect_, resolved);
            return false;  // the chain and level in hand keep the inner highlight
        }
    }
    chainHasDisplay_ = full.size() > windowChain.size();
    chain_ = std::move(full);
    // The snapshot chain's own default (before any sticky override -- a window target
    // resolves to this chain's Window level here too), so the next probe answer's
    // comparison in ApplyElementResult stays meaningful.
    defaultLevelsUp_ = DefaultLevelsUp(chain_, screenPt, chainHasDisplay_, minSize);
    levelsUp_ = stickyTarget_.active
                    ? ResolveLevelsUp(chain_, screenPt, chainHasDisplay_, minSize, stickyTarget_)
                    : defaultLevelsUp_;
    ClearHighlightHold();  // resolved locally from the snapshot: nothing left to wait for
    return true;
}

int CaptureOverlay::ChainMinSizePx() const noexcept {
    if (chain_.empty()) {
        return kMinElementSizeDip;
    }
    const size_t windowIdx = (chainHasDisplay_ && chain_.size() > 1) ? size_t{1} : size_t{0};
    return MinElementSizePx(MonitorDpiAt(chain_[windowIdx].rect));
}

bool CaptureOverlay::ApplyElementResult() {
    ElementProbeResult res;
    if (!probe_.TakeResult(res)) {
        return false;
    }
    return ApplyProbeResult(res);
}

bool CaptureOverlay::InjectProbeResultForTest(ElementProbeResult res) {
    return active_ && !finishing_ && ApplyProbeResult(res);
}

bool CaptureOverlay::ApplyProbeResult(ElementProbeResult& res) {
    if (res.isPrefetchEnd) {
        return false;  // batch terminator: nothing to paint, the cache already holds its windows
    }
    if (res.isPrefetch) {
        // Background whole-window snapshot: cache it per HWND for the rest of the
        // capture (anchor-only results the Win32 fill could not complete are dropped
        // by the cache's entry floor and their window keeps the normal probe path).
        if (res.hwnd && res.snapshot.entries.size() >= 2) {
            prefetchCache_.Put(res.hwnd, res.windowRect, res.snapshot);
        }
        if (res.isPartial) {
            ++stats_.prefetchPartial;
        } else if (res.hwnd) {
            ++stats_.prefetchFinal;
            const bool incomplete = std::any_of(res.snapshot.entries.begin(), res.snapshot.entries.end(),
                                                [](const SnapshotEntry& e) { return e.frontier; });
            if (incomplete) {
                ++stats_.prefetchFinalFrontier;
            }
            if (res.hwnd == stats_.firstHwnd && !stats_.firstFinalReceived) {
                stats_.firstFinalReceived = true;
                stats_.firstComplete = !incomplete && res.snapshot.entries.size() >= 2;
                stats_.firstFinalAfterMs = NowMs() - stats_.firstAnswerAtMs;
            }
        }
        // The cursor already crossed into this window before its snapshot landed and
        // no snapshot is held for it yet: adopt it and resolve locally right now.
        if (res.hwnd && res.hwnd == chainHwnd_ && snapshotHwnd_ != res.hwnd &&
            res.snapshot.entries.size() >= 2 && !chain_.empty()) {
            snapshot_ = res.snapshot;
            snapshotHwnd_ = res.hwnd;
            if (TryApplySnapshot(cursorScreenPt_)) {
                RefreshHoverFromChain();
                return true;
            }
        }
        return false;
    }
    if (res.isSnapshotFrame) {
        // Late snapshot for an already-applied answer: store it for later moves
        // only when it still belongs to the current window and that answer's
        // anchor. It never moves or resizes the highlight being shown while
        // the cursor is still (no repaint, no re-resolve here).
        if (!chainHwnd_ || res.hwnd != chainHwnd_ || chain_.empty() ||
            res.snapshot.entries.size() < 2) {
            return false;
        }
        const SnapshotEntry& anchor = res.snapshot.entries[0];
        bool anchorOk = hasLastAnswerAnchor_ && anchor.kind == lastAnswerAnchorKind_ &&
                        ::EqualRect(&anchor.rect, &lastAnswerAnchorRect_) != FALSE;
        if (!anchorOk && !res.snapshot.anchorPath.empty()) {
            const ElementRect& pathAnchor = res.snapshot.anchorPath.back();
            anchorOk = hasLastAnswerAnchor_ && pathAnchor.kind == lastAnswerAnchorKind_ &&
                       ::EqualRect(&pathAnchor.rect, &lastAnswerAnchorRect_) != FALSE;
        }
        if (!anchorOk) {
            return false;
        }
        snapshot_ = res.snapshot;
        snapshotHwnd_ = chainHwnd_;
        const int winIdx = (chainHasDisplay_ && chain_.size() > 1) ? 1 : 0;
        if (!prefetchCache_.Contains(chainHwnd_)) {
            prefetchCache_.Put(chainHwnd_, chain_[static_cast<size_t>(winIdx)].rect, snapshot_);
        }
        return false;
    }
    if (!chainHwnd_ || res.hwnd != chainHwnd_ || chain_.empty()) {
        return false;
    }
    // A superseded interim must not reveal the overlay while hidden: the cursor moved
    // (and a latest-wins re-request was issued for the new point) after this interim's
    // request was sent, so the real answer for the current point is the one that may
    // reveal first -- or the absolute 500 ms cap, if that answer is not on time either.
    // An interim for the current request point still reveals at ~400 ms as before.
    if (awaitingReveal_ && res.isInterim &&
        (res.point.x != lastRequestPt_.x || res.point.y != lastRequestPt_.y)) {
        return false;
    }
    // An early/partial descent prefix may already be showing: a wider
    // interim fallback is refused by the widen block below (the prefix
    // chain is not interim-exempt), while a finer interim chain may still
    // apply and add its levels. The complete answer follows either way.
    const bool preliminary = res.isEarlyAnswer || res.isPartialAnswer;
    if (preliminary && prelimSentTickMs_ == 0) {
        prelimSentTickMs_ = res.answerSentTickMs != 0 ? res.answerSentTickMs : res.answerReceivedTickMs;
    }
    if (!res.isInterim && !preliminary && lastRequestAtMs_ != 0 && res.point.x == lastRequestPt_.x &&
        res.point.y == lastRequestPt_.y && stats_.roundTripMs.size() < 4096) {
        stats_.roundTripMs.push_back(static_cast<unsigned>(NowMs() - lastRequestAtMs_));
        lastRequestAtMs_ = 0;  // one sample per request
    }
    // The window rectangle this result belongs to sits below the display level when present.
    const int windowIdx = (chainHasDisplay_ && chain_.size() > 1) ? 1 : 0;
    const RECT windowRect = chain_[static_cast<size_t>(windowIdx)].rect;
    const RECT displayRect = chainHasDisplay_ ? chain_.front().rect : GetMonitorRectAtPoint(cursorScreenPt_);
    const int minSize = MinElementSizePx(MonitorDpiAt(windowRect));
    ElementChain nextWindow =
        BuildElementChainLevels(windowRect, res.elements, virtualRect_, minSize, snapSmallElements_);
    if (nextWindow.empty()) {
        return false;
    }
    // The display level goes back on top (also for Win32-fallback results, which arrive here).
    ElementChain next = WithDisplayLevel(nextWindow, displayRect, virtualRect_);
    const bool nextHasDisplay = next.size() > nextWindow.size();
    // Stale answer for another part of the window: every raw rect of the answer contains the
    // query point, so a still-current answer covers the cursor with its innermost kept region,
    // or the cursor sits outside all kept regions (tabs/toolbar) within slack of the query.
    const RECT& leaf = next.back().rect;
    const bool covers = ::PtInRect(&leaf, cursorScreenPt_) != FALSE;
    const bool closeEnough = std::abs(cursorScreenPt_.x - res.point.x) <= kProbeStaleSlackPx &&
                      std::abs(cursorScreenPt_.y - res.point.y) <= kProbeStaleSlackPx;
    // A preliminary prefix for the previous point stays usable before the
    // reveal when its deepest kept region (the innermost mayBeDefault level)
    // still contains the current cursor: the cursor may have moved within
    // that region, outside the small leaf/control the query point hit and
    // beyond the stale slack, while the latest-wins re-request for the new
    // point is still in flight. The prefix is applied at the current cursor,
    // so its default level is recomputed for this point below.
    bool coversPrelimRegion = false;
    if (preliminary && awaitingReveal_) {
        for (size_t i = next.size(); i-- > 0;) {
            if (next[i].mayBeDefault) {
                coversPrelimRegion = ::PtInRect(&next[i].rect, cursorScreenPt_) != FALSE;
                break;
            }
        }
    }
    if (!covers && !closeEnough && !coversPrelimRegion) {
        return false;  // stale answer: the pending request for the current point still applies
    }
    // Default = innermost large region containing the cursor (over the page: the content area;
    // over the tabs/toolbar or a small region only: the whole window). Small levels and
    // individual controls below the large ones are wheel-down only. The display level is
    // never the default. With a sticky wheel target, the window level (window target)
    // or the level closest to the target size (size target) wins.
    const int newDefault = DefaultLevelsUp(next, cursorScreenPt_, nextHasDisplay, minSize);
    bool sameChain = next.size() == chain_.size() && nextHasDisplay == chainHasDisplay_;
    for (size_t i = 0; sameChain && i < next.size(); ++i) {
        sameChain = next[i].kind == chain_[i].kind &&
                    ::EqualRect(&next[i].rect, &chain_[i].rect) != FALSE;
    }
    if (!stickyTarget_.active && (!sameChain || newDefault != defaultLevelsUp_)) {
        const RECT resolved = RectForLevelsUp(next, newDefault);
        if (WouldWidenHighlight(resolved)) {
            LogKeptInnerHighlight(L"answer", hoverRect_, resolved);
            return false;  // keep the chain and level in hand; the next answer decides again
        }
    }
    const RECT prevHoverBeforeApply = hoverRect_;
    const bool wasRevealedBeforeApply = revealed_;
    chain_ = std::move(next);
    chainHasDisplay_ = nextHasDisplay;
    // Remember this answer's anchor for matching its late snapshot frame.
    // Preliminary prefixes carry no snapshot frame of their own (the
    // complete answer's does), so they must not move the anchor either. An
    // interim answer does move it: a late snapshot of the answer before it
    // describes another point.
    if (!preliminary) {
        const int anchorIdx = SnapshotAnchorIndex(res.elements);
        if (anchorIdx >= 0 && anchorIdx < static_cast<int>(res.elements.size())) {
            lastAnswerAnchorRect_ = res.elements[static_cast<size_t>(anchorIdx)].rect;
            lastAnswerAnchorKind_ = res.elements[static_cast<size_t>(anchorIdx)].kind;
        } else {
            lastAnswerAnchorRect_ = windowRect;
            lastAnswerAnchorKind_ = ElementKind::Window;
        }
        hasLastAnswerAnchor_ = true;
    }
    // Keep the answer's snapshot for instant local sibling hit-testing on later moves;
    // an answer with none (or only the anchor) leaves the previous snapshot in place.
    if (res.snapshot.entries.size() >= 2) {
        snapshot_ = std::move(res.snapshot);
        snapshotHwnd_ = chainHwnd_;
        // A visited window's anchor snapshot also seeds the prefetch cache (only when
        // the background collection has no whole-window entry for it yet), so crossing
        // back into this window later can resolve instantly too.
        if (!prefetchCache_.Contains(chainHwnd_)) {
            prefetchCache_.Put(chainHwnd_, windowRect, snapshot_);
        }
    }
    if (stickyTarget_.active) {
        ApplyStickySelection(cursorScreenPt_);
    } else if (!sameChain || newDefault != defaultLevelsUp_) {
        levelsUp_ = newDefault;
    }
    defaultLevelsUp_ = newDefault;
    // An applied answer reveals the highlight: for the deferred initial reveal this is
    // the first probe-resolved level the user sees (never the window level before it);
    // after a window transition it is the new window's resolved level.
    // An interim fallback paints like an answer but is not the real first
    // answer: it neither counts as one in the statistics nor starts the
    // prefetch, and the real answer that follows still can (and must not be
    // widen-blocked against the interim chain, see WouldWidenHighlight).
    // The same holds for an early/partial prefix: it paints and may reveal,
    // but only the complete answer counts as the first answer (statistics,
    // prefetch trigger, timing-log completion).
    const bool complete = !res.isInterim && !preliminary;
    const bool firstAnswer = !firstProbeAnswerApplied_ && complete;
    if (complete) {
        firstProbeAnswerApplied_ = true;
    }
    if (firstAnswer) {
        firstAnswerSpawnedTickMs_ = res.helperSpawnedTickMs;
        firstAnswerReadyTickMs_ = res.helperReadyTickMs;
        firstAnswerSentTickMs_ = res.answerSentTickMs;
        firstAnswerReceivedTickMs_ = res.answerReceivedTickMs;
        firstAnswerSource_ = res.source;
        firstAnswerLevels_ = static_cast<uint32_t>(res.elements.size());
        firstAnswerRectCalls_ = res.rectQueryCalls;
        firstAnswerRectMs_ = res.rectQueryMs;
        firstAnswerSlowestMs_ = res.slowestRectMs;
        firstAnswerSlowestChildren_ = res.slowestRectChildren;
        firstAnswerSlowestDepth_ = res.slowestRectDepth;
        firstAnswerRejectedMs_ = res.rejectedMs;
    }
    chainFromInterim_ = res.isInterim;
    preliminaryApplied_ = preliminary ? true : (complete ? false : preliminaryApplied_);
    ClearHighlightHold();
    RefreshHoverFromChain();
    // A window-level interim must not reveal a still-hidden overlay: keep
    // waiting (the extended cap bounds the wait) for the real answer, whose
    // chain replaces this one without a widen block (chainFromInterim_).
    // An interim that resolves to a region level may still reveal. When the
    // cap fires, the best chain in hand (this interim's included) is shown.
    bool interimWindowOnly = false;
    if (awaitingReveal_ && res.isInterim && !chain_.empty()) {
        const int winIdxNow = (chainHasDisplay_ && chain_.size() > 1) ? 1 : 0;
        interimWindowOnly =
            ::EqualRect(&hoverRect_, &chain_[static_cast<size_t>(winIdxNow)].rect) != FALSE;
    }
    // Record what the first visible frame will be (the reveal below).
    if (awaitingReveal_ && !interimWindowOnly && ::wcscmp(firstFrameKind_, L"none") == 0) {
        firstFrameKind_ = res.isEarlyAnswer ? L"early"
                            : res.isPartialAnswer ? L"partial"
                            : res.isInterim ? L"interim"
                                            : L"complete";
        firstFrameSentTickMs_ = res.answerSentTickMs != 0 ? res.answerSentTickMs
                                                          : res.answerReceivedTickMs;
        firstFramePrelimMs_ = res.preliminaryMs;
        firstFrameLevels_ = static_cast<uint32_t>(res.elements.size());
        const int winIdx = (chainHasDisplay_ && chain_.size() > 1) ? 1 : 0;
        firstFrameElement_ = !chain_.empty() &&
                             ::EqualRect(&hoverRect_, &chain_[static_cast<size_t>(winIdx)].rect) == FALSE;
    }
    // Did the complete answer move the already-visible highlight? (An early
    // answer proves it cannot; a partial may refine it, never widen it --
    // WouldWidenHighlight above already refused a wider-only change.)
    if (complete && wasRevealedBeforeApply && !completeChangedKnown_) {
        completeChangedHighlight_ =
            ::EqualRect(&prevHoverBeforeApply, &hoverRect_) == FALSE;
        completeChangedKnown_ = true;
    }
    if (awaitingReveal_ && !interimWindowOnly) {
        RevealOverlay(res.isEarlyAnswer ? RevealReason::EarlyAnswer
                        : res.isPartialAnswer ? RevealReason::PartialAnswer
                        : res.isInterim ? RevealReason::InterimFallback
                                        : RevealReason::ProbeAnswer);
    }
    if (complete) {
        // The timing line is logged once the first complete answer has
        // arrived (or the capture ends); LogCaptureTiming itself waits for
        // the first paint when none has happened yet.
        LogCaptureTiming();
    }
    if (firstAnswer && !prefetchRequested_) {
        // The reveal path is unchanged (the first answer above was served first and
        // revealed the overlay); only now does the background collection of the other
        // visible windows start, nearest first. One batch per capture: a real probe
        // request only pauses it in the helper (resumed after a short idle gap), and
        // windows it gives up on (or times out on) keep the normal probe path on entry.
        prefetchRequested_ = true;
        // The window under the cursor goes FIRST (its whole-window snapshot is what
        // makes narrowing inside it instant); windows entirely covered by windows above
        // them can never be hovered and are skipped.
        stats_.firstHwnd = chainHwnd_;
        stats_.firstAnswerAtMs = NowMs();
        stats_.prefetchRequested = probe_.RequestPrefetch(
            FilterOccludedWindows(windows_, virtualRect_), cursorScreenPt_, nullptr, chainHwnd_);
    }
    return true;
}

ULONGLONG CaptureOverlay::NowMs() const {
    return clockForTest_ ? clockForTest_() : ::GetTickCount64();
}

void CaptureOverlay::ShowOverlayWindow(RevealReason reason) {
    // The show/activate calls below deliver WM_ACTIVATEAPP synchronously, so the grace
    // period must already be running when they do. Everything the log needs is captured
    // here: a cancelling deactivation cleans the overlay up (zeroing the members) mid-show.
    const ULONGLONG shownAt = NowMs();
    const ULONGLONG sinceStartMs = shownAt - startedAtMs_;
    shownAtMs_ = shownAt;
    if (revealCalledTickMs_ == 0) {
        revealCalledTickMs_ = shownAt;  // immediate show (no deferred reveal)
    }
    if (beforeActivateHookForTest_) {
        auto hook = std::move(beforeActivateHookForTest_);
        beforeActivateHookForTest_ = nullptr;
        hook();
    }
    if (!active_ || !hwnd_) {
        return;
    }
    ::SetWindowPos(
        hwnd_,
        HWND_TOPMOST,
        virtualRect_.left,
        virtualRect_.top,
        RectWidth(virtualRect_),
        RectHeight(virtualRect_),
        SWP_SHOWWINDOW);
    setPosTickMs_ = NowMs();
    if (!active_ || !hwnd_) {
        return;  // finished during the show: nothing was shown to the user
    }
    ::ShowWindow(hwnd_, SW_SHOW);
    if (!active_ || !hwnd_) {
        return;
    }
    TryActivateOverlayWindow(hwnd_);
    activatedTickMs_ = NowMs();
    if (!active_ || !hwnd_) {
        return;
    }
    ::UpdateWindow(hwnd_);
    const wchar_t* how = L"immediately";
    switch (reason) {
        case RevealReason::Immediate: break;
        case RevealReason::FinalTarget: how = L"final target without a probe answer"; break;
        case RevealReason::ProbeAnswer: how = L"probe answer"; break;
        case RevealReason::CapTimer: how = L"reveal cap timer"; break;
        case RevealReason::InterimFallback: how = L"interim fallback"; break;
        case RevealReason::EarlyAnswer: how = L"early answer"; break;
        case RevealReason::PartialAnswer: how = L"partial answer"; break;
    }
    LogInfo(
        L"overlay",
        std::wstring(L"shown: ") + how + L", " + std::to_wstring(sinceStartMs) +
            L" ms after start, foreground=" + (::GetForegroundWindow() == hwnd_ ? L"overlay" : L"other"));
}

void CaptureOverlay::LogCaptureTiming(bool force) {
    if (timingLogged_) {
        return;
    }
    if (!deferredReveal_ && !firstProbeAnswerApplied_) {
        timingLogged_ = true;
        return;  // no probe wait happened (desktop/taskbar/regions off)
    }
    if (!force) {
        // Logged once, when the first complete answer has arrived (or the
        // capture ends via Finish): an early/partial/interim/cap first frame
        // must not produce the line with the answer fields still zero.
        if (deferredReveal_ && !firstProbeAnswerApplied_) {
            return;
        }
        if (firstPaintTickMs_ == 0) {
            return;  // the paint handler calls again once the frame is shown
        }
    }
    timingLogged_ = true;
    // All times relative to the hotkey tick (the app's anchor), falling back
    // to this capture's Start tick. 0 means the stage never happened (for
    // example a cap reveal before any answer). No window titles or contents.
    const ULONGLONG anchor = hotkeyTickMs_ != 0 ? hotkeyTickMs_ : startedAtMs_;
    const auto rel = [anchor](ULONGLONG tick) -> ULONGLONG {
        return (tick == 0 || anchor == 0 || tick < anchor) ? 0 : tick - anchor;
    };
    const auto rel64 = [anchor](uint64_t tick) -> ULONGLONG {
        return (tick == 0 || anchor == 0 || tick < anchor) ? 0 : static_cast<ULONGLONG>(tick - anchor);
    };
    const wchar_t* sourceName = L"none";
    switch (firstAnswerSource_) {
        case 1: sourceName = L"MSAA"; break;
        case 2: sourceName = L"UIA walk"; break;
        case 3: sourceName = L"UIA descent"; break;
        case 4: sourceName = L"point"; break;
        default: break;
    }
    // The first visible frame was at element level when the highlight it
    // showed was an inner level of the chain, not the window level itself
    // (recorded at reveal time; the chain may have refined since).
    bool firstFrameElement = firstFrameElement_;
    if (::wcscmp(firstFrameKind_, L"none") == 0 && !chain_.empty() && RectWidth(hoverRect_) > 0) {
        const int winIdx = (chainHasDisplay_ && chain_.size() > 1) ? 1 : 0;
        firstFrameElement =
            ::EqualRect(&hoverRect_, &chain_[static_cast<size_t>(winIdx)].rect) == FALSE;
    }
    const wchar_t* completeChanged = !completeChangedKnown_
                                         ? L"na"
                                         : completeChangedHighlight_ ? L"yes"
                                                                   : L"no";
    LogInfo(
        L"overlay",
        L"capture timing: grabbed=" + std::to_wstring(rel(grabbedTickMs_)) +
            L" helperSpawned=" + std::to_wstring(rel64(firstAnswerSpawnedTickMs_)) +
            L" helperReady=" + std::to_wstring(rel64(firstAnswerReadyTickMs_)) +
            L" answerSent=" + std::to_wstring(rel64(firstAnswerSentTickMs_)) +
            L" answerReceived=" + std::to_wstring(rel64(firstAnswerReceivedTickMs_)) +
            L" reveal=" + std::to_wstring(rel(revealCalledTickMs_)) +
            L" setpos=" + std::to_wstring(rel(setPosTickMs_)) +
            L" activated=" + std::to_wstring(rel(activatedTickMs_)) +
            L" firstPaint=" + std::to_wstring(rel(firstPaintTickMs_)) +
            L" bufferPrep=" + std::to_wstring(bufferPrepMs_) +
            L" source=" + sourceName +
            L" levels=" + std::to_wstring(firstAnswerLevels_) +
            L" rectCalls=" + std::to_wstring(firstAnswerRectCalls_) +
            L" rectMs=" + std::to_wstring(firstAnswerRectMs_) +
            L" firstFrame=" + std::wstring(firstFrameKind_) + L"@" +
            std::to_wstring(rel64(firstFrameSentTickMs_)) +
            L" firstFrameLevels=" + std::to_wstring(firstFrameLevels_) +
            L" prelimMs=" + std::to_wstring(firstFramePrelimMs_) +
            L" prelimSentAt=" + std::to_wstring(rel64(prelimSentTickMs_)) +
            L" capExtended=" + (capExtended_ ? L"yes" : L"no") +
            L" slowest=" + std::to_wstring(firstAnswerSlowestMs_) + L"ms/" +
            std::to_wstring(firstAnswerSlowestChildren_) + L"children@d" +
            std::to_wstring(firstAnswerSlowestDepth_) +
            L" rejected=" + std::to_wstring(firstAnswerRejectedMs_) +
            L" completeChanged=" + completeChanged +
            L" firstFrameElement=" + (firstFrameElement ? L"yes" : L"no"));
}

void CaptureOverlay::LogHoverSummary() const {
    // One line per capture, only when the element probe was used (never per move).
    if (!firstProbeAnswerApplied_ && stats_.localResolutions == 0 && stats_.probeRequests == 0) {
        return;
    }
    std::vector<unsigned> samples = stats_.roundTripMs;
    std::sort(samples.begin(), samples.end());
    const unsigned median = samples.empty() ? 0 : samples[samples.size() / 2];
    const unsigned maxMs = samples.empty() ? 0 : samples.back();
    std::wstring current;
    if (stats_.prefetchRequested == 0) {
        current = L"not requested";
    } else if (!stats_.firstFinalReceived) {
        current = L"not received";
    } else {
        current = std::wstring(stats_.firstComplete ? L"complete" : L"incomplete (frontier)") + L" " +
                  std::to_wstring(stats_.firstFinalAfterMs) + L" ms after the first answer";
    }
    LogInfo(L"overlay",
            L"hover summary: local=" + std::to_wstring(stats_.localResolutions) +
                L" probe-waits=" + std::to_wstring(stats_.probeRequests) + L", probe round-trip n=" +
                std::to_wstring(samples.size()) + L" median=" + std::to_wstring(median) + L" ms max=" +
                std::to_wstring(maxMs) + L" ms, prefetch windows requested=" +
                std::to_wstring(stats_.prefetchRequested) + L" completed=" +
                std::to_wstring(stats_.prefetchFinal) + L" (frontier " +
                std::to_wstring(stats_.prefetchFinalFrontier) + L") partial-frames=" +
                std::to_wstring(stats_.prefetchPartial) + L" gave-up=" +
                std::to_wstring((std::max)(0, stats_.prefetchRequested - stats_.prefetchFinal)) +
                L", current-window snapshot: " + current);
}

void CaptureOverlay::LogOverlayEnd(const wchar_t* why, const std::wstring& detail) const {
    const std::wstring since =
        shownAtMs_ != 0 ? std::to_wstring(NowMs() - shownAtMs_) + L" ms after shown" : std::wstring(L"never shown");
    LogInfo(
        L"overlay",
        std::wstring(L"ended without user action: ") + why + L", " + since + L", deferred reveal=" +
            (deferredReveal_ ? L"yes" : L"no") + (detail.empty() ? std::wstring() : L", " + detail));
}

bool CaptureOverlay::HandleAppDeactivated(LPARAM newThreadId) {
    if (static_cast<DWORD>(newThreadId) == ::GetCurrentThreadId()) {
        // Activation moved to another window of this very thread (the overlay's own show /
        // AttachThreadInput dance reports the app as deactivated while it stays active):
        // the app is not being left, so it never cancels and uses no grace re-activation.
        if (!loggedSelfDeactivation_) {
            loggedSelfDeactivation_ = true;
            LogInfo(L"overlay", L"app deactivation to the overlay's own thread (kept, spurious)");
        }
        return true;
    }
    const std::wstring other = DescribeThreadOwner(static_cast<DWORD>(newThreadId));
    if (!revealed_ || shownAtMs_ == 0) {
        // Still hidden (awaiting the probe answer, or Start has not shown it yet): nothing is
        // on screen to lose, and the reveal activates the window itself.
        LogInfo(L"overlay", L"app deactivated while hidden (kept), activation went to " + other);
        return true;
    }
    const ULONGLONG sinceShown = NowMs() - shownAtMs_;
    if (shownAtMs_ != 0 && sinceShown < kActivationGraceMs && graceReactivations_ < kMaxGraceReactivations) {
        ++graceReactivations_;
        LogInfo(
            L"overlay",
            L"app deactivated " + std::to_wstring(sinceShown) + L" ms after shown (kept, re-activating " +
                std::to_wstring(graceReactivations_) + L"/" + std::to_wstring(kMaxGraceReactivations) +
                L"), activation went to " + other);
        if (hwnd_) {
            ::PostMessageW(hwnd_, kMsgReassertActivation, 0, 0);
        }
        return true;
    }
    LogOverlayEnd(L"app deactivated", L"activation went to " + other);
    return false;
}

void CaptureOverlay::RevealOverlay(RevealReason reason) {
    if (revealed_ || !hwnd_) {
        return;
    }
    // First-frame record for reveals that carry no probe answer of their own
    // (cap timer, final target, immediate): ApplyProbeResult already
    // recorded early/partial/complete/interim kinds before calling here.
    if (::wcscmp(firstFrameKind_, L"none") == 0) {
        firstFrameKind_ = reason == RevealReason::CapTimer ? L"cap"
                        : reason == RevealReason::InterimFallback ? L"interim"
                        : reason == RevealReason::EarlyAnswer ? L"early"
                        : reason == RevealReason::PartialAnswer ? L"partial"
                        : reason == RevealReason::ProbeAnswer ? L"complete"
                                                              : L"final";
        firstFrameLevels_ = static_cast<uint32_t>(chain_.size());
        if (!chain_.empty() && RectWidth(hoverRect_) > 0) {
            const int winIdx = (chainHasDisplay_ && chain_.size() > 1) ? 1 : 0;
            firstFrameElement_ =
                ::EqualRect(&hoverRect_, &chain_[static_cast<size_t>(winIdx)].rect) == FALSE;
        }
    }
    revealCalledTickMs_ = NowMs();
    awaitingReveal_ = false;
    revealed_ = true;
    DisarmRevealTimers();
    // Force a full first frame: any frame composed while hidden (forced PRINTCLIENT in
    // tests) must not leave stale prev-rect bookkeeping that skips the highlight paint.
    hasPrevFrame_ = false;
    prevSelLocal_ = {};
    prevBorderOuter_ = {};
    prevPillLocal_ = {};
    prevLoupeLocal_ = {};
    dirtyPending_ = true;
    // Compose the first frame while the window is still hidden, before any
    // show call: the SetWindowPos(SWP_SHOWWINDOW) paint that follows then
    // BitBlts the finished frame (resolved highlight included) instead of a
    // blank dimmed buffer, and its compose step early-outs unchanged. No
    // undimmed/window-level flash can precede the element highlight.
    if (!backBuffer_.Empty()) {
        std::vector<RECT> preDirty;
        ComposeBackBuffer(preDirty);
    }
    ShowOverlayWindow(reason);
}

void CaptureOverlay::PollCursorWhileHidden() {
    if (!awaitingReveal_ || !active_ || finishing_) {
        DisarmRevealTimers();
        return;
    }
    // Re-read the cursor before the deadline decision, so the reveal judges answers
    // against where the cursor is now rather than where the previous poll saw it.
    FollowCursorWhileHidden();
    if (!awaitingReveal_) {
        return;
    }
    // Absolute safety net behind the cap timer: the deadline is measured from capture
    // start (startedAtMs_), never from the latest re-request, so a cursor move while
    // hidden (which re-requests latest-wins in UpdateHoverAt) cannot restart the wait.
    // This also bounds the hidden wait if the cap timer itself could not be armed.
    // At 500 ms a live outstanding request extends the bound once to 750 ms
    // (TryExtendRevealCap); at 750 ms the cap fires regardless. While
    // extended, cursor polling below continues so a move still re-requests.
    if (startedAtMs_ != 0 && NowMs() - startedAtMs_ >= kRevealCapMs) {
        while (awaitingReveal_ && ApplyElementResultFollowingCursor()) {
        }
        if (!awaitingReveal_) {
            return;
        }
        const ULONGLONG elapsedMs = NowMs() - startedAtMs_;
        if (elapsedMs >= kRevealCapExtendedMs) {
            RevealAtCapExpiry();
            return;
        }
        if (!capExtended_ && TryExtendRevealCap()) {
            // Stay hidden until the extended bound; fall through to the
            // cursor poll so moves keep re-requesting the current point.
        } else if (!capExtended_) {
            RevealAtCapExpiry();
            return;
        }
    }
    FollowCursorWhileHidden();
}

void CaptureOverlay::FollowCursorWhileHidden() {
    if (!awaitingReveal_ || !active_ || finishing_ || followingCursor_) {
        return;
    }
    POINT pt{};
    if (!::GetCursorPos(&pt)) {
        return;
    }
    if (!hasLastPolledCursor_) {
        // No baseline yet (a synthetic start point and no real read since): record the
        // real cursor without treating it as a move, so a synthesized position stays.
        lastPolledCursor_ = pt;
        hasLastPolledCursor_ = true;
        return;
    }
    // Only react to a real physical move since the last read. Comparing against the
    // hover point instead would fight synthesized moves (tests drive the overlay with
    // SendMessage while the hardware cursor stays put).
    if (pt.x == lastPolledCursor_.x && pt.y == lastPolledCursor_.y) {
        return;
    }
    lastPolledCursor_ = pt;
    cursorScreenPt_ = ClampScreenPoint(pt);
    // Re-resolves the point and re-requests beyond the stale slack; a final target
    // (desktop/taskbar) reveals immediately, a probed window stays hidden. The guard
    // keeps a nested follow (from a reveal or hold inside UpdateHoverAt) from re-entering.
    followingCursor_ = true;
    UpdateHoverAt(cursorScreenPt_);
    followingCursor_ = false;
}

bool CaptureOverlay::ApplyElementResultFollowingCursor() {
    // While hidden, re-read the cursor before judging the answer: a result for a point the
    // cursor has already left is then rejected by ApplyProbeResult instead of revealed.
    FollowCursorWhileHidden();
    return ApplyElementResult();
}

void CaptureOverlay::PreferCurrentFrameWhileHidden() {
    if (!awaitingReveal_ || chain_.empty()) {
        return;
    }
    const RECT shown = RectForLevelsUp(chain_, levelsUp_);
    if (::PtInRect(&shown, cursorScreenPt_) != FALSE) {
        return;  // the level in hand still holds the cursor
    }
    // The chain in hand answers an earlier point the cursor has left. Drop it so
    // UpdateHoverAt takes the window (or display) frame at the current cursor and
    // re-requests the element answer for that point, instead of revealing the stale element.
    chain_.clear();
    chainHwnd_ = nullptr;
    chainFromInterim_ = false;
    preliminaryApplied_ = false;
    snapshot_ = ElementSnapshot{};
    snapshotHwnd_ = nullptr;
    chainHasDisplay_ = false;
    levelsUp_ = 0;
    UpdateHoverAt(cursorScreenPt_);
}

void CaptureOverlay::RevealAtCapExpiry() {
    PreferCurrentFrameWhileHidden();
    // The frame resolution may already have revealed the overlay (a final target).
    if (awaitingReveal_) {
        RevealOverlay(RevealReason::CapTimer);
    }
}

bool CaptureOverlay::TryExtendRevealCap() {
    if (capExtended_ || !awaitingReveal_ || startedAtMs_ == 0) {
        return false;
    }
    const ULONGLONG elapsedMs = NowMs() - startedAtMs_;
    if (elapsedMs < kRevealCapMs || elapsedMs >= kRevealCapExtendedMs) {
        return false;
    }
    // Lock-free atomic read only: never blocks the UI thread on the worker.
    if (!probe_.HasLiveOutstandingRequest()) {
        return false;
    }
    capExtended_ = true;
    // The cap timer handler clears revealTimerArmed_ before it gets here, so
    // re-arm regardless; the hidden poll enforces the bound if this fails.
    if (hwnd_) {
        revealTimerArmed_ = ::SetTimer(hwnd_, kTimerRevealCap,
                                       static_cast<UINT>(kRevealCapExtendedMs - elapsedMs), nullptr) != 0;
    }
    return true;
}

void CaptureOverlay::ArmRevealTimers() {
    if (!hwnd_) {
        return;
    }
    if (hasLastPolledCursor_) {
        // Start's baseline is the real cursor the first query was issued for: a move since
        // then (before the timers exist) is followed now instead of being taken as the baseline.
        FollowCursorWhileHidden();
        if (!awaitingReveal_) {
            return;  // the follow revealed the overlay: no timers are needed
        }
    } else {
        POINT pt{};
        if (::GetCursorPos(&pt)) {
            lastPolledCursor_ = pt;
            hasLastPolledCursor_ = true;
        }
    }
    if (::SetTimer(hwnd_, kTimerRevealCap, kRevealCapMs, nullptr) != 0) {
        revealTimerArmed_ = true;
    }
    if (::SetTimer(hwnd_, kTimerHiddenPoll, kHiddenPollMs, nullptr) != 0) {
        pollTimerArmed_ = true;
    }
}

void CaptureOverlay::DisarmRevealTimers() noexcept {
    if (hwnd_ && revealTimerArmed_) {
        ::KillTimer(hwnd_, kTimerRevealCap);
    }
    revealTimerArmed_ = false;
    if (hwnd_ && pollTimerArmed_) {
        ::KillTimer(hwnd_, kTimerHiddenPoll);
    }
    pollTimerArmed_ = false;
}

void CaptureOverlay::RebuildChainDisplayLevel(POINT screenPt) {
    if (chain_.empty()) {
        return;
    }
    const RECT selected = RectForLevelsUp(chain_, levelsUp_);
    const bool hadDisplay = chainHasDisplay_ && chain_.size() > 1;
    const bool selectedWasDisplay =
        hadDisplay && levelsUp_ >= static_cast<int>(chain_.size()) - 1;
    ElementChain windowChain(
        chain_.begin() + static_cast<std::ptrdiff_t>(hadDisplay ? 1 : 0), chain_.end());
    ElementChain next =
        WithDisplayLevel(windowChain, GetMonitorRectAtPoint(screenPt), virtualRect_);
    const bool nextHasDisplay = next.size() > windowChain.size();
    chain_ = std::move(next);
    chainHasDisplay_ = nextHasDisplay;
    if (selectedWasDisplay) {
        levelsUp_ = static_cast<int>(chain_.size()) - 1;  // stay on the (new) display level
    } else {
        int found = -1;
        for (int i = 0; i < static_cast<int>(chain_.size()); ++i) {
            if (::EqualRect(&chain_[static_cast<size_t>(i)].rect, &selected) != FALSE) {
                found = i;
                break;
            }
        }
        levelsUp_ = found >= 0
                        ? static_cast<int>(chain_.size()) - 1 - found
                        : DefaultLevelsUp(chain_, screenPt, chainHasDisplay_, ChainMinSizePx());
    }
    levelsUp_ = std::clamp(levelsUp_, 0, static_cast<int>(chain_.size()) - 1);
}

void CaptureOverlay::UpdateDragRect(POINT screenPt) {
    const POINT clamped = ClampScreenPoint(screenPt);
    dragRect_.left = (std::min)(anchorScreenPt_.x, clamped.x);
    dragRect_.top = (std::min)(anchorScreenPt_.y, clamped.y);
    dragRect_.right = (std::max)(anchorScreenPt_.x, clamped.x);
    dragRect_.bottom = (std::max)(anchorScreenPt_.y, clamped.y);
}

RECT CaptureOverlay::ClampToVirtualRect(const RECT& rc) const noexcept {
    RECT out{};
    if (!::IntersectRect(&out, &rc, &virtualRect_)) {
        return RECT{};
    }
    return out;
}

RECT CaptureOverlay::GetMonitorRectAtPoint(POINT screenPt) const noexcept {
    HMONITOR hMon = ::MonitorFromPoint(screenPt, MONITOR_DEFAULTTONEAREST);
    if (hMon) {
        MONITORINFO mi{};
        mi.cbSize = sizeof(mi);
        if (::GetMonitorInfoW(hMon, &mi)) {
            const RECT clamped = ClampToVirtualRect(mi.rcMonitor);
            if (RectWidth(clamped) > 0 && RectHeight(clamped) > 0) {
                return clamped;
            }
        }
    }
    return virtualRect_;
}

POINT CaptureOverlay::ClientToScreenPoint(LPARAM lParam) const noexcept {
    return POINT{
        virtualRect_.left + GET_X_LPARAM(lParam),
        virtualRect_.top + GET_Y_LPARAM(lParam)};
}

POINT CaptureOverlay::ClampScreenPoint(POINT pt) const noexcept {
    return POINT{
        std::clamp(pt.x, virtualRect_.left, virtualRect_.right),
        std::clamp(pt.y, virtualRect_.top, virtualRect_.bottom)};
}

std::size_t CaptureOverlayObjectSize() noexcept {
    return sizeof(CaptureOverlay);
}

}  // namespace pellic
