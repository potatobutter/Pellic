#include "recorder/session_ui.h"

#include <windows.h>
#include <objidl.h>
#include <gdiplus.h>
#include <windowsx.h>

#include <algorithm>
#include <atomic>
#include <cmath>
#include <cstdio>
#include <memory>
#include <mutex>
#include <optional>
#include <string>
#include <thread>
#include <utility>
#include <vector>

#include "core/bar_placement.h"
#include "core/gdiplus_scope.h"
#include "core/image_buffer.h"
#include "core/log.h"
#include "core/monitor_select.h"
#include "core/record_options.h"
#include "core/settings.h"
#include "core/storage.h"
#include "core/ui_text.h"
#include "recorder/audio_capture.h"
#include "recorder/encoder_enum.h"
#include "recorder/media_probe.h"
#include "recorder/recorder_engine.h"
#include "recorder/record_watchdog.h"
#include "ui/theme.h"
#include "util/win_utils.h"

#ifndef WDA_EXCLUDEFROMCAPTURE
#define WDA_EXCLUDEFROMCAPTURE 0x00000011
#endif

namespace pellic {

namespace {

constexpr wchar_t kFrameClassName[] = L"Pellic_RecordFrame_Wnd";
constexpr COLORREF kKeyColor = RGB(255, 0, 255);

constexpr UINT kMsgBegin = WM_APP + 1;        // start recording (auto start / test)
constexpr UINT kMsgStarted = WM_APP + 2;      // wParam: success
constexpr UINT kMsgStopped = WM_APP + 3;      // wParam: success
constexpr UINT kMsgEncoders = WM_APP + 4;     // encoder enumeration finished
constexpr UINT kMsgCancel = WM_APP + 5;       // Esc before recording

constexpr UINT_PTR kTimerClock = 1;
constexpr UINT_PTR kTimerAutoStop = 2;
constexpr UINT_PTR kTimerTopmost = 3;
constexpr UINT_PTR kTimerMeter = 4;           // microphone gauge refresh, running only while the mic option is on
constexpr UINT kMeterIntervalMs = 50;
constexpr ULONGLONG kClipHoldMs = 600;        // a clipped peak keeps the gauge red for this long
constexpr UINT kMicGainMenuBase = 1000;       // sensitivity items of the microphone menu

constexpr int kBarHeightDip = 52;
constexpr int kBarPadDip = 10;
constexpr int kBarGapDip = 6;
constexpr int kRecordButtonDip = 36;
constexpr int kTimeWidthDip = 60;
constexpr int kIconButtonDip = 34;
constexpr int kMicChevronDip = 16;
constexpr int kChipHeightDip = 30;
constexpr int kDividerDip = 9;
constexpr int kHandleDip = 10;
constexpr int kLineOffsetPx = 3;
constexpr int kMinRegionWidthDip = 160;
constexpr int kMinRegionHeightDip = 100;

enum class Phase { Ready, Starting, Recording, Stopping };

enum class Hit {
    None,
    Record,
    Close,
    Resolution,
    Fps,
    Encoder,
    Format,
    SystemAudio,
    Microphone,
    MicMenu,
};

// Resize handles: which edges a drag moves.
constexpr int kEdgeLeft = 1;
constexpr int kEdgeRight = 2;
constexpr int kEdgeTop = 4;
constexpr int kEdgeBottom = 8;
constexpr int kEdgeMove = 16;

struct LayoutItem {
    Hit id = Hit::None;
    RECT rc{};
};

std::wstring ShortEncoderName(const VideoEncoderInfo& info) {
    if (!info.hardware) {
        return info.displayName;
    }
    std::wstring name = info.displayName;
    auto eraseAll = [&](const std::wstring& what) {
        for (size_t pos = name.find(what); pos != std::wstring::npos; pos = name.find(what)) {
            name.erase(pos, what.size());
        }
    };
    eraseAll(L"®");
    eraseAll(L"™");
    eraseAll(L"(R)");
    eraseAll(L"(TM)");
    eraseAll(L" Hardware");
    eraseAll(L" Encoder");
    eraseAll(L" MFT");
    while (!name.empty() && name.back() == L' ') {
        name.pop_back();
    }
    return name.empty() ? info.displayName : name;
}

std::wstring FormatElapsed(LONGLONG ms) {
    const LONGLONG total = (std::max<LONGLONG>)(0, ms / 1000);
    wchar_t buf[24]{};
    if (total >= 3600) {
        std::swprintf(buf, std::size(buf), L"%lld:%02lld:%02lld", total / 3600, (total / 60) % 60, total % 60);
    } else {
        std::swprintf(buf, std::size(buf), L"%02lld:%02lld", total / 60, total % 60);
    }
    return buf;
}

const wchar_t* ResolutionLabel(ResolutionPreset preset) noexcept {
    switch (preset) {
    case ResolutionPreset::P1080: return L"1080p";
    case ResolutionPreset::P720: return L"720p";
    case ResolutionPreset::P480: return L"480p";
    case ResolutionPreset::Source: break;
    }
    return UiText(UiTextId::RecorderSourceResolution);
}

const wchar_t* FormatLabel(RecordFormat format) noexcept {
    switch (format) {
    case RecordFormat::Mp4Hevc: return L"MP4 HEVC";
    case RecordFormat::Gif: return L"GIF";
    case RecordFormat::Mp4H264: break;
    }
    return L"MP4 H.264";
}

class Session {
public:
    Session(HINSTANCE hInst, const RecordSessionArgs& args) : hInst_(hInst), args_(args) {}

    int Run();

private:
    // ---- windows ----
    static LRESULT CALLBACK FrameProc(HWND hwnd, UINT msg, WPARAM wParam, LPARAM lParam);
    static LRESULT CALLBACK BarProc(HWND hwnd, UINT msg, WPARAM wParam, LPARAM lParam);
    static LRESULT CALLBACK EscHookProc(int code, WPARAM wParam, LPARAM lParam);

    bool CreateWindows();
    void ShowWindows();
    void PositionAll();
    void PositionFrame();
    void PositionBar();
    void RecomputeDpi();
    void ApplyAffinity(HWND hwnd);
    int BarWidthPx() const;

    LRESULT HandleFrame(HWND hwnd, UINT msg, WPARAM wParam, LPARAM lParam);
    LRESULT HandleBar(HWND hwnd, UINT msg, WPARAM wParam, LPARAM lParam);

    // ---- frame ----
    RECT LineRect() const;
    int HandleSizePx() const;
    int HitFrame(POINT screenPt) const;
    void PaintFrame(HDC hdc);
    void DragTo(POINT screenPt);

    // ---- bar ----
    void BuildLayout();
    Hit HitBar(int x, int y) const;
    void PaintBar(HDC hdc);
    void ActivateBar(Hit hit);
    void ShowChoiceMenu(Hit hit);
    int TrackMenu(HMENU menu, const RECT& anchor);
    void InvalidateBar() const;

    // ---- recording ----
    void LoadOptions();
    void SaveOptions() const;
    void BeginRecording();
    void OnStarted(bool ok);
    void BeginStop();
    void OnStopped(bool ok);
    void Finish(int exitCode);
    bool ResolveSelectedEncoder(VideoEncoderInfo& out) const;
    void ReportError(const std::wstring& text);
    void ShowRecordingError(std::wstring error) const;
    void SyncMeter();
    void StartPreview();
    void StopPreview();
    void ResetMeter();
    void TickMeter();
    RECT VirtualRect() const;

    // Declared first, destroyed last: it also covers native destructor/thread joins
    // while Session unwinds. No thread is killed inside a process that keeps running.
    RecordWatchdog watchdog_{[](RecordDeadlineStage) {
        ::TerminateProcess(::GetCurrentProcess(), kRecordExitTimedOut);
    }};
    HINSTANCE hInst_;
    RecordSessionArgs args_;
    RecordOptions options_;
    RECT region_{};
    RECT dragStartRegion_{};
    POINT dragStartPt_{};
    int dragMode_ = 0;
    bool dragging_ = false;

    HWND frame_ = nullptr;
    HWND bar_ = nullptr;
    HHOOK escHook_ = nullptr;
    UINT toggleMsg_ = 0;
    float dpiScale_ = 1.0f;
    BarSide barSide_ = BarSide::Below;

    std::optional<GdiplusScope> gdip_;
    ImageBuffer barBuffer_;
    UniqueHFont fontLabel_;
    UniqueHFont fontSmall_;
    std::vector<LayoutItem> layout_;
    int barClientW_ = 0;
    int barClientH_ = 0;
    Hit hover_ = Hit::None;
    Hit pressed_ = Hit::None;
    bool trackingLeave_ = false;
    std::wstring errorText_;
    ULONGLONG errorUntil_ = 0;

    Phase phase_ = Phase::Ready;
    int exitCode_ = kRecordExitCancelled;
    std::atomic<bool> done_{false};
    std::wstring savedPath_;

    // Both the preview and a still-running engine may use this until their last audio thread joins.
    MicLevelMeter meter_;
    RecorderEngine engine_;
    std::thread startThread_;
    std::thread stopThread_;
    std::mutex resultMutex_;
    std::wstring workerError_;

    std::thread encoderThread_;
    std::vector<VideoEncoderInfo> encoders_;
    std::atomic<bool> encodersReady_{false};
    std::vector<AudioDeviceInfo> microphones_;
    bool microphonesLoaded_ = false;

    // Microphone gauge: the sensitivity and the loudest sample of each block. Before recording a
    // microphone-only capture (micPreview_) feeds it; while recording the engine's capture does.
    AudioCapture micPreview_;
    std::thread previewThread_;
    bool previewRunning_ = false;
    std::wstring previewDeviceId_;  // the device the preview capture was opened for
    int meterLit_ = 0;
    bool meterClip_ = false;
    ULONGLONG meterClipUntil_ = 0;

    static Session* s_active_;
};

Session* Session::s_active_ = nullptr;

// ------------------------------------------------------------------------------------------
// setup / teardown

RECT Session::VirtualRect() const {
    const int x = ::GetSystemMetrics(SM_XVIRTUALSCREEN);
    const int y = ::GetSystemMetrics(SM_YVIRTUALSCREEN);
    return RECT{x, y, x + ::GetSystemMetrics(SM_CXVIRTUALSCREEN), y + ::GetSystemMetrics(SM_CYVIRTUALSCREEN)};
}

void Session::LoadOptions() {
    const AppSettings settings = LoadSettings();
    options_ = settings.record;
    meter_.SetGainPercent(options_.micGainPercent);
    // The bar, its menus and the encoder names follow the same settings.ini the tray reads (portable
    // mode and the packaged app included). Read once, so a recording that is already running keeps
    // the language it started with.
    ApplyUiLanguagePreference(settings.language);
}

void Session::SaveOptions() const {
    AppSettings settings = LoadSettings();
    settings.record = options_;
    SaveSettings(settings);
}

int Session::Run() {
    watchdog_.Start();
    if (!args_.storageDir.empty()) {
        SetStorageDirOverrideForTest(args_.storageDir);
    }
    if (!args_.settingsPath.empty()) {
        SetSettingsPathOverrideForTest(args_.settingsPath);
    }
    LoadOptions();
    LogInfo(
        L"record",
        std::wstring(L"bar start, language=") + UiLanguageCode(CurrentUiLanguage()) +
            L", source label=" + UiText(UiTextId::RecorderSourceResolution));

    region_ = args_.rect;
    const RECT virt = VirtualRect();
    ::IntersectRect(&region_, &region_, &virt);
    if (region_.right - region_.left < 8 || region_.bottom - region_.top < 8) {
        return kRecordExitFailed;
    }

    gdip_.emplace();
    if (!gdip_->IsActive()) {
        return kRecordExitFailed;
    }
    toggleMsg_ = ::RegisterWindowMessageW(kRecordToggleMessageName);

    // Publish the bar handle before the discovery thread can post its result.
    if (!CreateWindows()) {
        return kRecordExitFailed;
    }

    // Encoder discovery loads Media Foundation; it runs beside the UI and finishes long before
    // anyone presses record.
    encoderThread_ = std::thread([this] {
        const HRESULT hr = ::CoInitializeEx(nullptr, COINIT_MULTITHREADED);
        encoders_ = EnumerateVideoEncoders();
        encodersReady_ = true;
        if (SUCCEEDED(hr)) {
            ::CoUninitialize();
        }
        if (bar_ && !done_) {
            ::PostMessageW(bar_, kMsgEncoders, 0, 0);
        }
    });

    s_active_ = this;
    escHook_ = ::SetWindowsHookExW(WH_KEYBOARD_LL, &Session::EscHookProc, hInst_, 0);

    ShowWindows();
    watchdog_.Complete(); // Ready may remain open as long as the user needs.
    if (args_.autoStart) {
        ::PostMessageW(bar_, kMsgBegin, 0, 0);
    }

    MSG msg{};
    while (::GetMessageW(&msg, nullptr, 0, 0) > 0) {
        ::TranslateMessage(&msg);
        ::DispatchMessageW(&msg);
    }

    if (escHook_) {
        ::UnhookWindowsHookEx(escHook_);
        escHook_ = nullptr;
    }
    s_active_ = nullptr;
    done_ = true;
    watchdog_.Stop(); // bound both preview shutdown and outstanding encoder discovery on cancel
    StopPreview();
    if (startThread_.joinable()) startThread_.join();
    if (stopThread_.joinable()) stopThread_.join();
    if (encoderThread_.joinable()) encoderThread_.join();
    if (bar_ && ::IsWindow(bar_)) ::DestroyWindow(bar_);
    if (frame_ && ::IsWindow(frame_)) ::DestroyWindow(frame_);
    return exitCode_;
}

bool Session::CreateWindows() {
    WNDCLASSEXW wc{};
    wc.cbSize = sizeof(wc);
    wc.lpfnWndProc = &Session::FrameProc;
    wc.hInstance = hInst_;
    wc.hCursor = ::LoadCursorW(nullptr, IDC_ARROW);
    wc.lpszClassName = kFrameClassName;
    if (!::RegisterClassExW(&wc) && ::GetLastError() != ERROR_CLASS_ALREADY_EXISTS) {
        return false;
    }
    wc.lpfnWndProc = &Session::BarProc;
    wc.lpszClassName = kRecordBarClassName;
    if (!::RegisterClassExW(&wc) && ::GetLastError() != ERROR_CLASS_ALREADY_EXISTS) {
        return false;
    }

    constexpr DWORD kEx = WS_EX_TOPMOST | WS_EX_TOOLWINDOW | WS_EX_NOACTIVATE;
    frame_ = ::CreateWindowExW(kEx | WS_EX_LAYERED, kFrameClassName, L"Pellic", WS_POPUP, 0, 0, 10, 10,
                               nullptr, nullptr, hInst_, this);
    bar_ = ::CreateWindowExW(kEx, kRecordBarClassName, L"Pellic", WS_POPUP, region_.left, region_.top, 10, 10,
                             nullptr, nullptr, hInst_, this);
    if (!frame_ || !bar_) {
        return false;
    }
    ::SetLayeredWindowAttributes(frame_, kKeyColor, 0, LWA_COLORKEY);
    EnableDarkRoundedWindow(bar_, true);
    ApplyAffinity(frame_);
    ApplyAffinity(bar_);
    RecomputeDpi();
    return true;
}

void Session::ApplyAffinity(HWND hwnd) {
    // The frame and the bar must never appear in the recording.
    ::SetWindowDisplayAffinity(hwnd, WDA_EXCLUDEFROMCAPTURE);
}

void Session::RecomputeDpi() {
    dpiScale_ = GetWindowDpiScale(bar_);
    fontLabel_ = theme::CreateUiFont(dpiScale_, 13, FW_SEMIBOLD);
    fontSmall_ = theme::CreateUiFont(dpiScale_, 12, FW_MEDIUM);
}

void Session::ShowWindows() {
    PositionAll();
    ::ShowWindow(frame_, SW_SHOWNOACTIVATE);
    ::ShowWindow(bar_, SW_SHOWNOACTIVATE);
    ::SetTimer(bar_, kTimerTopmost, 1500, nullptr);
    SyncMeter();
}

void Session::PositionAll() {
    PositionFrame();
    PositionBar();
}

int Session::HandleSizePx() const {
    return ScaleDip(kHandleDip, dpiScale_);
}

RECT Session::LineRect() const {
    // The dashed line sits just outside the region (so it is never part of the picture) but
    // stays on the desktop where the region touches its edge.
    RECT line = region_;
    ::InflateRect(&line, kLineOffsetPx, kLineOffsetPx);
    RECT virt = VirtualRect();
    ::InflateRect(&virt, -1, -1);
    ::IntersectRect(&line, &line, &virt);
    return line;
}

void Session::PositionFrame() {
    RECT wr = LineRect();
    const int pad = HandleSizePx() / 2 + 2;
    ::InflateRect(&wr, pad, pad);
    ::SetWindowPos(frame_, HWND_TOPMOST, wr.left, wr.top, wr.right - wr.left, wr.bottom - wr.top, SWP_NOACTIVATE);
    ::InvalidateRect(frame_, nullptr, FALSE);
}

int Session::BarWidthPx() const {
    int w = ScaleDip(kBarPadDip, dpiScale_) * 2;
    for (const LayoutItem& it : layout_) {
        w = (std::max)(w, static_cast<int>(it.rc.right) + ScaleDip(kBarPadDip, dpiScale_));
    }
    return w;
}

void Session::PositionBar() {
    for (int pass = 0; pass < 2; ++pass) {
        BuildLayout();
        const SIZE size{BarWidthPx(), ScaleDip(kBarHeightDip, dpiScale_)};

        std::vector<RECT> work;
        const std::vector<RECT> monitors = EnumerateMonitorRects(&work);
        int idx = PickMonitorByLargestOverlap(region_, monitors);
        if (idx < 0) {
            idx = 0;
        }
        const RECT monitorWork = (idx < static_cast<int>(work.size())) ? work[static_cast<size_t>(idx)] : VirtualRect();

        RECT avoid = LineRect();
        const int pad = HandleSizePx() / 2 + 2;
        ::InflateRect(&avoid, pad, pad);
        const BarPlacement placed = PlaceControlBar(
            avoid, monitorWork, size, ScaleDip(10, dpiScale_), ScaleDip(16, dpiScale_));
        barSide_ = placed.side;
        ::SetWindowPos(bar_, HWND_TOPMOST, placed.rect.left, placed.rect.top, size.cx, size.cy, SWP_NOACTIVATE);

        const float before = dpiScale_;
        RecomputeDpi();  // the move may have put the bar on a monitor with another scale
        if (std::fabs(before - dpiScale_) < 0.001f) {
            break;
        }
    }
    RECT client{};
    ::GetClientRect(bar_, &client);
    barClientW_ = client.right;
    barClientH_ = client.bottom;
    barBuffer_.Reset();
    InvalidateBar();
}

void Session::InvalidateBar() const {
    if (bar_ && ::IsWindow(bar_)) {
        ::InvalidateRect(bar_, nullptr, FALSE);
    }
}

// ------------------------------------------------------------------------------------------
// frame window

int Session::HitFrame(POINT pt) const {
    if (phase_ != Phase::Ready) {
        return 0;
    }
    const RECT line = LineRect();
    const int s = HandleSizePx();
    const int half = s / 2 + 2;
    const LONG xs[3] = {line.left, (line.left + line.right) / 2, line.right};
    const LONG ys[3] = {line.top, (line.top + line.bottom) / 2, line.bottom};
    for (int iy = 0; iy < 3; ++iy) {
        for (int ix = 0; ix < 3; ++ix) {
            if (ix == 1 && iy == 1) {
                continue;
            }
            const RECT hr{xs[ix] - half, ys[iy] - half, xs[ix] + half, ys[iy] + half};
            if (::PtInRect(&hr, pt)) {
                int mask = 0;
                mask |= (ix == 0) ? kEdgeLeft : (ix == 2 ? kEdgeRight : 0);
                mask |= (iy == 0) ? kEdgeTop : (iy == 2 ? kEdgeBottom : 0);
                return mask;
            }
        }
    }
    // The band along the dashed line moves the whole region.
    RECT outer = line;
    ::InflateRect(&outer, half, half);
    RECT inner = line;
    ::InflateRect(&inner, -half, -half);
    if (::PtInRect(&outer, pt) && !::PtInRect(&inner, pt)) {
        return kEdgeMove;
    }
    return 0;
}

void Session::PaintFrame(HDC hdc) {
    RECT wr{};
    ::GetClientRect(frame_, &wr);
    const int w = wr.right;
    const int h = wr.bottom;

    UniqueHDC mem(::CreateCompatibleDC(hdc));
    UniqueHBitmap bmp(::CreateCompatibleBitmap(hdc, w, h));
    HGDIOBJ old = ::SelectObject(mem.get(), bmp.get());

    HBRUSH key = ::CreateSolidBrush(kKeyColor);
    ::FillRect(mem.get(), &wr, key);
    ::DeleteObject(key);

    RECT winRect{};
    ::GetWindowRect(frame_, &winRect);
    RECT line = LineRect();
    ::OffsetRect(&line, -winRect.left, -winRect.top);

    const bool recording = (phase_ == Phase::Recording || phase_ == Phase::Stopping);
    const int thick = (std::max)(2, ScaleDip(2, dpiScale_));
    const DWORD dash[2] = {static_cast<DWORD>(ScaleDip(7, dpiScale_)), static_cast<DWORD>(ScaleDip(5, dpiScale_))};

    LOGBRUSH lb{};
    lb.lbStyle = BS_SOLID;
    HGDIOBJ oldBrush = ::SelectObject(mem.get(), ::GetStockObject(NULL_BRUSH));

    auto drawDashed = [&](COLORREF color, int width) {
        lb.lbColor = color;
        HPEN pen = ::ExtCreatePen(PS_GEOMETRIC | PS_USERSTYLE | PS_ENDCAP_FLAT | PS_JOIN_MITER, static_cast<DWORD>(width), &lb, 2, dash);
        if (pen) {
            HGDIOBJ oldPen = ::SelectObject(mem.get(), pen);
            ::SetBkMode(mem.get(), TRANSPARENT);
            ::Rectangle(mem.get(), line.left, line.top, line.right, line.bottom);
            ::SelectObject(mem.get(), oldPen);
            ::DeleteObject(pen);
        }
    };
    drawDashed(RGB(16, 18, 24), thick + 2);
    drawDashed(recording ? RGB(0xEF, 0x44, 0x44) : RGB(255, 255, 255), thick);
    ::SelectObject(mem.get(), oldBrush);

    if (phase_ == Phase::Ready) {
        const int s = HandleSizePx();
        const LONG xs[3] = {line.left, (line.left + line.right) / 2, line.right};
        const LONG ys[3] = {line.top, (line.top + line.bottom) / 2, line.bottom};
        HBRUSH fill = ::CreateSolidBrush(RGB(255, 255, 255));
        HPEN border = ::CreatePen(PS_SOLID, 1, RGB(0x3B, 0x82, 0xF6));
        HGDIOBJ oldB = ::SelectObject(mem.get(), fill);
        HGDIOBJ oldP = ::SelectObject(mem.get(), border);
        for (int iy = 0; iy < 3; ++iy) {
            for (int ix = 0; ix < 3; ++ix) {
                if (ix == 1 && iy == 1) {
                    continue;
                }
                ::Rectangle(mem.get(), xs[ix] - s / 2, ys[iy] - s / 2, xs[ix] + s / 2 + 1, ys[iy] + s / 2 + 1);
            }
        }
        ::SelectObject(mem.get(), oldB);
        ::SelectObject(mem.get(), oldP);
        ::DeleteObject(fill);
        ::DeleteObject(border);
    }

    ::BitBlt(hdc, 0, 0, w, h, mem.get(), 0, 0, SRCCOPY);
    ::SelectObject(mem.get(), old);
}

void Session::DragTo(POINT pt) {
    const int dx = pt.x - dragStartPt_.x;
    const int dy = pt.y - dragStartPt_.y;
    const RECT virt = VirtualRect();
    const int minW = ScaleDip(kMinRegionWidthDip, dpiScale_);
    const int minH = ScaleDip(kMinRegionHeightDip, dpiScale_);
    RECT r = dragStartRegion_;

    if (dragMode_ == kEdgeMove) {
        const int w = r.right - r.left;
        const int h = r.bottom - r.top;
        r.left = std::clamp<LONG>(r.left + dx, virt.left, (std::max)(virt.left, virt.right - w));
        r.top = std::clamp<LONG>(r.top + dy, virt.top, (std::max)(virt.top, virt.bottom - h));
        r.right = r.left + w;
        r.bottom = r.top + h;
    } else {
        if (dragMode_ & kEdgeLeft) {
            r.left = std::clamp<LONG>(r.left + dx, virt.left, r.right - minW);
        }
        if (dragMode_ & kEdgeRight) {
            r.right = std::clamp<LONG>(r.right + dx, r.left + minW, virt.right);
        }
        if (dragMode_ & kEdgeTop) {
            r.top = std::clamp<LONG>(r.top + dy, virt.top, r.bottom - minH);
        }
        if (dragMode_ & kEdgeBottom) {
            r.bottom = std::clamp<LONG>(r.bottom + dy, r.top + minH, virt.bottom);
        }
    }
    if (!::EqualRect(&r, &region_)) {
        region_ = r;
        PositionAll();
    }
}

LRESULT CALLBACK Session::FrameProc(HWND hwnd, UINT msg, WPARAM wParam, LPARAM lParam) {
    if (msg == WM_NCCREATE) {
        const auto* cs = reinterpret_cast<const CREATESTRUCTW*>(lParam);
        ::SetWindowLongPtrW(hwnd, GWLP_USERDATA, reinterpret_cast<LONG_PTR>(cs->lpCreateParams));
    }
    auto* self = reinterpret_cast<Session*>(::GetWindowLongPtrW(hwnd, GWLP_USERDATA));
    if (self) {
        return self->HandleFrame(hwnd, msg, wParam, lParam);
    }
    return ::DefWindowProcW(hwnd, msg, wParam, lParam);
}

LRESULT Session::HandleFrame(HWND hwnd, UINT msg, WPARAM wParam, LPARAM lParam) {
    switch (msg) {
    case WM_ERASEBKGND:
        return 1;
    case WM_PAINT: {
        PAINTSTRUCT ps{};
        HDC hdc = ::BeginPaint(hwnd, &ps);
        PaintFrame(hdc);
        ::EndPaint(hwnd, &ps);
        return 0;
    }
    case WM_MOUSEACTIVATE:
        return MA_NOACTIVATE;
    case WM_SETCURSOR: {
        POINT pt{};
        ::GetCursorPos(&pt);
        const int mode = HitFrame(pt);
        const wchar_t* cursor = IDC_ARROW;
        if (mode == kEdgeMove) {
            cursor = IDC_SIZEALL;
        } else if (mode == (kEdgeLeft | kEdgeTop) || mode == (kEdgeRight | kEdgeBottom)) {
            cursor = IDC_SIZENWSE;
        } else if (mode == (kEdgeRight | kEdgeTop) || mode == (kEdgeLeft | kEdgeBottom)) {
            cursor = IDC_SIZENESW;
        } else if (mode == kEdgeLeft || mode == kEdgeRight) {
            cursor = IDC_SIZEWE;
        } else if (mode == kEdgeTop || mode == kEdgeBottom) {
            cursor = IDC_SIZENS;
        }
        ::SetCursor(::LoadCursorW(nullptr, cursor));
        return TRUE;
    }
    case WM_LBUTTONDOWN: {
        POINT pt{};
        ::GetCursorPos(&pt);
        const int mode = HitFrame(pt);
        if (mode != 0) {
            dragMode_ = mode;
            dragging_ = true;
            dragStartPt_ = pt;
            dragStartRegion_ = region_;
            ::SetCapture(hwnd);
        }
        return 0;
    }
    case WM_MOUSEMOVE:
        if (dragging_) {
            POINT pt{};
            ::GetCursorPos(&pt);
            DragTo(pt);
        }
        return 0;
    case WM_LBUTTONUP:
    case WM_CAPTURECHANGED:
        if (dragging_) {
            dragging_ = false;
            if (::GetCapture() == hwnd) {
                ::ReleaseCapture();
            }
        }
        return 0;
    default:
        break;
    }
    return ::DefWindowProcW(hwnd, msg, wParam, lParam);
}

// ------------------------------------------------------------------------------------------
// control bar

void Session::BuildLayout() {
    layout_.clear();
    const int pad = ScaleDip(kBarPadDip, dpiScale_);
    const int gap = ScaleDip(kBarGapDip, dpiScale_);
    const int divider = ScaleDip(kDividerDip, dpiScale_);
    const int barH = ScaleDip(kBarHeightDip, dpiScale_);
    int x = pad;

    auto add = [&](Hit id, int width, int height) {
        const int y = (barH - height) / 2;
        layout_.push_back({id, RECT{x, y, x + width, y + height}});
        x += width + gap;
    };
    auto addGap = [&]() { x += divider - gap; };

    add(Hit::Record, ScaleDip(kRecordButtonDip, dpiScale_), ScaleDip(kRecordButtonDip, dpiScale_));
    x += ScaleDip(kTimeWidthDip, dpiScale_) + gap;  // elapsed time (drawn, not interactive)
    addGap();

    const int chipH = ScaleDip(kChipHeightDip, dpiScale_);
    add(Hit::Resolution, ScaleDip(72, dpiScale_), chipH);
    add(Hit::Fps, ScaleDip(60, dpiScale_), chipH);
    if (options_.format != RecordFormat::Gif) {
        add(Hit::Encoder, ScaleDip(124, dpiScale_), chipH);
    }
    add(Hit::Format, ScaleDip(102, dpiScale_), chipH);
    addGap();

    add(Hit::SystemAudio, ScaleDip(kIconButtonDip, dpiScale_), ScaleDip(kIconButtonDip, dpiScale_));
    add(Hit::Microphone, ScaleDip(kIconButtonDip, dpiScale_), ScaleDip(kIconButtonDip, dpiScale_));
    x -= gap;
    add(Hit::MicMenu, ScaleDip(kMicChevronDip, dpiScale_), ScaleDip(kIconButtonDip, dpiScale_));
    addGap();

    add(Hit::Close, ScaleDip(kIconButtonDip, dpiScale_), ScaleDip(kIconButtonDip, dpiScale_));
    x -= gap;
    layout_.push_back({Hit::None, RECT{x, 0, x, 0}});  // right edge marker for the width
}

Hit Session::HitBar(int x, int y) const {
    const POINT pt{x, y};
    for (const LayoutItem& it : layout_) {
        if (it.id != Hit::None && ::PtInRect(&it.rc, pt)) {
            return it.id;
        }
    }
    return Hit::None;
}

void Session::ReportError(const std::wstring& text) {
    LogError(L"record", text);
    errorText_ = text;
    errorUntil_ = ::GetTickCount64() + 5000;
    InvalidateBar();
}

bool Session::ResolveSelectedEncoder(VideoEncoderInfo& out) const {
    return ResolveEncoder(encoders_, options_.format, options_.encoder, out);
}

namespace {

void DrawChevron(Gdiplus::Graphics& g, const Gdiplus::RectF& box, const Gdiplus::Color& color, float scale) {
    const float cx = box.X + box.Width * 0.5f;
    const float cy = box.Y + box.Height * 0.5f;
    const float w = 3.6f * scale;
    Gdiplus::Pen pen(color, 1.5f * scale);
    pen.SetStartCap(Gdiplus::LineCapRound);
    pen.SetEndCap(Gdiplus::LineCapRound);
    pen.SetLineJoin(Gdiplus::LineJoinRound);
    Gdiplus::PointF pts[3] = {{cx - w, cy - w * 0.5f}, {cx, cy + w * 0.5f}, {cx + w, cy - w * 0.5f}};
    g.DrawLines(&pen, pts, 3);
}

void DrawCloseIcon(Gdiplus::Graphics& g, const Gdiplus::RectF& box, const Gdiplus::Color& color, float scale) {
    const float cx = box.X + box.Width * 0.5f;
    const float cy = box.Y + box.Height * 0.5f;
    const float d = 4.6f * scale;
    Gdiplus::Pen pen(color, 1.7f * scale);
    pen.SetStartCap(Gdiplus::LineCapRound);
    pen.SetEndCap(Gdiplus::LineCapRound);
    g.DrawLine(&pen, cx - d, cy - d, cx + d, cy + d);
    g.DrawLine(&pen, cx - d, cy + d, cx + d, cy - d);
}

void DrawSpeakerIcon(Gdiplus::Graphics& g, const Gdiplus::RectF& box, const Gdiplus::Color& color, bool on, float scale) {
    const float cx = box.X + box.Width * 0.5f;
    const float cy = box.Y + box.Height * 0.5f;
    const float u = scale;
    Gdiplus::SolidBrush brush(color);
    Gdiplus::PointF poly[6] = {
        {cx - 8.0f * u, cy - 3.0f * u}, {cx - 4.5f * u, cy - 3.0f * u}, {cx - 0.5f * u, cy - 7.0f * u},
        {cx - 0.5f * u, cy + 7.0f * u}, {cx - 4.5f * u, cy + 3.0f * u}, {cx - 8.0f * u, cy + 3.0f * u}};
    g.FillPolygon(&brush, poly, 6);
    Gdiplus::Pen pen(color, 1.5f * u);
    pen.SetStartCap(Gdiplus::LineCapRound);
    pen.SetEndCap(Gdiplus::LineCapRound);
    if (on) {
        g.DrawArc(&pen, cx - 3.0f * u, cy - 3.5f * u, 7.0f * u, 7.0f * u, -50.0f, 100.0f);
        g.DrawArc(&pen, cx - 4.5f * u, cy - 7.0f * u, 14.0f * u, 14.0f * u, -50.0f, 100.0f);
    } else {
        g.DrawLine(&pen, cx + 2.0f * u, cy - 3.5f * u, cx + 8.0f * u, cy + 3.5f * u);
        g.DrawLine(&pen, cx + 2.0f * u, cy + 3.5f * u, cx + 8.0f * u, cy - 3.5f * u);
    }
}

// The input level drawn inside the microphone capsule.
struct MicGaugeView {
    int lit = 0;  // segments lit, 0..kMicMeterSegments; 0 is silence
    bool clip = false;
};

// Without a gauge (microphone off, GIF) the capsule is solid. With one, its outline stays and the
// interior fills from the bottom in green, or red while clipping; silence leaves it empty.
void DrawMicIcon(Gdiplus::Graphics& g, const Gdiplus::RectF& box, const Gdiplus::Color& color, bool on, float scale,
                 const MicGaugeView* gauge) {
    const float cx = box.X + box.Width * 0.5f;
    const float cy = box.Y + box.Height * 0.5f;
    const float u = scale;
    Gdiplus::GraphicsPath capsule;
    theme::AddRoundedRect(capsule, cx - 2.8f * u, cy - 8.0f * u, 5.6f * u, 10.5f * u, 2.8f * u);
    if (gauge) {
        Gdiplus::Pen outline(color, 1.2f * u);
        g.DrawPath(&outline, &capsule);
        if (gauge->lit > 0) {
            const float bottom = cy + 2.5f * u;
            const float fillH = 10.5f * u * static_cast<float>(gauge->lit) / static_cast<float>(kMicMeterSegments);
            const Gdiplus::GraphicsState saved = g.Save();
            g.SetClip(&capsule);
            Gdiplus::SolidBrush level(theme::ToGdiplusColor(gauge->clip ? theme::kDanger : theme::kSuccess));
            g.FillRectangle(&level, cx - 2.8f * u, bottom - fillH, 5.6f * u, fillH);
            g.Restore(saved);
        }
    } else {
        Gdiplus::SolidBrush brush(color);
        g.FillPath(&brush, &capsule);
    }
    Gdiplus::Pen pen(color, 1.5f * u);
    pen.SetStartCap(Gdiplus::LineCapRound);
    pen.SetEndCap(Gdiplus::LineCapRound);
    g.DrawArc(&pen, cx - 5.5f * u, cy - 5.5f * u, 11.0f * u, 11.0f * u, 10.0f, 160.0f);
    g.DrawLine(&pen, cx, cy + 5.5f * u, cx, cy + 8.5f * u);
    g.DrawLine(&pen, cx - 3.0f * u, cy + 8.5f * u, cx + 3.0f * u, cy + 8.5f * u);
    if (!on) {
        Gdiplus::Pen slash(Gdiplus::Color(255, 0xEF, 0x44, 0x44), 1.8f * u);
        slash.SetStartCap(Gdiplus::LineCapRound);
        slash.SetEndCap(Gdiplus::LineCapRound);
        g.DrawLine(&slash, cx - 7.0f * u, cy + 8.0f * u, cx + 7.0f * u, cy - 8.0f * u);
    }
}

}  // namespace

void Session::PaintBar(HDC hdc) {
    if (barClientW_ <= 0 || barClientH_ <= 0 || !gdip_ || !gdip_->IsActive()) {
        return;
    }
    if (barBuffer_.Empty() || barBuffer_.Width() != barClientW_ || barBuffer_.Height() != barClientH_) {
        barBuffer_ = ImageBuffer::Create(barClientW_, barClientH_);
        if (barBuffer_.Empty()) {
            return;
        }
    }
    UniqueHDC mem(::CreateCompatibleDC(hdc));
    HGDIOBJ old = ::SelectObject(mem.get(), barBuffer_.Bitmap());
    {
        Gdiplus::Bitmap canvasBmp(barClientW_, barClientH_, barBuffer_.Stride(), PixelFormat32bppARGB, barBuffer_.Pixels());
        Gdiplus::Graphics g(&canvasBmp);
        g.SetSmoothingMode(Gdiplus::SmoothingModeHighQuality);
        g.SetPixelOffsetMode(Gdiplus::PixelOffsetModeHighQuality);
        g.SetTextRenderingHint(Gdiplus::TextRenderingHintClearTypeGridFit);
        g.Clear(theme::ToGdiplusColor(theme::kBgWindow));

        const float s = dpiScale_;
        const bool ready = (phase_ == Phase::Ready);
        const bool recording = (phase_ == Phase::Recording);
        const bool isGif = (options_.format == RecordFormat::Gif);
        const auto textPrimary = theme::ToGdiplusColor(theme::kTextPrimary);
        const auto textSecondary = theme::ToGdiplusColor(theme::kTextSecondary);

        Gdiplus::Font fontLabel(mem.get(), fontLabel_.get());
        Gdiplus::Font fontSmall(mem.get(), fontSmall_.get());
        Gdiplus::StringFormat centered;
        centered.SetAlignment(Gdiplus::StringAlignmentCenter);
        centered.SetLineAlignment(Gdiplus::StringAlignmentCenter);
        centered.SetFormatFlags(Gdiplus::StringFormatFlagsNoWrap);
        centered.SetTrimming(Gdiplus::StringTrimmingEllipsisCharacter);

        auto rectOf = [&](Hit id) -> RECT {
            for (const LayoutItem& it : layout_) {
                if (it.id == id) {
                    return it.rc;
                }
            }
            return RECT{};
        };

        // Dividers.
        {
            Gdiplus::Pen pen(theme::ToGdiplusColor(theme::kBorderSubtle), 1.0f);
            auto divider = [&](int x) {
                g.DrawLine(&pen, static_cast<float>(x), static_cast<float>(barClientH_) * 0.28f, static_cast<float>(x),
                           static_cast<float>(barClientH_) * 0.72f);
            };
            const RECT rec = rectOf(Hit::Record);
            const RECT res = rectOf(Hit::Resolution);
            divider((rec.right + ScaleDip(kTimeWidthDip, s) + res.left) / 2);
            const RECT fmt = rectOf(Hit::Format);
            const RECT sys = rectOf(Hit::SystemAudio);
            divider((fmt.right + sys.left) / 2);
            const RECT mic = rectOf(Hit::MicMenu);
            const RECT cls = rectOf(Hit::Close);
            divider((mic.right + cls.left) / 2);
        }

        // Record / stop button.
        {
            const RECT rc = rectOf(Hit::Record);
            const Gdiplus::RectF rf = theme::ToGdiplusRectF(rc);
            const bool hot = (hover_ == Hit::Record);
            const bool busy = (phase_ == Phase::Starting || phase_ == Phase::Stopping);
            Gdiplus::SolidBrush ring(theme::ToGdiplusColor(theme::kBgSurfaceActive));
            g.FillEllipse(&ring, rf);
            const float inset = rf.Width * (recording ? 0.30f : 0.20f);
            Gdiplus::Color red = busy ? Gdiplus::Color(255, 0x7F, 0x2A, 0x2A)
                                      : (hot ? Gdiplus::Color(255, 0xF8, 0x71, 0x71) : Gdiplus::Color(255, 0xEF, 0x44, 0x44));
            Gdiplus::SolidBrush fill(red);
            if (recording || phase_ == Phase::Stopping) {
                Gdiplus::GraphicsPath sq;
                theme::AddRoundedRect(sq, rf.X + inset, rf.Y + inset, rf.Width - 2 * inset, rf.Height - 2 * inset, 3.0f * s);
                g.FillPath(&fill, &sq);
            } else {
                g.FillEllipse(&fill, rf.X + inset, rf.Y + inset, rf.Width - 2 * inset, rf.Height - 2 * inset);
            }
        }

        // Elapsed time (or the latest error).
        {
            const RECT rec = rectOf(Hit::Record);
            const int tx = rec.right + ScaleDip(kBarGapDip, s);
            const Gdiplus::RectF timeRf(
                static_cast<float>(tx), 0.0f, static_cast<float>(ScaleDip(kTimeWidthDip, s)), static_cast<float>(barClientH_));
            const bool showError = !errorText_.empty() && ::GetTickCount64() < errorUntil_;
            std::wstring text = showError ? errorText_ : FormatElapsed(engine_.ElapsedMs());
            if (phase_ == Phase::Ready && !showError) {
                text = L"00:00";
            }
            Gdiplus::SolidBrush brush(showError ? theme::ToGdiplusColor(theme::kDanger)
                                                : (recording ? textPrimary : textSecondary));
            Gdiplus::StringFormat left;
            left.SetAlignment(Gdiplus::StringAlignmentNear);
            left.SetLineAlignment(Gdiplus::StringAlignmentCenter);
            left.SetFormatFlags(Gdiplus::StringFormatFlagsNoWrap);
            left.SetTrimming(Gdiplus::StringTrimmingEllipsisCharacter);
            g.DrawString(text.c_str(), -1, &fontLabel, timeRf, &left, &brush);
        }

        auto drawChip = [&](Hit id, const std::wstring& text) {
            const RECT rc = rectOf(id);
            const Gdiplus::RectF rf = theme::ToGdiplusRectF(rc);
            const bool hot = ready && (hover_ == id);
            Gdiplus::GraphicsPath path;
            theme::AddRoundedRect(path, rf, 7.0f * s);
            Gdiplus::SolidBrush bg(theme::ToGdiplusColor(hot ? theme::kBgSurfaceActive : theme::kBgSurface));
            g.FillPath(&bg, &path);
            Gdiplus::Pen border(theme::ToGdiplusColor(theme::kBorderSubtle), 1.0f);
            g.DrawPath(&border, &path);
            Gdiplus::SolidBrush tb(ready ? textPrimary : textSecondary);
            const float chevron = 16.0f * s;
            Gdiplus::RectF textRf(rf.X + 6.0f * s, rf.Y, rf.Width - chevron - 8.0f * s, rf.Height);
            g.DrawString(text.c_str(), -1, &fontSmall, textRf, &centered, &tb);
            DrawChevron(g, Gdiplus::RectF(rf.GetRight() - chevron - 2.0f * s, rf.Y, chevron, rf.Height),
                        ready ? textSecondary : theme::ToGdiplusColor(theme::kTextSecondary, 110), s);
        };

        drawChip(Hit::Resolution, ResolutionLabel(options_.resolution));
        drawChip(Hit::Fps, std::to_wstring(EffectiveRecordFps(options_.format, options_.fps)) + L" fps");
        if (!isGif) {
            VideoEncoderInfo enc;
            std::wstring name = encodersReady_.load() ? L"-" : L"...";
            if (encodersReady_.load() && ResolveSelectedEncoder(enc)) {
                name = ShortEncoderName(enc);
            }
            drawChip(Hit::Encoder, name);
        }
        drawChip(Hit::Format, FormatLabel(options_.format));

        // Audio toggles.
        auto drawIconButton = [&](Hit id, bool active, bool enabled, auto&& drawIcon) {
            const RECT rc = rectOf(id);
            const Gdiplus::RectF rf = theme::ToGdiplusRectF(rc);
            const bool hot = enabled && (hover_ == id);
            if (hot || (active && enabled)) {
                Gdiplus::GraphicsPath path;
                theme::AddRoundedRect(path, rf, 8.0f * s);
                Gdiplus::SolidBrush bg(theme::ToGdiplusColor(hot ? theme::kBgSurfaceActive : theme::kBgSurface));
                g.FillPath(&bg, &path);
            }
            const Gdiplus::Color color = !enabled ? theme::ToGdiplusColor(theme::kTextSecondary, 90)
                                                  : (active ? textPrimary : textSecondary);
            drawIcon(rf, color);
        };
        const bool audioEnabled = ready && !isGif;
        drawIconButton(Hit::SystemAudio, options_.systemAudio, audioEnabled,
                       [&](const Gdiplus::RectF& rf, const Gdiplus::Color& c) {
                           DrawSpeakerIcon(g, rf, c, options_.systemAudio, s);
                       });
        drawIconButton(Hit::Microphone, options_.microphone, audioEnabled,
                       [&](const Gdiplus::RectF& rf, const Gdiplus::Color& c) {
                           const MicGaugeView gauge{meterLit_, meterClip_};
                           DrawMicIcon(g, rf, c, options_.microphone, s, options_.microphone && !isGif ? &gauge : nullptr);
                       });
        {
            const RECT rc = rectOf(Hit::MicMenu);
            const bool hot = audioEnabled && hover_ == Hit::MicMenu;
            const Gdiplus::RectF rf = theme::ToGdiplusRectF(rc);
            if (hot) {
                Gdiplus::GraphicsPath path;
                theme::AddRoundedRect(path, rf, 6.0f * s);
                Gdiplus::SolidBrush bg(theme::ToGdiplusColor(theme::kBgSurfaceActive));
                g.FillPath(&bg, &path);
            }
            DrawChevron(g, rf, audioEnabled ? textSecondary : theme::ToGdiplusColor(theme::kTextSecondary, 90), s);
        }

        // Close.
        {
            const RECT rc = rectOf(Hit::Close);
            const Gdiplus::RectF rf = theme::ToGdiplusRectF(rc);
            const bool hot = (hover_ == Hit::Close);
            if (hot) {
                Gdiplus::GraphicsPath path;
                theme::AddRoundedRect(path, rf, 8.0f * s);
                Gdiplus::SolidBrush bg(theme::ToGdiplusColor(theme::kBgSurfaceActive));
                g.FillPath(&bg, &path);
            }
            DrawCloseIcon(g, rf, hot ? textPrimary : textSecondary, s);
        }
    }
    ::BitBlt(hdc, 0, 0, barClientW_, barClientH_, mem.get(), 0, 0, SRCCOPY);
    ::SelectObject(mem.get(), old);
}

int Session::TrackMenu(HMENU menu, const RECT& anchor) {
    RECT barRect{};
    ::GetWindowRect(bar_, &barRect);
    std::vector<RECT> work;
    const std::vector<RECT> monitors = EnumerateMonitorRects(&work);
    int idx = PickMonitorByLargestOverlap(barRect, monitors);
    if (idx < 0) {
        idx = 0;
    }
    const RECT mw = (idx < static_cast<int>(work.size())) ? work[static_cast<size_t>(idx)] : VirtualRect();
    const bool openUp = (barRect.bottom + 240 > mw.bottom);

    HWND previous = ::GetForegroundWindow();
    ::SetForegroundWindow(bar_);
    const int x = barRect.left + anchor.left;
    const int y = openUp ? barRect.top : barRect.bottom;
    const int cmd = ::TrackPopupMenu(
        menu,
        TPM_LEFTALIGN | (openUp ? TPM_BOTTOMALIGN : TPM_TOPALIGN) | TPM_RETURNCMD | TPM_NONOTIFY | TPM_RIGHTBUTTON,
        x, y, 0, bar_, nullptr);
    ::PostMessageW(bar_, WM_NULL, 0, 0);
    if (previous && previous != bar_ && ::IsWindow(previous)) {
        ::SetForegroundWindow(previous);  // hand the focus back to the application being recorded
    }
    return cmd;
}

void Session::ShowChoiceMenu(Hit hit) {
    UniqueHMenu menu(::CreatePopupMenu());
    if (!menu) {
        return;
    }
    RECT anchor{};
    for (const LayoutItem& it : layout_) {
        if (it.id == hit) {
            anchor = it.rc;
        }
    }

    std::vector<VideoEncoderInfo> encoderChoices;
    std::vector<std::wstring> micIds;
    constexpr UINT kBase = 100;

    switch (hit) {
    case Hit::Resolution: {
        const ResolutionPreset values[] = {ResolutionPreset::Source, ResolutionPreset::P1080, ResolutionPreset::P720, ResolutionPreset::P480};
        for (int i = 0; i < 4; ++i) {
            ::AppendMenuW(menu.get(), MF_STRING | (values[i] == options_.resolution ? MF_CHECKED : 0u), kBase + static_cast<UINT>(i), ResolutionLabel(values[i]));
        }
        const int cmd = TrackMenu(menu.get(), anchor);
        if (cmd >= static_cast<int>(kBase) && cmd < static_cast<int>(kBase) + 4) {
            options_.resolution = values[cmd - static_cast<int>(kBase)];
        }
        break;
    }
    case Hit::Fps: {
        const int values[] = {15, 30, 60};
        for (int i = 0; i < 3; ++i) {
            const std::wstring text = std::to_wstring(values[i]) + L" fps";
            ::AppendMenuW(menu.get(), MF_STRING | (values[i] == NormalizeRecordFps(options_.fps) ? MF_CHECKED : 0u), kBase + static_cast<UINT>(i), text.c_str());
        }
        const int cmd = TrackMenu(menu.get(), anchor);
        if (cmd >= static_cast<int>(kBase) && cmd < static_cast<int>(kBase) + 3) {
            options_.fps = values[cmd - static_cast<int>(kBase)];
        }
        break;
    }
    case Hit::Encoder: {
        if (!encodersReady_.load()) {
            return;
        }
        encoderChoices = EncodersForCodec(encoders_, options_.format);
        VideoEncoderInfo current;
        const bool haveCurrent = ResolveSelectedEncoder(current);
        UINT i = 0;
        for (const VideoEncoderInfo& e : encoderChoices) {
            const bool checked = haveCurrent && e.id == current.id;
            ::AppendMenuW(menu.get(), MF_STRING | (checked ? MF_CHECKED : 0u), kBase + i, e.displayName.c_str());
            ++i;
        }
        if (encoderChoices.empty()) {
            return;
        }
        const int cmd = TrackMenu(menu.get(), anchor);
        if (cmd >= static_cast<int>(kBase) && cmd < static_cast<int>(kBase + encoderChoices.size())) {
            options_.encoder = encoderChoices[static_cast<size_t>(cmd) - kBase].id;
        }
        break;
    }
    case Hit::Format: {
        std::vector<RecordFormat> formats = {RecordFormat::Mp4H264};
        const bool hevc = encodersReady_.load() &&
            !EncodersForCodec(encoders_, RecordFormat::Mp4Hevc).empty();
        if (hevc) {
            formats.push_back(RecordFormat::Mp4Hevc);
        }
        formats.push_back(RecordFormat::Gif);
        for (size_t i = 0; i < formats.size(); ++i) {
            ::AppendMenuW(menu.get(), MF_STRING | (formats[i] == options_.format ? MF_CHECKED : 0u),
                          kBase + static_cast<UINT>(i), FormatLabel(formats[i]));
        }
        const int cmd = TrackMenu(menu.get(), anchor);
        if (cmd >= static_cast<int>(kBase) && cmd < static_cast<int>(kBase + formats.size())) {
            options_.format = formats[static_cast<size_t>(cmd) - kBase];
        }
        break;
    }
    case Hit::MicMenu: {
        if (!microphonesLoaded_) {
            microphones_ = EnumerateMicrophones();
            microphonesLoaded_ = true;
        }
        ::AppendMenuW(menu.get(), MF_STRING | (options_.micDeviceId.empty() ? MF_CHECKED : 0u), kBase, UiText(UiTextId::RecorderDefaultDevice));
        micIds.push_back(L"");
        for (const AudioDeviceInfo& d : microphones_) {
            ::AppendMenuW(menu.get(), MF_STRING | (d.id == options_.micDeviceId ? MF_CHECKED : 0u),
                          kBase + static_cast<UINT>(micIds.size()), d.name.c_str());
            micIds.push_back(d.id);
        }
        // The sensitivity submenu belongs to `menu`, which destroys it; it must not be wrapped in its own handle.
        ::AppendMenuW(menu.get(), MF_SEPARATOR, 0, nullptr);
        HMENU gainMenu = ::CreatePopupMenu();
        for (int percent = kMicGainMin; percent <= kMicGainMax; percent += kMicGainStep) {
            ::AppendMenuW(gainMenu, MF_STRING | (percent == options_.micGainPercent ? MF_CHECKED : 0u),
                          kMicGainMenuBase + static_cast<UINT>(percent / kMicGainStep),
                          (std::to_wstring(percent) + L"%").c_str());
        }
        ::AppendMenuW(menu.get(), MF_POPUP, reinterpret_cast<UINT_PTR>(gainMenu), UiText(UiTextId::RecorderMicSensitivity));

        const int cmd = TrackMenu(menu.get(), anchor);
        if (cmd >= static_cast<int>(kBase) && cmd < static_cast<int>(kBase + micIds.size())) {
            options_.micDeviceId = micIds[static_cast<size_t>(cmd) - kBase];
            options_.microphone = true;
        } else if (cmd >= static_cast<int>(kMicGainMenuBase) &&
                   cmd <= static_cast<int>(kMicGainMenuBase) + kMicGainMax / kMicGainStep) {
            options_.micGainPercent = (cmd - static_cast<int>(kMicGainMenuBase)) * kMicGainStep;
            meter_.SetGainPercent(options_.micGainPercent);
        }
        break;
    }
    default:
        return;
    }

    options_.fps = NormalizeRecordFps(options_.fps);
    SaveOptions();
    PositionAll();  // the encoder chip appears or disappears with the format
    SyncMeter();    // a device choice can switch the microphone on; GIF switches the gauge off
}

void Session::ActivateBar(Hit hit) {
    switch (hit) {
    case Hit::Record:
        if (phase_ == Phase::Ready) {
            BeginRecording();
        } else if (phase_ == Phase::Recording) {
            BeginStop();
        }
        break;
    case Hit::Close:
        if (phase_ == Phase::Ready) {
            Finish(kRecordExitCancelled);
        } else if (phase_ == Phase::Recording) {
            BeginStop();
        }
        break;
    case Hit::SystemAudio:
        if (phase_ == Phase::Ready && options_.format != RecordFormat::Gif) {
            options_.systemAudio = !options_.systemAudio;
            SaveOptions();
            InvalidateBar();
        }
        break;
    case Hit::Microphone:
        if (phase_ == Phase::Ready && options_.format != RecordFormat::Gif) {
            options_.microphone = !options_.microphone;
            SaveOptions();
            SyncMeter();
            InvalidateBar();
        }
        break;
    case Hit::Resolution:
    case Hit::Fps:
    case Hit::Format:
        if (phase_ == Phase::Ready) {
            ShowChoiceMenu(hit);
        }
        break;
    case Hit::Encoder:
    case Hit::MicMenu:
        if (phase_ == Phase::Ready && options_.format != RecordFormat::Gif) {
            ShowChoiceMenu(hit);
        }
        break;
    default:
        break;
    }
}

LRESULT CALLBACK Session::BarProc(HWND hwnd, UINT msg, WPARAM wParam, LPARAM lParam) {
    if (msg == WM_NCCREATE) {
        const auto* cs = reinterpret_cast<const CREATESTRUCTW*>(lParam);
        ::SetWindowLongPtrW(hwnd, GWLP_USERDATA, reinterpret_cast<LONG_PTR>(cs->lpCreateParams));
    }
    auto* self = reinterpret_cast<Session*>(::GetWindowLongPtrW(hwnd, GWLP_USERDATA));
    if (self) {
        return self->HandleBar(hwnd, msg, wParam, lParam);
    }
    return ::DefWindowProcW(hwnd, msg, wParam, lParam);
}

LRESULT Session::HandleBar(HWND hwnd, UINT msg, WPARAM wParam, LPARAM lParam) {
    if (toggleMsg_ != 0 && msg == toggleMsg_) {
        // The record shortcut was pressed again: stop a running recording, or bring the bar forward.
        if (phase_ == Phase::Recording) {
            BeginStop();
        } else if (phase_ == Phase::Ready) {
            ::SetWindowPos(bar_, HWND_TOPMOST, 0, 0, 0, 0, SWP_NOMOVE | SWP_NOSIZE | SWP_NOACTIVATE);
            ::SetWindowPos(frame_, HWND_TOPMOST, 0, 0, 0, 0, SWP_NOMOVE | SWP_NOSIZE | SWP_NOACTIVATE);
        }
        return 0;
    }

    switch (msg) {
    case WM_ERASEBKGND:
        return 1;
    case WM_PAINT: {
        PAINTSTRUCT ps{};
        HDC hdc = ::BeginPaint(hwnd, &ps);
        PaintBar(hdc);
        ::EndPaint(hwnd, &ps);
        return 0;
    }
    case WM_MOUSEACTIVATE:
        return MA_NOACTIVATE;
    case WM_DPICHANGED:
        RecomputeDpi();
        PositionBar();
        return 0;
    case WM_SETCURSOR:
        if (LOWORD(lParam) == HTCLIENT) {
            ::SetCursor(::LoadCursorW(nullptr, hover_ != Hit::None ? IDC_HAND : IDC_ARROW));
            return TRUE;
        }
        break;
    case WM_MOUSEMOVE: {
        if (!trackingLeave_) {
            TRACKMOUSEEVENT tme{sizeof(tme), TME_LEAVE, hwnd, 0};
            if (::TrackMouseEvent(&tme)) {
                trackingLeave_ = true;
            }
        }
        const Hit hit = HitBar(GET_X_LPARAM(lParam), GET_Y_LPARAM(lParam));
        if (hit != hover_) {
            hover_ = hit;
            InvalidateBar();
        }
        return 0;
    }
    case WM_MOUSELEAVE:
        trackingLeave_ = false;
        if (hover_ != Hit::None) {
            hover_ = Hit::None;
            InvalidateBar();
        }
        return 0;
    case WM_LBUTTONDOWN:
        pressed_ = HitBar(GET_X_LPARAM(lParam), GET_Y_LPARAM(lParam));
        ::SetCapture(hwnd);
        return 0;
    case WM_LBUTTONUP: {
        const Hit released = pressed_;
        pressed_ = Hit::None;
        if (::GetCapture() == hwnd) {
            ::ReleaseCapture();
        }
        if (released != Hit::None && released == HitBar(GET_X_LPARAM(lParam), GET_Y_LPARAM(lParam))) {
            ActivateBar(released);
        }
        return 0;
    }
    case WM_TIMER:
        if (wParam == kTimerClock) {
            if (phase_ == Phase::Recording && !engine_.IsRecording()) BeginStop();
            else InvalidateBar();
        } else if (wParam == kTimerAutoStop) {
            ::KillTimer(hwnd, kTimerAutoStop);
            if (phase_ == Phase::Recording) {
                BeginStop();
            }
        } else if (wParam == kTimerMeter) {
            TickMeter();
        } else if (wParam == kTimerTopmost) {
            ::SetWindowPos(bar_, HWND_TOPMOST, 0, 0, 0, 0, SWP_NOMOVE | SWP_NOSIZE | SWP_NOACTIVATE);
            ::SetWindowPos(frame_, HWND_TOPMOST, 0, 0, 0, 0, SWP_NOMOVE | SWP_NOSIZE | SWP_NOACTIVATE);
        }
        return 0;
    case kMsgBegin:
        BeginRecording();
        return 0;
    case kMsgStarted:
        OnStarted(wParam != 0);
        return 0;
    case kMsgStopped:
        OnStopped(wParam != 0);
        return 0;
    case kMsgEncoders:
        if (!encodersReady_.load()) {
            return 0;
        }
        // A stored HEVC choice only stays when an HEVC encoder exists on this machine.
        if (options_.format == RecordFormat::Mp4Hevc && EncodersForCodec(encoders_, RecordFormat::Mp4Hevc).empty()) {
            options_.format = RecordFormat::Mp4H264;
        }
        InvalidateBar();
        return 0;
    case kMsgCancel:
        if (phase_ == Phase::Ready) {
            Finish(kRecordExitCancelled);
        }
        return 0;
    case WM_CLOSE:
        if (phase_ == Phase::Ready) {
            Finish(kRecordExitCancelled);
        }
        return 0;
    default:
        break;
    }
    return ::DefWindowProcW(hwnd, msg, wParam, lParam);
}

LRESULT CALLBACK Session::EscHookProc(int code, WPARAM wParam, LPARAM lParam) {
    Session* self = s_active_;
    if (code == HC_ACTION && self != nullptr && lParam != 0 && self->phase_ == Phase::Ready) {
        const auto* kbd = reinterpret_cast<const KBDLLHOOKSTRUCT*>(lParam);
        if (kbd->vkCode == VK_ESCAPE) {
            if (wParam == WM_KEYDOWN || wParam == WM_SYSKEYDOWN) {
                ::PostMessageW(self->bar_, kMsgCancel, 0, 0);
            }
            return 1;  // Esc belongs to the session while it is being set up
        }
    }
    return ::CallNextHookEx(nullptr, code, wParam, lParam);
}

// ------------------------------------------------------------------------------------------
// recording lifecycle

void Session::BeginRecording() {
    if (done_ || phase_ != Phase::Ready) {
        return;
    }
    if (!watchdog_.Start()) return;
    if (encoderThread_.joinable()) {
        encoderThread_.join();  // normally long finished
    }

    RecorderConfig cfg;
    cfg.region = region_;
    cfg.options = options_;
    cfg.options.fps = NormalizeRecordFps(options_.fps);
    if (options_.format != RecordFormat::Gif) {
        if (!ResolveSelectedEncoder(cfg.encoder)) {
            watchdog_.Complete();
            ReportError(UiText(UiTextId::RecorderNoEncoder));
            if (args_.autoStart) {
                Finish(kRecordExitFailed);
            }
            return;
        }
    }
    cfg.outputPath = GenerateNewVideoPath(RecordFormatExtension(options_.format));
    cfg.watchdog = &watchdog_;
    cfg.micMeter = &meter_;
    SaveOptions();

    // The preview capture gives the microphone back before the recording opens it.
    StopPreview();
    phase_ = Phase::Starting;
    // From here the region is fixed: the frame stays visible but lets every click through.
    ::SetWindowLongPtrW(frame_, GWL_EXSTYLE, ::GetWindowLongPtrW(frame_, GWL_EXSTYLE) | WS_EX_TRANSPARENT);
    ::InvalidateRect(frame_, nullptr, FALSE);
    InvalidateBar();

    startThread_ = std::thread([this, cfg]() mutable {
        std::wstring error;
        const bool ok = engine_.Start(cfg, &error);
        {
            std::lock_guard<std::mutex> lock(resultMutex_);
            workerError_ = error;
        }
        if (!done_) {
            ::PostMessageW(bar_, kMsgStarted, ok ? 1 : 0, 0);
        }
    });
}

void Session::OnStarted(bool ok) {
    if (startThread_.joinable()) {
        startThread_.join();
    }
    if (ok) {
        phase_ = Phase::Recording;
        ::SetTimer(bar_, kTimerClock, 250, nullptr);
        if (args_.autoStopMs != 0) {
            ::SetTimer(bar_, kTimerAutoStop, args_.autoStopMs, nullptr);
        }
        ::InvalidateRect(frame_, nullptr, FALSE);
        InvalidateBar();
        return;
    }

    std::wstring error;
    {
        std::lock_guard<std::mutex> lock(resultMutex_);
        error = workerError_;
    }
    LogError(L"record", L"recording could not start: " + (error.empty() ? std::wstring(L"no details") : error));
    if (args_.autoStart) {
        Finish(kRecordExitFailed);
        return;
    }
    phase_ = Phase::Ready;
    SyncMeter();  // the bar is back to choosing, so the gauge previews the microphone again
    ::SetWindowLongPtrW(frame_, GWL_EXSTYLE, ::GetWindowLongPtrW(frame_, GWL_EXSTYLE) & ~static_cast<LONG_PTR>(WS_EX_TRANSPARENT));
    ::InvalidateRect(frame_, nullptr, FALSE);
    ReportError(UiText(UiTextId::RecorderCannotStart));
    ShowRecordingError(std::move(error));
}

void Session::ShowRecordingError(std::wstring error) const {
    // Add the local path only to the dialog, after logging the diagnostic.
    if (const auto pending = engine_.PendingPath(); !pending.empty()) {
        error += L"\n\n";
        error += UiText(UiTextId::RecorderUnfinishedFile);
        error += L"\n" + pending;
        if (::MessageBoxW(bar_, error.c_str(), L"Pellic", MB_YESNO | MB_ICONERROR | MB_TOPMOST) == IDYES) {
            OpenFolderInExplorer({}, pending);
        }
        return;
    }
    if (!error.empty()) {
        ::MessageBoxW(bar_, error.c_str(), L"Pellic", MB_OK | MB_ICONERROR | MB_TOPMOST);
    }
}

void Session::BeginStop() {
    if (phase_ != Phase::Recording) {
        return;
    }
    watchdog_.Stop();
    phase_ = Phase::Stopping;
    ::KillTimer(bar_, kTimerClock);
    InvalidateBar();
    stopThread_ = std::thread([this] {
        std::wstring error;
        const bool ok = engine_.Stop(&error);
        {
            std::lock_guard<std::mutex> lock(resultMutex_);
            workerError_ = error;
        }
        if (!done_) {
            ::PostMessageW(bar_, kMsgStopped, ok ? 1 : 0, 0);
        }
    });
}

void Session::OnStopped(bool ok) {
    if (stopThread_.joinable()) {
        stopThread_.join();
    }
    if (ok) {
        savedPath_ = engine_.OutputPath();
        Finish(kRecordExitSaved);
        return;
    }
    std::wstring error;
    {
        std::lock_guard<std::mutex> lock(resultMutex_);
        error = workerError_;
    }
    LogError(L"record", L"recording could not be finished: " + (error.empty() ? std::wstring(L"no details") : error));
    if (!args_.autoStart) ShowRecordingError(std::move(error));
    Finish(kRecordExitFailed);
}

// The gauge runs while the microphone option is on and the format is not GIF. The preview capture
// runs only on the choosing bar; once recording starts, the engine's capture feeds the gauge.
void Session::SyncMeter() {
    if (!bar_) {
        return;
    }
    if (!options_.microphone || options_.format == RecordFormat::Gif) {
        StopPreview();  // also clears the gauge
        ::KillTimer(bar_, kTimerMeter);
        return;
    }
    ::SetTimer(bar_, kTimerMeter, kMeterIntervalMs, nullptr);
    if (phase_ == Phase::Ready) {
        StartPreview();
    } else {
        StopPreview();
    }
}

void Session::StartPreview() {
    // A capture already open on another device must be released first, or the gauge keeps reading it.
    if (previewRunning_ && previewDeviceId_ == options_.micDeviceId) {
        return;
    }
    StopPreview();
    previewRunning_ = true;
    previewDeviceId_ = options_.micDeviceId;
    AudioCaptureConfig config;
    config.microphone = true;
    config.microphoneId = options_.micDeviceId;
    config.micMeter = &meter_;
    LARGE_INTEGER now{};
    ::QueryPerformanceCounter(&now);
    const LONGLONG qpcStart = now.QuadPart;
    // Opening a device can take a moment (Bluetooth headsets), so it starts beside the bar's thread.
    previewThread_ = std::thread([this, config, qpcStart] {
        micPreview_.Start(config, qpcStart, [](const int16_t*, uint32_t, LONGLONG) {});
    });
}

void Session::StopPreview() {
    if (previewRunning_) {
        if (previewThread_.joinable()) {
            previewThread_.join();  // Start must return before Stop may run on the same capture object
        }
        micPreview_.Stop();
        previewRunning_ = false;
    }
    ResetMeter();
}

// A stopped or switched capture leaves its last peak and clip hold behind; drop them so the gauge starts from silence.
void Session::ResetMeter() {
    meter_.TakePeak();
    meterClipUntil_ = 0;
    if (meterLit_ != 0 || meterClip_) {
        meterLit_ = 0;
        meterClip_ = false;
        InvalidateBar();
    }
}

void Session::TickMeter() {
    const uint32_t peak = meter_.TakePeak();
    const ULONGLONG now = ::GetTickCount64();
    if (MicMeterClipped(peak)) {
        meterClipUntil_ = now + kClipHoldMs;
    }
    const bool clip = now < meterClipUntil_;
    const int target = MicMeterSegments(peak);
    // Segments rise at once and fall one per tick, so a short peak still reads on screen.
    const int lit = target >= meterLit_ ? target : (std::max)(target, meterLit_ - 1);
    if (lit != meterLit_ || clip != meterClip_) {
        meterLit_ = lit;
        meterClip_ = clip;
        InvalidateBar();
    }
}

void Session::Finish(int exitCode) {
    if (done_) {
        return;
    }
    exitCode_ = exitCode;
    if (exitCode == kRecordExitSaved) {
        LogInfo(L"record", L"saved " + LogFileNameOf(savedPath_));
    }
    if (exitCode == kRecordExitSaved && !savedPath_.empty() && args_.ownerHwnd != 0) {
        HWND owner = reinterpret_cast<HWND>(static_cast<uintptr_t>(args_.ownerHwnd));
        if (::IsWindow(owner)) {
            COPYDATASTRUCT cds{};
            cds.dwData = 0x50454C31;  // 'PEL1'
            cds.cbData = static_cast<DWORD>((savedPath_.size() + 1) * sizeof(wchar_t));
            cds.lpData = const_cast<wchar_t*>(savedPath_.c_str());
            DWORD_PTR result = 0;
            ::SendMessageTimeoutW(owner, WM_COPYDATA, reinterpret_cast<WPARAM>(bar_), reinterpret_cast<LPARAM>(&cds),
                                  SMTO_ABORTIFHUNG, 2000, &result);
        }
    }
    done_ = true;
    ::PostQuitMessage(exitCode);
}

}  // namespace

int RunRecordSession(HINSTANCE hInst, const RecordSessionArgs& args) {
    Session session(hInst, args);
    return session.Run();
}

int RunVideoThumbHelper(std::wstring_view token) {
    std::vector<VideoThumbJob> jobs;
    int maxW = 0;
    int maxH = 0;
    if (!ParseVideoThumbBatch(token, jobs, maxW, maxH)) {
        return 1;
    }
    const HRESULT hr = ::CoInitializeEx(nullptr, COINIT_MULTITHREADED);
    int failures = 0;
    for (const auto& job : jobs) {
        if (!ExtractVideoPoster(job.videoPath, job.outPath, maxW, maxH)) {
            ::DeleteFileW(job.outPath.c_str());  // never leave a partial JPEG behind
            ++failures;
        }
    }
    if (SUCCEEDED(hr)) {
        ::CoUninitialize();
    }
    return failures == 0 ? 0 : 1;
}

}  // namespace pellic
