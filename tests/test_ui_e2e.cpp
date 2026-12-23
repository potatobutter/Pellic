#include <windows.h>
#include <commctrl.h>
#include <objidl.h>
#include <gdiplus.h>
#include <ole2.h>
#include <shellapi.h>

#include <algorithm>
#include <array>
#include <atomic>
#include <cmath>
#include <cstdint>
#include <cstdio>
#include <cstring>
#include <filesystem>
#include <fstream>
#include <functional>
#include <string>
#include <thread>
#include <utility>
#include <vector>

#include "ci_env.h"
#include "core/element_probe.h"
#include "core/gdiplus_scope.h"
#include "core/image_buffer.h"
#include "core/log.h"
#include "core/package_identity.h"
#include "core/settings.h"
#include "core/storage.h"
#include "core/thumbnail_cache.h"
#include "core/ui_text.h"
#include "core/window_snap.h"
#include "ui/capture_overlay.h"
#include "ui/editor_window.h"
#include "ui/gallery_window.h"
#include "ui/settings_layout.h"
#include "ui/settings_window.h"
#include "ui/theme.h"
#include "util/win_utils.h"

#ifndef PW_RENDERFULLCONTENT
#define PW_RENDERFULLCONTENT 0x00000002
#endif

namespace {

int g_totalChecks = 0;
int g_failedChecks = 0;

void ReportFailure(const char* expr, const char* file, int line) {
    ++g_failedChecks;
    std::fprintf(stderr, "  [FAIL] %s:%d: %s\n", file, line, expr);
}

#define ASSERT_TRUE(expr)                                      \
    do {                                                       \
        ++g_totalChecks;                                       \
        if (!(expr)) {                                         \
            ReportFailure(#expr, __FILE__, __LINE__);          \
        }                                                      \
    } while (false)

#define ASSERT_EQ(a, b)                                        \
    do {                                                       \
        ++g_totalChecks;                                       \
        if (!((a) == (b))) {                                   \
            ReportFailure(#a " == " #b, __FILE__, __LINE__);   \
        }                                                      \
    } while (false)

#define ASSERT_NE(a, b)                                        \
    do {                                                       \
        ++g_totalChecks;                                       \
        if (!((a) != (b))) {                                   \
            ReportFailure(#a " != " #b, __FILE__, __LINE__);   \
        }                                                      \
    } while (false)

std::filesystem::path GetExeDir() {
    wchar_t exePath[MAX_PATH * 4]{};
    const DWORD len = ::GetModuleFileNameW(nullptr, exePath, static_cast<DWORD>(std::size(exePath)));
    if (len > 0 && len < std::size(exePath)) {
        return std::filesystem::path(exePath).parent_path();
    }
    return std::filesystem::current_path();
}

// Screenshot name for `base` ("gallery", "settings", ...): English renders get an "_en"
// suffix so both languages sit side by side in build/e2e_screenshots.
std::wstring ScreenshotName(const wchar_t* base, pellic::UiLanguage language) {
    return std::wstring(base) +
           (language == pellic::UiLanguage::English ? L"_en" : L"") + L".png";
}

std::filesystem::path ParseScreenshotsDir() {
    int argc = 0;
    LPWSTR* argv = ::CommandLineToArgvW(::GetCommandLineW(), &argc);
    std::filesystem::path result = GetExeDir() / L"e2e_screenshots";
    if (argv) {
        const std::wstring prefix = L"--screenshots-dir=";
        for (int i = 1; i < argc; ++i) {
            std::wstring arg(argv[i]);
            if (arg.rfind(prefix, 0) == 0 && arg.size() > prefix.size()) {
                result = std::filesystem::path(arg.substr(prefix.size()));
            }
        }
        ::LocalFree(argv);
    }
    std::filesystem::create_directories(result);
    return result;
}

void PumpMessages(DWORD durationMs = 0) {
    const ULONGLONG deadline = ::GetTickCount64() + durationMs;
    MSG msg{};
    for (;;) {
        while (::PeekMessageW(&msg, nullptr, 0, 0, PM_REMOVE)) {
            ::TranslateMessage(&msg);
            ::DispatchMessageW(&msg);
        }
        if (durationMs == 0 || ::GetTickCount64() >= deadline) {
            break;
        }
        ::Sleep(10);
    }
}

bool GetEncoderClsid(const wchar_t* mimeType, CLSID& outClsid) {
    UINT numEncoders = 0;
    UINT size = 0;
    if (Gdiplus::GetImageEncodersSize(&numEncoders, &size) != Gdiplus::Ok || size == 0) {
        return false;
    }

    std::vector<uint8_t> buffer(size);
    auto* encoders = reinterpret_cast<Gdiplus::ImageCodecInfo*>(buffer.data());
    if (Gdiplus::GetImageEncoders(numEncoders, size, encoders) != Gdiplus::Ok) {
        return false;
    }

    for (UINT i = 0; i < numEncoders; ++i) {
        if (encoders[i].MimeType && ::wcscmp(encoders[i].MimeType, mimeType) == 0) {
            outClsid = encoders[i].Clsid;
            return true;
        }
    }
    return false;
}

bool HasNonBlankVariedRgb(const pellic::ImageBuffer& buf) {
    if (buf.Empty()) {
        return false;
    }
    bool hasNonZero = false;
    bool hasVariation = false;
    uint32_t firstRgb = 0;
    bool firstSet = false;

    const int w = buf.Width();
    const int h = buf.Height();
    for (int y = 0; y < h; ++y) {
        const uint8_t* row = buf.Pixels() + static_cast<size_t>(y) * static_cast<size_t>(buf.Stride());
        for (int x = 0; x < w; ++x) {
            const uint8_t b = row[static_cast<size_t>(x) * 4 + 0];
            const uint8_t g = row[static_cast<size_t>(x) * 4 + 1];
            const uint8_t r = row[static_cast<size_t>(x) * 4 + 2];
            const uint32_t rgb = static_cast<uint32_t>(r) |
                                 (static_cast<uint32_t>(g) << 8) |
                                 (static_cast<uint32_t>(b) << 16);
            if (rgb != 0) {
                hasNonZero = true;
            }
            if (!firstSet) {
                firstRgb = rgb;
                firstSet = true;
            } else if (rgb != firstRgb) {
                hasVariation = true;
            }
            if (hasNonZero && hasVariation) {
                return true;
            }
        }
    }
    return false;
}

void ForceOpaqueAlpha(pellic::ImageBuffer& buf) {
    if (buf.Empty()) {
        return;
    }
    const int w = buf.Width();
    const int h = buf.Height();
    for (int y = 0; y < h; ++y) {
        uint8_t* row = buf.Pixels() + static_cast<size_t>(y) * static_cast<size_t>(buf.Stride());
        for (int x = 0; x < w; ++x) {
            row[static_cast<size_t>(x) * 4 + 3] = 0xFF;
        }
    }
}

bool SaveWindowSnapshotPng(HWND hwnd, const std::wstring& pngPath) {
    if (!hwnd || !::IsWindow(hwnd)) {
        return false;
    }

    ::UpdateWindow(hwnd);

    RECT rc{};
    if (!::GetWindowRect(hwnd, &rc)) {
        return false;
    }
    const int w = static_cast<int>(rc.right - rc.left);
    const int h = static_cast<int>(rc.bottom - rc.top);
    if (w <= 0 || h <= 0) {
        return false;
    }

    pellic::ImageBuffer buf = pellic::ImageBuffer::Create(w, h);
    if (buf.Empty()) {
        return false;
    }

    HDC screenDC = ::GetDC(nullptr);
    pellic::UniqueHDC memDC(::CreateCompatibleDC(screenDC ? screenDC : nullptr));
    if (screenDC) {
        ::ReleaseDC(nullptr, screenDC);
    }
    if (!memDC) {
        return false;
    }

    HGDIOBJ oldBmp = ::SelectObject(memDC.get(), buf.Bitmap());
    const size_t totalBytes = static_cast<size_t>(buf.Stride()) * static_cast<size_t>(h);

    auto tryCapture = [&](int mode) -> bool {
        std::memset(buf.Pixels(), 0, totalBytes);
        BOOL ok = FALSE;
        if (mode == 0) {
            ok = ::PrintWindow(hwnd, memDC.get(), PW_RENDERFULLCONTENT);
        } else if (mode == 1) {
            ok = ::PrintWindow(hwnd, memDC.get(), 0);
        } else {
            ::SendMessageW(
                hwnd,
                WM_PRINT,
                reinterpret_cast<WPARAM>(memDC.get()),
                PRF_CLIENT | PRF_NONCLIENT | PRF_CHILDREN | PRF_ERASEBKGND);
            ok = TRUE;
        }
        ::GdiFlush();
        return ok != FALSE && HasNonBlankVariedRgb(buf);
    };

    bool captured = tryCapture(0);
    if (!captured) {
        captured = tryCapture(1);
    }
    if (!captured) {
        captured = tryCapture(2);
    }

    ::SelectObject(memDC.get(), oldBmp);

    if (!captured) {
        return false;
    }

    ForceOpaqueAlpha(buf);

    std::error_code ec;
    std::filesystem::create_directories(std::filesystem::path(pngPath).parent_path(), ec);

    pellic::GdiplusScope gdip;
    if (!gdip.IsActive()) {
        return false;
    }

    CLSID pngClsid{};
    if (!GetEncoderClsid(L"image/png", pngClsid)) {
        return false;
    }

    Gdiplus::Bitmap bmp(w, h, buf.Stride(), PixelFormat32bppARGB, buf.Pixels());
    if (bmp.GetLastStatus() != Gdiplus::Ok) {
        return false;
    }

    return bmp.Save(pngPath.c_str(), &pngClsid, nullptr) == Gdiplus::Ok;
}

void DrawMockAppWindow(
    Gdiplus::Graphics& g,
    const RECT& rc,
    const wchar_t* title,
    Gdiplus::Color accent,
    bool codeStyle) {
    const float x = static_cast<float>(rc.left);
    const float y = static_cast<float>(rc.top);
    const float w = static_cast<float>(rc.right - rc.left);
    const float h = static_cast<float>(rc.bottom - rc.top);

    // Subtle drop shadow
    Gdiplus::SolidBrush shadowBrush(Gdiplus::Color(110, 0, 0, 0));
    Gdiplus::GraphicsPath shadowPath;
    pellic::theme::AddRoundedRect(shadowPath, x + 6.0f, y + 8.0f, w, h, 10.0f);
    g.FillPath(&shadowBrush, &shadowPath);

    // Window body
    Gdiplus::GraphicsPath bodyPath;
    pellic::theme::AddRoundedRect(bodyPath, x, y, w, h, 10.0f);
    Gdiplus::SolidBrush bodyBrush(Gdiplus::Color(255, 22, 26, 34));
    g.FillPath(&bodyBrush, &bodyPath);

    // Titlebar
    Gdiplus::GraphicsState saved = g.Save();
    g.SetClip(&bodyPath);

    const float titleH = 34.0f;
    Gdiplus::SolidBrush titleBrush(Gdiplus::Color(255, 30, 35, 45));
    g.FillRectangle(&titleBrush, x, y, w, titleH);

    // Windows 11 caption buttons (minimize, maximize, close) at the top right.
    {
        constexpr float kButtonW = 40.0f;
        constexpr float kGlyph = 10.0f;
        Gdiplus::Pen glyphPen(Gdiplus::Color(255, 203, 213, 225), 1.0f);
        const float top = std::floor(y + (titleH - kGlyph) * 0.5f) + 0.5f;
        auto glyphLeft = [&](int fromRight) {
            return std::floor(x + w - kButtonW * static_cast<float>(fromRight) +
                              (kButtonW - kGlyph) * 0.5f) + 0.5f;
        };
        const float minX = glyphLeft(3);
        g.DrawLine(&glyphPen, minX, top + kGlyph * 0.5f, minX + kGlyph, top + kGlyph * 0.5f);
        Gdiplus::GraphicsPath maxPath;
        pellic::theme::AddRoundedRect(maxPath, glyphLeft(2), top, kGlyph, kGlyph, 2.0f);
        g.DrawPath(&glyphPen, &maxPath);
        const float closeX = glyphLeft(1);
        g.DrawLine(&glyphPen, closeX, top, closeX + kGlyph, top + kGlyph);
        g.DrawLine(&glyphPen, closeX + kGlyph, top, closeX, top + kGlyph);
    }

    Gdiplus::FontFamily ff(L"Segoe UI");
    Gdiplus::Font titleFont(&ff, 12.0f, Gdiplus::FontStyleBold, Gdiplus::UnitPixel);
    Gdiplus::SolidBrush titleTxt(Gdiplus::Color(255, 226, 232, 240));
    g.DrawString(title, -1, &titleFont, Gdiplus::PointF(x + 12.0f, y + 9.0f), &titleTxt);

    // Sidebar
    const float sideW = 136.0f;
    Gdiplus::SolidBrush sideBrush(Gdiplus::Color(255, 18, 21, 28));
    g.FillRectangle(&sideBrush, x, y + titleH, sideW, h - titleH);

    for (int i = 0; i < 6; ++i) {
        const float itemY = y + titleH + 16.0f + static_cast<float>(i) * 32.0f;
        Gdiplus::SolidBrush itemBrush(
            i == 1 ? Gdiplus::Color(55, accent.GetR(), accent.GetG(), accent.GetB())
                   : Gdiplus::Color(255, 38, 44, 58));
        Gdiplus::GraphicsPath itemPath;
        pellic::theme::AddRoundedRect(itemPath, x + 12.0f, itemY, sideW - 24.0f, 20.0f, 5.0f);
        g.FillPath(&itemBrush, &itemPath);
    }

    const float contentX = x + sideW + 18.0f;
    const float contentY = y + titleH + 18.0f;
    const float contentW = w - sideW - 36.0f;

    if (codeStyle) {
        const std::array<Gdiplus::Color, 5> syntaxColors = {
            accent,
            Gdiplus::Color(255, 56, 189, 248),
            Gdiplus::Color(255, 168, 85, 247),
            Gdiplus::Color(255, 34, 197, 94),
            Gdiplus::Color(255, 245, 158, 11),
        };
        for (int row = 0; row < 12; ++row) {
            const float ly = contentY + static_cast<float>(row) * 24.0f;
            const float indent = static_cast<float>((row % 3) * 22);
            const float seg1W = 48.0f + static_cast<float>((row * 17) % 45);
            const float seg2W = 70.0f + static_cast<float>((row * 29) % 90);
            Gdiplus::SolidBrush b1(syntaxColors[static_cast<size_t>(row % 5)]);
            Gdiplus::SolidBrush b2(Gdiplus::Color(255, 100, 116, 139));
            g.FillRectangle(&b1, contentX + indent, ly, (std::min)(seg1W, contentW - indent), 10.0f);
            if (contentX + indent + seg1W + 10.0f + seg2W < x + w - 18.0f) {
                g.FillRectangle(&b2, contentX + indent + seg1W + 10.0f, ly, seg2W, 10.0f);
            }
        }
    } else {
        // Colorful metric cards + bar chart
        const float cardGap = 12.0f;
        const float cardW = (contentW - cardGap * 2.0f) / 3.0f;
        const std::array<Gdiplus::Color, 3> cardColors = {
            Gdiplus::Color(255, 59, 130, 246),
            Gdiplus::Color(255, 16, 185, 129),
            Gdiplus::Color(255, 245, 158, 11),
        };
        for (int c = 0; c < 3; ++c) {
            const float cx = contentX + static_cast<float>(c) * (cardW + cardGap);
            Gdiplus::GraphicsPath cp;
            pellic::theme::AddRoundedRect(cp, cx, contentY, cardW, 74.0f, 8.0f);
            Gdiplus::SolidBrush cb(Gdiplus::Color(255, 31, 37, 48));
            g.FillPath(&cb, &cp);

            Gdiplus::SolidBrush bar(cardColors[static_cast<size_t>(c)]);
            g.FillRectangle(&bar, cx + 12.0f, contentY + 14.0f, cardW * 0.45f, 8.0f);
            Gdiplus::SolidBrush val(Gdiplus::Color(255, 226, 232, 240));
            g.FillRectangle(&val, cx + 12.0f, contentY + 36.0f, cardW * 0.65f, 16.0f);
        }

        const float chartY = contentY + 94.0f;
        const float chartH = h - titleH - 130.0f;
        if (chartH > 40.0f) {
            Gdiplus::GraphicsPath chartPath;
            pellic::theme::AddRoundedRect(chartPath, contentX, chartY, contentW, chartH, 8.0f);
            Gdiplus::SolidBrush chartBg(Gdiplus::Color(255, 28, 33, 44));
            g.FillPath(&chartBg, &chartPath);

            const int bars = 10;
            const float bw = (contentW - 40.0f) / static_cast<float>(bars);
            for (int b = 0; b < bars; ++b) {
                const float bh = (chartH - 36.0f) * (0.28f + 0.65f * static_cast<float>((b * 37 + 19) % 10) / 10.0f);
                Gdiplus::SolidBrush bb(Gdiplus::Color(220, accent.GetR(), accent.GetG(), accent.GetB()));
                g.FillRectangle(
                    &bb,
                    contentX + 20.0f + static_cast<float>(b) * bw + 3.0f,
                    chartY + chartH - 18.0f - bh,
                    (std::max)(4.0f, bw - 8.0f),
                    bh);
            }
        }
    }

    g.Restore(saved);

    Gdiplus::Pen borderPen(Gdiplus::Color(255, 64, 74, 94), 1.5f);
    g.DrawPath(&borderPen, &bodyPath);
}

pellic::ImageBuffer BuildMockDesktop(const RECT& win1Rect, const RECT& win2Rect) {
    const int w = 1280;
    const int h = 720;
    pellic::ImageBuffer desktop = pellic::ImageBuffer::Create(w, h);
    if (desktop.Empty()) {
        return {};
    }

    {
        pellic::GdiplusScope gdip;
        Gdiplus::Bitmap bmp(w, h, desktop.Stride(), PixelFormat32bppARGB, desktop.Pixels());
        Gdiplus::Graphics g(&bmp);
        g.SetSmoothingMode(Gdiplus::SmoothingModeHighQuality);
        g.SetTextRenderingHint(Gdiplus::TextRenderingHintClearTypeGridFit);

        // Rich gradient wallpaper
        Gdiplus::LinearGradientBrush bgBrush(
            Gdiplus::Point(0, 0),
            Gdiplus::Point(w, h),
            Gdiplus::Color(255, 16, 24, 42),
            Gdiplus::Color(255, 42, 24, 62));
        g.FillRectangle(&bgBrush, 0, 0, w, h);

        // Decorative glowing accents
        Gdiplus::SolidBrush orb1(Gdiplus::Color(70, 59, 130, 246));
        g.FillEllipse(&orb1, 780, -80, 540, 540);
        Gdiplus::SolidBrush orb2(Gdiplus::Color(60, 16, 185, 129));
        g.FillEllipse(&orb2, -100, 360, 480, 480);

        // Window #2 behind, Window #1 in front
        DrawMockAppWindow(g, win2Rect, L"Analytics Studio", Gdiplus::Color(255, 16, 185, 129), false);
        DrawMockAppWindow(g, win1Rect, L"Pellic Editor.cpp", Gdiplus::Color(255, 59, 130, 246), true);
    }

    ForceOpaqueAlpha(desktop);
    return desktop;
}

std::vector<std::wstring> SeedTestJpegs(const std::filesystem::path& tmpDir) {
    std::filesystem::create_directories(tmpDir);
    for (const auto& entry : std::filesystem::directory_iterator(tmpDir)) {
        if (entry.is_regular_file()) {
            std::error_code ec;
            std::filesystem::remove(entry.path(), ec);
        }
    }

    struct Spec {
        const wchar_t* name;
        int w;
        int h;
        const wchar_t* title;
        Gdiplus::Color c1;
        Gdiplus::Color c2;
        bool codeStyle;
        ULONGLONG ageSeconds;
    };

    const std::vector<Spec> specs = {
        {L"Pellic_20260401_100001.jpg", 640, 400, L"Release Metrics - v2.4",
         Gdiplus::Color(255, 19, 30, 52), Gdiplus::Color(255, 36, 59, 102), false, 300},
        {L"Pellic_20260401_100002.jpg", 520, 340, L"capture_overlay.cpp",
         Gdiplus::Color(255, 18, 36, 40), Gdiplus::Color(255, 22, 78, 72), true, 240},
        {L"Pellic_20260401_100003.jpg", 480, 360, L"Memory Profiler",
         Gdiplus::Color(255, 38, 22, 52), Gdiplus::Color(255, 76, 36, 98), false, 180},
        {L"Pellic_20260401_100004_edit.jpg", 560, 360, L"settings_window.cpp",
         Gdiplus::Color(255, 24, 34, 48), Gdiplus::Color(255, 44, 72, 110), true, 120},
        {L"Pellic_20260401_100005.jpg", 600, 380, L"Multi-Monitor Stitch",
         Gdiplus::Color(255, 28, 36, 26), Gdiplus::Color(255, 42, 86, 54), false, 60},
        {L"Pellic_20260401_100006.jpg", 540, 350, L"gallery_window.cpp",
         Gdiplus::Color(255, 46, 26, 36), Gdiplus::Color(255, 104, 44, 68), true, 0},
    };

    FILETIME ftNow{};
    ::GetSystemTimeAsFileTime(&ftNow);
    ULARGE_INTEGER nowInt{};
    nowInt.LowPart = ftNow.dwLowDateTime;
    nowInt.HighPart = ftNow.dwHighDateTime;

    std::vector<std::wstring> paths;
    for (const auto& sp : specs) {
        pellic::ImageBuffer buf = pellic::ImageBuffer::Create(sp.w, sp.h);
        ASSERT_TRUE(!buf.Empty());

        {
            pellic::GdiplusScope gdip;
            Gdiplus::Bitmap bmp(sp.w, sp.h, buf.Stride(), PixelFormat32bppARGB, buf.Pixels());
            Gdiplus::Graphics g(&bmp);
            g.SetSmoothingMode(Gdiplus::SmoothingModeHighQuality);
            g.SetTextRenderingHint(Gdiplus::TextRenderingHintClearTypeGridFit);

            Gdiplus::LinearGradientBrush bg(
                Gdiplus::Point(0, 0),
                Gdiplus::Point(sp.w, sp.h),
                sp.c1,
                sp.c2);
            g.FillRectangle(&bg, 0, 0, sp.w, sp.h);

            RECT cardRc{24, 24, sp.w - 24, sp.h - 24};
            DrawMockAppWindow(g, cardRc, sp.title, Gdiplus::Color(255, 59, 130, 246), sp.codeStyle);
        }

        ForceOpaqueAlpha(buf);
        const std::wstring fullPath = (tmpDir / sp.name).wstring();
        ASSERT_TRUE(buf.SaveAsJpeg(fullPath, 92));

        ULARGE_INTEGER stamp{};
        stamp.QuadPart = nowInt.QuadPart - sp.ageSeconds * 10000000ULL;
        FILETIME ft{};
        ft.dwLowDateTime = stamp.LowPart;
        ft.dwHighDateTime = stamp.HighPart;
        HANDLE hf = ::CreateFileW(fullPath.c_str(), FILE_WRITE_ATTRIBUTES, 0, nullptr, OPEN_EXISTING, FILE_ATTRIBUTE_NORMAL, nullptr);
        if (hf != INVALID_HANDLE_VALUE) {
            ::SetFileTime(hf, &ft, &ft, &ft);
            ::CloseHandle(hf);
        }

        paths.push_back(fullPath);
    }

    return paths;
}

bool ReadAllFileBytes(const std::wstring& path, std::vector<uint8_t>& outBytes) {
    outBytes.clear();
    std::ifstream ifs(std::filesystem::path(path), std::ios::binary | std::ios::ate);
    if (!ifs) {
        return false;
    }
    const auto sz = ifs.tellg();
    if (sz <= 0) {
        return false;
    }
    outBytes.resize(static_cast<size_t>(sz));
    ifs.seekg(0, std::ios::beg);
    return static_cast<bool>(ifs.read(reinterpret_cast<char*>(outBytes.data()), sz));
}

bool NearRect(const RECT& a, const RECT& b, int tol = 3) {
    return std::abs(a.left - b.left) <= tol && std::abs(a.top - b.top) <= tol &&
           std::abs(a.right - b.right) <= tol && std::abs(a.bottom - b.bottom) <= tol;
}

// Element snapping against a real window with child controls (UI Automation, in-process target).
void TestElementSnapE2E(HINSTANCE hInst) {
    std::printf("Running TestElementSnapE2E...\n");
    // PELLIC_FORCE_ELEMENT_TESTS=1 runs this on a session without an input desktop (not in CI).
    wchar_t force[4]{};
    const bool forced = ::GetEnvironmentVariableW(L"PELLIC_FORCE_ELEMENT_TESTS", force, 4) == 1 &&
                        force[0] == L'1' && !pellic_test::IsCiRun();
    if (!forced && pellic_test::SkipInteractive()) {
        pellic_test::ReportSkip("element snap overlay");
        return;
    }

    WNDCLASSW wc{};
    wc.lpfnWndProc = ::DefWindowProcW;
    wc.hInstance = hInst;
    wc.lpszClassName = L"Pellic_ElementSnapTest";
    wc.hbrBackground = reinterpret_cast<HBRUSH>(COLOR_WINDOW + 1);
    ::RegisterClassW(&wc);
    HWND win = ::CreateWindowExW(0, wc.lpszClassName, L"snap test", WS_POPUP | WS_VISIBLE, 100, 60, 800, 560,
                                 nullptr, nullptr, hInst, nullptr);
    ASSERT_TRUE(win != nullptr);
    // A large pane (600x360 px, above the minimum element size even at 200% DPI) and, beside it, a
    // small button (100x40 px, below it).
    HWND pane = ::CreateWindowExW(0, wc.lpszClassName, L"", WS_CHILD | WS_VISIBLE, 100, 100, 600, 360,
                                  win, reinterpret_cast<HMENU>(2), hInst, nullptr);
    ASSERT_TRUE(pane != nullptr);
    HWND button = ::CreateWindowExW(0, L"BUTTON", L"OK", WS_CHILD | WS_VISIBLE | BS_PUSHBUTTON, 20, 20, 100, 40,
                                    win, reinterpret_cast<HMENU>(1), hInst, nullptr);
    ASSERT_TRUE(button != nullptr);
    // A small button inside the large pane: hovering it must highlight the pane (the innermost
    // kept region containing the cursor), not the whole window.
    HWND paneButton = ::CreateWindowExW(0, L"BUTTON", L"In", WS_CHILD | WS_VISIBLE | BS_PUSHBUTTON, 480, 280, 100, 40,
                                        pane, reinterpret_cast<HMENU>(3), hInst, nullptr);
    ASSERT_TRUE(paneButton != nullptr);
    // A small region pane inside the large pane (same class, so a region kind on both the UI
    // Automation and the Win32 fallback paths): below the minimum element size, kept in the
    // chain below the large pane and reached by wheel-down only.
    HWND smallPane = ::CreateWindowExW(0, wc.lpszClassName, L"", WS_CHILD | WS_VISIBLE, 50, 250, 100, 40,
                                       pane, reinterpret_cast<HMENU>(4), hInst, nullptr);
    ASSERT_TRUE(smallPane != nullptr);
    PumpMessages(50);

    RECT winRect{}, paneRect{}, buttonRect{}, paneButtonRect{}, smallPaneRect{};
    ::GetWindowRect(win, &winRect);
    ::GetWindowRect(pane, &paneRect);
    ::GetWindowRect(button, &buttonRect);
    ::GetWindowRect(paneButton, &paneButtonRect);
    ::GetWindowRect(smallPane, &smallPaneRect);

    const RECT virtualRect{
        ::GetSystemMetrics(SM_XVIRTUALSCREEN), ::GetSystemMetrics(SM_YVIRTUALSCREEN),
        ::GetSystemMetrics(SM_XVIRTUALSCREEN) + ::GetSystemMetrics(SM_CXVIRTUALSCREEN),
        ::GetSystemMetrics(SM_YVIRTUALSCREEN) + ::GetSystemMetrics(SM_CYVIRTUALSCREEN)};
    pellic::ImageBuffer desktop = pellic::ImageBuffer::Create(
        virtualRect.right - virtualRect.left, virtualRect.bottom - virtualRect.top);
    ASSERT_TRUE(!desktop.Empty());
    std::vector<pellic::WindowSnapRect> windows = {{win, winRect}};

    // The display the test window sits on (the outermost wheel level), clipped to the
    // virtual screen the same way the overlay clips it.
    RECT monRect{};
    {
        HMONITOR hm = ::MonitorFromRect(&winRect, MONITOR_DEFAULTTONEAREST);
        MONITORINFO mi{};
        mi.cbSize = sizeof(mi);
        ASSERT_TRUE(hm != nullptr && ::GetMonitorInfoW(hm, &mi) != FALSE);
        ASSERT_TRUE(::IntersectRect(&monRect, &mi.rcMonitor, &virtualRect) != FALSE);
    }

    pellic::CaptureOverlay overlay;
    bool finished = false;
    pellic::CaptureResult result{};
    ASSERT_TRUE(overlay.Start(hInst, nullptr, desktop, virtualRect, windows, [&](pellic::CaptureResult r) {
        finished = true;
        result = r;
    }));
    HWND ov = overlay.Handle();
    ASSERT_TRUE(ov != nullptr);

    // A foreign topmost window covering the whole test window sits above the probe point
    // in z-order (on top of the overlay itself): ElementFromPoint hit tests return this
    // cover, never the target, so the probe must find the controls through an anchored
    // hit test inside the target window. All hover/wheel assertions below run under it.
    HWND cover = ::CreateWindowExW(WS_EX_TOPMOST | WS_EX_TOOLWINDOW, wc.lpszClassName, L"cover",
                                   WS_POPUP | WS_VISIBLE, winRect.left, winRect.top,
                                   winRect.right - winRect.left, winRect.bottom - winRect.top,
                                   nullptr, nullptr, hInst, nullptr);
    ASSERT_TRUE(cover != nullptr);
    ::SetWindowPos(cover, HWND_TOPMOST, winRect.left, winRect.top,
                   winRect.right - winRect.left, winRect.bottom - winRect.top, SWP_SHOWWINDOW);
    PumpMessages(50);

    const POINT onButton{(buttonRect.left + buttonRect.right) / 2, (buttonRect.top + buttonRect.bottom) / 2};
    const POINT onPaneButton{(paneButtonRect.left + paneButtonRect.right) / 2, (paneButtonRect.top + paneButtonRect.bottom) / 2};
    const POINT onPane{paneRect.left + 400, paneRect.top + 250};  // empty part of the large pane
    const POINT onSmallPane{(smallPaneRect.left + smallPaneRect.right) / 2, (smallPaneRect.top + smallPaneRect.bottom) / 2};
    auto moveTo = [&](POINT pt) {
        ::SendMessageW(ov, WM_MOUSEMOVE, 0, MAKELPARAM(pt.x - virtualRect.left, pt.y - virtualRect.top));
        PumpMessages(40);
    };
    auto waitHover = [&](POINT pt, const RECT& want, int timeoutMs) {
        const ULONGLONG end = ::GetTickCount64() + timeoutMs;
        while (::GetTickCount64() < end) {
            moveTo(pt);
            if (NearRect(overlay.HoverRect(), want)) {
                return true;
            }
        }
        return false;
    };
    auto wheel = [&](POINT pt, int notches) {
        const short delta = static_cast<short>(notches > 0 ? WHEEL_DELTA : -WHEEL_DELTA);
        for (int i = 0; i < (notches > 0 ? notches : -notches); ++i) {
            ::SendMessageW(ov, WM_MOUSEWHEEL, MAKEWPARAM(0, static_cast<WORD>(delta)), MAKELPARAM(pt.x, pt.y));
        }
    };

    // Over a large, empty part of the pane the innermost large element is the default highlight.
    ASSERT_TRUE(waitHover(onPane, paneRect, 6000));

    // Over the small button inside the pane the innermost kept region (the pane) is highlighted,
    // not the button and not the whole window: controls are wheel-down only, never the default.
    ASSERT_TRUE(waitHover(onPaneButton, paneRect, 6000));
    PumpMessages(300);  // let the probe answer settle; the default must stay the pane
    moveTo(onPaneButton);
    ASSERT_TRUE(NearRect(overlay.HoverRect(), paneRect));
    // Wheel-down reaches the button itself; wheel-up returns to the pane (the default
    // level at this point, which also clears any sticky wheel size).
    bool reachedPaneButton = false;
    for (int i = 0; i < 120 && !reachedPaneButton; ++i) {
        moveTo(onPaneButton);
        wheel(onPaneButton, -1);
        reachedPaneButton = NearRect(overlay.HoverRect(), paneButtonRect);
        if (!reachedPaneButton) {
            PumpMessages(50);
        }
    }
    ASSERT_TRUE(reachedPaneButton);
    wheel(onPaneButton, 1);
    ASSERT_TRUE(NearRect(overlay.HoverRect(), paneRect));

    // Over the small region pane inside the large pane the default stays the large pane (the
    // small pane is below the minimum element size); wheel-down reaches the small pane and
    // wheel-up returns to the large pane (clamped at the small pane).
    ASSERT_TRUE(waitHover(onSmallPane, paneRect, 6000));
    PumpMessages(300);  // let the probe answer settle; the default must stay the large pane
    moveTo(onSmallPane);
    ASSERT_TRUE(NearRect(overlay.HoverRect(), paneRect));
    // The probe answer for this point may land after the old chain already shows the pane:
    // keep wheeling down (clamped at the pane until the answer applies) until the small pane
    // becomes the highlight, then wheel-up returns to the large pane.
    bool reachedSmall = false;
    for (int i = 0; i < 120 && !reachedSmall; ++i) {
        moveTo(onSmallPane);
        wheel(onSmallPane, -1);
        reachedSmall = NearRect(overlay.HoverRect(), smallPaneRect);
        if (!reachedSmall) {
            PumpMessages(50);
        }
    }
    ASSERT_TRUE(reachedSmall);
    wheel(onSmallPane, -3);
    ASSERT_TRUE(NearRect(overlay.HoverRect(), smallPaneRect));
    // The sticky target now holds the wheel-chosen small pane size (physical px).
    ASSERT_TRUE(overlay.StickySnapTarget().active);
    ASSERT_TRUE(overlay.StickySnapTarget().width == static_cast<int>(smallPaneRect.right - smallPaneRect.left));
    ASSERT_TRUE(overlay.StickySnapTarget().height == static_cast<int>(smallPaneRect.bottom - smallPaneRect.top));
    // Sticky wheel size: the wheel chose a 100x40 rect (the small pane), and the button
    // in the pane is the same size. Sliding onto it (no wheel) snaps to the button;
    // crossing the pane shows the pane (the closest available size) on the way.
    ASSERT_TRUE(waitHover(onPaneButton, paneButtonRect, 6000));
    // Snapshot: both controls sit inside the same pane anchor of the settled answer, so
    // sliding between them (sticky still active) highlights the sibling synchronously in
    // the move itself, before any new probe result is pumped. Each direction is checked
    // right after SendMessage with no pumping in between; the probe answer for the new
    // point is still queued unapplied at those moments.
    ::SendMessageW(ov, WM_MOUSEMOVE, 0, MAKELPARAM(onSmallPane.x - virtualRect.left, onSmallPane.y - virtualRect.top));
    if (!NearRect(overlay.HoverRect(), smallPaneRect)) {
        std::fprintf(stderr, "  snap545 diag: hover=%ld,%ld chain=%d snapEntries=%d\n",
                     overlay.HoverRect().left, overlay.HoverRect().top,
                     static_cast<int>(overlay.ChainForTest().size()),
                     static_cast<int>(overlay.SnapshotForTest().entries.size()));
        for (size_t i = 0; i < overlay.ChainForTest().size(); ++i) {
            const RECT& rc = overlay.ChainForTest()[i].rect;
            std::fprintf(stderr, "    chain%zu [%ld,%ld,%ld,%ld] kind=%d\n", i, rc.left, rc.top, rc.right,
                         rc.bottom, static_cast<int>(overlay.ChainForTest()[i].kind));
        }
        for (size_t i = 0; i < overlay.SnapshotForTest().entries.size(); ++i) {
            const auto& e = overlay.SnapshotForTest().entries[i];
            std::fprintf(stderr, "    snap%zu [%ld,%ld,%ld,%ld] kind=%d parent=%d\n", i, e.rect.left,
                         e.rect.top, e.rect.right, e.rect.bottom, static_cast<int>(e.kind), e.parent);
        }
        std::fflush(stderr);
    }
    ASSERT_TRUE(NearRect(overlay.HoverRect(), smallPaneRect));
    PumpMessages(300);  // let the confirming probe answer settle
    moveTo(onSmallPane);
    ASSERT_TRUE(NearRect(overlay.HoverRect(), smallPaneRect));
    ::SendMessageW(ov, WM_MOUSEMOVE, 0, MAKELPARAM(onPaneButton.x - virtualRect.left, onPaneButton.y - virtualRect.top));
    ASSERT_TRUE(NearRect(overlay.HoverRect(), paneButtonRect));
    PumpMessages(300);
    moveTo(onPaneButton);
    ASSERT_TRUE(NearRect(overlay.HoverRect(), paneButtonRect));
    // Wheel-up from the button lands on the pane, the default at this point, which
    // clears the sticky target.
    wheel(onPaneButton, 1);
    ASSERT_TRUE(NearRect(overlay.HoverRect(), paneRect));

    // Over the small button outside any large region the whole window is highlighted,
    // even though the button is a wheel-down level in its chain.
    moveTo(onButton);
    ASSERT_TRUE(waitHover(onButton, winRect, 6000));
    PumpMessages(300);  // let the probe answer settle; the default must stay the window
    moveTo(onButton);
    ASSERT_TRUE(NearRect(overlay.HoverRect(), winRect));
    bool reachedButton = false;
    for (int i = 0; i < 120 && !reachedButton; ++i) {
        moveTo(onButton);
        wheel(onButton, -1);
        reachedButton = NearRect(overlay.HoverRect(), buttonRect);
        if (!reachedButton) {
            PumpMessages(50);
        }
    }
    ASSERT_TRUE(reachedButton);
    wheel(onButton, 1);
    ASSERT_TRUE(NearRect(overlay.HoverRect(), winRect));
    // Landing on the window level is window mode even where the window is the default
    // here; it follows onto the pane, and wheeling down onto the pane default clears it.
    ASSERT_TRUE(overlay.StickySnapTarget().active);
    ASSERT_TRUE(overlay.StickySnapTarget().kind == pellic::StickyTargetKind::Window);
    ASSERT_TRUE(waitHover(onPane, winRect, 6000));
    {
        const auto chainWait = overlay.ChainForTest();
        const auto snapWait = overlay.SnapshotForTest();
        std::printf("  sticky-wheel post-waitHover chain=%d snapEntries=%d anchorPath=%d\n",
                    static_cast<int>(chainWait.size()), static_cast<int>(snapWait.entries.size()),
                    static_cast<int>(snapWait.anchorPath.size()));
        for (size_t i = 0; i < chainWait.size(); ++i) {
            std::printf("    wait chain%zu [%ld,%ld,%ld,%ld] kind=%d\n", i, chainWait[i].rect.left,
                        chainWait[i].rect.top, chainWait[i].rect.right, chainWait[i].rect.bottom,
                        static_cast<int>(chainWait[i].kind));
        }
        for (size_t i = 0; i < snapWait.entries.size(); ++i) {
            const auto& e = snapWait.entries[i];
            std::printf("    wait snap%zu [%ld,%ld,%ld,%ld] kind=%d parent=%d\n", i, e.rect.left, e.rect.top,
                        e.rect.right, e.rect.bottom, static_cast<int>(e.kind), e.parent);
        }
    }
    // The snapshot now arrives as its own frame after the answer: wait until
    // the pane chain is the one in hand (answer landed or snapshot resolved
    // locally on re-move), then wheel.
    for (int i = 0; i < 120; ++i) {
        PumpMessages(50);
        moveTo(onPane);
        const auto chainNow = overlay.ChainForTest();
        if (chainNow.size() >= 3 && ::EqualRect(&chainNow[2].rect, &paneRect) != FALSE) {
            break;
        }
    }
    {
        const auto chainBefore = overlay.ChainForTest();
        std::printf("  sticky-wheel pre-wheel chain=%d probeRequests=%d local=%d\n",
                    static_cast<int>(chainBefore.size()),
                    static_cast<int>(overlay.HoverStatsForTest().probeRequests),
                    static_cast<int>(overlay.HoverStatsForTest().localResolutions));
        for (size_t i = 0; i < chainBefore.size(); ++i) {
            std::printf("    pre level%zu [%ld,%ld,%ld,%ld] kind=%d mayDefault=%d\n", i,
                        chainBefore[i].rect.left, chainBefore[i].rect.top, chainBefore[i].rect.right,
                        chainBefore[i].rect.bottom, static_cast<int>(chainBefore[i].kind),
                        chainBefore[i].mayBeDefault ? 1 : 0);
        }
    }
    ASSERT_TRUE(NearRect(overlay.HoverRect(), winRect));
    wheel(onPane, -1);
    {
        const RECT hr = overlay.HoverRect();
        const auto chainNow = overlay.ChainForTest();
        std::printf("  sticky-wheel diag hover=[%ld,%ld,%ld,%ld] levelsUp=%d chain=%d sticky=%d kind=%d\n",
                    hr.left, hr.top, hr.right, hr.bottom, overlay.LevelsUpForTest(),
                    static_cast<int>(chainNow.size()), overlay.StickySnapTarget().active ? 1 : 0,
                    static_cast<int>(overlay.StickySnapTarget().kind));
        for (size_t i = 0; i < chainNow.size(); ++i) {
            std::printf("    level%zu [%ld,%ld,%ld,%ld] kind=%d mayDefault=%d\n", i, chainNow[i].rect.left,
                        chainNow[i].rect.top, chainNow[i].rect.right, chainNow[i].rect.bottom,
                        static_cast<int>(chainNow[i].kind), chainNow[i].mayBeDefault ? 1 : 0);
        }
    }
    ASSERT_TRUE(NearRect(overlay.HoverRect(), paneRect));
    ASSERT_TRUE(!overlay.StickySnapTarget().active);

    // On the large pane: wheel up walks out pane -> window -> whole display, wheel down
    // comes back (clamped at the pane and at the display). The display is only a wheel
    // level: the defaults above stayed at the pane/window.
    ASSERT_TRUE(waitHover(onPane, paneRect, 6000));
    wheel(onPane, 1);
    ASSERT_TRUE(NearRect(overlay.HoverRect(), winRect));
    // Wheeling onto the Window level sticks by kind, not by this window's size.
    ASSERT_TRUE(overlay.StickySnapTarget().active);
    ASSERT_TRUE(overlay.StickySnapTarget().kind == pellic::StickyTargetKind::Window);
    wheel(onPane, 1);
    ASSERT_TRUE(NearRect(overlay.HoverRect(), monRect));
    ASSERT_TRUE(overlay.StickySnapTarget().kind == pellic::StickyTargetKind::Size);
    wheel(onPane, 3);
    ASSERT_TRUE(NearRect(overlay.HoverRect(), monRect));
    wheel(onPane, -1);
    ASSERT_TRUE(NearRect(overlay.HoverRect(), winRect));
    ASSERT_TRUE(overlay.StickySnapTarget().kind == pellic::StickyTargetKind::Window);
    wheel(onPane, -1);
    ASSERT_TRUE(NearRect(overlay.HoverRect(), paneRect));
    ASSERT_TRUE(!overlay.StickySnapTarget().active);  // landed back on the default (pane)
    wheel(onPane, -3);
    ASSERT_TRUE(NearRect(overlay.HoverRect(), paneRect));

    // Back on the small button the whole window is the default again.
    ASSERT_TRUE(waitHover(onButton, winRect, 6000));

    // The covering window has done its job; remove it before the click assertions.
    ::DestroyWindow(cover);
    cover = nullptr;

    // A plain click captures the highlighted window.
    const LPARAM lp = MAKELPARAM(onButton.x - virtualRect.left, onButton.y - virtualRect.top);
    ::SendMessageW(ov, WM_LBUTTONDOWN, MK_LBUTTON, lp);
    ::SendMessageW(ov, WM_LBUTTONUP, 0, lp);
    PumpMessages(30);
    ASSERT_TRUE(finished && result.accepted);
    ASSERT_TRUE(NearRect(result.screenRect, winRect));
    ASSERT_TRUE(!overlay.IsActive());

    // Small elements off (snap_small_elements=0): a fresh overlay, as after a restart with
    // the persisted sticky size of a small button loaded. The default highlight is unchanged
    // (pane over its button, window over the lone button), wheel-down stops at the large
    // pane, and the too-small sticky target resolves to the pane instead of the button.
    pellic::CaptureOverlay overlayOff;
    overlayOff.SetSnapSmallElementsEnabled(false);
    overlayOff.SetStickySnapTarget(pellic::StickySizeTarget{true, 100, 40});
    ASSERT_TRUE(overlayOff.StickySnapTarget().active);
    bool finishedOff = false;
    pellic::CaptureResult resultOff{};
    const std::vector<pellic::WindowSnapRect> windowsOff = {{win, winRect}};
    ASSERT_TRUE(overlayOff.Start(hInst, nullptr, desktop, virtualRect, windowsOff, [&](pellic::CaptureResult r) {
        finishedOff = true;
        resultOff = r;
    }));
    HWND ovOff = overlayOff.Handle();
    ASSERT_TRUE(ovOff != nullptr);
    HWND coverOff = ::CreateWindowExW(WS_EX_TOPMOST | WS_EX_TOOLWINDOW, wc.lpszClassName, L"cover",
                                      WS_POPUP | WS_VISIBLE, winRect.left, winRect.top,
                                      winRect.right - winRect.left, winRect.bottom - winRect.top,
                                      nullptr, nullptr, hInst, nullptr);
    ASSERT_TRUE(coverOff != nullptr);
    ::SetWindowPos(coverOff, HWND_TOPMOST, winRect.left, winRect.top,
                   winRect.right - winRect.left, winRect.bottom - winRect.top, SWP_SHOWWINDOW);
    PumpMessages(50);
    auto moveToOff = [&](POINT pt) {
        ::SendMessageW(ovOff, WM_MOUSEMOVE, 0, MAKELPARAM(pt.x - virtualRect.left, pt.y - virtualRect.top));
        PumpMessages(40);
    };
    auto waitHoverOff = [&](POINT pt, const RECT& want, int timeoutMs) {
        const ULONGLONG end = ::GetTickCount64() + timeoutMs;
        while (::GetTickCount64() < end) {
            moveToOff(pt);
            if (NearRect(overlayOff.HoverRect(), want)) {
                return true;
            }
        }
        return false;
    };
    auto wheelOff = [&](POINT pt, int notches) {
        const short delta = static_cast<short>(notches > 0 ? WHEEL_DELTA : -WHEEL_DELTA);
        for (int i = 0; i < (notches > 0 ? notches : -notches); ++i) {
            ::SendMessageW(ovOff, WM_MOUSEWHEEL, MAKEWPARAM(0, static_cast<WORD>(delta)), MAKELPARAM(pt.x, pt.y));
        }
    };

    ASSERT_TRUE(waitHoverOff(onPaneButton, paneRect, 6000));
    PumpMessages(300);  // let the probe answer settle; the default stays the pane
    moveToOff(onPaneButton);
    ASSERT_TRUE(NearRect(overlayOff.HoverRect(), paneRect));
    ASSERT_TRUE(waitHoverOff(onButton, winRect, 6000));
    // Wheel-down from the pane button and from the small pane stays clamped on the pane:
    // neither the button nor the small pane is a level any more.
    ASSERT_TRUE(waitHoverOff(onPaneButton, paneRect, 6000));
    for (int i = 0; i < 10; ++i) {
        moveToOff(onPaneButton);
        wheelOff(onPaneButton, -1);
        PumpMessages(30);
    }
    ASSERT_TRUE(NearRect(overlayOff.HoverRect(), paneRect));
    ASSERT_TRUE(waitHoverOff(onSmallPane, paneRect, 6000));
    for (int i = 0; i < 10; ++i) {
        moveToOff(onSmallPane);
        wheelOff(onSmallPane, -1);
        PumpMessages(30);
    }
    ASSERT_TRUE(NearRect(overlayOff.HoverRect(), paneRect));

    ::DestroyWindow(coverOff);
    overlayOff.Cancel();
    PumpMessages(30);
    ASSERT_TRUE(finishedOff && !resultOff.accepted);
    ASSERT_TRUE(!overlayOff.IsActive());

    // Sticky window target loaded as persisted (snap_sticky_window=1, no size): the
    // whole window stays highlighted over the pane/button/small pane at every point --
    // the pane the default (and a same-sized size target) would snap to never wins --
    // including the synchronous snapshot move. Wheel up to the display makes it a
    // size target again; wheel down back to the window restores the window target.
    {
        pellic::CaptureOverlay overlayWin;
        overlayWin.SetStickySnapTarget(pellic::StickySizeTarget{true, 0, 0, pellic::StickyTargetKind::Window});
        ASSERT_TRUE(overlayWin.StickySnapTarget().active);
        ASSERT_TRUE(overlayWin.StickySnapTarget().kind == pellic::StickyTargetKind::Window);
        bool finishedWinT = false;
        pellic::CaptureResult resultWinT{};
        ASSERT_TRUE(overlayWin.Start(hInst, nullptr, desktop, virtualRect, windows, [&](pellic::CaptureResult r) {
            finishedWinT = true;
            resultWinT = r;
        }));
        HWND ovWin = overlayWin.Handle();
        ASSERT_TRUE(ovWin != nullptr);
        HWND coverWin = ::CreateWindowExW(WS_EX_TOPMOST | WS_EX_TOOLWINDOW, wc.lpszClassName, L"cover",
                                          WS_POPUP | WS_VISIBLE, winRect.left, winRect.top,
                                          winRect.right - winRect.left, winRect.bottom - winRect.top,
                                          nullptr, nullptr, hInst, nullptr);
        ASSERT_TRUE(coverWin != nullptr);
        ::SetWindowPos(coverWin, HWND_TOPMOST, winRect.left, winRect.top,
                       winRect.right - winRect.left, winRect.bottom - winRect.top, SWP_SHOWWINDOW);
        PumpMessages(50);
        auto moveToWin = [&](POINT pt) {
            ::SendMessageW(ovWin, WM_MOUSEMOVE, 0, MAKELPARAM(pt.x - virtualRect.left, pt.y - virtualRect.top));
            PumpMessages(40);
        };
        auto waitHoverWin = [&](POINT pt, const RECT& want, int timeoutMs) {
            const ULONGLONG end = ::GetTickCount64() + timeoutMs;
            while (::GetTickCount64() < end) {
                moveToWin(pt);
                if (NearRect(overlayWin.HoverRect(), want)) {
                    return true;
                }
            }
            return false;
        };
        ASSERT_TRUE(waitHoverWin(onPaneButton, winRect, 6000));
        PumpMessages(300);  // let the probe answer settle; the window must stay
        moveToWin(onPaneButton);
        ASSERT_TRUE(NearRect(overlayWin.HoverRect(), winRect));
        ASSERT_TRUE(waitHoverWin(onPane, winRect, 6000));
        // Snapshot move: no pumping between the move and the check, so this is the
        // synchronous local resolution (snapshot chain or sticky on the known chain).
        ::SendMessageW(ovWin, WM_MOUSEMOVE, 0, MAKELPARAM(onSmallPane.x - virtualRect.left, onSmallPane.y - virtualRect.top));
        ASSERT_TRUE(NearRect(overlayWin.HoverRect(), winRect));
        PumpMessages(300);
        moveToWin(onSmallPane);
        ASSERT_TRUE(NearRect(overlayWin.HoverRect(), winRect));
        // Wait for the first probe answer to land (cold helper, seconds): only then
        // does the chain reach below the window, so wheel-down from the window can
        // reach the pane (on the window-only chain it is clamped at the window and
        // keeps the window target).
        auto wheelWin = [&](POINT pt, int notches) {
            const short delta = static_cast<short>(notches > 0 ? WHEEL_DELTA : -WHEEL_DELTA);
            for (int i = 0; i < (notches > 0 ? notches : -notches); ++i) {
                ::SendMessageW(ovWin, WM_MOUSEWHEEL, MAKEWPARAM(0, static_cast<WORD>(delta)), MAKELPARAM(pt.x, pt.y));
            }
        };
        // Wheel down from the window target until it lands on the pane default and
        // clears: on a window-only chain (no probe answer yet) the wheel clamps at the
        // window, which keeps window mode, so retry until the full chain is in hand.
        bool reachedPaneWin = false;
        for (int i = 0; i < 160 && !reachedPaneWin; ++i) {
            moveToWin(onSmallPane);
            wheelWin(onSmallPane, -1);
            reachedPaneWin = NearRect(overlayWin.HoverRect(), paneRect) && !overlayWin.StickySnapTarget().active;
            if (!reachedPaneWin) {
                PumpMessages(50);
            }
        }
        ASSERT_TRUE(reachedPaneWin);
        // Full chain in hand, default at this point is the pane: wheel up onto the
        // window sets a window target, up to the display a size target, down back
        // onto the window a window target again.
        wheelWin(onSmallPane, 1);
        ASSERT_TRUE(NearRect(overlayWin.HoverRect(), winRect));
        ASSERT_TRUE(overlayWin.StickySnapTarget().kind == pellic::StickyTargetKind::Window);
        wheelWin(onSmallPane, 1);
        ASSERT_TRUE(NearRect(overlayWin.HoverRect(), monRect));
        ASSERT_TRUE(overlayWin.StickySnapTarget().kind == pellic::StickyTargetKind::Size);
        wheelWin(onSmallPane, -1);
        ASSERT_TRUE(NearRect(overlayWin.HoverRect(), winRect));
        ASSERT_TRUE(overlayWin.StickySnapTarget().kind == pellic::StickyTargetKind::Window);
        ::DestroyWindow(coverWin);
        overlayWin.Cancel();
        PumpMessages(30);
        ASSERT_TRUE(finishedWinT && !resultWinT.accepted);
        ASSERT_TRUE(!overlayWin.IsActive());
    }

    // Click while still hidden (deferred reveal): SendMessage only (no pumping, so no
    // probe answer can be applied yet) -- the overlay window is not visible and the
    // click captures the logical window-level rectangle, exactly as a click before the
    // first probe answer did before the reveal wait existed. (Real clicks cannot reach
    // the hidden window; production cancel paths are Esc / second hotkey.)
    {
        pellic::CaptureOverlay overlayClick;
        overlayClick.SetInitialCursorPointForTest(onPane);
        bool finishedClick = false;
        pellic::CaptureResult resultClick{};
        ASSERT_TRUE(overlayClick.Start(hInst, nullptr, desktop, virtualRect, windows, [&](pellic::CaptureResult r) {
            finishedClick = true;
            resultClick = r;
        }));
        HWND ovClick = overlayClick.Handle();
        ASSERT_TRUE(ovClick != nullptr);
        ASSERT_TRUE(!::IsWindowVisible(ovClick) && !overlayClick.IsRevealedForTest());
        ::SendMessageW(ovClick, WM_MOUSEMOVE, 0, MAKELPARAM(onPane.x - virtualRect.left, onPane.y - virtualRect.top));
        ASSERT_TRUE(overlayClick.HoverRect().right - overlayClick.HoverRect().left == 0);
        const LPARAM lpClick = MAKELPARAM(onPane.x - virtualRect.left, onPane.y - virtualRect.top);
        ::SendMessageW(ovClick, WM_LBUTTONDOWN, MK_LBUTTON, lpClick);
        ::SendMessageW(ovClick, WM_LBUTTONUP, 0, lpClick);
        PumpMessages(30);
        ASSERT_TRUE(finishedClick && resultClick.accepted);
        ASSERT_TRUE(NearRect(resultClick.screenRect, winRect));
    }

    // Deferred reveal: with the real cursor still on the large pane as the first probe
    // point and no mouse movement at all after Start, the overlay window must stay
    // hidden until the first applied answer, the ~400 ms interim fallback, or the
    // 500 ms reveal cap (the safety net behind the interim). An answer inside the cap
    // reveals directly with the pane as the first frame; on a slow helper the interim
    // (then the cap) reveals first (never immediately at Start) and the pane refines
    // in when the answer lands. Observed through WM_PRINTCLIENT frames:
    // the accent border at the pane's top edge vs the window's top edge.
    {
        HWND coverFirst = ::CreateWindowExW(WS_EX_TOPMOST | WS_EX_TOOLWINDOW, wc.lpszClassName, L"cover",
                                            WS_POPUP | WS_VISIBLE, winRect.left, winRect.top,
                                            winRect.right - winRect.left, winRect.bottom - winRect.top,
                                            nullptr, nullptr, hInst, nullptr);
        ASSERT_TRUE(coverFirst != nullptr);

        pellic::CaptureOverlay overlayFirst;
        overlayFirst.SetInitialCursorPointForTest(onPane);
        bool finishedFirst = false;
        pellic::CaptureResult resultFirst{};
        const ULONGLONG t0 = ::GetTickCount64();
        ASSERT_TRUE(overlayFirst.Start(hInst, nullptr, desktop, virtualRect, windows, [&](pellic::CaptureResult r) {
            finishedFirst = true;
            resultFirst = r;
        }));
        HWND ovFirst = overlayFirst.Handle();
        ASSERT_TRUE(ovFirst != nullptr);
        ASSERT_TRUE(overlayFirst.ProbeRunningForTest());
        // Still hidden before any pumping: the real desktop stays untouched while the
        // cold helper answers for the still cursor. No synthesized move follows.
        ASSERT_TRUE(!::IsWindowVisible(ovFirst) && !overlayFirst.IsRevealedForTest());
        ASSERT_TRUE(overlayFirst.HoverRect().right - overlayFirst.HoverRect().left == 0);
        ::SetWindowPos(coverFirst, HWND_TOPMOST, winRect.left, winRect.top,
                       winRect.right - winRect.left, winRect.bottom - winRect.top, SWP_SHOWWINDOW);

        pellic::ImageBuffer printBuf = pellic::ImageBuffer::Create(virtualRect.right - virtualRect.left,
                                                                   virtualRect.bottom - virtualRect.top);
        ASSERT_TRUE(!printBuf.Empty());
        HDC screenDc = ::GetDC(nullptr);
        pellic::UniqueHDC printDc(::CreateCompatibleDC(screenDc ? screenDc : nullptr));
        if (screenDc) {
            ::ReleaseDC(nullptr, screenDc);
        }
        ASSERT_TRUE(printDc.get() != nullptr);
        HGDIOBJ oldPrintBmp = ::SelectObject(printDc.get(), printBuf.Bitmap());
        auto pxAt = [&](int x, int y) {
            const uint8_t* p = printBuf.Pixels() + static_cast<size_t>(y) * static_cast<size_t>(printBuf.Stride()) +
                               static_cast<size_t>(x) * 4u;
            return RGB(p[2], p[1], p[0]);
        };
        auto isAccent = [](COLORREF px) {
            const int r = GetRValue(px);
            const int g = GetGValue(px);
            const int b = GetBValue(px);
            return std::abs(r - 0x3B) <= 35 && std::abs(g - 0x82) <= 35 && std::abs(b - 0xF6) <= 35;
        };
        // Any accent pixel along a rect's border (the size pill can cover one spot).
        auto hasAccentBorder = [&](const RECT& rc) {
            const int x0 = rc.left - virtualRect.left;
            const int x1 = rc.right - virtualRect.left;
            const int y0 = rc.top - virtualRect.top;
            const int y1 = rc.bottom - virtualRect.top;
            for (int x = x0; x < x1; x += 3) {
                if (isAccent(pxAt(x, y0)) || isAccent(pxAt(x, y0 + 1)) ||
                    isAccent(pxAt(x, y1 - 1)) || isAccent(pxAt(x, y1 - 2))) {
                    return true;
                }
            }
            for (int y = y0; y < y1; y += 3) {
                if (isAccent(pxAt(x0, y)) || isAccent(pxAt(x0 + 1, y)) ||
                    isAccent(pxAt(x1 - 1, y)) || isAccent(pxAt(x1 - 2, y))) {
                    return true;
                }
            }
            return false;
        };
        long long firstPaneMs = -1;
        long long firstWinMs = -1;
        long long hoverPaneMs = -1;
        long long firstVisibleMs = -1;
        const ULONGLONG pollEnd = ::GetTickCount64() + 9000;
        while (::GetTickCount64() < pollEnd && firstPaneMs < 0 && hoverPaneMs < 0) {
            PumpMessages(2);
            const long long elapsed = static_cast<long long>(::GetTickCount64() - t0);
            if (firstVisibleMs < 0 && ::IsWindowVisible(ovFirst)) {
                firstVisibleMs = elapsed;
            }
            if (hoverPaneMs < 0 && NearRect(overlayFirst.HoverRect(), paneRect)) {
                hoverPaneMs = elapsed;
            }
            ::SendMessageW(ovFirst, WM_PRINTCLIENT, reinterpret_cast<WPARAM>(printDc.get()), 0);
            if (firstPaneMs < 0 && hasAccentBorder(paneRect)) {
                firstPaneMs = elapsed;
            }
            if (firstWinMs < 0 && hasAccentBorder(winRect)) {
                firstWinMs = elapsed;
            }
        }
        std::printf("  initial highlight: first visible %lld ms, first pane accent %lld ms, first window accent %lld ms, hover=pane %lld ms\n",
                    firstVisibleMs, firstPaneMs, firstWinMs, hoverPaneMs);
        {
            ::SendMessageW(ovFirst, WM_PRINTCLIENT, reinterpret_cast<WPARAM>(printDc.get()), 0);
            const int px = paneRect.left - virtualRect.left;
            const int py = paneRect.top - virtualRect.top;
            std::printf("  initial highlight: fresh frame border=%d cornerPx=%08lX topPx=%08lX centerPx=%08lX\n",
                        hasAccentBorder(paneRect) ? 1 : 0,
                        static_cast<unsigned long>(pxAt(px, py)),
                        static_cast<unsigned long>(pxAt(px + 4, py + 1)),
                        static_cast<unsigned long>(pxAt((paneRect.left + paneRect.right) / 2 - virtualRect.left,
                                                         (paneRect.top + paneRect.bottom) / 2 - virtualRect.top)));
        }
        ::SelectObject(printDc.get(), oldPrintBmp);
        ASSERT_TRUE(firstVisibleMs >= 0);
        ASSERT_TRUE(firstPaneMs >= 0);
        // No immediate window-level flash at Start: a window accent that
        // precedes the pane accent is only the interim/cap reveal before the
        // real answer lands. An answer inside the cap reveals the pane
        // directly as the first frame (proven deterministically by the
        // reply-250 block below).
        ASSERT_TRUE(firstWinMs < 0 || firstWinMs > firstPaneMs || firstVisibleMs >= 100);
        ASSERT_TRUE(firstPaneMs >= firstVisibleMs);
        ASSERT_TRUE(NearRect(overlayFirst.HoverRect(), paneRect));
        ::DestroyWindow(coverFirst);
        overlayFirst.Cancel();
        PumpMessages(30);
        ASSERT_TRUE(finishedFirst && !resultFirst.accepted);
        ASSERT_TRUE(!overlayFirst.IsActive());
    }

    // Still cursor, resolved rect equals the logical (window) rect: leaving the cursor
    // motionless after Start must still paint the highlight once the first answer is
    // applied and reveals the overlay. Regression test for the applied-answer repaint
    // gate: the handler used to repaint only when hoverRect_ changed, but during the
    // wait hoverRect_ already held the window rect, so clearing the hold at the same
    // rect presented nothing until the next mouse move. The initial cursor point is
    // injected (the hardware cursor cannot be moved on this test desktop), and no
    // move message follows Start at all.
    {
        pellic::CaptureOverlay overlayStill;
        overlayStill.SetInitialCursorPointForTest(onButton);
        bool finishedStill = false;
        pellic::CaptureResult resultStill{};
        ASSERT_TRUE(overlayStill.Start(hInst, nullptr, desktop, virtualRect, windows, [&](pellic::CaptureResult r) {
            finishedStill = true;
            resultStill = r;
        }));
        HWND ovStill = overlayStill.Handle();
        ASSERT_TRUE(ovStill != nullptr);
        ASSERT_TRUE(!::IsWindowVisible(ovStill) && !overlayStill.IsRevealedForTest());
        bool revealedStill = false;
        const ULONGLONG stillEnd = ::GetTickCount64() + 9000;
        while (::GetTickCount64() < stillEnd) {
            PumpMessages(10);
            if (::IsWindowVisible(ovStill) && NearRect(overlayStill.HoverRect(), winRect)) {
                revealedStill = true;
                break;
            }
        }
        ASSERT_TRUE(revealedStill);
        // No mouse movement happened after Start. Read the back buffer through
        // WM_PRINTCLIENT (which only recomposes when a frame was actually requested,
        // so a missing present after the applied answer shows up here as no accent)
        // and look for the accent border on the window edges.
        pellic::ImageBuffer stillBuf = pellic::ImageBuffer::Create(virtualRect.right - virtualRect.left,
                                                                   virtualRect.bottom - virtualRect.top);
        ASSERT_TRUE(!stillBuf.Empty());
        HDC stillScreenDc = ::GetDC(nullptr);
        pellic::UniqueHDC stillDc(::CreateCompatibleDC(stillScreenDc ? stillScreenDc : nullptr));
        if (stillScreenDc) {
            ::ReleaseDC(nullptr, stillScreenDc);
        }
        ASSERT_TRUE(stillDc.get() != nullptr);
        HGDIOBJ oldStillBmp = ::SelectObject(stillDc.get(), stillBuf.Bitmap());
        ::SendMessageW(ovStill, WM_PRINTCLIENT, reinterpret_cast<WPARAM>(stillDc.get()), 0);
        auto stillPx = [&](int x, int y) {
            const uint8_t* p = stillBuf.Pixels() + static_cast<size_t>(y) * static_cast<size_t>(stillBuf.Stride()) +
                               static_cast<size_t>(x) * 4u;
            return RGB(p[2], p[1], p[0]);
        };
        auto stillIsAccent = [](COLORREF px) {
            const int r = GetRValue(px);
            const int g = GetGValue(px);
            const int b = GetBValue(px);
            return std::abs(r - 0x3B) <= 35 && std::abs(g - 0x82) <= 35 && std::abs(b - 0xF6) <= 35;
        };
        const int stillX0 = winRect.left - virtualRect.left;
        const int stillX1 = winRect.right - virtualRect.left;
        const int stillY0 = winRect.top - virtualRect.top;
        const int stillY1 = winRect.bottom - virtualRect.top;
        bool stillHasAccent = false;
        for (int x = stillX0; x < stillX1 && !stillHasAccent; x += 3) {
            stillHasAccent = stillIsAccent(stillPx(x, stillY0)) || stillIsAccent(stillPx(x, stillY0 + 1)) ||
                             stillIsAccent(stillPx(x, stillY1 - 1)) || stillIsAccent(stillPx(x, stillY1 - 2));
        }
        for (int y = stillY0; y < stillY1 && !stillHasAccent; y += 3) {
            stillHasAccent = stillIsAccent(stillPx(stillX0, y)) || stillIsAccent(stillPx(stillX0 + 1, y)) ||
                             stillIsAccent(stillPx(stillX1 - 1, y)) || stillIsAccent(stillPx(stillX1 - 2, y));
        }
        std::printf("  still-cursor window highlight painted=%d\n", stillHasAccent ? 1 : 0);
        ::SelectObject(stillDc.get(), oldStillBmp);
        ASSERT_TRUE(stillHasAccent);
        // Right-click cancels on release only, so the release never falls through to
        // the window below (its context menu would open).
        ::SendMessageW(overlayStill.Handle(), WM_RBUTTONDOWN, MK_RBUTTON, 0);
        PumpMessages(30);
        ASSERT_TRUE(!finishedStill && overlayStill.IsActive());
        ::SendMessageW(overlayStill.Handle(), WM_RBUTTONUP, 0, 0);
        PumpMessages(30);
        ASSERT_TRUE(finishedStill && !resultStill.accepted);
        ASSERT_TRUE(!overlayStill.IsActive());
    }

    // Cancel and cap while hidden, against the fake helper in sleep mode (never
    // replies): Esc while hidden cancels cleanly (no stuck hidden window, probe
    // stopped), and without Esc the ~400 ms interim fallback reveals the overlay
    // (the Win32 pane chain for this window), with the 500 ms reveal cap as the
    // absolute safety net behind it -- never a wait for the helper's reply deadline,
    // and a re-request while hidden must not restart that wait.
    {
        const std::filesystem::path fakeExe = GetExeDir() / L"pellic_fake_probe_helper.exe";
        ASSERT_TRUE(::GetFileAttributesW(fakeExe.c_str()) != INVALID_FILE_ATTRIBUTES);
        ::SetEnvironmentVariableW(L"PELLIC_FAKE_PROBE_HELPER_MODE", L"sleep");
        pellic::SetElementProbeHelperExeForTest(fakeExe.wstring());
        {
            pellic::CaptureOverlay overlayHidden;
            overlayHidden.SetInitialCursorPointForTest(onPane);
            bool finishedHidden = false;
            pellic::CaptureResult resultHidden{};
            ASSERT_TRUE(overlayHidden.Start(hInst, nullptr, desktop, virtualRect, windows, [&](pellic::CaptureResult r) {
                finishedHidden = true;
                resultHidden = r;
            }));
            HWND ovHidden = overlayHidden.Handle();
            ASSERT_TRUE(ovHidden != nullptr);
            ASSERT_TRUE(!::IsWindowVisible(ovHidden) && !overlayHidden.IsRevealedForTest());
            ASSERT_TRUE(overlayHidden.ProbeRunningForTest());
            // The tray keyboard hook posts exactly this message for Esc while the
            // overlay is active; the hidden window must cancel and stop the probe.
            ::SendMessageW(ovHidden, WM_KEYDOWN, VK_ESCAPE, 0);
            PumpMessages(50);
            ASSERT_TRUE(finishedHidden && !resultHidden.accepted);
            ASSERT_TRUE(!overlayHidden.IsActive());
            ASSERT_TRUE(!overlayHidden.ProbeRunningForTest());
        }
        {
            pellic::CaptureOverlay overlayCap;
            overlayCap.SetInitialCursorPointForTest(onPane);
            bool finishedCap = false;
            pellic::CaptureResult resultCap{};
            const ULONGLONG capT0 = ::GetTickCount64();
            ASSERT_TRUE(overlayCap.Start(hInst, nullptr, desktop, virtualRect, windows, [&](pellic::CaptureResult r) {
                finishedCap = true;
                resultCap = r;
            }));
            HWND ovCap = overlayCap.Handle();
            ASSERT_TRUE(ovCap != nullptr);
            ASSERT_TRUE(!::IsWindowVisible(ovCap));
            bool revealedCap = false;
            bool movedCap = false;
            while (::GetTickCount64() - capT0 < 8000) {
                PumpMessages(20);
                // Re-request while hidden at ~300 ms (still on the pane): the wait
                // must stay absolute from Start (the superseded interim for the
                // first point must not reveal early either), not 500 ms after
                // this move. The sleeping helper is alive with the moved
                // point's request outstanding, so the 500 ms cap extends once
                // to the absolute 750 ms bound and the reveal lands there.
                if (!movedCap && ::GetTickCount64() - capT0 >= 300) {
                    movedCap = true;
                    const POINT movedPt{onPane.x + 20, onPane.y};
                    ::SendMessageW(ovCap, WM_MOUSEMOVE, 0,
                                   MAKELPARAM(movedPt.x - virtualRect.left, movedPt.y - virtualRect.top));
                }
                if (::IsWindowVisible(ovCap)) {
                    revealedCap = true;
                    break;
                }
            }
            const ULONGLONG capElapsed = ::GetTickCount64() - capT0;
            std::printf("  hidden cap reveal: elapsedMs=%llu\n", static_cast<unsigned long long>(capElapsed));
            ASSERT_TRUE(revealedCap);
            ASSERT_TRUE(movedCap);
            ASSERT_TRUE(capElapsed >= 350 && capElapsed < 1100);
            ASSERT_TRUE(NearRect(overlayCap.HoverRect(), winRect) || NearRect(overlayCap.HoverRect(), paneRect));
            overlayCap.Cancel();
            PumpMessages(30);
            ASSERT_TRUE(finishedCap && !resultCap.accepted);
            ASSERT_TRUE(!overlayCap.IsActive());
        }
        ::SetEnvironmentVariableW(L"PELLIC_FAKE_PROBE_HELPER_MODE", nullptr);
        pellic::SetElementProbeHelperExeForTest((GetExeDir() / L"Pellic.exe").wstring());
    }

    // Late answer after the interim fallback: the fake helper answers its first
    // request after 600 ms with the window inset by 40 px. The overlay must
    // reveal before the real answer lands (the ~400 ms interim shows the Win32
    // pane chain for this window; the 500 ms cap is only the safety net behind
    // it), then refine to the inset when the answer lands; the answer still
    // starts the prefetch and its round trip sample is the real ~600 ms, not
    // the interim's.
    {
        const RECT insetRect{winRect.left + 40, winRect.top + 40, winRect.right - 40, winRect.bottom - 40};
        const std::filesystem::path fakeExe = GetExeDir() / L"pellic_fake_probe_helper.exe";
        ASSERT_TRUE(::GetFileAttributesW(fakeExe.c_str()) != INVALID_FILE_ATTRIBUTES);
        ::SetEnvironmentVariableW(L"PELLIC_FAKE_PROBE_HELPER_MODE", L"late-reply");
        pellic::SetElementProbeHelperExeForTest(fakeExe.wstring());
        pellic::CaptureOverlay overlayLate;
        overlayLate.SetInitialCursorPointForTest(onPane);
        bool finishedLate = false;
        pellic::CaptureResult resultLate{};
        ASSERT_TRUE(overlayLate.Start(hInst, nullptr, desktop, virtualRect, windows, [&](pellic::CaptureResult r) {
            finishedLate = true;
            resultLate = r;
        }));
        HWND ovLate = overlayLate.Handle();
        ASSERT_TRUE(ovLate != nullptr);
        bool sawPreInsetFrame = false;
        bool sawInset = false;
        const ULONGLONG lateEnd = ::GetTickCount64() + 8000;
        while (::GetTickCount64() < lateEnd && !sawInset) {
            PumpMessages(15);
            if (!sawPreInsetFrame && ::IsWindowVisible(ovLate) &&
                (NearRect(overlayLate.HoverRect(), winRect) || NearRect(overlayLate.HoverRect(), paneRect))) {
                sawPreInsetFrame = true;
            }
            if (NearRect(overlayLate.HoverRect(), insetRect)) {
                sawInset = true;
            }
        }
        {
            const RECT hov = overlayLate.HoverRect();
            std::printf("  late answer: sawPreInsetFrame=%d sawInset=%d finalHover=%ld,%ld %ldx%ld wantInset=%ld,%ld %ldx%ld\n",
                        sawPreInsetFrame ? 1 : 0, sawInset ? 1 : 0,
                        static_cast<long>(hov.left), static_cast<long>(hov.top),
                        static_cast<long>(hov.right - hov.left), static_cast<long>(hov.bottom - hov.top),
                        static_cast<long>(insetRect.left), static_cast<long>(insetRect.top),
                        static_cast<long>(insetRect.right - insetRect.left),
                        static_cast<long>(insetRect.bottom - insetRect.top));
        }
        ASSERT_TRUE(sawPreInsetFrame);
        ASSERT_TRUE(sawInset);
        ASSERT_TRUE(overlayLate.HoverStatsForTest().prefetchRequested > 0);
        ASSERT_TRUE(!overlayLate.HoverStatsForTest().roundTripMs.empty());
        ASSERT_TRUE(!overlayLate.HoverStatsForTest().roundTripMs.empty() &&
                    overlayLate.HoverStatsForTest().roundTripMs.front() >= 550);
        overlayLate.Cancel();
        PumpMessages(30);
        ASSERT_TRUE(finishedLate && !resultLate.accepted);
        ::SetEnvironmentVariableW(L"PELLIC_FAKE_PROBE_HELPER_MODE", nullptr);
        pellic::SetElementProbeHelperExeForTest((GetExeDir() / L"Pellic.exe").wstring());
    }

    // Healthy 250 ms first reply: inside the 500 ms reveal cap (and before the
    // 400 ms interim), so the first visible frame must already carry the
    // resolved element (the inset), and the window level must never be shown
    // first. With the old 150 ms cap this failed: the cap revealed the window
    // level at ~150 ms and the inset only refined in at ~250 ms. A move while
    // hidden (past the stale slack exchange, still inside the inset) re-requests
    // latest-wins; it must neither restart the wait nor let the superseded
    // answer reveal early at window level.
    {
        const RECT insetRect{winRect.left + 40, winRect.top + 40, winRect.right - 40, winRect.bottom - 40};
        const std::filesystem::path fakeExe = GetExeDir() / L"pellic_fake_probe_helper.exe";
        ASSERT_TRUE(::GetFileAttributesW(fakeExe.c_str()) != INVALID_FILE_ATTRIBUTES);
        ::SetEnvironmentVariableW(L"PELLIC_FAKE_PROBE_HELPER_MODE", L"reply-250");
        pellic::SetElementProbeHelperExeForTest(fakeExe.wstring());
        pellic::CaptureOverlay overlay250;
        overlay250.SetInitialCursorPointForTest(onPane);
        bool finished250 = false;
        pellic::CaptureResult result250{};
        const ULONGLONG t250 = ::GetTickCount64();
        ASSERT_TRUE(overlay250.Start(hInst, nullptr, desktop, virtualRect, windows, [&](pellic::CaptureResult r) {
            finished250 = true;
            result250 = r;
        }));
        HWND ov250 = overlay250.Handle();
        ASSERT_TRUE(ov250 != nullptr);
        ASSERT_TRUE(!::IsWindowVisible(ov250) && !overlay250.IsRevealedForTest());
        long long firstVisible250 = -1;
        bool firstFrameInset = false;
        bool sawWindow250 = false;
        bool sawInset250 = false;
        bool moved250 = false;
        const ULONGLONG end250 = ::GetTickCount64() + 8000;
        while (::GetTickCount64() < end250 && !sawInset250) {
            PumpMessages(15);
            const long long elapsed250 = static_cast<long long>(::GetTickCount64() - t250);
            if (!moved250 && elapsed250 >= 100) {
                moved250 = true;
                const POINT movedPt{onPane.x + 20, onPane.y};
                ::SendMessageW(ov250, WM_MOUSEMOVE, 0,
                               MAKELPARAM(movedPt.x - virtualRect.left, movedPt.y - virtualRect.top));
            }
            if (::IsWindowVisible(ov250)) {
                if (firstVisible250 < 0) {
                    firstVisible250 = elapsed250;
                    firstFrameInset = NearRect(overlay250.HoverRect(), insetRect);
                }
                if (NearRect(overlay250.HoverRect(), winRect)) {
                    sawWindow250 = true;
                }
                if (NearRect(overlay250.HoverRect(), insetRect)) {
                    sawInset250 = true;
                }
            }
        }
        {
            const RECT hov250 = overlay250.HoverRect();
            std::printf("  reply-250: firstVisible=%lld firstInset=%d sawWindow=%d sawInset=%d finalHover=%ld,%ld %ldx%ld\n",
                        firstVisible250, firstFrameInset ? 1 : 0, sawWindow250 ? 1 : 0, sawInset250 ? 1 : 0,
                        static_cast<long>(hov250.left), static_cast<long>(hov250.top),
                        static_cast<long>(hov250.right - hov250.left),
                        static_cast<long>(hov250.bottom - hov250.top));
        }
        ASSERT_TRUE(firstVisible250 >= 150);
        ASSERT_TRUE(firstFrameInset);
        ASSERT_TRUE(!sawWindow250);
        ASSERT_TRUE(sawInset250);
        overlay250.Cancel();
        PumpMessages(30);
        ASSERT_TRUE(finished250 && !result250.accepted);
        ::SetEnvironmentVariableW(L"PELLIC_FAKE_PROBE_HELPER_MODE", nullptr);
        pellic::SetElementProbeHelperExeForTest((GetExeDir() / L"Pellic.exe").wstring());
    }

    // Interim fallback then real answer: the fake helper answers its first
    // request after 1200 ms (past the tray's 400 ms interim). The overlay
    // must show the Win32 pane from the interim first, then refine to the
    // inset when the real answer lands (not widen-blocked against the
    // interim chain), with the real round trip counted, not the interim's.
    {
        const RECT insetRect{winRect.left + 40, winRect.top + 40, winRect.right - 40, winRect.bottom - 40};
        const std::filesystem::path fakeExe = GetExeDir() / L"pellic_fake_probe_helper.exe";
        ASSERT_TRUE(::GetFileAttributesW(fakeExe.c_str()) != INVALID_FILE_ATTRIBUTES);
        ::SetEnvironmentVariableW(L"PELLIC_FAKE_PROBE_HELPER_MODE", L"slow-reply");
        pellic::SetElementProbeHelperExeForTest(fakeExe.wstring());
        pellic::CaptureOverlay overlaySlow;
        overlaySlow.SetInitialCursorPointForTest(onPane);
        bool finishedSlow = false;
        pellic::CaptureResult resultSlow{};
        ASSERT_TRUE(overlaySlow.Start(hInst, nullptr, desktop, virtualRect, windows, [&](pellic::CaptureResult r) {
            finishedSlow = true;
            resultSlow = r;
        }));
        HWND ovSlow = overlaySlow.Handle();
        ASSERT_TRUE(ovSlow != nullptr);
        long long paneAtMs = -1;
        long long insetAtMs = -1;
        const ULONGLONG slowT0 = ::GetTickCount64();
        while (::GetTickCount64() - slowT0 < 9000 && insetAtMs < 0) {
            PumpMessages(15);
            const long long nowMs = static_cast<long long>(::GetTickCount64() - slowT0);
            if (paneAtMs < 0 && NearRect(overlaySlow.HoverRect(), paneRect)) {
                paneAtMs = nowMs;
            }
            if (NearRect(overlaySlow.HoverRect(), insetRect)) {
                insetAtMs = nowMs;
            }
        }
        std::printf("  interim then real: paneAt=%lld insetAt=%lld\n", paneAtMs, insetAtMs);
        ASSERT_TRUE(paneAtMs >= 0);
        ASSERT_TRUE(insetAtMs > paneAtMs);
        ASSERT_TRUE(overlaySlow.HoverStatsForTest().prefetchRequested > 0);
        ASSERT_TRUE(!overlaySlow.HoverStatsForTest().roundTripMs.empty());
        ASSERT_TRUE(!overlaySlow.HoverStatsForTest().roundTripMs.empty() &&
                    overlaySlow.HoverStatsForTest().roundTripMs.front() >= 1100);
        overlaySlow.Cancel();
        PumpMessages(30);
        ASSERT_TRUE(finishedSlow && !resultSlow.accepted);
        ::SetEnvironmentVariableW(L"PELLIC_FAKE_PROBE_HELPER_MODE", nullptr);
        pellic::SetElementProbeHelperExeForTest((GetExeDir() / L"Pellic.exe").wstring());
    }

    // Regions level off (window-only snapping): the window highlight is there
    // synchronously on the first move (no helper, no wait), the wheel steps
    // window <-> display only, and a persisted sticky size resolves to the window.
    {
        pellic::CaptureOverlay overlayWinOnly;
        overlayWinOnly.SetSnapRegionsEnabled(false);
        overlayWinOnly.SetStickySnapTarget(pellic::StickySizeTarget{true, 100, 40});
        bool finishedWin = false;
        pellic::CaptureResult resultWin{};
        ASSERT_TRUE(overlayWinOnly.Start(hInst, nullptr, desktop, virtualRect, windows, [&](pellic::CaptureResult r) {
            finishedWin = true;
            resultWin = r;
        }));
        HWND ovWin = overlayWinOnly.Handle();
        ASSERT_TRUE(ovWin != nullptr);
        ASSERT_TRUE(!overlayWinOnly.ProbeRunningForTest());
        ::SendMessageW(ovWin, WM_MOUSEMOVE, 0, MAKELPARAM(onPane.x - virtualRect.left, onPane.y - virtualRect.top));
        ASSERT_TRUE(NearRect(overlayWinOnly.HoverRect(), winRect));
        PumpMessages(300);
        ::SendMessageW(ovWin, WM_MOUSEMOVE, 0, MAKELPARAM(onPane.x - virtualRect.left, onPane.y - virtualRect.top));
        ASSERT_TRUE(NearRect(overlayWinOnly.HoverRect(), winRect));
        const short upDelta = static_cast<short>(WHEEL_DELTA);
        ::SendMessageW(ovWin, WM_MOUSEWHEEL, MAKEWPARAM(0, static_cast<WORD>(upDelta)),
                       MAKELPARAM(onPane.x, onPane.y));
        ASSERT_TRUE(NearRect(overlayWinOnly.HoverRect(), monRect));
        const short downDelta = static_cast<short>(-WHEEL_DELTA);
        ::SendMessageW(ovWin, WM_MOUSEWHEEL, MAKEWPARAM(0, static_cast<WORD>(downDelta)),
                       MAKELPARAM(onPane.x, onPane.y));
        ASSERT_TRUE(NearRect(overlayWinOnly.HoverRect(), winRect));
        const LPARAM lpWin = MAKELPARAM(onButton.x - virtualRect.left, onButton.y - virtualRect.top);
        ::SendMessageW(ovWin, WM_LBUTTONDOWN, MK_LBUTTON, lpWin);
        ::SendMessageW(ovWin, WM_LBUTTONUP, 0, lpWin);
        PumpMessages(30);
        ASSERT_TRUE(finishedWin && resultWin.accepted);
        ASSERT_TRUE(NearRect(resultWin.screenRect, winRect));
    }

    // Snap master toggle off: no highlight anywhere, no probe session, the wheel does
    // nothing, a click without drag does nothing (the overlay stays), and a drag still
    // captures the dragged rectangle. The persisted sticky size is untouched.
    {
        pellic::CaptureOverlay overlaySnapOff;
        overlaySnapOff.SetSnapEnabled(false);
        overlaySnapOff.SetStickySnapTarget(pellic::StickySizeTarget{true, 100, 40});
        bool finishedSnapOff = false;
        pellic::CaptureResult resultSnapOff{};
        ASSERT_TRUE(overlaySnapOff.Start(hInst, nullptr, desktop, virtualRect, windows, [&](pellic::CaptureResult r) {
            finishedSnapOff = true;
            resultSnapOff = r;
        }));
        HWND ovSnapOff = overlaySnapOff.Handle();
        ASSERT_TRUE(ovSnapOff != nullptr);
        ASSERT_TRUE(!overlaySnapOff.ProbeRunningForTest());
        auto emptyRect = [](const RECT& rc) { return rc.right - rc.left == 0 && rc.bottom - rc.top == 0; };
        ASSERT_TRUE(emptyRect(overlaySnapOff.HoverRect()));
        ::SendMessageW(ovSnapOff, WM_MOUSEMOVE, 0,
                       MAKELPARAM(onPaneButton.x - virtualRect.left, onPaneButton.y - virtualRect.top));
        ASSERT_TRUE(emptyRect(overlaySnapOff.HoverRect()));
        const short downDelta = static_cast<short>(-WHEEL_DELTA);
        ::SendMessageW(ovSnapOff, WM_MOUSEWHEEL, MAKEWPARAM(0, static_cast<WORD>(downDelta)),
                       MAKELPARAM(onPaneButton.x, onPaneButton.y));
        ASSERT_TRUE(emptyRect(overlaySnapOff.HoverRect()));
        ASSERT_TRUE(overlaySnapOff.IsActive());
        const LPARAM lpOff = MAKELPARAM(onPaneButton.x - virtualRect.left, onPaneButton.y - virtualRect.top);
        ::SendMessageW(ovSnapOff, WM_LBUTTONDOWN, MK_LBUTTON, lpOff);
        ::SendMessageW(ovSnapOff, WM_LBUTTONUP, 0, lpOff);
        PumpMessages(30);
        ASSERT_TRUE(!finishedSnapOff && overlaySnapOff.IsActive());
        const POINT dragA{paneRect.left + 10, paneRect.top + 10};
        const POINT dragB{dragA.x + 200, dragA.y + 120};
        const LPARAM lpA = MAKELPARAM(dragA.x - virtualRect.left, dragA.y - virtualRect.top);
        const LPARAM lpB = MAKELPARAM(dragB.x - virtualRect.left, dragB.y - virtualRect.top);
        ::SendMessageW(ovSnapOff, WM_LBUTTONDOWN, MK_LBUTTON, lpA);
        ::SendMessageW(ovSnapOff, WM_MOUSEMOVE, MK_LBUTTON, lpB);
        ::SendMessageW(ovSnapOff, WM_LBUTTONUP, 0, lpB);
        PumpMessages(30);
        ASSERT_TRUE(finishedSnapOff && resultSnapOff.accepted);
        ASSERT_TRUE(NearRect(resultSnapOff.screenRect, RECT{dragA.x, dragA.y, dragB.x, dragB.y}, 0));
        ASSERT_TRUE(overlaySnapOff.StickySnapTarget().active);
        ASSERT_TRUE(overlaySnapOff.StickySnapTarget().width == 100);
        ASSERT_TRUE(overlaySnapOff.StickySnapTarget().height == 40);
    }

    // UI Automation lives in the helper process: this process never maps UIAutomationCore.dll
    // because of the overlay (the test window's own provider side is not asserted here).

    ::DestroyWindow(win);
    ::UnregisterClassW(wc.lpszClassName, hInst);
}

// Reply deadline against a fake helper (pellic_fake_probe_helper.exe): in reply mode the
// overlapped named-pipe round trip lands at once; in sleep mode the helper never replies,
// so the first-reply timeout (4 s) must release the worker, terminate the helper and fall
// back to the Win32 child chain instead of blocking in ReadFile forever. Before the reply
// pipe was opened FILE_FLAG_OVERLAPPED the read blocked until the fake's 30 s sleep ended.
void TestElementProbeReplyTimeout(HINSTANCE hInst) {
    std::printf("Running TestElementProbeReplyTimeout...\n");
    wchar_t force[4]{};
    const bool forced = ::GetEnvironmentVariableW(L"PELLIC_FORCE_ELEMENT_TESTS", force, 4) == 1 &&
                        force[0] == L'1' && !pellic_test::IsCiRun();
    if (!forced && pellic_test::SkipInteractive()) {
        pellic_test::ReportSkip("element probe reply timeout");
        return;
    }
    const std::filesystem::path fakeExe = GetExeDir() / L"pellic_fake_probe_helper.exe";
    ASSERT_TRUE(::GetFileAttributesW(fakeExe.c_str()) != INVALID_FILE_ATTRIBUTES);

    WNDCLASSW wc{};
    wc.lpfnWndProc = ::DefWindowProcW;
    wc.hInstance = hInst;
    wc.lpszClassName = L"Pellic_ProbeTimeoutTest";
    wc.hbrBackground = reinterpret_cast<HBRUSH>(COLOR_WINDOW + 1);
    ::RegisterClassW(&wc);
    HWND win = ::CreateWindowExW(0, wc.lpszClassName, L"probe timeout", WS_POPUP | WS_VISIBLE, 120, 80, 700, 500,
                                 nullptr, nullptr, hInst, nullptr);
    ASSERT_TRUE(win != nullptr);
    HWND button = ::CreateWindowExW(0, L"BUTTON", L"OK", WS_CHILD | WS_VISIBLE | BS_PUSHBUTTON, 40, 40, 120, 44,
                                    win, reinterpret_cast<HMENU>(1), hInst, nullptr);
    ASSERT_TRUE(button != nullptr);
    HWND msgWnd = ::CreateWindowExW(0, wc.lpszClassName, L"msg", WS_POPUP, -3000, -3000, 10, 10,
                                    nullptr, nullptr, hInst, nullptr);
    ASSERT_TRUE(msgWnd != nullptr);
    PumpMessages(50);
    RECT buttonRect{};
    ::GetWindowRect(button, &buttonRect);
    const POINT pt{(buttonRect.left + buttonRect.right) / 2, (buttonRect.top + buttonRect.bottom) / 2};
    const std::vector<pellic::ElementRect> win32Chain = pellic::QueryWin32ChildChain(win, pt);
    ASSERT_TRUE(!win32Chain.empty() && NearRect(win32Chain.back().rect, buttonRect));

    auto runOnce = [&](const wchar_t* mode, DWORD budgetMs, pellic::ElementProbeResult& out) {
        ::SetEnvironmentVariableW(L"PELLIC_FAKE_PROBE_HELPER_MODE", mode);
        pellic::SetElementProbeHelperExeForTest(fakeExe.wstring());
        pellic::ElementProbe probe;
        const ULONGLONG t0 = ::GetTickCount64();
        ASSERT_TRUE(probe.Start(msgWnd, WM_APP + 50));
        probe.Request(win, pt);
        bool got = false;
        while (::GetTickCount64() - t0 < budgetMs) {
            PumpMessages(10);
            if (probe.TakeResult(out)) {
                got = true;
                break;
            }
        }
        const ULONGLONG elapsed = ::GetTickCount64() - t0;
        probe.Stop();
        std::printf("  mode=%ls got=%d elapsedMs=%llu elems=%d\n", mode, got ? 1 : 0,
                    static_cast<unsigned long long>(elapsed), static_cast<int>(out.elements.size()));
        return std::pair<bool, ULONGLONG>{got, elapsed};
    };

    // Reply mode: the named-pipe round trip itself works and is fast.
    pellic::ElementProbeResult res;
    auto [gotReply, elapsedReply] = runOnce(L"reply", 3000, res);
    ASSERT_TRUE(gotReply);
    ASSERT_TRUE(elapsedReply < 3000);
    ASSERT_TRUE(res.hwnd == win && res.elements.size() == 1 && !res.isInterim &&
                NearRect(res.elements[0].rect, RECT{pt.x - 5, pt.y - 5, pt.x + 5, pt.y + 5}, 0));

    // Sleep mode: no reply arrives. At ~400 ms the Win32 fallback is delivered
    // as an interim result without closing the helper; at the 4 s first-reply
    // deadline the helper is closed/terminated and the final (non-interim)
    // posted result is again the Win32 fallback chain.
    {
        ::SetEnvironmentVariableW(L"PELLIC_FAKE_PROBE_HELPER_MODE", L"sleep");
        pellic::SetElementProbeHelperExeForTest(fakeExe.wstring());
        pellic::ElementProbe probe;
        const ULONGLONG t0 = ::GetTickCount64();
        ASSERT_TRUE(probe.Start(msgWnd, WM_APP + 50));
        probe.Request(win, pt);
        pellic::ElementProbeResult interimRes;
        pellic::ElementProbeResult finalRes;
        ULONGLONG interimElapsed = 0;
        ULONGLONG finalElapsed = 0;
        while (::GetTickCount64() - t0 < 9000 && finalElapsed == 0) {
            PumpMessages(10);
            pellic::ElementProbeResult one;
            if (!probe.TakeResult(one)) {
                continue;
            }
            if (one.isInterim && interimElapsed == 0) {
                interimRes = std::move(one);
                interimElapsed = ::GetTickCount64() - t0;
            } else if (!one.isInterim) {
                finalRes = std::move(one);
                finalElapsed = ::GetTickCount64() - t0;
            }
        }
        std::printf("  mode=sleep interimMs=%llu finalMs=%llu\n",
                    static_cast<unsigned long long>(interimElapsed),
                    static_cast<unsigned long long>(finalElapsed));
        probe.Stop();
        ASSERT_TRUE(interimElapsed >= 250 && interimElapsed < 2000);
        ASSERT_TRUE(interimRes.hwnd == win && interimRes.elements.size() == win32Chain.size() &&
                    !interimRes.elements.empty() && NearRect(interimRes.elements.back().rect, buttonRect));
        ASSERT_TRUE(finalElapsed >= 3000 && finalElapsed < 8000);
        ASSERT_TRUE(finalRes.hwnd == win && finalRes.elements.size() == win32Chain.size() &&
                    !finalRes.elements.empty() && NearRect(finalRes.elements.back().rect, buttonRect));
    }

    ::SetEnvironmentVariableW(L"PELLIC_FAKE_PROBE_HELPER_MODE", nullptr);
    pellic::SetElementProbeHelperExeForTest((GetExeDir() / L"Pellic.exe").wstring());
    ::DestroyWindow(msgWnd);
    ::DestroyWindow(win);
    ::UnregisterClassW(wc.lpszClassName, hInst);
}

// Fast first answer: with the fake helper in slow-snapshot mode the real
// answer frame arrives at once and its snapshot frame lags 700 ms behind.
// The first result must be the real (non-snapshot) answer well before the
// snapshot; the snapshot frame follows as its own result.
void TestProbeFastAnswerBeforeSnapshot(HINSTANCE hInst) {
    std::printf("Running TestProbeFastAnswerBeforeSnapshot...\n");
    wchar_t force[4]{};
    const bool forced = ::GetEnvironmentVariableW(L"PELLIC_FORCE_ELEMENT_TESTS", force, 4) == 1 &&
                        force[0] == L'1' && !pellic_test::IsCiRun();
    if (!forced && pellic_test::SkipInteractive()) {
        pellic_test::ReportSkip("probe fast answer before snapshot");
        return;
    }
    const std::filesystem::path fakeExe = GetExeDir() / L"pellic_fake_probe_helper.exe";
    ASSERT_TRUE(::GetFileAttributesW(fakeExe.c_str()) != INVALID_FILE_ATTRIBUTES);
    WNDCLASSW wc{};
    wc.lpfnWndProc = ::DefWindowProcW;
    wc.hInstance = hInst;
    wc.lpszClassName = L"Pellic_FastAnswerTest";
    wc.hbrBackground = reinterpret_cast<HBRUSH>(COLOR_WINDOW + 1);
    ::RegisterClassW(&wc);
    HWND win = ::CreateWindowExW(0, wc.lpszClassName, L"fast answer", WS_POPUP | WS_VISIBLE, 120, 80, 700, 500,
                                 nullptr, nullptr, hInst, nullptr);
    HWND msgWnd = ::CreateWindowExW(0, wc.lpszClassName, L"msg", WS_POPUP, -3000, -3000, 10, 10,
                                    nullptr, nullptr, hInst, nullptr);
    ASSERT_TRUE(win != nullptr && msgWnd != nullptr);
    PumpMessages(50);
    const POINT pt{300, 300};
    ::SetEnvironmentVariableW(L"PELLIC_FAKE_PROBE_HELPER_MODE", L"slow-snapshot");
    pellic::SetElementProbeHelperExeForTest(fakeExe.wstring());
    pellic::ElementProbe probe;
    const ULONGLONG t0 = ::GetTickCount64();
    ASSERT_TRUE(probe.Start(msgWnd, WM_APP + 50));
    probe.Request(win, pt);
    pellic::ElementProbeResult first;
    pellic::ElementProbeResult snap;
    ULONGLONG firstAt = 0;
    ULONGLONG snapAt = 0;
    int resultsSeen = 0;
    while (::GetTickCount64() - t0 < 4000 && snapAt == 0) {
        PumpMessages(10);
        pellic::ElementProbeResult one;
        if (!probe.TakeResult(one)) {
            continue;
        }
        ++resultsSeen;
        if (one.isInterim) {
            continue;
        }
        if (one.isSnapshotFrame && snapAt == 0) {
            snap = std::move(one);
            snapAt = ::GetTickCount64() - t0;
        } else if (!one.isSnapshotFrame && firstAt == 0) {
            first = std::move(one);
            firstAt = ::GetTickCount64() - t0;
        }
    }
    std::printf("  fast-answer firstMs=%llu snapMs=%llu firstElems=%d snapEntries=%d results=%d\n",
                static_cast<unsigned long long>(firstAt), static_cast<unsigned long long>(snapAt),
                static_cast<int>(first.elements.size()), static_cast<int>(snap.snapshot.entries.size()),
                resultsSeen);
    probe.Stop();
    ::SetEnvironmentVariableW(L"PELLIC_FAKE_PROBE_HELPER_MODE", nullptr);
    pellic::SetElementProbeHelperExeForTest((GetExeDir() / L"Pellic.exe").wstring());
    ASSERT_TRUE(firstAt > 0 && firstAt < 1500);
    ASSERT_TRUE(!first.isSnapshotFrame && !first.elements.empty());
    ASSERT_TRUE(snapAt > firstAt + 300);
    ASSERT_TRUE(snap.isSnapshotFrame && snap.snapshot.entries.size() >= 2);
    ::DestroyWindow(msgWnd);
    ::DestroyWindow(win);
    ::UnregisterClassW(wc.lpszClassName, hInst);
}

// Shared window for the real-helper snapshot tests: outer window, child pane,
// child button inside the pane.
struct SnapshotTestWindow {
    WNDCLASSW wc{};
    HWND win = nullptr;
    HWND pane = nullptr;
    HWND button = nullptr;
    HWND msgWnd = nullptr;
    RECT paneRect{};
    RECT buttonRect{};
    POINT panePt{};
    POINT buttonPt{};
};
bool MakeSnapshotTestWindow(HINSTANCE hInst, const wchar_t* className, SnapshotTestWindow& out) {
    out.wc.lpfnWndProc = ::DefWindowProcW;
    out.wc.hInstance = hInst;
    out.wc.lpszClassName = className;
    out.wc.hbrBackground = reinterpret_cast<HBRUSH>(COLOR_WINDOW + 1);
    if (!::RegisterClassW(&out.wc)) {
        return false;
    }
    out.win = ::CreateWindowExW(0, className, L"snapshot test", WS_POPUP | WS_VISIBLE, 120, 80, 900, 600,
                                nullptr, nullptr, hInst, nullptr);
    out.pane = out.win ? ::CreateWindowExW(0, className, L"", WS_CHILD | WS_VISIBLE, 100, 100, 600, 360,
                                           out.win, reinterpret_cast<HMENU>(2), hInst, nullptr)
                       : nullptr;
    out.button = out.pane ? ::CreateWindowExW(0, L"BUTTON", L"OK", WS_CHILD | WS_VISIBLE | BS_PUSHBUTTON,
                                              40, 40, 120, 44, out.pane, reinterpret_cast<HMENU>(3), hInst,
                                              nullptr)
                          : nullptr;
    out.msgWnd = out.win ? ::CreateWindowExW(0, className, L"msg", WS_POPUP, -3000, -3000, 10, 10, nullptr,
                                             nullptr, hInst, nullptr)
                         : nullptr;
    if (!out.win || !out.pane || !out.button || !out.msgWnd) {
        return false;
    }
    PumpMessages(50);
    ::GetWindowRect(out.pane, &out.paneRect);
    ::GetWindowRect(out.button, &out.buttonRect);
    out.panePt = POINT{out.paneRect.left + 400, out.paneRect.top + 250};
    out.buttonPt = POINT{(out.buttonRect.left + out.buttonRect.right) / 2,
                         (out.buttonRect.top + out.buttonRect.bottom) / 2};
    return true;
}
void DestroySnapshotTestWindow(SnapshotTestWindow& w) {
    if (w.msgWnd) ::DestroyWindow(w.msgWnd);
    if (w.win) ::DestroyWindow(w.win);
    ::UnregisterClassW(w.wc.lpszClassName, w.wc.hInstance);
}
bool ForceElementTests() {
    wchar_t force[4]{};
    return ::GetEnvironmentVariableW(L"PELLIC_FORCE_ELEMENT_TESTS", force, 4) == 1 && force[0] == L'1' &&
           !pellic_test::IsCiRun();
}

// Slow FindAll keeps its entries: with the snapshot budget forced to 0 ms the
// anchor walk's first FindAll already overruns it, but the fetched array must
// still yield its nearest entries in the snapshot frame (not anchor-only).
void TestSnapshotBudgetKeepsEntries(HINSTANCE hInst) {
    std::printf("Running TestSnapshotBudgetKeepsEntries...\n");
    if (!ForceElementTests() && pellic_test::SkipInteractive()) {
        pellic_test::ReportSkip("snapshot budget keeps entries");
        return;
    }
    SnapshotTestWindow w;
    ASSERT_TRUE(MakeSnapshotTestWindow(hInst, L"Pellic_SnapBudgetTest", w));
    pellic::SetElementProbeHelperExeForTest((GetExeDir() / L"Pellic.exe").wstring());
    ::SetEnvironmentVariableW(L"PELLIC_ELEMENT_PROBE_SNAPSHOT_BUDGET_MS", L"0");
    pellic::ElementProbe probe;
    const ULONGLONG t0 = ::GetTickCount64();
    ASSERT_TRUE(probe.Start(w.msgWnd, WM_APP + 50));
    probe.Request(w.win, w.panePt);
    pellic::ElementProbeResult snap;
    bool gotSnap = false;
    while (::GetTickCount64() - t0 < 12000 && !gotSnap) {
        PumpMessages(10);
        pellic::ElementProbeResult one;
        if (!probe.TakeResult(one)) {
            continue;
        }
        if (one.isSnapshotFrame) {
            snap = std::move(one);
            gotSnap = true;
        }
    }
    std::printf("  snap-budget gotSnap=%d entries=%d\n", gotSnap ? 1 : 0,
                static_cast<int>(snap.snapshot.entries.size()));
    probe.Stop();
    ::SetEnvironmentVariableW(L"PELLIC_ELEMENT_PROBE_SNAPSHOT_BUDGET_MS", nullptr);
    ASSERT_TRUE(gotSnap);
    ASSERT_TRUE(snap.snapshot.entries.size() >= 2);
    // With no budget left every nested container stays unexpanded: each listed region must
    // say so, and a point inside one must not resolve to the region itself.
    int unexpanded = 0;
    for (size_t i = 1; i < snap.snapshot.entries.size(); ++i) {
        const pellic::SnapshotEntry& e = snap.snapshot.entries[i];
        if (!pellic::IsRegionElementKind(e.kind)) {
            continue;
        }
        ++unexpanded;
        ASSERT_TRUE(e.frontier);
        const POINT inside{(e.rect.left + e.rect.right) / 2, (e.rect.top + e.rect.bottom) / 2};
        ASSERT_TRUE(pellic::FindSnapshotEntryAt(snap.snapshot, inside) < 0);
    }
    ASSERT_TRUE(unexpanded > 0);
    DestroySnapshotTestWindow(w);
}

// Interruption: with the snapshot walk artificially slowed (env sleep), a new
// real request issued during the walk gets its answer without waiting for the
// walk to finish.
void TestSnapshotWalkInterruptedByRequest(HINSTANCE hInst) {
    std::printf("Running TestSnapshotWalkInterruptedByRequest...\n");
    if (!ForceElementTests() && pellic_test::SkipInteractive()) {
        pellic_test::ReportSkip("snapshot walk interruption");
        return;
    }
    SnapshotTestWindow w;
    ASSERT_TRUE(MakeSnapshotTestWindow(hInst, L"Pellic_SnapInterruptTest", w));
    pellic::SetElementProbeHelperExeForTest((GetExeDir() / L"Pellic.exe").wstring());
    ::SetEnvironmentVariableW(L"PELLIC_ELEMENT_PROBE_SNAPSHOT_SLEEP_MS", L"1500");
    pellic::ElementProbe probe;
    const ULONGLONG t0 = ::GetTickCount64();
    ASSERT_TRUE(probe.Start(w.msgWnd, WM_APP + 50));
    probe.Request(w.win, w.panePt);
    ULONGLONG firstAt = 0;
    ULONGLONG secondAt = 0;
    ULONGLONG secondRequestedAt = 0;
    pellic::ElementProbeResult second;
    while (::GetTickCount64() - t0 < 8000 && secondAt == 0) {
        PumpMessages(10);
        pellic::ElementProbeResult one;
        if (!probe.TakeResult(one)) {
            continue;
        }
        if (one.isSnapshotFrame || one.isInterim || one.isEarlyAnswer || one.isPartialAnswer) {
            continue;
        }
        if (firstAt == 0) {
            firstAt = ::GetTickCount64() - t0;
            secondRequestedAt = ::GetTickCount64();
            probe.Request(w.win, w.buttonPt);
        } else {
            second = std::move(one);
            secondAt = ::GetTickCount64() - t0;
        }
    }
    const ULONGLONG secondWait = secondAt && secondRequestedAt ? secondAt - (secondRequestedAt - t0) : 0;
    std::printf("  snap-interrupt firstMs=%llu secondMs=%llu secondWaitMs=%llu elems=%d\n",
                static_cast<unsigned long long>(firstAt), static_cast<unsigned long long>(secondAt),
                static_cast<unsigned long long>(secondWait), static_cast<int>(second.elements.size()));
    probe.Stop();
    ::SetEnvironmentVariableW(L"PELLIC_ELEMENT_PROBE_SNAPSHOT_SLEEP_MS", nullptr);
    ASSERT_TRUE(firstAt > 0);
    ASSERT_TRUE(secondAt > 0 && secondWait < 1200);
    ASSERT_TRUE(!second.elements.empty());
    DestroySnapshotTestWindow(w);
}

// Late snapshot must not move a still highlight: the snapshot frame is stored
// (a later move resolves from it) but injecting it changes nothing on screen.
void TestLateSnapshotDoesNotMoveHighlight(HINSTANCE hInst) {
    std::printf("Running TestLateSnapshotDoesNotMoveHighlight...\n");
    const RECT screenRect{0, 0, 800, 600};
    const RECT contentRect{0, 60, 800, 600};
    const RECT innerRect{200, 200, 600, 500};
    pellic::ImageBuffer desktop = pellic::ImageBuffer::Create(800, 600);
    ASSERT_TRUE(!desktop.Empty());
    HWND appWin = ::CreateWindowExW(0, L"STATIC", L"late-snapshot-app", WS_POPUP, 0, 0, 800, 600,
                                    nullptr, nullptr, hInst, nullptr);
    ASSERT_TRUE(appWin != nullptr);
    pellic::SetElementProbeHelperExeForTest((GetExeDir() / L"no_such_probe_helper.exe").wstring());
    std::vector<pellic::WindowSnapRect> windows = {{appWin, screenRect}};
    const POINT start{300, 300};
    pellic::CaptureOverlay overlay;
    overlay.SetInitialCursorPointForTest(start);
    bool finished = false;
    ASSERT_TRUE(overlay.Start(hInst, nullptr, desktop, screenRect, windows,
                              [&](pellic::CaptureResult) { finished = true; }));
    HWND ov = overlay.Handle();
    ASSERT_TRUE(ov != nullptr && overlay.ProbeRunningForTest());
    pellic::ElementProbeResult answer;
    answer.hwnd = appWin;
    answer.point = start;
    answer.elements.push_back(pellic::ElementRect{contentRect, pellic::ElementKind::Document});
    answer.elements.push_back(pellic::ElementRect{RECT{start.x - 20, start.y - 10, start.x + 20, start.y + 10},
                                                  pellic::ElementKind::Text});
    ASSERT_TRUE(overlay.InjectProbeResultForTest(answer));
    const auto sameRect = [](const RECT& a, const RECT& b) { return ::EqualRect(&a, &b) != FALSE; };
    ASSERT_TRUE(sameRect(overlay.HoverRect(), contentRect));
    // The late snapshot frame for that answer: stored, not applied.
    pellic::ElementProbeResult snapFrame;
    snapFrame.isSnapshotFrame = true;
    snapFrame.hwnd = appWin;
    snapFrame.point = start;
    snapFrame.snapshot.anchorPath.push_back(
        pellic::ElementRect{contentRect, pellic::ElementKind::Document});
    snapFrame.snapshot.entries.push_back(
        pellic::SnapshotEntry{contentRect, pellic::ElementKind::Document, -1});
    snapFrame.snapshot.entries.push_back(pellic::SnapshotEntry{innerRect, pellic::ElementKind::Pane, 0});
    ASSERT_TRUE(!overlay.InjectProbeResultForTest(snapFrame));
    ASSERT_TRUE(sameRect(overlay.HoverRect(), contentRect));
    // The next move resolves locally from the stored snapshot.
    ::SendMessageW(ov, WM_MOUSEMOVE, 0, MAKELPARAM(start.x + 10, start.y));
    ASSERT_TRUE(sameRect(overlay.HoverRect(), innerRect));
    overlay.Cancel();
    PumpMessages(30);
    ASSERT_TRUE(finished && !overlay.IsActive());
    ::DestroyWindow(appWin);
    pellic::SetElementProbeHelperExeForTest((GetExeDir() / L"Pellic.exe").wstring());
}

// Slow accLocation provider: with PELLIC_ELEMENT_PROBE_ACCLOC_DELAY_MS every
// MSAA rectangle query sleeps 40 ms in the helper. The first answer must not
// scale as levels x delay: a Chromium-class window answers from the UIA
// descent without any accLocation walk, and any other window abandons the
// MSAA chain at the slow-rectangle cutoff (2 calls) and answers from the
// descent. Asserted on the reported source and rectangle-call count, not on
// absolute timing. A foreign topmost cover keeps the global point lookup
// from answering instead (it would return the cover and fail its walk).
void TestSlowRectFirstAnswer(HINSTANCE hInst, const wchar_t* className, const wchar_t* label) {
    std::printf("Running TestSlowRectFirstAnswer (%ls)...\n", label);
    wchar_t force[4]{};
    const bool forced = ::GetEnvironmentVariableW(L"PELLIC_FORCE_ELEMENT_TESTS", force, 4) == 1 &&
                        force[0] == L'1' && !pellic_test::IsCiRun();
    if (!forced && pellic_test::SkipInteractive()) {
        pellic_test::ReportSkip("slow-rect first answer");
        return;
    }
    WNDCLASSW wc{};
    wc.lpfnWndProc = ::DefWindowProcW;
    wc.hInstance = hInst;
    wc.lpszClassName = className;
    wc.hbrBackground = reinterpret_cast<HBRUSH>(COLOR_WINDOW + 1);
    ::RegisterClassW(&wc);
    HWND win = ::CreateWindowExW(0, className, L"slow rect", WS_POPUP | WS_VISIBLE, 120, 80, 900, 600,
                                 nullptr, nullptr, hInst, nullptr);
    ASSERT_TRUE(win != nullptr);
    HWND pane = ::CreateWindowExW(0, className, L"", WS_CHILD | WS_VISIBLE, 100, 100, 600, 360,
                                  win, reinterpret_cast<HMENU>(2), hInst, nullptr);
    ASSERT_TRUE(pane != nullptr);
    HWND paneButton = ::CreateWindowExW(0, L"BUTTON", L"In", WS_CHILD | WS_VISIBLE | BS_PUSHBUTTON,
                                        480, 280, 100, 40, pane, reinterpret_cast<HMENU>(3), hInst, nullptr);
    ASSERT_TRUE(paneButton != nullptr);
    HWND msgWnd = ::CreateWindowExW(0, className, L"msg", WS_POPUP, -3000, -3000, 10, 10,
                                    nullptr, nullptr, hInst, nullptr);
    ASSERT_TRUE(msgWnd != nullptr);
    RECT winRect{}, paneRect{}, paneButtonRect{};
    ::GetWindowRect(win, &winRect);
    ::GetWindowRect(pane, &paneRect);
    ::GetWindowRect(paneButton, &paneButtonRect);
    const POINT pt{(paneButtonRect.left + paneButtonRect.right) / 2,
                   (paneButtonRect.top + paneButtonRect.bottom) / 2};
    HWND cover = ::CreateWindowExW(WS_EX_TOPMOST | WS_EX_TOOLWINDOW, className, L"cover",
                                   WS_POPUP | WS_VISIBLE, winRect.left, winRect.top,
                                   winRect.right - winRect.left, winRect.bottom - winRect.top,
                                   nullptr, nullptr, hInst, nullptr);
    ASSERT_TRUE(cover != nullptr);
    ::SetWindowPos(cover, HWND_TOPMOST, winRect.left, winRect.top,
                   winRect.right - winRect.left, winRect.bottom - winRect.top, SWP_SHOWWINDOW);
    PumpMessages(50);

    pellic::SetElementProbeHelperExeForTest((GetExeDir() / L"Pellic.exe").wstring());
    ::SetEnvironmentVariableW(L"PELLIC_ELEMENT_PROBE_ACCLOC_DELAY_MS", L"40");
    pellic::ElementProbe probe;
    ASSERT_TRUE(probe.Start(msgWnd, WM_APP + 50));
    const ULONGLONG t0 = ::GetTickCount64();
    probe.Request(win, pt);
    pellic::ElementProbeResult answer;
    bool found = false;
    while (::GetTickCount64() - t0 < 8000) {
        PumpMessages(10);
        pellic::ElementProbeResult one;
        if (!probe.TakeResult(one) || one.isSnapshotFrame || one.isInterim || one.isPrefetch ||
            one.isEarlyAnswer || one.isPartialAnswer) {
            continue;
        }
        if (one.source == 0) {
            continue;  // tray-side Win32 fallback (no helper answer yet)
        }
        answer = std::move(one);
        found = true;
        break;
    }
    const ULONGLONG elapsed = ::GetTickCount64() - t0;
    std::printf("  slow-rect %ls: elapsedMs=%llu source=%u levels=%d rectCalls=%u rectMs=%u\n",
                label, static_cast<unsigned long long>(elapsed), answer.source,
                static_cast<int>(answer.elements.size()), answer.rectQueryCalls, answer.rectQueryMs);
    probe.Stop();
    ::SetEnvironmentVariableW(L"PELLIC_ELEMENT_PROBE_ACCLOC_DELAY_MS", nullptr);
    ASSERT_TRUE(found);
    // Source 3 = UIA descent. The old MSAA-first order answered source 1 here
    // (Chromium) or paid levels x 40 ms of accLocation before settling.
    ASSERT_TRUE(answer.source == 3);
    ASSERT_TRUE(answer.rectQueryCalls <= 16);
    bool hasPane = false;
    bool hasButton = false;
    for (const pellic::ElementRect& el : answer.elements) {
        hasPane = hasPane || NearRect(el.rect, paneRect);
        hasButton = hasButton || NearRect(el.rect, paneButtonRect);
    }
    ASSERT_TRUE(hasPane);
    ASSERT_TRUE(hasButton);
    ::DestroyWindow(cover);
    ::DestroyWindow(msgWnd);
    ::DestroyWindow(win);
    PumpMessages(30);
}

// Preliminary descent answers from the real helper, driven by the injected
// per-call descent delay (PELLIC_ELEMENT_PROBE_DESCENT_DELAY_MS /
// _PER_CHILD_MS). Early: three nested large panes prove the default after
// three FindAll calls, before the deeper levels are walked. Partial: only
// two large levels precede a wide level whose call blocks past the 300 ms
// watcher deadline, so the published prefix answers first. Both assert
// ordering (preliminary before complete) and that the default rectangle of
// the preliminary equals the complete answer's -- no absolute timings.
void TestDescentPreliminaryAnswers(HINSTANCE hInst) {
    std::printf("Running TestDescentPreliminaryAnswers...\n");
    wchar_t force[4]{};
    const bool forced = ::GetEnvironmentVariableW(L"PELLIC_FORCE_ELEMENT_TESTS", force, 4) == 1 &&
                        force[0] == L'1' && !pellic_test::IsCiRun();
    if (!forced && pellic_test::SkipInteractive()) {
        pellic_test::ReportSkip("descent preliminary answers");
        return;
    }
    const RECT virtualRect{::GetSystemMetrics(SM_XVIRTUALSCREEN), ::GetSystemMetrics(SM_YVIRTUALSCREEN),
                           ::GetSystemMetrics(SM_XVIRTUALSCREEN) + ::GetSystemMetrics(SM_CXVIRTUALSCREEN),
                           ::GetSystemMetrics(SM_YVIRTUALSCREEN) + ::GetSystemMetrics(SM_CYVIRTUALSCREEN)};
    const auto defaultRectOf = [&](HWND win, const pellic::ElementProbeResult& res) {
        const int minSize = pellic::MinElementSizePx(::GetDpiForWindow(win));
        const auto chain = pellic::BuildElementChainLevels(res.elements.empty() ? RECT{} : [&] {
            RECT wr{};
            ::GetWindowRect(win, &wr);
            return wr;
        }(), res.elements, virtualRect, minSize, true);
        return pellic::RectForLevelsUp(chain, pellic::DefaultLevelsUp(chain, res.point));
    };
    const auto runScenario = [&](HWND win, HWND cover, POINT pt, const wchar_t* perCall,
                                 const wchar_t* perChild, bool expectEarly) {
        pellic::SetElementProbeHelperExeForTest((GetExeDir() / L"Pellic.exe").wstring());
        ::SetEnvironmentVariableW(L"PELLIC_ELEMENT_PROBE_DESCENT_DELAY_MS", perCall);
        ::SetEnvironmentVariableW(L"PELLIC_ELEMENT_PROBE_DESCENT_DELAY_PER_CHILD_MS", perChild);
        // The early scenario disables the partial watcher: on a slow harness
        // each real FindAll can outlast the 300 ms partial deadline, which
        // would (correctly) answer partial first and mask the early path.
        ::SetEnvironmentVariableW(L"PELLIC_ELEMENT_PROBE_NO_PARTIAL_WATCHER", expectEarly ? L"1" : nullptr);
        HWND msgWnd = ::CreateWindowExW(0, L"Chrome_WidgetWin_Prelim", L"msg", WS_POPUP, -3000, -3000, 10,
                                        10, nullptr, nullptr, hInst, nullptr);
        ASSERT_TRUE(msgWnd != nullptr);
        pellic::ElementProbe probe;
        pellic::ElementProbeResult preliminary;
        pellic::ElementProbeResult complete;
        bool gotPrelim = false;
        bool gotComplete = false;
        int prelimCount = 0;
        ASSERT_TRUE(probe.Start(msgWnd, WM_APP + 50));
        const ULONGLONG t0 = ::GetTickCount64();
        probe.Request(win, pt);
        while (::GetTickCount64() - t0 < 9000 && !gotComplete) {
            PumpMessages(5);
            pellic::ElementProbeResult one;
            if (!probe.TakeResult(one)) {
                continue;
            }
            std::printf("    result at=%llu snap=%d interim=%d early=%d partial=%d source=%u elems=%d calls=%u\n",
                        static_cast<unsigned long long>(::GetTickCount64() - t0),
                        one.isSnapshotFrame ? 1 : 0, one.isInterim ? 1 : 0, one.isEarlyAnswer ? 1 : 0,
                        one.isPartialAnswer ? 1 : 0, one.source, static_cast<int>(one.elements.size()),
                        one.rectQueryCalls);
            if (one.isSnapshotFrame || one.isInterim || one.isPrefetch || one.isPrefetchEnd) {
                continue;
            }
            if (one.isEarlyAnswer || one.isPartialAnswer) {
                if (!gotPrelim) {
                    preliminary = one;
                }
                gotPrelim = true;
                ++prelimCount;
                continue;
            }
            if (one.source == 0) {
                continue;  // tray-side Win32 fallback
            }
            complete = std::move(one);
            gotComplete = true;
        }
        const ULONGLONG elapsed = ::GetTickCount64() - t0;
        const auto dumpElems = [](const wchar_t* tag, const pellic::ElementProbeResult& r) {
            for (size_t i = 0; i < r.elements.size(); ++i) {
                const RECT& rc = r.elements[i].rect;
                std::printf("    %ls elem%zu [%ld,%ld,%ld,%ld] kind=%d\n", tag, i, rc.left, rc.top, rc.right,
                            rc.bottom, static_cast<int>(r.elements[i].kind));
            }
        };
        dumpElems(L"prelim", preliminary);
        dumpElems(L"complete", complete);
        std::printf("  prelim scenario: elapsedMs=%llu prelim=%d early=%d partial=%d count=%d "
                    "prelimElems=%d completeElems=%d prelimCalls=%u completeCalls=%u source=%u\n",
                    static_cast<unsigned long long>(elapsed), gotPrelim ? 1 : 0,
                    preliminary.isEarlyAnswer ? 1 : 0, preliminary.isPartialAnswer ? 1 : 0, prelimCount,
                    static_cast<int>(preliminary.elements.size()),
                    static_cast<int>(complete.elements.size()), preliminary.rectQueryCalls,
                    complete.rectQueryCalls, complete.source);
        probe.Stop();
        ::DestroyWindow(msgWnd);
        ::SetEnvironmentVariableW(L"PELLIC_ELEMENT_PROBE_DESCENT_DELAY_MS", nullptr);
        ::SetEnvironmentVariableW(L"PELLIC_ELEMENT_PROBE_DESCENT_DELAY_PER_CHILD_MS", nullptr);
        ::SetEnvironmentVariableW(L"PELLIC_ELEMENT_PROBE_NO_PARTIAL_WATCHER", nullptr);
        ASSERT_TRUE(gotPrelim);
        ASSERT_TRUE(gotComplete);
        ASSERT_TRUE(prelimCount == 1);
        ASSERT_TRUE(preliminary.isEarlyAnswer == expectEarly);
        ASSERT_TRUE(preliminary.isPartialAnswer == !expectEarly);
        ASSERT_TRUE(complete.source == 3);  // both scenarios answer from the descent
        if (expectEarly) {
            // The early frame fired mid-descent, after the three calls that
            // reached the third large pane; the complete answer may add the
            // button level (on a fast machine) or stop at the same prefix
            // (the query deadline truncates the walk on a slow one) -- the
            // default rectangle equality below is the invariant either way.
            ASSERT_TRUE(preliminary.rectQueryCalls <= 3);
            ASSERT_TRUE(preliminary.rectQueryCalls <= complete.rectQueryCalls);
        } else {
            ASSERT_TRUE(preliminary.elements.size() < complete.elements.size());
        }
        const RECT prelimDefault = defaultRectOf(win, preliminary);
        const RECT completeDefault = defaultRectOf(win, complete);
        ASSERT_TRUE(::EqualRect(&prelimDefault, &completeDefault) != FALSE);
        (void)cover;
    };

    WNDCLASSW wc{};
    wc.lpfnWndProc = ::DefWindowProcW;
    wc.hInstance = hInst;
    wc.lpszClassName = L"Chrome_WidgetWin_Prelim";
    wc.hbrBackground = reinterpret_cast<HBRUSH>(COLOR_WINDOW + 1);
    ::RegisterClassW(&wc);

    // Early scenario: window -> pane -> pane -> pane -> button, one
    // containing child per level, 25 ms of injected delay per descent call.
    {
        HWND win = ::CreateWindowExW(0, wc.lpszClassName, L"prelim early", WS_POPUP | WS_VISIBLE, 120, 80,
                                     900, 600, nullptr, nullptr, hInst, nullptr);
        ASSERT_TRUE(win != nullptr);
        HWND p1 = ::CreateWindowExW(0, wc.lpszClassName, L"", WS_CHILD | WS_VISIBLE, 20, 20, 860, 560, win,
                                    reinterpret_cast<HMENU>(11), hInst, nullptr);
        HWND p2 = ::CreateWindowExW(0, wc.lpszClassName, L"", WS_CHILD | WS_VISIBLE, 20, 20, 820, 520, p1,
                                    reinterpret_cast<HMENU>(12), hInst, nullptr);
        HWND p3 = ::CreateWindowExW(0, wc.lpszClassName, L"", WS_CHILD | WS_VISIBLE, 20, 20, 780, 480, p2,
                                    reinterpret_cast<HMENU>(13), hInst, nullptr);
        HWND btn = ::CreateWindowExW(0, L"BUTTON", L"In", WS_CHILD | WS_VISIBLE | BS_PUSHBUTTON, 300, 250,
                                     120, 40, p3, reinterpret_cast<HMENU>(14), hInst, nullptr);
        ASSERT_TRUE(p1 && p2 && p3 && btn);
        RECT winRect{}, btnRect{};
        ::GetWindowRect(win, &winRect);
        ::GetWindowRect(btn, &btnRect);
        const POINT pt{(btnRect.left + btnRect.right) / 2, (btnRect.top + btnRect.bottom) / 2};
        HWND cover = ::CreateWindowExW(WS_EX_TOPMOST | WS_EX_TOOLWINDOW, wc.lpszClassName, L"cover",
                                       WS_POPUP | WS_VISIBLE, winRect.left, winRect.top,
                                       winRect.right - winRect.left, winRect.bottom - winRect.top, nullptr,
                                       nullptr, hInst, nullptr);
        ASSERT_TRUE(cover != nullptr);
        ::SetWindowPos(cover, HWND_TOPMOST, winRect.left, winRect.top, winRect.right - winRect.left,
                       winRect.bottom - winRect.top, SWP_SHOWWINDOW);
        PumpMessages(50);
        runScenario(win, cover, pt, L"25", L"0", true);
        ::DestroyWindow(cover);
        ::DestroyWindow(win);
        PumpMessages(30);
    }

    // Partial scenario: window -> large pane -> small panel (below the
    // minimum size, so the pane stays the default) -> target button among
    // 8 siblings. The injected 60 ms per child blocks the panel's FindAll
    // call for ~540 ms; the watcher answers with the published prefix
    // (pane, then pane+panel) while that call is still in flight. The
    // complete descent still settles on the button (a control leaf), so
    // the answer comes from the descent itself.
    {
        HWND win = ::CreateWindowExW(0, wc.lpszClassName, L"prelim partial", WS_POPUP | WS_VISIBLE, 120, 80,
                                     900, 600, nullptr, nullptr, hInst, nullptr);
        ASSERT_TRUE(win != nullptr);
        HWND pane = ::CreateWindowExW(0, wc.lpszClassName, L"", WS_CHILD | WS_VISIBLE, 20, 20, 860, 560,
                                      win, reinterpret_cast<HMENU>(21), hInst, nullptr);
        HWND panel = ::CreateWindowExW(0, wc.lpszClassName, L"", WS_CHILD | WS_VISIBLE, 100, 100, 200, 100,
                                       pane, reinterpret_cast<HMENU>(22), hInst, nullptr);
        ASSERT_TRUE(pane && panel);
        HWND target = ::CreateWindowExW(0, L"BUTTON", L"Target", WS_CHILD | WS_VISIBLE | BS_PUSHBUTTON, 30,
                                        30, 120, 40, panel, reinterpret_cast<HMENU>(100), hInst, nullptr);
        ASSERT_TRUE(target != nullptr);
        for (int i = 0; i < 8; ++i) {
            HWND sib = ::CreateWindowExW(0, L"BUTTON", L"", WS_CHILD | WS_VISIBLE | BS_PUSHBUTTON,
                                         10 + i * 22, 75, 20, 20, panel,
                                         reinterpret_cast<HMENU>(static_cast<INT_PTR>(200 + i)), hInst,
                                         nullptr);
            ASSERT_TRUE(sib != nullptr);
        }
        RECT winRect{}, btnRect{};
        ::GetWindowRect(win, &winRect);
        ::GetWindowRect(target, &btnRect);
        const POINT pt{(btnRect.left + btnRect.right) / 2, (btnRect.top + btnRect.bottom) / 2};
        HWND cover = ::CreateWindowExW(WS_EX_TOPMOST | WS_EX_TOOLWINDOW, wc.lpszClassName, L"cover",
                                       WS_POPUP | WS_VISIBLE, winRect.left, winRect.top,
                                       winRect.right - winRect.left, winRect.bottom - winRect.top, nullptr,
                                       nullptr, hInst, nullptr);
        ASSERT_TRUE(cover != nullptr);
        ::SetWindowPos(cover, HWND_TOPMOST, winRect.left, winRect.top, winRect.right - winRect.left,
                       winRect.bottom - winRect.top, SWP_SHOWWINDOW);
        PumpMessages(50);
        runScenario(win, cover, pt, L"0", L"60", false);
        ::DestroyWindow(cover);
        ::DestroyWindow(win);
        PumpMessages(30);
    }
}

// Reveal preparation: while the overlay is still hidden waiting for the first
// answer, Start has already rendered the size pill (the GDI+ font path paid
// while hidden), and injecting that answer reveals a visible window whose
// first frame is the element level. Deterministic: pill state and hover
// rectangle, no timing thresholds beyond a sanity bound on the inject call.
void TestRevealPreparedFirstFrame(HINSTANCE hInst) {
    std::printf("Running TestRevealPreparedFirstFrame...\n");
    const RECT screenRect{0, 0, 800, 600};
    const RECT contentRect{0, 60, 800, 600};
    pellic::ImageBuffer desktop = pellic::ImageBuffer::Create(800, 600);
    ASSERT_TRUE(!desktop.Empty());
    HWND appWin = ::CreateWindowExW(0, L"STATIC", L"reveal-prep-app", WS_POPUP, 0, 0, 800, 600,
                                    nullptr, nullptr, hInst, nullptr);
    ASSERT_TRUE(appWin != nullptr);
    pellic::SetElementProbeHelperExeForTest((GetExeDir() / L"no_such_probe_helper.exe").wstring());
    std::vector<pellic::WindowSnapRect> windows = {{appWin, screenRect}};
    const POINT start{300, 300};
    pellic::CaptureOverlay overlay;
    overlay.SetInitialCursorPointForTest(start);
    bool finished = false;
    ASSERT_TRUE(overlay.Start(hInst, nullptr, desktop, screenRect, windows,
                              [&](pellic::CaptureResult) { finished = true; }));
    HWND ov = overlay.Handle();
    ASSERT_TRUE(ov != nullptr && overlay.AwaitingRevealForTest());
    ASSERT_TRUE(!::IsWindowVisible(ov));
    // Prepared while hidden, before any answer arrived.
    ASSERT_TRUE(overlay.PillWarmedForTest());
    pellic::ElementProbeResult answer;
    answer.hwnd = appWin;
    answer.point = start;
    answer.source = 3;
    answer.rectQueryCalls = 3;
    answer.elements.push_back(pellic::ElementRect{contentRect, pellic::ElementKind::Document});
    answer.elements.push_back(pellic::ElementRect{RECT{start.x - 20, start.y - 10, start.x + 20, start.y + 10},
                                                  pellic::ElementKind::Text});
    const ULONGLONG t0 = ::GetTickCount64();
    ASSERT_TRUE(overlay.InjectProbeResultForTest(answer));
    const ULONGLONG injectMs = ::GetTickCount64() - t0;
    std::printf("  reveal-prep injectMs=%llu\n", static_cast<unsigned long long>(injectMs));
    ASSERT_TRUE(injectMs < 2000);
    ASSERT_TRUE(overlay.IsRevealedForTest());
    ASSERT_TRUE(::IsWindowVisible(ov) != FALSE);
    ASSERT_TRUE(overlay.FirstPaintDoneForTest());
    // First visible frame is the element level (the content area), not the window.
    const RECT hoverNow = overlay.HoverRect();
    ASSERT_TRUE(::EqualRect(&hoverNow, &contentRect) != FALSE);
    overlay.Cancel();
    PumpMessages(30);
    ASSERT_TRUE(finished && !overlay.IsActive());
    ::DestroyWindow(appWin);
    pellic::SetElementProbeHelperExeForTest((GetExeDir() / L"Pellic.exe").wstring());
}

// Preliminary answers (early/partial descent prefixes): the first visible
// frame is already the region-level highlight, an interim Win32 fallback
// never overwrites it, and the following complete answer does not move it
// (early: the default was proven fixed) -- while a partial may still refine
// it to a narrower region. Deterministic injected results, no helper.
void TestPreliminaryFirstFrame(HINSTANCE hInst) {
    std::printf("Running TestPreliminaryFirstFrame...\n");
    const RECT screenRect{0, 0, 800, 600};
    const RECT docRect{0, 60, 800, 600};
    const RECT groupRect{40, 100, 760, 560};
    const RECT paneRect{100, 140, 700, 520};
    const RECT buttonRect{250, 250, 400, 400};
    const auto sameRect = [](const RECT& a, const RECT& b) { return ::EqualRect(&a, &b) != FALSE; };

    // Early: three large levels prove the default; the complete answer adds
    // the button below it and must not move the visible highlight.
    {
        pellic::ImageBuffer desktop = pellic::ImageBuffer::Create(800, 600);
        ASSERT_TRUE(!desktop.Empty());
        HWND appWin = ::CreateWindowExW(0, L"STATIC", L"prelim-early-app", WS_POPUP, 0, 0, 800, 600,
                                        nullptr, nullptr, hInst, nullptr);
        ASSERT_TRUE(appWin != nullptr);
        pellic::SetElementProbeHelperExeForTest((GetExeDir() / L"no_such_probe_helper.exe").wstring());
        const POINT start{300, 300};
        pellic::CaptureOverlay overlay;
        overlay.SetInitialCursorPointForTest(start);
        bool finished = false;
        ASSERT_TRUE(overlay.Start(hInst, nullptr, desktop, screenRect, {{appWin, screenRect}},
                                  [&](pellic::CaptureResult) { finished = true; }));
        ASSERT_TRUE(overlay.AwaitingRevealForTest());
        ASSERT_TRUE(!::IsWindowVisible(overlay.Handle()));

        pellic::ElementProbeResult early;
        early.hwnd = appWin;
        early.point = start;
        early.isEarlyAnswer = true;
        early.source = 3;
        early.elements = {{docRect, pellic::ElementKind::Document},
                          {groupRect, pellic::ElementKind::Group},
                          {paneRect, pellic::ElementKind::Pane}};
        ASSERT_TRUE(overlay.InjectProbeResultForTest(early));
        ASSERT_TRUE(overlay.IsRevealedForTest());
        ASSERT_TRUE(::IsWindowVisible(overlay.Handle()) != FALSE);
        ASSERT_TRUE(overlay.FirstFrameKindForTest() == 1);  // early
        ASSERT_TRUE(sameRect(overlay.HoverRect(), paneRect));

        // The Win32 interim (whole window only) must not overwrite the prefix.
        pellic::ElementProbeResult interim;
        interim.hwnd = appWin;
        interim.point = start;
        interim.isInterim = true;
        interim.elements = {{screenRect, pellic::ElementKind::Pane}};
        ASSERT_TRUE(!overlay.InjectProbeResultForTest(interim));
        ASSERT_TRUE(sameRect(overlay.HoverRect(), paneRect));

        pellic::ElementProbeResult complete;
        complete.hwnd = appWin;
        complete.point = start;
        complete.source = 3;
        complete.elements = {{docRect, pellic::ElementKind::Document},
                             {groupRect, pellic::ElementKind::Group},
                             {paneRect, pellic::ElementKind::Pane},
                             {buttonRect, pellic::ElementKind::Button}};
        ASSERT_TRUE(overlay.InjectProbeResultForTest(complete));
        ASSERT_TRUE(sameRect(overlay.HoverRect(), paneRect));
        ASSERT_TRUE(!overlay.CompleteChangedHighlightForTest());
        ASSERT_TRUE(overlay.FirstFrameKindForTest() == 1);
        overlay.Cancel();
        PumpMessages(30);
        ASSERT_TRUE(finished && !overlay.IsActive());
        ::DestroyWindow(appWin);
    }

    // Partial: two large levels only; the complete answer refines the
    // highlight to the deeper large pane (narrower, never wider).
    {
        pellic::ImageBuffer desktop = pellic::ImageBuffer::Create(800, 600);
        ASSERT_TRUE(!desktop.Empty());
        HWND appWin = ::CreateWindowExW(0, L"STATIC", L"prelim-partial-app", WS_POPUP, 0, 0, 800, 600,
                                        nullptr, nullptr, hInst, nullptr);
        ASSERT_TRUE(appWin != nullptr);
        pellic::SetElementProbeHelperExeForTest((GetExeDir() / L"no_such_probe_helper.exe").wstring());
        const POINT start{300, 300};
        pellic::CaptureOverlay overlay;
        overlay.SetInitialCursorPointForTest(start);
        bool finished = false;
        ASSERT_TRUE(overlay.Start(hInst, nullptr, desktop, screenRect, {{appWin, screenRect}},
                                  [&](pellic::CaptureResult) { finished = true; }));
        ASSERT_TRUE(overlay.AwaitingRevealForTest());

        pellic::ElementProbeResult partial;
        partial.hwnd = appWin;
        partial.point = start;
        partial.isPartialAnswer = true;
        partial.source = 3;
        partial.elements = {{docRect, pellic::ElementKind::Document},
                            {groupRect, pellic::ElementKind::Group}};
        ASSERT_TRUE(overlay.InjectProbeResultForTest(partial));
        ASSERT_TRUE(overlay.IsRevealedForTest());
        ASSERT_TRUE(overlay.FirstFrameKindForTest() == 2);  // partial
        ASSERT_TRUE(sameRect(overlay.HoverRect(), groupRect));

        pellic::ElementProbeResult interim;
        interim.hwnd = appWin;
        interim.point = start;
        interim.isInterim = true;
        interim.elements = {{screenRect, pellic::ElementKind::Pane}};
        ASSERT_TRUE(!overlay.InjectProbeResultForTest(interim));
        ASSERT_TRUE(sameRect(overlay.HoverRect(), groupRect));

        pellic::ElementProbeResult complete;
        complete.hwnd = appWin;
        complete.point = start;
        complete.source = 3;
        complete.elements = {{docRect, pellic::ElementKind::Document},
                             {groupRect, pellic::ElementKind::Group},
                             {paneRect, pellic::ElementKind::Pane},
                             {buttonRect, pellic::ElementKind::Button}};
        ASSERT_TRUE(overlay.InjectProbeResultForTest(complete));
        ASSERT_TRUE(sameRect(overlay.HoverRect(), paneRect));
        ASSERT_TRUE(overlay.CompleteChangedHighlightForTest());
        overlay.Cancel();
        PumpMessages(30);
        ASSERT_TRUE(finished && !overlay.IsActive());
        ::DestroyWindow(appWin);
    }
    pellic::SetElementProbeHelperExeForTest((GetExeDir() / L"Pellic.exe").wstring());
}

// Late helper (ready only ~350 ms after capture start) plus a slow deep
// descent: the first visible frame must be the partial region-level answer,
// revealed inside the extended cap, not the window level at 500 ms. The
// cursor also moves within the pane (outside the queried leaf) while hidden;
// the partial for the previous point stays usable because its deepest kept
// region still contains the cursor. A bogus capture tick falls back to the
// plain receipt-relative partial rule (direct probe request below).
void TestLateHelperPartialFirstFrame(HINSTANCE hInst) {
    std::printf("Running TestLateHelperPartialFirstFrame...\n");
    wchar_t force[4]{};
    const bool forced = ::GetEnvironmentVariableW(L"PELLIC_FORCE_ELEMENT_TESTS", force, 4) == 1 &&
                        force[0] == L'1' && !pellic_test::IsCiRun();
    if (!forced && pellic_test::SkipInteractive()) {
        pellic_test::ReportSkip("late helper partial first frame");
        return;
    }
    WNDCLASSW wc{};
    wc.lpfnWndProc = ::DefWindowProcW;
    wc.hInstance = hInst;
    wc.lpszClassName = L"Chrome_WidgetWin_LatePartial";
    wc.hbrBackground = reinterpret_cast<HBRUSH>(COLOR_WINDOW + 1);
    ::RegisterClassW(&wc);
    // Window -> large pane -> small panel (9 children, the blocking level)
    // -> target button. Same shape as the partial scenario in
    // TestDescentPreliminaryAnswers.
    const auto buildWindow = [&](HWND& win, RECT& paneRectOut, POINT& targetPt) {
        win = ::CreateWindowExW(0, wc.lpszClassName, L"late partial", WS_POPUP | WS_VISIBLE, 120, 80, 900,
                                600, nullptr, nullptr, hInst, nullptr);
        if (!win) {
            return false;
        }
        HWND pane = ::CreateWindowExW(0, wc.lpszClassName, L"", WS_CHILD | WS_VISIBLE, 20, 20, 860, 560,
                                      win, reinterpret_cast<HMENU>(21), hInst, nullptr);
        HWND panel = ::CreateWindowExW(0, wc.lpszClassName, L"", WS_CHILD | WS_VISIBLE, 100, 100, 200, 100,
                                       pane, reinterpret_cast<HMENU>(22), hInst, nullptr);
        HWND target = ::CreateWindowExW(0, L"BUTTON", L"Target", WS_CHILD | WS_VISIBLE | BS_PUSHBUTTON, 30,
                                        30, 120, 40, panel, reinterpret_cast<HMENU>(100), hInst, nullptr);
        if (!pane || !panel || !target) {
            return false;
        }
        for (int i = 0; i < 8; ++i) {
            ::CreateWindowExW(0, L"BUTTON", L"", WS_CHILD | WS_VISIBLE | BS_PUSHBUTTON, 10 + i * 22, 75, 20,
                              20, panel, reinterpret_cast<HMENU>(static_cast<INT_PTR>(200 + i)), hInst,
                              nullptr);
        }
        ::GetWindowRect(pane, &paneRectOut);
        RECT btn{};
        ::GetWindowRect(target, &btn);
        targetPt = POINT{(btn.left + btn.right) / 2, (btn.top + btn.bottom) / 2};
        return true;
    };
    // The window pumps on its own thread, like a real application: on this
    // thread every provider call would wait for the next pump, so a descent
    // level took ~500 ms or hit the helper's 150 ms UIA connection timeout.
    class HostedWindow {
    public:
        using BuildFn = std::function<bool(HWND&, RECT&, POINT&)>;
        HostedWindow(const BuildFn& build, HWND& win, RECT& pane, POINT& target)
            : thread_([&, this]() {
                  const bool ok = build(win, pane, target);
                  const HWND own = win;
                  built_.store(ok ? 1 : 2);
                  MSG msg{};
                  while (::GetMessageW(&msg, nullptr, 0, 0) > 0) {
                      ::DispatchMessageW(&msg);
                  }
                  if (own) {
                      ::DestroyWindow(own);
                  }
              }) {
            while (built_.load() == 0) {
                ::Sleep(1);
            }
        }
        ~HostedWindow() {
            ::PostThreadMessageW(::GetThreadId(thread_.native_handle()), WM_QUIT, 0, 0);
            thread_.join();
        }
        bool Ok() const { return built_.load() == 1; }

    private:
        std::atomic<int> built_{0};  // declared first: the thread writes it
        std::thread thread_;
    };
    // A loaded machine can still hit that UIA timeout; the helper then answers
    // from another source and no partial exists to judge, so such a run (and
    // only such a run) is repeated.
    constexpr int kAttempts = 3;
    const RECT virtualRect{::GetSystemMetrics(SM_XVIRTUALSCREEN), ::GetSystemMetrics(SM_YVIRTUALSCREEN),
                           ::GetSystemMetrics(SM_XVIRTUALSCREEN) + ::GetSystemMetrics(SM_CXVIRTUALSCREEN),
                           ::GetSystemMetrics(SM_YVIRTUALSCREEN) + ::GetSystemMetrics(SM_CYVIRTUALSCREEN)};
    // Overlay scenario: helper ready late, descent blocked at the panel.
    for (int attempt = 1; attempt <= kAttempts; ++attempt) {
        HWND win = nullptr;
        RECT paneRect{};
        POINT targetPt{};
        HostedWindow host(buildWindow, win, paneRect, targetPt);
        ASSERT_TRUE(host.Ok());
        pellic::ImageBuffer desktop = pellic::ImageBuffer::Create(virtualRect.right - virtualRect.left,
                                                                  virtualRect.bottom - virtualRect.top);
        ASSERT_TRUE(!desktop.Empty());
        RECT winRect{};
        ::GetWindowRect(win, &winRect);
        pellic::SetElementProbeHelperExeForTest((GetExeDir() / L"Pellic.exe").wstring());
        // A late process start: with the receipt-relative 300 ms rule the
        // partial would leave only ~600 ms after the start. The per-child
        // delay blocks the descent at the panel (9 children) until long
        // after the extended cap, so no complete answer can win.
        ::SetEnvironmentVariableW(L"PELLIC_ELEMENT_PROBE_START_DELAY_MS", L"250");
        ::SetEnvironmentVariableW(L"PELLIC_ELEMENT_PROBE_DESCENT_DELAY_PER_CHILD_MS", L"60");
        pellic::CaptureOverlay overlay;
        overlay.SetInitialCursorPointForTest(targetPt);
        bool finished = false;
        const ULONGLONG t0 = ::GetTickCount64();
        ASSERT_TRUE(overlay.Start(hInst, nullptr, desktop, virtualRect, {{win, winRect}},
                                  [&](pellic::CaptureResult) { finished = true; }));
        ASSERT_TRUE(overlay.AwaitingRevealForTest());
        const POINT movedPt{paneRect.right - 100, paneRect.bottom - 60};
        bool moved = false;
        long long revealElapsed = -1;
        while (::GetTickCount64() - t0 < 6000 && revealElapsed < 0) {
            PumpMessages(10);
            const long long elapsed = static_cast<long long>(::GetTickCount64() - t0);
            if (!moved && elapsed >= 300) {
                moved = true;
                ::SendMessageW(overlay.Handle(), WM_MOUSEMOVE, 0,
                               MAKELPARAM(movedPt.x - virtualRect.left, movedPt.y - virtualRect.top));
            }
            if (overlay.IsRevealedForTest()) {
                revealElapsed = elapsed;
            }
        }
        const bool partialSent = overlay.PrelimSentTickForTest() != 0;
        const bool partialFirst = overlay.FirstFrameKindForTest() == 2;
        const long long prelimMs = overlay.FirstFramePrelimMsForTest();
        std::printf("  late-partial: attempt=%d revealElapsed=%lld kind=%d capExtended=%d sent=%d prelimMs=%lld hoverNearPane=%d\n",
                    attempt, revealElapsed, overlay.FirstFrameKindForTest(), overlay.CapExtendedForTest() ? 1 : 0,
                    partialSent ? 1 : 0, prelimMs, NearRect(overlay.HoverRect(), paneRect) ? 1 : 0);
        ASSERT_TRUE(revealElapsed >= 0 && revealElapsed < 1500);
        const bool retry = !partialFirst && attempt < kAttempts;
        if (!retry) {
            ASSERT_TRUE(partialFirst);
            ASSERT_TRUE(NearRect(overlay.HoverRect(), paneRect));
            // Capture-anchored deadline (120 ms minimum), never receipt + 300 ms.
            ASSERT_TRUE(partialSent && prelimMs >= 100 && prelimMs < 300);
        }
        overlay.Cancel();
        PumpMessages(50);
        ASSERT_TRUE(finished && !overlay.IsActive());
        ::SetEnvironmentVariableW(L"PELLIC_ELEMENT_PROBE_START_DELAY_MS", nullptr);
        ::SetEnvironmentVariableW(L"PELLIC_ELEMENT_PROBE_DESCENT_DELAY_PER_CHILD_MS", nullptr);
        PumpMessages(30);
        if (!retry) {
            break;
        }
    }
    // Bogus capture tick (far in the future): the helper must fall back to
    // the plain receipt-relative partial rule and still answer partial
    // before the complete descent answer.
    for (int attempt = 1; attempt <= kAttempts; ++attempt) {
        HWND win = nullptr;
        RECT paneRect{};
        POINT targetPt{};
        HostedWindow host(buildWindow, win, paneRect, targetPt);
        ASSERT_TRUE(host.Ok());
        pellic::SetElementProbeHelperExeForTest((GetExeDir() / L"Pellic.exe").wstring());
        ::SetEnvironmentVariableW(L"PELLIC_ELEMENT_PROBE_DESCENT_DELAY_PER_CHILD_MS", L"60");
        HWND msgWnd = ::CreateWindowExW(0, wc.lpszClassName, L"msg", WS_POPUP, -3000, -3000, 10, 10, nullptr,
                                        nullptr, hInst, nullptr);
        ASSERT_TRUE(msgWnd != nullptr);
        pellic::ElementProbe probe;
        ASSERT_TRUE(probe.Start(msgWnd, WM_APP + 50));
        const ULONGLONG t0 = ::GetTickCount64();
        probe.Request(win, targetPt, false, true, ::GetTickCount64() + 60000, true);
        bool gotPartial = false;
        bool partialBeforeComplete = false;
        while (::GetTickCount64() - t0 < 9000) {
            PumpMessages(5);
            pellic::ElementProbeResult one;
            if (!probe.TakeResult(one)) {
                continue;
            }
            if (one.isSnapshotFrame || one.isInterim || one.isPrefetch || one.isPrefetchEnd) {
                continue;
            }
            if (one.isPartialAnswer) {
                gotPartial = true;
                continue;
            }
            if (one.isEarlyAnswer) {
                continue;
            }
            if (one.source == 0) {
                continue;
            }
            partialBeforeComplete = gotPartial;
            break;  // complete answer
        }
        std::printf("  bogus-tick: attempt=%d partial=%d beforeComplete=%d\n", attempt, gotPartial ? 1 : 0,
                    partialBeforeComplete ? 1 : 0);
        const bool retry = !gotPartial && attempt < kAttempts;
        if (!retry) {
            ASSERT_TRUE(gotPartial);
            ASSERT_TRUE(partialBeforeComplete);
        }
        probe.Stop();
        ::DestroyWindow(msgWnd);
        ::SetEnvironmentVariableW(L"PELLIC_ELEMENT_PROBE_DESCENT_DELAY_PER_CHILD_MS", nullptr);
        PumpMessages(30);
        if (!retry) {
            break;
        }
    }
    ::UnregisterClassW(wc.lpszClassName, hInst);
}

// Reveal-cap extension and the interim rules, against the fake helper and
// injected answers: a hung helper extends the cap to 750 ms and reveals the
// window there; a helper that never starts keeps the 500 ms cap; a
// region-level answer at ~600 ms reveals with the element inside the
// extension; a window-level interim never reveals a hidden overlay while a
// region-level interim still may.
void TestRevealCapExtensionAndInterim(HINSTANCE hInst) {
    std::printf("Running TestRevealCapExtensionAndInterim...\n");
    const RECT screenRect{0, 0, 800, 600};
    const RECT insetRect{40, 40, 760, 560};
    const auto makeAppWin = [&](const wchar_t* title) {
        return ::CreateWindowExW(0, L"STATIC", title, WS_POPUP, 0, 0, 800, 600, nullptr, nullptr, hInst,
                                 nullptr);
    };
    const auto pumpTimersOnly = [&](DWORD durationMs) {
        const ULONGLONG end = ::GetTickCount64() + durationMs;
        MSG msg{};
        while (::GetTickCount64() < end) {
            while (::PeekMessageW(&msg, nullptr, WM_TIMER, WM_TIMER, PM_REMOVE)) {
                ::DispatchMessageW(&msg);
            }
            ::Sleep(5);
        }
    };
    // Injected interim answers: window-level does not reveal, region-level does.
    {
        pellic::ImageBuffer desktop = pellic::ImageBuffer::Create(800, 600);
        ASSERT_TRUE(!desktop.Empty());
        HWND appWin = makeAppWin(L"cap-interim-app");
        ASSERT_TRUE(appWin != nullptr);
        pellic::SetElementProbeHelperExeForTest((GetExeDir() / L"no_such_probe_helper.exe").wstring());
        const POINT start{300, 300};
        pellic::CaptureOverlay overlay;
        overlay.SetInitialCursorPointForTest(start);
        bool finished = false;
        ASSERT_TRUE(overlay.Start(hInst, nullptr, desktop, screenRect, {{appWin, screenRect}},
                                  [&](pellic::CaptureResult) { finished = true; }));
        ASSERT_TRUE(overlay.AwaitingRevealForTest());
        pellic::ElementProbeResult interimWin;
        interimWin.hwnd = appWin;
        interimWin.point = start;
        interimWin.isInterim = true;
        interimWin.elements = {{screenRect, pellic::ElementKind::Pane}};
        ASSERT_TRUE(overlay.InjectProbeResultForTest(interimWin));
        ASSERT_TRUE(overlay.AwaitingRevealForTest() && !overlay.IsRevealedForTest());
        pellic::ElementProbeResult interimRegion;
        interimRegion.hwnd = appWin;
        interimRegion.point = start;
        interimRegion.isInterim = true;
        interimRegion.elements = {{insetRect, pellic::ElementKind::Pane}};
        ASSERT_TRUE(overlay.InjectProbeResultForTest(interimRegion));
        ASSERT_TRUE(overlay.IsRevealedForTest());
        ASSERT_TRUE(overlay.FirstFrameKindForTest() == 4);  // interim
        ASSERT_TRUE(NearRect(overlay.HoverRect(), insetRect));
        overlay.Cancel();
        PumpMessages(30);
        ASSERT_TRUE(finished && !overlay.IsActive());
        ::DestroyWindow(appWin);
        pellic::SetElementProbeHelperExeForTest((GetExeDir() / L"Pellic.exe").wstring());
    }
    // Hung helper (fake sleep mode): alive with the request outstanding, so
    // the cap extends to 750 ms. The ~400 ms interim is window-level only
    // (STATIC window, no Win32 children) and must not reveal early.
    {
        const std::filesystem::path fakeExe = GetExeDir() / L"pellic_fake_probe_helper.exe";
        ASSERT_TRUE(::GetFileAttributesW(fakeExe.c_str()) != INVALID_FILE_ATTRIBUTES);
        pellic::ImageBuffer desktop = pellic::ImageBuffer::Create(800, 600);
        ASSERT_TRUE(!desktop.Empty());
        HWND appWin = makeAppWin(L"cap-hung-app");
        ASSERT_TRUE(appWin != nullptr);
        ::SetEnvironmentVariableW(L"PELLIC_FAKE_PROBE_HELPER_MODE", L"sleep");
        pellic::SetElementProbeHelperExeForTest(fakeExe.wstring());
        pellic::CaptureOverlay overlay;
        overlay.SetInitialCursorPointForTest(POINT{300, 300});
        bool finished = false;
        const ULONGLONG t0 = ::GetTickCount64();
        ASSERT_TRUE(overlay.Start(hInst, nullptr, desktop, screenRect, {{appWin, screenRect}},
                                  [&](pellic::CaptureResult) { finished = true; }));
        long long revealElapsed = -1;
        while (::GetTickCount64() - t0 < 5000 && revealElapsed < 0) {
            PumpMessages(10);
            if (overlay.IsRevealedForTest()) {
                revealElapsed = static_cast<long long>(::GetTickCount64() - t0);
            }
        }
        std::printf("  cap-hung: revealElapsed=%lld kind=%d capExtended=%d\n", revealElapsed,
                    overlay.FirstFrameKindForTest(), overlay.CapExtendedForTest() ? 1 : 0);
        ASSERT_TRUE(revealElapsed >= 650 && revealElapsed < 1600);
        ASSERT_TRUE(overlay.CapExtendedForTest());
        ASSERT_TRUE(overlay.FirstFrameKindForTest() == 5);  // cap
        ASSERT_TRUE(NearRect(overlay.HoverRect(), screenRect));
        overlay.Cancel();
        PumpMessages(200);
        ASSERT_TRUE(finished && !overlay.IsActive());
        ::DestroyWindow(appWin);
        ::SetEnvironmentVariableW(L"PELLIC_FAKE_PROBE_HELPER_MODE", nullptr);
        pellic::SetElementProbeHelperExeForTest((GetExeDir() / L"Pellic.exe").wstring());
    }
    // Region-level answer inside the extension (fake late-reply, ~600 ms):
    // the first frame is the inset element, revealed past the 500 ms cap. On a
    // loaded machine the helper can start too late for the 750 ms limit; only
    // that outcome (cap frame) is retried, and it must not happen every time.
    for (int attempt = 1; attempt <= 3; ++attempt) {
        const std::filesystem::path fakeExe = GetExeDir() / L"pellic_fake_probe_helper.exe";
        ASSERT_TRUE(::GetFileAttributesW(fakeExe.c_str()) != INVALID_FILE_ATTRIBUTES);
        pellic::ImageBuffer desktop = pellic::ImageBuffer::Create(800, 600);
        ASSERT_TRUE(!desktop.Empty());
        HWND appWin = makeAppWin(L"cap-late-app");
        ASSERT_TRUE(appWin != nullptr);
        ::SetEnvironmentVariableW(L"PELLIC_FAKE_PROBE_HELPER_MODE", L"late-reply");
        pellic::SetElementProbeHelperExeForTest(fakeExe.wstring());
        pellic::CaptureOverlay overlay;
        overlay.SetInitialCursorPointForTest(POINT{300, 300});
        bool finished = false;
        const ULONGLONG t0 = ::GetTickCount64();
        ASSERT_TRUE(overlay.Start(hInst, nullptr, desktop, screenRect, {{appWin, screenRect}},
                                  [&](pellic::CaptureResult) { finished = true; }));
        long long revealElapsed = -1;
        bool firstHoverInset = false;
        while (::GetTickCount64() - t0 < 6000 && revealElapsed < 0) {
            PumpMessages(10);
            if (overlay.IsRevealedForTest()) {
                revealElapsed = static_cast<long long>(::GetTickCount64() - t0);
                firstHoverInset = NearRect(overlay.HoverRect(), insetRect);
            }
        }
        std::printf("  cap-late-region: attempt=%d revealElapsed=%lld kind=%d capExtended=%d firstInset=%d\n",
                    attempt, revealElapsed, overlay.FirstFrameKindForTest(),
                    overlay.CapExtendedForTest() ? 1 : 0, firstHoverInset ? 1 : 0);
        const bool retry = overlay.FirstFrameKindForTest() == 5 && attempt < 3;
        if (retry) {
            overlay.Cancel();
            PumpMessages(200);
            ::DestroyWindow(appWin);
            continue;
        }
        ASSERT_TRUE(revealElapsed >= 480 && revealElapsed < 1600);
        ASSERT_TRUE(overlay.CapExtendedForTest());
        ASSERT_TRUE(overlay.FirstFrameKindForTest() == 3);  // complete
        ASSERT_TRUE(firstHoverInset);
        overlay.Cancel();
        PumpMessages(50);
        ASSERT_TRUE(finished && !overlay.IsActive());
        ::DestroyWindow(appWin);
        ::SetEnvironmentVariableW(L"PELLIC_FAKE_PROBE_HELPER_MODE", nullptr);
        pellic::SetElementProbeHelperExeForTest((GetExeDir() / L"Pellic.exe").wstring());
        break;
    }
    // Helper never starts (missing exe): no extension, the 500 ms cap
    // reveals the window. Fake clock + timer-only pumping keep the worker's
    // queued Win32 fallback from revealing before the cap mark.
    {
        pellic::ImageBuffer desktop = pellic::ImageBuffer::Create(800, 600);
        ASSERT_TRUE(!desktop.Empty());
        HWND appWin = makeAppWin(L"cap-never-app");
        ASSERT_TRUE(appWin != nullptr);
        pellic::SetElementProbeHelperExeForTest((GetExeDir() / L"no_such_probe_helper.exe").wstring());
        ULONGLONG nowMs = ::GetTickCount64();
        pellic::CaptureOverlay overlay;
        overlay.SetClockForTest([&]() { return nowMs; });
        overlay.SetInitialCursorPointForTest(POINT{300, 300});
        bool finished = false;
        ASSERT_TRUE(overlay.Start(hInst, nullptr, desktop, screenRect, {{appWin, screenRect}},
                                  [&](pellic::CaptureResult) { finished = true; }));
        ASSERT_TRUE(overlay.AwaitingRevealForTest());
        pumpTimersOnly(350);
        ASSERT_TRUE(overlay.AwaitingRevealForTest() && !overlay.IsRevealedForTest());
        nowMs += 501;
        pumpTimersOnly(250);
        std::printf("  cap-never: revealed=%d capExtended=%d\n", overlay.IsRevealedForTest() ? 1 : 0,
                    overlay.CapExtendedForTest() ? 1 : 0);
        ASSERT_TRUE(overlay.IsRevealedForTest());
        ASSERT_TRUE(!overlay.CapExtendedForTest());
        ASSERT_TRUE(NearRect(overlay.HoverRect(), screenRect));
        overlay.Cancel();
        PumpMessages(30);
        ASSERT_TRUE(finished && !overlay.IsActive());
        ::DestroyWindow(appWin);
        pellic::SetElementProbeHelperExeForTest((GetExeDir() / L"Pellic.exe").wstring());
    }
}

// Registration delay: with PELLIC_ELEMENT_PROBE_REG_DELAY_MS the helper's focus
// registration blocks for 6 s (a hung provider). The first real answer for a
// healthy window must still land well before that (the registration runs off
// the path to the first answer), and stopping the probe must not wait for the
// blocked registration either.
void TestElementProbeRegistrationDelay(HINSTANCE hInst) {
    std::printf("Running TestElementProbeRegistrationDelay...\n");
    wchar_t force[4]{};
    const bool forced = ::GetEnvironmentVariableW(L"PELLIC_FORCE_ELEMENT_TESTS", force, 4) == 1 &&
                        force[0] == L'1' && !pellic_test::IsCiRun();
    if (!forced && pellic_test::SkipInteractive()) {
        pellic_test::ReportSkip("element probe registration delay");
        return;
    }
    WNDCLASSW wc{};
    wc.lpfnWndProc = ::DefWindowProcW;
    wc.hInstance = hInst;
    wc.lpszClassName = L"Pellic_RegDelayTest";
    wc.hbrBackground = reinterpret_cast<HBRUSH>(COLOR_WINDOW + 1);
    ::RegisterClassW(&wc);
    HWND win = ::CreateWindowExW(0, wc.lpszClassName, L"reg delay", WS_POPUP | WS_VISIBLE, 120, 80, 900, 600,
                                 nullptr, nullptr, hInst, nullptr);
    ASSERT_TRUE(win != nullptr);
    HWND pane = ::CreateWindowExW(0, wc.lpszClassName, L"", WS_CHILD | WS_VISIBLE, 100, 100, 600, 360,
                                  win, reinterpret_cast<HMENU>(2), hInst, nullptr);
    ASSERT_TRUE(pane != nullptr);
    HWND msgWnd = ::CreateWindowExW(0, wc.lpszClassName, L"msg", WS_POPUP, -3000, -3000, 10, 10,
                                    nullptr, nullptr, hInst, nullptr);
    ASSERT_TRUE(msgWnd != nullptr);
    PumpMessages(50);
    RECT paneRect{};
    ::GetWindowRect(pane, &paneRect);
    const POINT pt{paneRect.left + 400, paneRect.top + 250};

    pellic::SetElementProbeHelperExeForTest((GetExeDir() / L"Pellic.exe").wstring());
    ::SetEnvironmentVariableW(L"PELLIC_ELEMENT_PROBE_REG_DELAY_MS", L"6000");
    pellic::ElementProbe probe;
    const ULONGLONG t0 = ::GetTickCount64();
    ASSERT_TRUE(probe.Start(msgWnd, WM_APP + 50));
    probe.Request(win, pt);
    // The Win32 interim fallback (after ~400 ms) is expected first; the real
    // answer must still land well before the 6 s registration would finish.
    pellic::ElementProbeResult res;
    bool got = false;
    bool gotInterim = false;
    ULONGLONG gotAt = 0;
    ULONGLONG interimAt = 0;
    while (::GetTickCount64() - t0 < 4500) {
        PumpMessages(10);
        pellic::ElementProbeResult one;
        if (!probe.TakeResult(one)) {
            continue;
        }
        if (one.isEarlyAnswer || one.isPartialAnswer) {
            continue;  // preliminary prefix: the complete answer still follows
        }
        if (one.isInterim) {
            gotInterim = true;
            interimAt = ::GetTickCount64() - t0;
            continue;
        }
        if (one.isSnapshotFrame) {
            continue;
        }
        res = std::move(one);
        got = true;
        gotAt = ::GetTickCount64() - t0;
        break;
    }
    std::printf("  reg-delay interim=%d at %llu ms, real got=%d elapsedMs=%llu elems=%d\n", gotInterim ? 1 : 0,
                static_cast<unsigned long long>(interimAt), got ? 1 : 0,
                static_cast<unsigned long long>(gotAt), static_cast<int>(res.elements.size()));
    // The interim may or may not precede the real answer now that the first
    // answer no longer waits for registration; either way the real answer
    // lands well before the blocked registration would finish.
    ASSERT_TRUE(got);
    ASSERT_TRUE(gotAt < 3500);
    ASSERT_TRUE(!res.elements.empty() && NearRect(res.elements.back().rect, paneRect));
    const ULONGLONG stopT0 = ::GetTickCount64();
    probe.Stop();
    std::printf("  reg-delay stop elapsedMs=%llu\n",
                static_cast<unsigned long long>(::GetTickCount64() - stopT0));
    ::SetEnvironmentVariableW(L"PELLIC_ELEMENT_PROBE_REG_DELAY_MS", nullptr);
    ::DestroyWindow(msgWnd);
    ::DestroyWindow(win);
    ::UnregisterClassW(wc.lpszClassName, hInst);
}

// Hung-window child mode (this same test binary, --pellic-hung-window-child):
// creates 12 visible top-level windows placed beyond the virtual screen (so
// they never cover or disturb the desktop; invisible windows do not engage a
// UIA provider), publishes their HWNDs to a file, signals readiness, then
// stops pumping messages entirely (waits on an exit event in slices, max
// ~40 s as a safety net). It stands in for a hung background app; it must
// never be a window hung inside the test process itself.
bool TryRunHungWindowChild() {
    int argc = 0;
    LPWSTR* argv = ::CommandLineToArgvW(::GetCommandLineW(), &argc);
    if (!argv) {
        return false;
    }
    std::wstring readyEvent, exitEvent, hwndPath;
    bool ours = false;
    for (int i = 1; i + 3 < argc; ++i) {
        if (std::wstring(argv[i]) == L"--pellic-hung-window-child") {
            ours = true;
            readyEvent = argv[i + 1];
            exitEvent = argv[i + 2];
            hwndPath = argv[i + 3];
            break;
        }
    }
    ::LocalFree(argv);
    if (!ours) {
        return false;
    }
    const HINSTANCE hInst = ::GetModuleHandleW(nullptr);
    WNDCLASSW wc{};
    wc.lpfnWndProc = ::DefWindowProcW;
    wc.hInstance = hInst;
    wc.lpszClassName = L"PellicHungChildWindow";
    ::RegisterClassW(&wc);
    std::vector<HWND> wins;
    const int baseX = ::GetSystemMetrics(SM_XVIRTUALSCREEN) + ::GetSystemMetrics(SM_CXVIRTUALSCREEN) + 100;
    const int baseY = ::GetSystemMetrics(SM_YVIRTUALSCREEN) + ::GetSystemMetrics(SM_CYVIRTUALSCREEN) + 100;
    for (int k = 0; k < 12; ++k) {
        HWND w = ::CreateWindowExW(0, wc.lpszClassName, L"hung", WS_POPUP | WS_VISIBLE, baseX + k * 210, baseY,
                                   200, 200, nullptr, nullptr, hInst, nullptr);
        if (w) {
            wins.push_back(w);
        }
    }
    {
        std::ofstream out(hwndPath, std::ios::binary);
        out << ::GetCurrentProcessId() << "\n";
        for (HWND w : wins) {
            out << reinterpret_cast<uintptr_t>(w) << "\n";
        }
    }
    HANDLE hReady = ::OpenEventW(EVENT_MODIFY_STATE, FALSE, readyEvent.c_str());
    if (hReady) {
        ::SetEvent(hReady);
        ::CloseHandle(hReady);
    }
    HANDLE hExit = ::OpenEventW(SYNCHRONIZE, FALSE, exitEvent.c_str());
    const ULONGLONG deadline = ::GetTickCount64() + 40000;
    while (::GetTickCount64() < deadline) {
        if (hExit && ::WaitForSingleObject(hExit, 100) == WAIT_OBJECT_0) {
            break;
        }
    }
    if (hExit) {
        ::CloseHandle(hExit);
    }
    return true;
}

bool OnlyHungProbeRequested() {
    int argc = 0;
    LPWSTR* argv = ::CommandLineToArgvW(::GetCommandLineW(), &argc);
    bool only = false;
    if (argv) {
        for (int i = 1; i < argc; ++i) {
            if (std::wstring(argv[i]) == L"--only-element-hung-probe") {
                only = true;
            }
        }
        ::LocalFree(argv);
    }
    return only;
}

// Hung desktop regression: a child process owning 12 windows stops
// pumping. With the legacy CUIAutomation coclass the helper's QI for
// IUIAutomation6 fails (E_NOINTERFACE), so the 150/300 ms UIA timeouts never
// apply: focus registration blocks on the hung provider and element answers
// stall. With CUIAutomation8 the timeouts apply and everything stays fast:
// a real (non-interim) answer for a healthy window lands under 1 s,
// registration completes, and a query aimed at a hung window returns fast.
void TestElementProbeHungProcess(HINSTANCE hInst) {
    std::printf("Running TestElementProbeHungProcess...\n");
    wchar_t force[4]{};
    const bool forced = ::GetEnvironmentVariableW(L"PELLIC_FORCE_ELEMENT_TESTS", force, 4) == 1 &&
                        force[0] == L'1' && !pellic_test::IsCiRun();
    if (!forced && pellic_test::SkipInteractive()) {
        pellic_test::ReportSkip("element probe hung process");
        return;
    }
    const std::wstring suffix =
        std::to_wstring(::GetCurrentProcessId()) + L"-" + std::to_wstring(::GetTickCount64());
    const std::wstring readyName = L"Local\\PellicHungReady-" + suffix;
    const std::wstring exitName = L"Local\\PellicHungExit-" + suffix;
    HANDLE hReady = ::CreateEventW(nullptr, TRUE, FALSE, readyName.c_str());
    HANDLE hExit = ::CreateEventW(nullptr, TRUE, FALSE, exitName.c_str());
    ASSERT_TRUE(hReady != nullptr && hExit != nullptr);
    const std::filesystem::path tmpDir = GetExeDir() / L"ui_test_tmp";
    std::filesystem::create_directories(tmpDir);
    const std::filesystem::path hwndFile = tmpDir / (L"hung_child_" + suffix + L".txt");

    wchar_t exePath[MAX_PATH * 4]{};
    ::GetModuleFileNameW(nullptr, exePath, static_cast<DWORD>(std::size(exePath)));
    std::wstring cmdline = L"\"" + std::wstring(exePath) + L"\" --pellic-hung-window-child \"" + readyName +
                           L"\" \"" + exitName + L"\" \"" + hwndFile.wstring() + L"\"";
    STARTUPINFOW si{};
    si.cb = sizeof(si);
    PROCESS_INFORMATION pi{};
    const BOOL spawned = ::CreateProcessW(exePath, cmdline.data(), nullptr, nullptr, FALSE, 0, nullptr, nullptr,
                                          &si, &pi);
    ASSERT_TRUE(spawned != FALSE);
    const DWORD childPid = spawned ? pi.dwProcessId : 0;
    std::printf("  hung child pid=%lu file=%ls\n", childPid, hwndFile.c_str());
    std::vector<HWND> hungWins;
    if (spawned) {
        ASSERT_TRUE(::WaitForSingleObject(hReady, 10000) == WAIT_OBJECT_0);
        std::ifstream in(hwndFile, std::ios::binary);
        std::string line;
        bool first = true;
        while (std::getline(in, line)) {
            const unsigned long long v = std::stoull(line);
            if (first) {
                first = false;
                ASSERT_TRUE(v == childPid);
                continue;
            }
            if (v != 0) {
                hungWins.push_back(reinterpret_cast<HWND>(static_cast<uintptr_t>(v)));
            }
        }
    }
    ASSERT_TRUE(hungWins.size() == 12);

    WNDCLASSW wc{};
    wc.lpfnWndProc = ::DefWindowProcW;
    wc.hInstance = hInst;
    wc.lpszClassName = L"Pellic_HungProbeTest";
    wc.hbrBackground = reinterpret_cast<HBRUSH>(COLOR_WINDOW + 1);
    ::RegisterClassW(&wc);
    HWND win = ::CreateWindowExW(0, wc.lpszClassName, L"hung probe", WS_POPUP | WS_VISIBLE, 120, 80, 900, 600,
                                 nullptr, nullptr, hInst, nullptr);
    ASSERT_TRUE(win != nullptr);
    HWND pane = ::CreateWindowExW(0, L"BUTTON", L"OK", WS_CHILD | WS_VISIBLE | BS_PUSHBUTTON, 100, 100, 600,
                                  360, win, reinterpret_cast<HMENU>(2), hInst, nullptr);
    ASSERT_TRUE(pane != nullptr);
    HWND msgWnd = ::CreateWindowExW(0, wc.lpszClassName, L"msg", WS_POPUP, -3000, -3000, 10, 10, nullptr,
                                    nullptr, hInst, nullptr);
    ASSERT_TRUE(msgWnd != nullptr);
    PumpMessages(50);
    RECT paneRect{};
    ::GetWindowRect(pane, &paneRect);
    const POINT pt{(paneRect.left + paneRect.right) / 2, (paneRect.top + paneRect.bottom) / 2};

    const std::filesystem::path logDir = tmpDir / (L"hung_logs_" + suffix);
    pellic::SetLogDirOverrideForTest(logDir.wstring());
    const auto readLogTail = [&]() {
        std::ifstream in(logDir / L"pellic.log", std::ios::binary);
        return std::string(std::istreambuf_iterator<char>(in), std::istreambuf_iterator<char>());
    };

    pellic::SetElementProbeHelperExeForTest((GetExeDir() / L"Pellic.exe").wstring());
    pellic::ElementProbe probe;
    ASSERT_TRUE(probe.Start(msgWnd, WM_APP + 50));
    // Waits for the first non-interim real answer; records interim/real times.
    auto waitForReal = [&](ULONGLONG t0, DWORD budgetMs, pellic::ElementProbeResult& out, ULONGLONG& realAt,
                           ULONGLONG& interimAt) {
        realAt = 0;
        interimAt = 0;
        while (::GetTickCount64() - t0 < budgetMs) {
            PumpMessages(5);
            pellic::ElementProbeResult one;
            if (!probe.TakeResult(one)) {
                continue;
            }
            if (one.isPrefetch || one.isPrefetchEnd || one.isSnapshotFrame) {
                continue;
            }
            if (one.isInterim) {
                if (interimAt == 0) {
                    interimAt = ::GetTickCount64() - t0;
                }
                continue;
            }
            if (one.isEarlyAnswer || one.isPartialAnswer) {
                continue;  // preliminary prefix: the complete answer still follows
            }
            out = std::move(one);
            realAt = ::GetTickCount64() - t0;
            return true;
        }
        return false;
    };

    const ULONGLONG t0 = ::GetTickCount64();
    probe.Request(win, pt);
    pellic::ElementProbeResult res;
    ULONGLONG realAt = 0, interimAt = 0;
    const bool gotHealthy = waitForReal(t0, 8000, res, realAt, interimAt);
    std::printf("  hung-probe healthy interimMs=%llu realMs=%llu got=%d elems=%d\n",
                static_cast<unsigned long long>(interimAt), static_cast<unsigned long long>(realAt),
                gotHealthy ? 1 : 0, static_cast<int>(res.elements.size()));
    ASSERT_TRUE(gotHealthy);
    ASSERT_TRUE(realAt < 1000);
    ASSERT_TRUE(!res.elements.empty() && NearRect(res.elements.back().rect, paneRect));

    // Drain round trips: let the worker demultiplex the registration-done
    // progress frame (logged as INFO only when it took over 500 ms) so the
    // Stop() check below proves registration actually completed.
    for (int round = 0; round < 40 && ::GetTickCount64() - t0 < 3500; ++round) {
        if (readLogTail().find("focus registration took") != std::string::npos) {
            break;
        }
        const ULONGLONG rt0 = ::GetTickCount64();
        probe.Request(win, pt);
        pellic::ElementProbeResult drain;
        ULONGLONG drainReal = 0, drainInterim = 0;
        waitForReal(rt0, 2000, drain, drainReal, drainInterim);
        ::Sleep(10);
    }

    // A query aimed directly at a hung window must come back fast too
    // (the connection timeout fails ElementFromHandle instead of blocking).
    if (!hungWins.empty()) {
        RECT hungRect{};
        ::GetWindowRect(hungWins[0], &hungRect);
        const POINT hungPt{(hungRect.left + hungRect.right) / 2, (hungRect.top + hungRect.bottom) / 2};
        const ULONGLONG ht0 = ::GetTickCount64();
        probe.Request(hungWins[0], hungPt);
        pellic::ElementProbeResult hungRes;
        ULONGLONG hungReal = 0, hungInterim = 0;
        const bool gotHung = waitForReal(ht0, 5000, hungRes, hungReal, hungInterim);
        std::printf("  hung-probe hung-target interimMs=%llu realMs=%llu got=%d elems=%d\n",
                    static_cast<unsigned long long>(hungInterim), static_cast<unsigned long long>(hungReal),
                    gotHung ? 1 : 0, static_cast<int>(hungRes.elements.size()));
        ASSERT_TRUE(gotHung);
        ASSERT_TRUE(hungReal < 1500);
        ASSERT_TRUE(hungRes.hwnd == hungWins[0]);
    }

    probe.Stop();
    const std::string logText = readLogTail();
    const bool regUnfinished = logText.find("focus registration had not finished") != std::string::npos;
    std::printf("  hung-probe registration-unfinished-logged=%d logDir=%ls\n", regUnfinished ? 1 : 0,
                logDir.c_str());
    ASSERT_TRUE(!regUnfinished);
    pellic::SetLogDirOverrideForTest(L"");

    // Stop the child by its recorded PID handle, then confirm it is gone.
    if (spawned) {
        ::SetEvent(hExit);
        DWORD exitCode = STILL_ACTIVE;
        if (::WaitForSingleObject(pi.hProcess, 3000) != WAIT_OBJECT_0) {
            ::TerminateProcess(pi.hProcess, 0);
            ::WaitForSingleObject(pi.hProcess, 2000);
        }
        ::GetExitCodeProcess(pi.hProcess, &exitCode);
        std::printf("  hung child pid=%lu exitCode=%lu stillActive=%d\n", childPid, exitCode,
                    exitCode == STILL_ACTIVE ? 1 : 0);
        ASSERT_TRUE(exitCode != STILL_ACTIVE);
        ::CloseHandle(pi.hThread);
        ::CloseHandle(pi.hProcess);
    }
    if (hExit) {
        ::CloseHandle(hExit);
    }
    if (hReady) {
        ::CloseHandle(hReady);
    }
    ::DestroyWindow(msgWnd);
    ::DestroyWindow(win);
    ::UnregisterClassW(wc.lpszClassName, hInst);
}

// Prefetch e2e: (a) with a fake helper, a real request pauses a slow prefetch batch
// and it resumes afterwards (also under repeated simulated cursor movement), a
// window that is always cut short is given up on after the attempt cap, and a hung
// prefetch window falls back to the normal Win32 path; (b) with the real helper,
// crossing from one real window into a second resolves instantly (synchronous
// SendMessage, no pumping, no transition hold) from the prefetched whole-window
// snapshot while the confirming probe request still goes out.
void TestElementPrefetchE2E(HINSTANCE hInst) {
    std::printf("Running TestElementPrefetchE2E...\n");
    wchar_t force[4]{};
    const bool forced = ::GetEnvironmentVariableW(L"PELLIC_FORCE_ELEMENT_TESTS", force, 4) == 1 &&
                        force[0] == L'1' && !pellic_test::IsCiRun();
    if (!forced && pellic_test::SkipInteractive()) {
        pellic_test::ReportSkip("element prefetch");
        return;
    }
    const std::filesystem::path fakeExe = GetExeDir() / L"pellic_fake_probe_helper.exe";
    ASSERT_TRUE(::GetFileAttributesW(fakeExe.c_str()) != INVALID_FILE_ATTRIBUTES);

    WNDCLASSW wc{};
    wc.lpfnWndProc = ::DefWindowProcW;
    wc.hInstance = hInst;
    wc.lpszClassName = L"Pellic_PrefetchTest";
    wc.hbrBackground = reinterpret_cast<HBRUSH>(COLOR_WINDOW + 1);
    ::RegisterClassW(&wc);

    auto makeWin = [&](int x, int y, const wchar_t* title) {
        HWND w = ::CreateWindowExW(0, wc.lpszClassName, title, WS_POPUP | WS_VISIBLE, x, y, 800, 560, nullptr,
                                   nullptr, hInst, nullptr);
        ASSERT_TRUE(w != nullptr);
        HWND pane = ::CreateWindowExW(0, wc.lpszClassName, L"", WS_CHILD | WS_VISIBLE, 100, 100, 600, 360, w,
                                      reinterpret_cast<HMENU>(2), hInst, nullptr);
        ASSERT_TRUE(pane != nullptr);
        HWND button = ::CreateWindowExW(0, L"BUTTON", L"OK", WS_CHILD | WS_VISIBLE | BS_PUSHBUTTON, 20, 20, 100, 40,
                                        w, reinterpret_cast<HMENU>(1), hInst, nullptr);
        ASSERT_TRUE(button != nullptr);
        return w;
    };
    HWND winA = makeWin(100, 60, L"prefetch A");
    HWND winB = makeWin(1020, 60, L"prefetch B");
    HWND msgWnd = ::CreateWindowExW(0, wc.lpszClassName, L"msg", WS_POPUP, -3000, -3000, 10, 10, nullptr, nullptr,
                                    hInst, nullptr);
    ASSERT_TRUE(msgWnd != nullptr);
    PumpMessages(50);
    RECT rectA{}, rectB{};
    ::GetWindowRect(winA, &rectA);
    ::GetWindowRect(winB, &rectB);
    const POINT ptA{rectA.left + 300, rectA.top + 300};
    const POINT ptB{rectB.left + 300, rectB.top + 300};
    RECT buttonBRect{};
    {
        // The button is the smallest child window (the other child is the large pane).
        long long bestArea = -1;
        for (HWND c = ::GetWindow(winB, GW_CHILD); c; c = ::GetWindow(c, GW_HWNDNEXT)) {
            RECT rc{};
            if (::GetWindowRect(c, &rc) == FALSE) {
                continue;
            }
            const long long area = static_cast<long long>(rc.right - rc.left) * (rc.bottom - rc.top);
            if (bestArea < 0 || area < bestArea) {
                bestArea = area;
                buttonBRect = rc;
            }
        }
        ASSERT_TRUE(bestArea > 0);
    }
    const POINT ptBButton{(buttonBRect.left + buttonBRect.right) / 2, (buttonBRect.top + buttonBRect.bottom) / 2};
    const std::vector<pellic::ElementRect> win32B = pellic::QueryWin32ChildChain(winB, ptBButton);
    ASSERT_TRUE(!win32B.empty() && NearRect(win32B.back().rect, buttonBRect));

    // --- (a1) pause/resume: a real request lands while the batch is still collecting ---
    {
        ::SetEnvironmentVariableW(L"PELLIC_FAKE_PROBE_HELPER_MODE", L"prefetch-slow");
        pellic::SetElementProbeHelperExeForTest(fakeExe.wstring());
        pellic::ElementProbe probe;
        ASSERT_TRUE(probe.Start(msgWnd, WM_APP + 50));
        const HWND fake1 = reinterpret_cast<HWND>(static_cast<uintptr_t>(0xB101));
        const HWND fake2 = reinterpret_cast<HWND>(static_cast<uintptr_t>(0xB202));
        const HWND fake3 = reinterpret_cast<HWND>(static_cast<uintptr_t>(0xB303));
        int seen1 = 0, seen2 = 0, seen3 = 0, ends = 0;
        // Tally prefetch frames wherever they are taken (waiting for a real answer
        // must not drop a prefetch frame that happens to land first).
        auto tally = [&](const pellic::ElementProbeResult& r) {
            if (r.isPrefetchEnd) {
                ++ends;
            } else if (r.isPrefetch && r.hwnd == fake1) {
                ++seen1;
            } else if (r.isPrefetch && r.hwnd == fake2) {
                ++seen2;
            } else if (r.isPrefetch && r.hwnd == fake3) {
                ++seen3;
            }
        };
        auto takeReal = [&](HWND want, DWORD budgetMs, pellic::ElementProbeResult& out) {
            const ULONGLONG end = ::GetTickCount64() + budgetMs;
            while (::GetTickCount64() < end) {
                PumpMessages(10);
                pellic::ElementProbeResult r;
                while (probe.TakeResult(r)) {
                    if (!r.isPrefetch && !r.isPrefetchEnd && r.hwnd == want) {
                        out = std::move(r);
                        return true;
                    }
                    tally(r);
                    r = pellic::ElementProbeResult{};
                }
            }
            return false;
        };
        pellic::ElementProbeResult res;
        probe.Request(winA, ptA);
        ASSERT_TRUE(takeReal(winA, 4000, res));
        // Ordered by the probe: fake1 (nearest), fake2, fake3; winA excluded.
        probe.RequestPrefetch({{winA, rectA},
                               {fake3, RECT{900, 60, 1200, 300}},
                               {fake1, RECT{rectA.right + 40, rectA.top, rectA.right + 340, rectA.top + 300}},
                               {fake2, RECT{rectA.right + 400, rectA.top, rectA.right + 700, rectA.top + 300}}},
                              ptA, winA);
        PumpMessages(300);  // the batch is in flight (fake sleeping on its first window)
        const ULONGLONG t0 = ::GetTickCount64();
        probe.Request(winB, ptB);  // pauses the batch: it sleeps 700 ms per window (2100 ms total)
        ASSERT_TRUE(takeReal(winB, 4000, res));
        const ULONGLONG elapsed = ::GetTickCount64() - t0;
        std::printf("  pause: real answer in %llu ms (full batch would be ~2100 ms)\n",
                    static_cast<unsigned long long>(elapsed));
        ASSERT_TRUE(elapsed < 700);  // not delayed by the remaining batch
        ASSERT_TRUE(res.hwnd == winB);
        // The batch resumed after the real reply: every window is still prefetched
        // exactly once, followed by exactly one terminator.
        const ULONGLONG gatherEnd = ::GetTickCount64() + 8000;
        while (::GetTickCount64() < gatherEnd && ends < 1) {
            PumpMessages(10);
            pellic::ElementProbeResult r;
            while (probe.TakeResult(r)) {
                tally(r);
                r = pellic::ElementProbeResult{};
            }
        }
        std::printf("  pause/resume: prefetched=%d/%d/%d terminators=%d\n", seen1, seen2, seen3, ends);
        ASSERT_TRUE(seen1 == 1 && seen2 == 1 && seen3 == 1);
        ASSERT_TRUE(ends == 1);
        probe.Stop();
    }

    // --- (a1b) simulated cursor movement: real requests every ~20 ms for 1 s ---
    {
        ::SetEnvironmentVariableW(L"PELLIC_FAKE_PROBE_HELPER_MODE", L"prefetch-slow");
        pellic::SetElementProbeHelperExeForTest(fakeExe.wstring());
        pellic::ElementProbe probe;
        ASSERT_TRUE(probe.Start(msgWnd, WM_APP + 50));
        const HWND fake1 = reinterpret_cast<HWND>(static_cast<uintptr_t>(0xC101));
        const HWND fake2 = reinterpret_cast<HWND>(static_cast<uintptr_t>(0xC202));
        const HWND fake3 = reinterpret_cast<HWND>(static_cast<uintptr_t>(0xC303));
        int seen1 = 0, seen2 = 0, seen3 = 0, ends = 0;
        const auto tally = [&](const pellic::ElementProbeResult& r) {
            if (r.isPrefetchEnd) {
                ++ends;
            } else if (r.isPrefetch && r.hwnd == fake1) {
                ++seen1;
            } else if (r.isPrefetch && r.hwnd == fake2) {
                ++seen2;
            } else if (r.isPrefetch && r.hwnd == fake3) {
                ++seen3;
            }
        };
        const auto waitReal = [&](HWND want, DWORD budgetMs, pellic::ElementProbeResult& out) {
            const ULONGLONG end = ::GetTickCount64() + budgetMs;
            while (::GetTickCount64() < end) {
                PumpMessages(5);
                pellic::ElementProbeResult r;
                while (probe.TakeResult(r)) {
                    if (!r.isPrefetch && !r.isPrefetchEnd && r.hwnd == want) {
                        out = std::move(r);
                        return true;
                    }
                    tally(r);
                    r = pellic::ElementProbeResult{};
                }
            }
            return false;
        };
        pellic::ElementProbeResult res;
        probe.Request(winA, ptA);
        ASSERT_TRUE(waitReal(winA, 4000, res));
        probe.RequestPrefetch({{winA, rectA},
                               {fake3, RECT{rectA.right + 760, rectA.top, rectA.right + 1060, rectA.top + 300}},
                               {fake1, RECT{rectA.right + 40, rectA.top, rectA.right + 340, rectA.top + 300}},
                               {fake2, RECT{rectA.right + 400, rectA.top, rectA.right + 700, rectA.top + 300}}},
                              ptA, winA);
        // Simulated movement: a real request every ~20 ms for 1 s. Each reply must
        // stay prompt (prefetch paused, never blocking), and the batch must not be
        // abandoned: after movement stops it resumes and delivers every window.
        ULONGLONG maxLatency = 0;
        int moves = 0;
        const ULONGLONG moveStart = ::GetTickCount64();
        const ULONGLONG moveEnd = moveStart + 1000;
        while (::GetTickCount64() < moveEnd) {
            const POINT pt{ptA.x + (moves % 10) * 6, ptA.y};
            const ULONGLONG tReq = ::GetTickCount64();
            probe.Request(winA, pt);
            ASSERT_TRUE(waitReal(winA, 2000, res));
            const ULONGLONG latency = ::GetTickCount64() - tReq;
            if (latency > maxLatency) {
                maxLatency = latency;
            }
            ++moves;
            // Keep the ~20 ms cadence on an absolute schedule (reply latency must
            // not stretch the period past the helper's base resume gap).
            const ULONGLONG nextTick = moveStart + static_cast<ULONGLONG>(moves) * 20;
            const ULONGLONG now = ::GetTickCount64();
            if (nextTick > now) {
                PumpMessages(static_cast<DWORD>(nextTick - now));
            }
        }
        std::printf("  movement: %d real requests in ~1 s, max reply latency %llu ms\n", moves,
                    static_cast<unsigned long long>(maxLatency));
        ASSERT_TRUE(moves >= 20);
        ASSERT_TRUE(maxLatency < 500);
        const ULONGLONG gatherEnd = ::GetTickCount64() + 8000;
        while (::GetTickCount64() < gatherEnd && ends < 1) {
            PumpMessages(10);
            pellic::ElementProbeResult r;
            while (probe.TakeResult(r)) {
                tally(r);
                r = pellic::ElementProbeResult{};
            }
        }
        std::printf("  movement/resume: prefetched=%d/%d/%d terminators=%d\n", seen1, seen2, seen3, ends);
        ASSERT_TRUE(seen1 == 1 && seen2 == 1 && seen3 == 1);
        ASSERT_TRUE(ends == 1);
        probe.Stop();
    }

    // --- (a3) retry cap: a window always cut short is given up on, batch ends ---
    {
        ::SetEnvironmentVariableW(L"PELLIC_FAKE_PROBE_HELPER_MODE", L"prefetch-cut");
        pellic::SetElementProbeHelperExeForTest(fakeExe.wstring());
        pellic::ElementProbe probe;
        ASSERT_TRUE(probe.Start(msgWnd, WM_APP + 50));
        const HWND fakeCut = reinterpret_cast<HWND>(static_cast<uintptr_t>(0xD001));
        const HWND fakeOk1 = reinterpret_cast<HWND>(static_cast<uintptr_t>(0xD101));
        const HWND fakeOk2 = reinterpret_cast<HWND>(static_cast<uintptr_t>(0xD202));
        int seenCut = 0, seenOk1 = 0, seenOk2 = 0, ends = 0;
        const auto tally = [&](const pellic::ElementProbeResult& r) {
            if (r.isPrefetchEnd) {
                ++ends;
            } else if (r.isPrefetch && r.hwnd == fakeCut) {
                ++seenCut;
            } else if (r.isPrefetch && r.hwnd == fakeOk1) {
                ++seenOk1;
            } else if (r.isPrefetch && r.hwnd == fakeOk2) {
                ++seenOk2;
            }
        };
        pellic::ElementProbeResult res;
        probe.Request(winA, ptA);
        {
            const ULONGLONG end = ::GetTickCount64() + 4000;
            bool ok = false;
            while (::GetTickCount64() < end && !ok) {
                PumpMessages(10);
                pellic::ElementProbeResult r;
                if (probe.TakeResult(r) && !r.isPrefetch && !r.isPrefetchEnd && r.hwnd == winA) {
                    res = std::move(r);
                    ok = true;
                }
            }
            ASSERT_TRUE(ok);
        }
        // fakeCut is nearest, so it is the fake's first (always-cut) window.
        probe.RequestPrefetch({{winA, rectA},
                               {fakeOk2, RECT{rectA.right + 760, rectA.top, rectA.right + 1060, rectA.top + 300}},
                               {fakeCut, RECT{rectA.right + 40, rectA.top, rectA.right + 340, rectA.top + 300}},
                               {fakeOk1, RECT{rectA.right + 400, rectA.top, rectA.right + 700, rectA.top + 300}}},
                              ptA, winA);
        const ULONGLONG tBatch = ::GetTickCount64();
        const ULONGLONG gatherEnd = tBatch + 8000;
        while (::GetTickCount64() < gatherEnd && ends < 1) {
            PumpMessages(10);
            pellic::ElementProbeResult r;
            while (probe.TakeResult(r)) {
                tally(r);
                r = pellic::ElementProbeResult{};
            }
        }
        const ULONGLONG batchMs = ::GetTickCount64() - tBatch;
        std::printf("  retry cap: cut=%d ok=%d/%d terminators=%d in %llu ms\n", seenCut, seenOk1, seenOk2,
                    ends, static_cast<unsigned long long>(batchMs));
        ASSERT_TRUE(seenCut == 0);  // given up on after the capped attempts, no frame
        ASSERT_TRUE(seenOk1 == 1 && seenOk2 == 1);  // the rest of the batch still arrives
        ASSERT_TRUE(ends == 1);  // terminator exactly once, batch really ended
        ASSERT_TRUE(batchMs < 6000);  // bounded: no endless retry loop
        // The helper still serves real requests promptly after giving up.
        const ULONGLONG tReq = ::GetTickCount64();
        probe.Request(winB, ptB);
        bool ok = false;
        const ULONGLONG end2 = ::GetTickCount64() + 2000;
        while (::GetTickCount64() < end2 && !ok) {
            PumpMessages(10);
            pellic::ElementProbeResult r;
            while (probe.TakeResult(r)) {
                if (!r.isPrefetch && !r.isPrefetchEnd && r.hwnd == winB) {
                    ok = true;
                }
                r = pellic::ElementProbeResult{};
            }
        }
        ASSERT_TRUE(ok);
        ASSERT_TRUE(::GetTickCount64() - tReq < 1000);
        probe.Stop();
    }

    // --- (a2) hung prefetch window: real request times out into the Win32 fallback ---
    {
        ::SetEnvironmentVariableW(L"PELLIC_FAKE_PROBE_HELPER_MODE", L"prefetch-hang");
        pellic::SetElementProbeHelperExeForTest(fakeExe.wstring());
        pellic::ElementProbe probe;
        ASSERT_TRUE(probe.Start(msgWnd, WM_APP + 50));
        auto takeReal = [&](HWND want, DWORD budgetMs, pellic::ElementProbeResult& out) {
            const ULONGLONG end = ::GetTickCount64() + budgetMs;
            while (::GetTickCount64() < end) {
                PumpMessages(10);
                pellic::ElementProbeResult r;
                if (probe.TakeResult(r) && !r.isPrefetch && !r.isPrefetchEnd && r.hwnd == want) {
                    out = std::move(r);
                    return true;
                }
            }
            return false;
        };
        pellic::ElementProbeResult res;
        probe.Request(winA, ptA);
        ASSERT_TRUE(takeReal(winA, 4000, res));
        probe.RequestPrefetch({{winB, rectB}}, ptA, winA);
        PumpMessages(200);  // batch started; the fake now sleeps 30 s on its first window
        const ULONGLONG t0 = ::GetTickCount64();
        probe.Request(winB, ptBButton);
        ASSERT_TRUE(takeReal(winB, 8000, res));
        const ULONGLONG elapsed = ::GetTickCount64() - t0;
        std::printf("  hang fallback: Win32 answer in %llu ms\n", static_cast<unsigned long long>(elapsed));
        ASSERT_TRUE(elapsed < 7000);
        ASSERT_TRUE(res.hwnd == winB && !res.elements.empty() && NearRect(res.elements.back().rect, buttonBRect));
        probe.Stop();
    }
    ::SetEnvironmentVariableW(L"PELLIC_FAKE_PROBE_HELPER_MODE", nullptr);
    pellic::SetElementProbeHelperExeForTest((GetExeDir() / L"Pellic.exe").wstring());

    // --- (b) real helper + overlay: instant cross-window resolution from the cache ---
    {
        const RECT virtualRect{
            ::GetSystemMetrics(SM_XVIRTUALSCREEN), ::GetSystemMetrics(SM_YVIRTUALSCREEN),
            ::GetSystemMetrics(SM_XVIRTUALSCREEN) + ::GetSystemMetrics(SM_CXVIRTUALSCREEN),
            ::GetSystemMetrics(SM_YVIRTUALSCREEN) + ::GetSystemMetrics(SM_CYVIRTUALSCREEN)};
        pellic::ImageBuffer desktop = pellic::ImageBuffer::Create(virtualRect.right - virtualRect.left,
                                                                  virtualRect.bottom - virtualRect.top);
        ASSERT_TRUE(!desktop.Empty());
        // Place both test windows fully inside the actual virtual screen. The fixed
        // creation coordinates (B at x=1020) assumed a landscape virtual screen at
        // least ~1900 px wide; on a portrait/narrow virtual screen (measured
        // 1080x2244 here) B's pane point falls outside the virtual rect, the overlay
        // clamps the hover point to the edge, the snapshot lookup misses there and
        // the cross-window move takes the transition hold instead of the cache hit.
        // Side by side when that fits, stacked when only the height allows it.
        {
            const int ax = virtualRect.left + 100;
            const int ay = virtualRect.top + 60;
            int bx = ax + 820;
            int by = ay;
            if (bx + 800 > virtualRect.right - 20) {
                bx = ax;
                by = ay + 580;
            }
            std::printf("  prefetch placement: virt=%ld,%ld %ldx%ld A=%d,%d B=%d,%d\n",
                        static_cast<long>(virtualRect.left), static_cast<long>(virtualRect.top),
                        static_cast<long>(virtualRect.right - virtualRect.left),
                        static_cast<long>(virtualRect.bottom - virtualRect.top), ax, ay, bx, by);
            ASSERT_TRUE(bx + 800 <= virtualRect.right - 20 && by + 560 <= virtualRect.bottom - 20);
            ASSERT_TRUE(::SetWindowPos(winA, nullptr, ax, ay, 800, 560, SWP_NOZORDER | SWP_NOACTIVATE) != FALSE);
            ASSERT_TRUE(::SetWindowPos(winB, nullptr, bx, by, 800, 560, SWP_NOZORDER | SWP_NOACTIVATE) != FALSE);
            ::GetWindowRect(winA, &rectA);
            ::GetWindowRect(winB, &rectB);
            // The button point below must follow the moved window.
            RECT smallest{};
            long long smallestArea = -1;
            for (HWND c = ::GetWindow(winB, GW_CHILD); c; c = ::GetWindow(c, GW_HWNDNEXT)) {
                RECT rc{};
                if (::GetWindowRect(c, &rc) == FALSE) {
                    continue;
                }
                const long long area = static_cast<long long>(rc.right - rc.left) * (rc.bottom - rc.top);
                if (smallestArea < 0 || area < smallestArea) {
                    smallestArea = area;
                    smallest = rc;
                }
            }
            ASSERT_TRUE(smallestArea > 0 && ::PtInRect(&virtualRect, POINT{(smallest.left + smallest.right) / 2,
                                                                            (smallest.top + smallest.bottom) / 2}) != FALSE);
            buttonBRect = smallest;
        }
        const POINT ptBButtonPlaced{(buttonBRect.left + buttonBRect.right) / 2,
                                    (buttonBRect.top + buttonBRect.bottom) / 2};
        // Large pane rects (children at +100,+100 size 600x360) and the pane-button points.
        RECT paneARect{}, paneBRect{};
        {
            // The large pane is the largest child window (the other child is the button).
            auto largestChildRect = [](HWND w) {
                RECT best{};
                long long bestArea = -1;
                for (HWND c = ::GetWindow(w, GW_CHILD); c; c = ::GetWindow(c, GW_HWNDNEXT)) {
                    RECT rc{};
                    if (::GetWindowRect(c, &rc) == FALSE) {
                        continue;
                    }
                    const long long area = static_cast<long long>(rc.right - rc.left) * (rc.bottom - rc.top);
                    if (area > bestArea) {
                        bestArea = area;
                        best = rc;
                    }
                }
                return best;
            };
            paneARect = largestChildRect(winA);
            paneBRect = largestChildRect(winB);
            ASSERT_TRUE(paneARect.right > paneARect.left && paneBRect.right > paneBRect.left);
        }
        const POINT onPaneB{paneBRect.left + 400, paneBRect.top + 250};
        const POINT onPaneA{paneARect.left + 400, paneARect.top + 250};

        pellic::CaptureOverlay overlay;
        overlay.SetInitialCursorPointForTest(onPaneA);
        bool finished = false;
        pellic::CaptureResult result{};
        const std::vector<pellic::WindowSnapRect> windows = {{winA, rectA}, {winB, rectB}};
        ASSERT_TRUE(overlay.Start(hInst, nullptr, desktop, virtualRect, windows,
                                  [&](pellic::CaptureResult r) { finished = true; result = r; }));
        HWND ov = overlay.Handle();
        ASSERT_TRUE(ov != nullptr);
        // Foreign topmost covers (as in TestElementSnapE2E): anchored probe paths only.
        HWND coverA = ::CreateWindowExW(WS_EX_TOPMOST | WS_EX_TOOLWINDOW, wc.lpszClassName, L"coverA",
                                        WS_POPUP | WS_VISIBLE, rectA.left, rectA.top, rectA.right - rectA.left,
                                        rectA.bottom - rectA.top, nullptr, nullptr, hInst, nullptr);
        HWND coverB = ::CreateWindowExW(WS_EX_TOPMOST | WS_EX_TOOLWINDOW, wc.lpszClassName, L"coverB",
                                        WS_POPUP | WS_VISIBLE, rectB.left, rectB.top, rectB.right - rectB.left,
                                        rectB.bottom - rectB.top, nullptr, nullptr, hInst, nullptr);
        ASSERT_TRUE(coverA && coverB);
        ::SetWindowPos(coverA, HWND_TOPMOST, rectA.left, rectA.top, rectA.right - rectA.left,
                       rectA.bottom - rectA.top, SWP_SHOWWINDOW);
        ::SetWindowPos(coverB, HWND_TOPMOST, rectB.left, rectB.top, rectB.right - rectB.left,
                       rectB.bottom - rectB.top, SWP_SHOWWINDOW);
        PumpMessages(50);

        // First answer for A (this also triggers the background prefetch of B). The
        // point is re-sent like waitHover in TestElementSnapE2E: the hidden-poll timer
        // tracks the physical cursor, which is not ours to command in this harness.
        // Re-sending the same point issues no new probe request (below the 3 px move
        // threshold), so it cannot pause the background batch either.
        auto holdPointA = [&]() {
            ::SendMessageW(ov, WM_MOUSEMOVE, 0,
                           MAKELPARAM(onPaneA.x - virtualRect.left, onPaneA.y - virtualRect.top));
        };
        bool firstOk = false;
        {
            const ULONGLONG end = ::GetTickCount64() + 10000;
            while (::GetTickCount64() < end && !firstOk) {
                holdPointA();
                PumpMessages(40);
                firstOk = NearRect(overlay.HoverRect(), paneARect);
            }
        }
        if (!firstOk) {
            const RECT hov = overlay.HoverRect();
            std::printf("  paneA=%ld,%ld %ldx%ld paneB=%ld,%ld %ldx%ld\n",
                        static_cast<long>(paneARect.left), static_cast<long>(paneARect.top),
                        static_cast<long>(paneARect.right - paneARect.left),
                        static_cast<long>(paneARect.bottom - paneARect.top),
                        static_cast<long>(paneBRect.left), static_cast<long>(paneBRect.top),
                        static_cast<long>(paneBRect.right - paneBRect.left),
                        static_cast<long>(paneBRect.bottom - paneBRect.top));
            std::printf("  firstOk timeout: hover=%ld,%ld %ldx%ld revealed=%d prefetchedA=%d windows=%d\n",
                        static_cast<long>(hov.left), static_cast<long>(hov.top),
                        static_cast<long>(hov.right - hov.left), static_cast<long>(hov.bottom - hov.top),
                        overlay.IsRevealedForTest() ? 1 : 0, overlay.PrefetchedForTest(winA) ? 1 : 0,
                        static_cast<int>(overlay.PrefetchedWindowCountForTest()));
        }
        ASSERT_TRUE(firstOk);
        // Simulated movement right after the reveal: steps inside A's pane every
        // ~20 ms for 1 s. Each step past the 3 px threshold issues a real probe
        // request, which pauses the helper's prefetch batch (real first) instead
        // of abandoning it; B must still land in the cache after movement stops.
        {
            const ULONGLONG moveEnd = ::GetTickCount64() + 1000;
            int step = 0;
            while (::GetTickCount64() < moveEnd) {
                const int off = (step % 20) * 6;
                ::SendMessageW(ov, WM_MOUSEMOVE, 0,
                               MAKELPARAM(onPaneA.x + off - virtualRect.left,
                                          onPaneA.y - virtualRect.top));
                PumpMessages(20);
                ++step;
            }
            std::printf("  overlay movement: %d steps in ~1 s, prefetchedB=%d\n", step,
                        overlay.PrefetchedForTest(winB) ? 1 : 0);
        }
        // Wait for B's whole-window snapshot to land in the cache.
        bool prefetchedB = false;
        {
            const ULONGLONG end = ::GetTickCount64() + 10000;
            while (::GetTickCount64() < end && !prefetchedB) {
                holdPointA();
                PumpMessages(40);
                prefetchedB = overlay.PrefetchedCompleteForTest(winB);
            }
        }
        std::printf("  prefetchedB=%d cachedWindows=%d\n", prefetchedB ? 1 : 0,
                    static_cast<int>(overlay.PrefetchedWindowCountForTest()));
        ASSERT_TRUE(prefetchedB);
        // Stay settled on A's pane (an inner level), so the cross-window move would
        // normally take the 150 ms transition hold.
        {
            const ULONGLONG end = ::GetTickCount64() + 5000;
            while (::GetTickCount64() < end && !NearRect(overlay.HoverRect(), paneARect)) {
                holdPointA();
                PumpMessages(40);
            }
        }
        ASSERT_TRUE(NearRect(overlay.HoverRect(), paneARect));
        // Synchronous cross-window move, no pumping: the highlight must already be B's
        // pane (prefetch cache hit, no hold -- HoverRect is empty during a hold).
        ::SendMessageW(ov, WM_MOUSEMOVE, 0,
                       MAKELPARAM(onPaneB.x - virtualRect.left, onPaneB.y - virtualRect.top));
        {
            const RECT hovB = overlay.HoverRect();
            wchar_t clsB[128]{};
            const HWND atB = ::WindowFromPoint(onPaneB);
            if (atB) {
                ::GetClassNameW(atB, clsB, static_cast<int>(std::size(clsB)));
            }
            std::printf("  cross-window sync move: hover=%ld,%ld %ldx%ld paneB=%ld,%ld %ldx%ld "
                        "prefetchedB=%d complete=%d local=%d probeWaits=%d atPointClass=%ls atPointIsCoverB=%d "
                        "atPointIsOverlay=%d winBVisible=%d\n",
                        static_cast<long>(hovB.left), static_cast<long>(hovB.top),
                        static_cast<long>(hovB.right - hovB.left), static_cast<long>(hovB.bottom - hovB.top),
                        static_cast<long>(paneBRect.left), static_cast<long>(paneBRect.top),
                        static_cast<long>(paneBRect.right - paneBRect.left),
                        static_cast<long>(paneBRect.bottom - paneBRect.top),
                        overlay.PrefetchedForTest(winB) ? 1 : 0, overlay.PrefetchedCompleteForTest(winB) ? 1 : 0,
                        overlay.HoverStatsForTest().localResolutions, overlay.HoverStatsForTest().probeRequests,
                        clsB, atB == coverB ? 1 : 0, atB == ov ? 1 : 0, ::IsWindowVisible(winB) ? 1 : 0);
            std::printf("  cross-window state: held=%d awaiting=%d chainIsB=%d chainIsA=%d virt=%ld,%ld %ldx%ld ptB=%ld,%ld\n",
                        overlay.HighlightHeldForTest() ? 1 : 0, overlay.AwaitingRevealForTest() ? 1 : 0,
                        overlay.ChainHwndForTest() == winB ? 1 : 0, overlay.ChainHwndForTest() == winA ? 1 : 0,
                        static_cast<long>(virtualRect.left), static_cast<long>(virtualRect.top),
                        static_cast<long>(virtualRect.right - virtualRect.left),
                        static_cast<long>(virtualRect.bottom - virtualRect.top),
                        static_cast<long>(onPaneB.x), static_cast<long>(onPaneB.y));
            if (const pellic::ElementSnapshot* snapB = overlay.PrefetchedSnapshotForTest(winB)) {
                std::printf("  cachedB snapshot: entries=%d entryAtPane=%d anchorPath=%d\n",
                            static_cast<int>(snapB->entries.size()), pellic::FindSnapshotEntryAt(*snapB, onPaneB),
                            static_cast<int>(snapB->anchorPath.size()));
                const int dumpN = (std::min)(static_cast<int>(snapB->entries.size()), 8);
                for (int i = 0; i < dumpN; ++i) {
                    const pellic::SnapshotEntry& e = snapB->entries[static_cast<size_t>(i)];
                    std::printf("    entry[%d] %ld,%ld %ldx%ld kind=%d parent=%d frontier=%d\n", i,
                                static_cast<long>(e.rect.left), static_cast<long>(e.rect.top),
                                static_cast<long>(e.rect.right - e.rect.left),
                                static_cast<long>(e.rect.bottom - e.rect.top), static_cast<int>(e.kind), e.parent,
                                e.frontier ? 1 : 0);
                }
            } else {
                std::printf("  cachedB snapshot: none\n");
            }
        }
        ASSERT_TRUE(NearRect(overlay.HoverRect(), paneBRect));
        PumpMessages(200);
        ::SendMessageW(ov, WM_MOUSEMOVE, 0,
                       MAKELPARAM(onPaneB.x - virtualRect.left, onPaneB.y - virtualRect.top));
        ASSERT_TRUE(NearRect(overlay.HoverRect(), paneBRect));
        // Over B's small button (outside the pane) the default is B's whole window,
        // still resolved locally from the prefetched snapshot with no pumping.
        ::SendMessageW(ov, WM_MOUSEMOVE, 0,
                       MAKELPARAM(ptBButtonPlaced.x - virtualRect.left, ptBButtonPlaced.y - virtualRect.top));
        ASSERT_TRUE(NearRect(overlay.HoverRect(), rectB));

        ::DestroyWindow(coverA);
        ::DestroyWindow(coverB);
        overlay.Cancel();
        PumpMessages(30);
        ASSERT_TRUE(finished && !result.accepted);
        ASSERT_TRUE(!overlay.IsActive());
        // Cache freed at capture end (idle RAM rule).
        ASSERT_TRUE(!overlay.PrefetchedForTest(winB));
    }

    ::DestroyWindow(msgWnd);
    ::DestroyWindow(winA);
    ::DestroyWindow(winB);
    ::UnregisterClassW(wc.lpszClassName, hInst);
}

void TestCaptureOverlayLiveE2E(HINSTANCE hInst, const std::filesystem::path& screenshotsDir) {
    std::printf("Running TestCaptureOverlayLiveE2E...\n");
    const RECT virtualRect{0, 0, 1280, 720};
    const RECT win1Rect{90, 70, 650, 460};
    const RECT win2Rect{680, 220, 1240, 640};

    pellic::ImageBuffer mockDesktop = BuildMockDesktop(win1Rect, win2Rect);
    ASSERT_TRUE(!mockDesktop.Empty());

    std::vector<pellic::WindowSnapRect> windows = {
        {nullptr, win1Rect},
        {nullptr, win2Rect},
    };

    // 1. Hover over window #1, capture overlay_hover.png, click without drag -> snaps win1Rect
    {
        pellic::CaptureOverlay overlay;
        bool finished = false;
        pellic::CaptureResult result{};
        ASSERT_TRUE(overlay.Start(hInst, nullptr, mockDesktop, virtualRect, windows, [&](pellic::CaptureResult r) {
            finished = true;
            result = r;
        }));
        ASSERT_TRUE(overlay.IsActive());
        HWND hwnd = overlay.Handle();
        ASSERT_TRUE(hwnd != nullptr && ::IsWindow(hwnd));

        ::SendMessageW(hwnd, WM_MOUSEMOVE, 0, MAKELPARAM(260, 220));
        PumpMessages(30);

        // A real mouse resting over the overlay queues its own moves; restate ours right before
        // the snapshot and the click, with nothing pumped in between.
        ::SendMessageW(hwnd, WM_MOUSEMOVE, 0, MAKELPARAM(260, 220));
        ::SendMessageW(hwnd, WM_TIMER, 1, 0);
        const std::wstring hoverPng = (screenshotsDir / L"overlay_hover.png").wstring();
        ASSERT_TRUE(SaveWindowSnapshotPng(hwnd, hoverPng));
        ASSERT_TRUE(std::filesystem::exists(hoverPng));

        ::SendMessageW(hwnd, WM_MOUSEMOVE, 0, MAKELPARAM(260, 220));
        ::SendMessageW(hwnd, WM_LBUTTONDOWN, MK_LBUTTON, MAKELPARAM(260, 220));
        ::SendMessageW(hwnd, WM_LBUTTONUP, 0, MAKELPARAM(260, 220));
        PumpMessages(30);

        ASSERT_TRUE(finished);
        ASSERT_TRUE(result.accepted);
        ASSERT_TRUE(::EqualRect(&result.screenRect, &win1Rect) != FALSE);
        ASSERT_TRUE(!overlay.IsActive());
        ASSERT_EQ(pellic::GdiplusScope::ActiveRefCount(), size_t{0});
    }

    // 2. Drag selection from (220, 180) to (884, 490), capture overlay_drag.png -> exact drag rect
    {
        pellic::CaptureOverlay overlay;
        bool finished = false;
        pellic::CaptureResult result{};
        ASSERT_TRUE(overlay.Start(hInst, nullptr, mockDesktop, virtualRect, windows, [&](pellic::CaptureResult r) {
            finished = true;
            result = r;
        }));
        HWND hwnd = overlay.Handle();
        ASSERT_TRUE(hwnd != nullptr && ::IsWindow(hwnd));

        ::SendMessageW(hwnd, WM_LBUTTONDOWN, MK_LBUTTON, MAKELPARAM(220, 180));
        ::SendMessageW(hwnd, WM_MOUSEMOVE, MK_LBUTTON, MAKELPARAM(884, 490));
        PumpMessages(30);

        ::SendMessageW(hwnd, WM_MOUSEMOVE, MK_LBUTTON, MAKELPARAM(884, 490));
        ::SendMessageW(hwnd, WM_TIMER, 1, 0);
        const std::wstring dragPng = (screenshotsDir / L"overlay_drag.png").wstring();
        ASSERT_TRUE(SaveWindowSnapshotPng(hwnd, dragPng));
        ASSERT_TRUE(std::filesystem::exists(dragPng));

        ::SendMessageW(hwnd, WM_LBUTTONUP, 0, MAKELPARAM(884, 490));
        PumpMessages(30);

        const RECT expectedDrag{220, 180, 884, 490};
        ASSERT_TRUE(finished);
        ASSERT_TRUE(result.accepted);
        ASSERT_TRUE(::EqualRect(&result.screenRect, &expectedDrag) != FALSE);
        ASSERT_TRUE(!overlay.IsActive());
        ASSERT_EQ(pellic::GdiplusScope::ActiveRefCount(), size_t{0});
    }

    // 3. Escape cancels cleanly and releases GdiplusScope
    {
        pellic::CaptureOverlay overlay;
        bool finished = false;
        pellic::CaptureResult result{};
        ASSERT_TRUE(overlay.Start(hInst, nullptr, mockDesktop, virtualRect, windows, [&](pellic::CaptureResult r) {
            finished = true;
            result = r;
        }));
        HWND hwnd = overlay.Handle();
        ASSERT_TRUE(hwnd != nullptr && ::IsWindow(hwnd));

        ::SendMessageW(hwnd, WM_KEYDOWN, VK_ESCAPE, 0);
        PumpMessages(30);

        ASSERT_TRUE(finished);
        ASSERT_TRUE(!result.accepted);
        ASSERT_TRUE(!overlay.IsActive());
        ASSERT_EQ(pellic::GdiplusScope::ActiveRefCount(), size_t{0});
    }

    // 4. 1920x1080 drag benchmark (120 simulated drag updates, verify >300 FPS capability)
    {
        pellic::ImageBuffer benchDesktop = pellic::ImageBuffer::Create(1920, 1080);
        ASSERT_TRUE(!benchDesktop.Empty());
        for (int y = 0; y < 1080; ++y) {
            uint8_t* row = benchDesktop.Pixels() + static_cast<size_t>(y) * static_cast<size_t>(benchDesktop.Stride());
            const uint8_t g = static_cast<uint8_t>((y * 140) / 1080);
            for (int x = 0; x < 1920; ++x) {
                row[static_cast<size_t>(x) * 4 + 0] = static_cast<uint8_t>((x * 180) / 1920);
                row[static_cast<size_t>(x) * 4 + 1] = g;
                row[static_cast<size_t>(x) * 4 + 2] = 44;
                row[static_cast<size_t>(x) * 4 + 3] = 255;
            }
        }

        pellic::CaptureOverlay overlay;
        bool finished = false;
        const RECT benchVirtual{0, 0, 1920, 1080};
        ASSERT_TRUE(overlay.Start(hInst, nullptr, benchDesktop, benchVirtual, {}, [&](pellic::CaptureResult) {
            finished = true;
        }));
        HWND hwnd = overlay.Handle();
        ASSERT_TRUE(hwnd != nullptr && ::IsWindow(hwnd));

        ::SendMessageW(hwnd, WM_LBUTTONDOWN, MK_LBUTTON, MAKELPARAM(200, 150));
        ::SendMessageW(hwnd, WM_MOUSEMOVE, MK_LBUTTON, MAKELPARAM(240, 190));
        ::SendMessageW(hwnd, WM_TIMER, 1, 0);

        LARGE_INTEGER freq{}, t0{}, t1{};
        ::QueryPerformanceFrequency(&freq);
        ::QueryPerformanceCounter(&t0);

        constexpr int kBenchFrames = 120;
        for (int i = 0; i < kBenchFrames; ++i) {
            const int x = 250 + ((i * 11) % 1400);
            const int y = 200 + ((i * 7) % 750);
            ::SendMessageW(hwnd, WM_MOUSEMOVE, MK_LBUTTON, MAKELPARAM(x, y));
            ::SendMessageW(hwnd, WM_TIMER, 1, 0);
        }

        ::QueryPerformanceCounter(&t1);
        const double totalMs =
            static_cast<double>(t1.QuadPart - t0.QuadPart) * 1000.0 / static_cast<double>(freq.QuadPart);
        const double avgMs = totalMs / static_cast<double>(kBenchFrames);
        const double fps = (avgMs > 0.0) ? (1000.0 / avgMs) : 0.0;
        std::printf(
            "  [Bench] CaptureOverlay 1920x1080 drag (%d frames): total=%.2f ms, avg=%.3f ms (%.1f FPS)\n",
            kBenchFrames,
            totalMs,
            avgMs,
            fps);
        if (pellic_test::SkipInteractive()) {
            pellic_test::ReportSkip("overlay drag FPS threshold (timing on shared hardware)");
        } else {
            ASSERT_TRUE(avgMs < 3.33);
        }

        ::SendMessageW(hwnd, WM_KEYDOWN, VK_ESCAPE, 0);
        PumpMessages(30);
        ASSERT_TRUE(finished);
        ASSERT_TRUE(!overlay.IsActive());
        ASSERT_EQ(pellic::GdiplusScope::ActiveRefCount(), size_t{0});
    }
}

// WM_ACTIVATEAPP(FALSE) handling: another app taking activation right after the overlay was
// shown (or while it is still hidden awaiting the probe answer) must not cancel it; one after
// the grace period still does (Alt+Tab away). The grace clock is injected, nothing sleeps.
void TestOverlayActivationGrace(HINSTANCE hInst) {
    std::printf("Running TestOverlayActivationGrace...\n");
    const RECT virtualRect{0, 0, 1280, 720};
    const RECT winRect{90, 70, 650, 460};
    pellic::ImageBuffer desktop = BuildMockDesktop(winRect, RECT{560, 220, 1180, 640});
    ASSERT_TRUE(!desktop.Empty());
    std::vector<pellic::WindowSnapRect> noHwnd = {{nullptr, winRect}};

    // (a) Shown at once (no probed window): deactivation inside the grace period keeps the
    // overlay and queues a bounded re-activation; the 4th one in the window cancels.
    {
        ULONGLONG nowMs = 1000;
        pellic::CaptureOverlay overlay;
        overlay.SetClockForTest([&]() { return nowMs; });
        bool finished = false;
        ASSERT_TRUE(overlay.Start(hInst, nullptr, desktop, virtualRect, noHwnd, [&](pellic::CaptureResult) {
            finished = true;
        }));
        HWND hwnd = overlay.Handle();
        ASSERT_TRUE(hwnd != nullptr && overlay.IsRevealedForTest());
        nowMs += 100;
        for (int i = 1; i <= 3; ++i) {
            ::SendMessageW(hwnd, WM_ACTIVATEAPP, FALSE, 0);
            ASSERT_TRUE(overlay.IsActive() && !finished);
            ASSERT_EQ(overlay.GraceReactivationsForTest(), i);
        }
        PumpMessages(30);  // the queued re-activations run; the overlay is still alive
        ASSERT_TRUE(overlay.IsActive() && !finished);
        ::SendMessageW(hwnd, WM_ACTIVATEAPP, FALSE, 0);  // bounded: the 4th cancels
        PumpMessages(30);
        ASSERT_TRUE(finished && !overlay.IsActive());
    }

    // (c) After the grace period the old behaviour holds: deactivation cancels.
    {
        ULONGLONG nowMs = 5000;
        pellic::CaptureOverlay overlay;
        overlay.SetClockForTest([&]() { return nowMs; });
        bool finished = false;
        pellic::CaptureResult result{};
        ASSERT_TRUE(overlay.Start(hInst, nullptr, desktop, virtualRect, noHwnd, [&](pellic::CaptureResult r) {
            finished = true;
            result = r;
        }));
        HWND hwnd = overlay.Handle();
        ASSERT_TRUE(hwnd != nullptr);
        nowMs += 499;
        ::SendMessageW(hwnd, WM_ACTIVATEAPP, FALSE, 0);
        ASSERT_TRUE(overlay.IsActive() && !finished);  // still inside the grace period
        nowMs += 2;                                    // 501 ms after shown
        ::SendMessageW(hwnd, WM_ACTIVATEAPP, FALSE, 0);
        PumpMessages(30);
        ASSERT_TRUE(finished && !result.accepted && !overlay.IsActive());
    }

    // (d) A deactivation whose new thread is the overlay's own thread is spurious (the show /
    // AttachThreadInput dance inside the app): it never cancels, however late, and uses no
    // grace re-activation.
    {
        ULONGLONG nowMs = 9000;
        pellic::CaptureOverlay overlay;
        overlay.SetClockForTest([&]() { return nowMs; });
        bool finished = false;
        ASSERT_TRUE(overlay.Start(hInst, nullptr, desktop, virtualRect, noHwnd, [&](pellic::CaptureResult) {
            finished = true;
        }));
        HWND hwnd = overlay.Handle();
        ASSERT_TRUE(hwnd != nullptr && overlay.IsRevealedForTest());
        nowMs += 60000;
        for (int i = 0; i < 5; ++i) {
            ::SendMessageW(hwnd, WM_ACTIVATEAPP, FALSE, static_cast<LPARAM>(::GetCurrentThreadId()));
            ASSERT_TRUE(overlay.IsActive() && !finished);
            ASSERT_EQ(overlay.GraceReactivationsForTest(), 0);
        }
        ::SendMessageW(hwnd, WM_ACTIVATEAPP, FALSE, 0);  // another thread, long after the grace: cancels
        PumpMessages(30);
        ASSERT_TRUE(finished && !overlay.IsActive());
    }

    // (e) A deactivation delivered synchronously from inside the show (before any show or
    // activate call ran, clock unchanged) already falls inside the grace period: the
    // timestamp is set before the show, so it re-activates instead of cancelling.
    {
        ULONGLONG nowMs = 20000;
        pellic::CaptureOverlay overlay;
        overlay.SetClockForTest([&]() { return nowMs; });
        bool finished = false;
        overlay.SetBeforeActivateHookForTest([&]() {
            ::SendMessageW(overlay.Handle(), WM_ACTIVATEAPP, FALSE, 0);
        });
        ASSERT_TRUE(overlay.Start(hInst, nullptr, desktop, virtualRect, noHwnd, [&](pellic::CaptureResult) {
            finished = true;
        }));
        ASSERT_TRUE(overlay.IsActive() && !finished);
        ASSERT_EQ(overlay.GraceReactivationsForTest(), 1);
        PumpMessages(30);
        ASSERT_TRUE(overlay.IsActive() && !finished);
        overlay.Cancel();
        PumpMessages(30);
        ASSERT_TRUE(finished && !overlay.IsActive());
    }

    // (b) Still hidden, awaiting the probe answer (cursor over a window with an HWND, helper
    // running): deactivation never cancels, however late (the clock is far past the grace period).
    {
        HWND appWin = ::CreateWindowExW(0, L"STATIC", L"grace-app", WS_POPUP, winRect.left, winRect.top,
                                        winRect.right - winRect.left, winRect.bottom - winRect.top,
                                        nullptr, nullptr, hInst, nullptr);
        ASSERT_TRUE(appWin != nullptr);
        std::vector<pellic::WindowSnapRect> withHwnd = {{appWin, winRect}};
        ULONGLONG nowMs = 100000;
        pellic::CaptureOverlay overlay;
        overlay.SetClockForTest([&]() { return nowMs; });
        overlay.SetInitialCursorPointForTest(POINT{300, 200});
        bool finished = false;
        ASSERT_TRUE(overlay.Start(hInst, nullptr, desktop, virtualRect, withHwnd, [&](pellic::CaptureResult) {
            finished = true;
        }));
        HWND hwnd = overlay.Handle();
        ASSERT_TRUE(hwnd != nullptr);
        if (!overlay.ProbeRunningForTest() || overlay.IsRevealedForTest()) {
            pellic_test::ReportSkip("hidden-wait deactivation (element probe helper not running)");
        } else {
            nowMs += 60000;
            ::SendMessageW(hwnd, WM_ACTIVATEAPP, FALSE, 0);
            ASSERT_TRUE(overlay.IsActive() && !finished);
            ASSERT_TRUE(!::IsWindowVisible(hwnd) && !overlay.IsRevealedForTest());
            ASSERT_EQ(overlay.GraceReactivationsForTest(), 0);
        }
        overlay.Cancel();
        PumpMessages(30);
        ASSERT_TRUE(finished && !overlay.IsActive());
        ::DestroyWindow(appWin);
    }
}

// Fullscreen window (rect == monitor) with a content element below it: answers for
// neighbouring points disagree about whether the content region is in the chain (a
// window-level / Win32-fallback answer vs a full answer, a snapshot-built chain vs a live
// one). The highlight must not widen to the window and back while the cursor stays inside the
// content element. Answers are injected, so no helper, desktop or pumping is involved.
void TestHoverStaysOnContentArea(HINSTANCE hInst) {
    std::printf("Running TestHoverStaysOnContentArea...\n");
    const RECT screenRect{0, 0, 800, 600};      // fullscreen window == the whole screen
    const RECT contentRect{0, 60, 800, 600};    // page content below a strip
    pellic::ImageBuffer desktop = pellic::ImageBuffer::Create(800, 600);
    ASSERT_TRUE(!desktop.Empty());
    HWND appWin = ::CreateWindowExW(0, L"STATIC", L"fullscreen-app", WS_POPUP, 0, 0, 800, 600,
                                    nullptr, nullptr, hInst, nullptr);
    ASSERT_TRUE(appWin != nullptr);
    // No helper process: nothing but the injected answers decides the highlight.
    pellic::SetElementProbeHelperExeForTest((GetExeDir() / L"no_such_probe_helper.exe").wstring());
    std::vector<pellic::WindowSnapRect> windows = {{appWin, screenRect}};

    auto answer = [&](POINT pt, bool withContent) {
        pellic::ElementProbeResult res;
        res.hwnd = appWin;
        res.point = pt;
        if (withContent) {
            res.elements.push_back(pellic::ElementRect{contentRect, pellic::ElementKind::Document});
            res.elements.push_back(pellic::ElementRect{RECT{pt.x - 20, pt.y - 10, pt.x + 20, pt.y + 10},
                                                       pellic::ElementKind::Text});
        }  // else: the window-level answer (UIA gave nothing, or the Win32 fallback)
        return res;
    };
    auto sameRect = [](const RECT& a, const RECT& b) { return ::EqualRect(&a, &b) != FALSE; };

    pellic::CaptureOverlay overlay;
    const POINT start{300, 300};
    overlay.SetInitialCursorPointForTest(start);
    bool finished = false;
    ASSERT_TRUE(overlay.Start(hInst, nullptr, desktop, screenRect, windows, [&](pellic::CaptureResult) {
        finished = true;
    }));
    HWND ov = overlay.Handle();
    ASSERT_TRUE(ov != nullptr && overlay.ProbeRunningForTest());
    // First answer resolves the content element and reveals the overlay.
    ASSERT_TRUE(overlay.InjectProbeResultForTest(answer(start, true)));
    ASSERT_TRUE(overlay.IsRevealedForTest());
    ASSERT_TRUE(sameRect(overlay.HoverRect(), contentRect));

    // Moving about inside the content area while answers alternate: full answer, window-level
    // answer, full answer, ... The highlight must stay on the content element throughout.
    for (int i = 1; i <= 8; ++i) {
        const POINT pt{300 + i * 17, 300 + (i % 3) * 23};
        ::SendMessageW(ov, WM_MOUSEMOVE, 0, MAKELPARAM(pt.x, pt.y));
        ASSERT_TRUE(sameRect(overlay.HoverRect(), contentRect));
        overlay.InjectProbeResultForTest(answer(pt, (i % 2) == 0));
        ASSERT_TRUE(sameRect(overlay.HoverRect(), contentRect));
    }

    // Leaving the content element (over the strip above it) still widens to the window.
    const POINT strip{300, 30};
    ::SendMessageW(ov, WM_MOUSEMOVE, 0, MAKELPARAM(strip.x, strip.y));
    overlay.InjectProbeResultForTest(answer(strip, false));
    ASSERT_TRUE(sameRect(overlay.HoverRect(), screenRect));
    // ...and coming back narrows to the content element again.
    const POINT back{400, 320};
    ::SendMessageW(ov, WM_MOUSEMOVE, 0, MAKELPARAM(back.x, back.y));
    overlay.InjectProbeResultForTest(answer(back, true));
    ASSERT_TRUE(sameRect(overlay.HoverRect(), contentRect));

    overlay.Cancel();
    PumpMessages(30);
    ASSERT_TRUE(finished && !overlay.IsActive());
    ::DestroyWindow(appWin);
    pellic::SetElementProbeHelperExeForTest((GetExeDir() / L"Pellic.exe").wstring());
}

void TestPrefetchPartialSnapshotFallsBack(HINSTANCE hInst) {
    std::printf("Running TestPrefetchPartialSnapshotFallsBack...\n");
    const RECT screenRect{0, 0, 800, 600};
    const RECT rightInner{450, 100, 750, 500};
    const RECT leftInner{50, 50, 350, 550};
    pellic::ImageBuffer desktop = pellic::ImageBuffer::Create(800, 600);
    ASSERT_TRUE(!desktop.Empty());
    auto makeWin = [&](int w, int h) {
        return ::CreateWindowExW(0, L"STATIC", L"prefetch-app", WS_POPUP, 0, 0, w, h, nullptr, nullptr, hInst,
                                 nullptr);
    };
    HWND appWin = makeWin(800, 600);
    HWND frontWin = makeWin(100, 100);
    HWND hiddenWin = makeWin(100, 100);
    ASSERT_TRUE(appWin && frontWin && hiddenWin);
    // No helper process: nothing but the injected frames decides the highlight.
    pellic::SetElementProbeHelperExeForTest((GetExeDir() / L"no_such_probe_helper.exe").wstring());
    // Front to back: a small window above the app, the app, and a window entirely
    // covered by the app (never hoverable, so never prefetched).
    std::vector<pellic::WindowSnapRect> windows = {{frontWin, RECT{100, 100, 200, 200}},
                                                   {appWin, screenRect},
                                                   {hiddenWin, RECT{300, 300, 400, 400}}};
    auto sameRect = [](const RECT& a, const RECT& b) { return ::EqualRect(&a, &b) != FALSE; };
    auto entry = [](RECT rc, int parent, bool frontier = false) {
        return pellic::SnapshotEntry{rc, pellic::ElementKind::Pane, parent, frontier};
    };
    auto prefetchFrame = [&](bool partial, bool leftExpanded) {
        pellic::ElementProbeResult res;
        res.isPrefetch = true;
        res.isPartial = partial;
        res.hwnd = appWin;
        res.windowRect = screenRect;
        res.snapshot.entries.push_back(pellic::SnapshotEntry{screenRect, pellic::ElementKind::Window, -1});
        res.snapshot.entries.push_back(entry(RECT{0, 0, 400, 600}, 0, !leftExpanded));
        res.snapshot.entries.push_back(entry(RECT{400, 0, 800, 600}, 0));
        res.snapshot.entries.push_back(entry(rightInner, 2));
        if (leftExpanded) {
            res.snapshot.entries.push_back(entry(leftInner, 1));
        }
        return res;
    };

    pellic::CaptureOverlay overlay;
    const POINT start{200, 300};
    overlay.SetInitialCursorPointForTest(start);
    bool finished = false;
    ASSERT_TRUE(overlay.Start(hInst, nullptr, desktop, screenRect, windows, [&](pellic::CaptureResult) {
        finished = true;
    }));
    HWND ov = overlay.Handle();
    ASSERT_TRUE(ov != nullptr && overlay.ProbeRunningForTest());
    // The first answer (window level only) reveals the overlay and starts the prefetch:
    // the window under the cursor FIRST, the fully covered window left out.
    pellic::ElementProbeResult first;
    first.hwnd = appWin;
    first.point = start;
    ASSERT_TRUE(overlay.InjectProbeResultForTest(first));
    ASSERT_TRUE(sameRect(overlay.HoverRect(), screenRect));
    ASSERT_EQ(overlay.HoverStatsForTest().prefetchRequested, 2);
    ASSERT_TRUE(overlay.HoverStatsForTest().firstHwnd == appWin);

    // A partial snapshot (the left pane was not expanded yet): a point under the
    // unexpanded pane is NOT resolved to a coarse rectangle, it stays on the probe path...
    overlay.InjectProbeResultForTest(prefetchFrame(true, false));
    ASSERT_EQ(overlay.HoverStatsForTest().prefetchPartial, 1);
    ASSERT_TRUE(sameRect(overlay.HoverRect(), screenRect));
    // ...while a point the collected part covers resolves locally, with no answer.
    const POINT right{600, 300};
    ::SendMessageW(ov, WM_MOUSEMOVE, 0, MAKELPARAM(right.x, right.y));
    ASSERT_TRUE(sameRect(overlay.HoverRect(), rightInner));
    ASSERT_TRUE(overlay.HoverStatsForTest().localResolutions >= 1);
    // Back over the unexpanded pane: the miss is a probe wait, the highlight falls back
    // to the window (never to the partial snapshot's coarse left pane).
    const int probeRequestsBefore = overlay.HoverStatsForTest().probeRequests;
    ::SendMessageW(ov, WM_MOUSEMOVE, 0, MAKELPARAM(start.x, start.y));
    ASSERT_TRUE(sameRect(overlay.HoverRect(), screenRect));
    ASSERT_TRUE(overlay.HoverStatsForTest().probeRequests > probeRequestsBefore);

    // The final snapshot lands (the held partial is kept, the cache entry is replaced):
    // the same point now resolves locally from the cache, still without any answer.
    overlay.InjectProbeResultForTest(prefetchFrame(false, true));
    ASSERT_EQ(overlay.HoverStatsForTest().prefetchFinal, 1);
    ASSERT_TRUE(overlay.HoverStatsForTest().firstFinalReceived && overlay.HoverStatsForTest().firstComplete);
    ::SendMessageW(ov, WM_MOUSEMOVE, 0, MAKELPARAM(start.x + 30, start.y));
    ASSERT_TRUE(sameRect(overlay.HoverRect(), leftInner));
    ::SendMessageW(ov, WM_MOUSEMOVE, 0, MAKELPARAM(right.x, right.y));
    ASSERT_TRUE(sameRect(overlay.HoverRect(), rightInner));

    overlay.Cancel();
    PumpMessages(30);
    ASSERT_TRUE(finished && !overlay.IsActive());
    ::DestroyWindow(appWin);
    ::DestroyWindow(frontWin);
    ::DestroyWindow(hiddenWin);
    pellic::SetElementProbeHelperExeForTest((GetExeDir() / L"Pellic.exe").wstring());
}

void TestGalleryWindowLiveE2E(
    HINSTANCE hInst,
    const std::vector<std::wstring>& seededPaths,
    const std::filesystem::path& screenshotsDir,
    pellic::UiLanguage language) {
    std::printf("Running TestGalleryWindowLiveE2E (%s)...\n",
                language == pellic::UiLanguage::English ? "en" : "ja");
    pellic::SetUiLanguageOverrideForTest(language);
    ASSERT_EQ(seededPaths.size(), size_t{6});

    pellic::GalleryWindow gallery;
    bool requestCaptureFired = false;
    bool openEditorFired = false;
    bool openSettingsFired = false;
    std::wstring openedPath;
    bool hiddenFired = false;

    pellic::GalleryCallbacks cb;
    cb.onRequestCapture = [&]() {
        requestCaptureFired = true;
    };
    cb.onOpenEditor = [&](const std::wstring& path) {
        openEditorFired = true;
        openedPath = path;
    };
    cb.onOpenSettings = [&]() {
        openSettingsFired = true;
    };
    cb.onHidden = [&]() {
        hiddenFired = true;
    };

    ASSERT_TRUE(gallery.Show(hInst, nullptr, cb, false));
    ASSERT_TRUE(gallery.IsVisible());
    HWND hwnd = gallery.Handle();
    ASSERT_TRUE(hwnd != nullptr && ::IsWindow(hwnd));
    PumpMessages(60);

    // Verify docked within primary monitor's work area
    HMONITOR primaryMon = ::MonitorFromPoint(POINT{0, 0}, MONITOR_DEFAULTTOPRIMARY);
    MONITORINFO primaryMi{};
    primaryMi.cbSize = sizeof(primaryMi);
    ASSERT_TRUE(::GetMonitorInfoW(primaryMon, &primaryMi) != FALSE);
    RECT galleryWinRc{};
    ASSERT_TRUE(::GetWindowRect(hwnd, &galleryWinRc) != FALSE);
    ASSERT_TRUE(galleryWinRc.left >= primaryMi.rcWork.left && galleryWinRc.right <= primaryMi.rcWork.right);
    ASSERT_TRUE(galleryWinRc.top >= primaryMi.rcWork.top && galleryWinRc.bottom <= primaryMi.rcWork.bottom);

    RECT clientRc{};
    ASSERT_TRUE(::GetClientRect(hwnd, &clientRc) != FALSE);
    const int clientW = static_cast<int>(clientRc.right - clientRc.left);
    const float dpi = pellic::GetWindowDpiScale(hwnd);

    const int headerH = pellic::ScaleDip(44, dpi);
    const int padLeft = pellic::ScaleDip(12, dpi);
    const int padRight = pellic::ScaleDip(14, dpi);
    const int padTop = pellic::ScaleDip(12, dpi);
    const int gap = pellic::ScaleDip(10, dpi);
    const int availW = (std::max)(0, clientW - padLeft - padRight);
    const int cardW = (std::max)(40, (availW - gap * 2) / 3);
    const int cardH = pellic::ScaleDip(129, dpi);

    // Oldest-to-newest: #0 is top-left, #5 is row 1 col 2 (bottom-right)
    const int c0x = padLeft + cardW / 2;
    const int c0y = headerH + padTop + cardH / 2;
    const int c5x = padLeft + 2 * (cardW + gap) + cardW / 2;
    const int c5y = headerH + padTop + cardH + gap + cardH / 2;

    // Click card #0 (oldest), then Ctrl + Click card #5 (newest)
    ::SendMessageW(hwnd, WM_LBUTTONDOWN, MK_LBUTTON, MAKELPARAM(c0x, c0y));
    ::SendMessageW(hwnd, WM_LBUTTONUP, 0, MAKELPARAM(c0x, c0y));
    PumpMessages(20);

    ::SendMessageW(hwnd, WM_LBUTTONDOWN, MK_LBUTTON | MK_CONTROL, MAKELPARAM(c5x, c5y));
    ::SendMessageW(hwnd, WM_LBUTTONUP, MK_CONTROL, MAKELPARAM(c5x, c5y));
    PumpMessages(30);

    const auto selected = gallery.SelectedPaths();
    ASSERT_EQ(selected.size(), size_t{2});
    if (selected.size() == 2) {
        ASSERT_EQ(selected[0], seededPaths[0]);
        ASSERT_EQ(selected[1], seededPaths[5]);
    }

    const std::wstring galleryPng = (screenshotsDir / ScreenshotName(L"gallery", language)).wstring();
    ASSERT_TRUE(SaveWindowSnapshotPng(hwnd, galleryPng));
    ASSERT_TRUE(std::filesystem::exists(galleryPng));

    // Double click card #0 -> onOpenEditor fired with oldest path
    ::SendMessageW(hwnd, WM_LBUTTONDBLCLK, MK_LBUTTON, MAKELPARAM(c0x, c0y));
    PumpMessages(20);
    ASSERT_TRUE(openEditorFired);
    ASSERT_EQ(openedPath, seededPaths[0]);

    // Explicit regression test for top-right header buttons:
    // 0: Capture, 1: OpenFolder, 2: Settings, 3: Pin, 4: Close
    const int btnW = pellic::ScaleDip(30, dpi);
    const int btnH = pellic::ScaleDip(28, dpi);
    const int btnGap = pellic::ScaleDip(4, dpi);
    const int rightPad = pellic::ScaleDip(10, dpi);
    const int btnCy = (headerH - btnH) / 2 + btnH / 2;
    auto headerBtnCenterX = [&](int idx) {
        const int reverseIdx = (5 - 1) - idx;
        const int right = clientW - rightPad - reverseIdx * (btnW + btnGap);
        return right - btnW / 2;
    };
    auto clickHeaderBtn = [&](int idx) {
        const int bx = headerBtnCenterX(idx);
        ::SendMessageW(hwnd, WM_LBUTTONDOWN, MK_LBUTTON, MAKELPARAM(bx, btnCy));
        ::SendMessageW(hwnd, WM_LBUTTONUP, 0, MAKELPARAM(bx, btnCy));
        PumpMessages(20);
    };

    // Pin toggle false -> true -> false
    ASSERT_TRUE(!gallery.IsPinned());
    clickHeaderBtn(3);
    ASSERT_TRUE(gallery.IsPinned());
    clickHeaderBtn(3);
    ASSERT_TRUE(!gallery.IsPinned());

    // Settings gear button
    clickHeaderBtn(2);
    ASSERT_TRUE(openSettingsFired);

    // Capture button
    clickHeaderBtn(0);
    ASSERT_TRUE(requestCaptureFired);

    // Close button
    clickHeaderBtn(4);
    ASSERT_TRUE(hiddenFired);
    ASSERT_TRUE(!gallery.IsVisible());
    ASSERT_EQ(pellic::GdiplusScope::ActiveRefCount(), size_t{0});

    // Auto-hide disabled when duration is 0
    hiddenFired = false;
    gallery.SetAutoHideDurationMs(0);
    ASSERT_TRUE(gallery.Show(hInst, nullptr, cb, true));
    ASSERT_TRUE(gallery.IsVisible());
    PumpMessages(300);
    ASSERT_TRUE(!hiddenFired);
    ASSERT_TRUE(gallery.IsVisible());
    gallery.HideAndRelease();
    PumpMessages(20);
    ASSERT_TRUE(hiddenFired);

    // Auto-hide timer verification (250ms, pump up to 1.5s)
    hiddenFired = false;
    gallery.SetAutoHideDurationMs(250);
    ASSERT_TRUE(gallery.Show(hInst, nullptr, cb, true));
    ASSERT_TRUE(gallery.IsVisible());

    const ULONGLONG startTick = ::GetTickCount64();
    bool sentLeaveHint = false;
    while (!hiddenFired && (::GetTickCount64() - startTick) < 1500) {
        PumpMessages(25);
        if (!hiddenFired && !sentLeaveHint && (::GetTickCount64() - startTick) > 450) {
            HWND curHwnd = gallery.Handle();
            POINT pt{};
            RECT wr{};
            if (curHwnd && ::GetCursorPos(&pt) && ::GetWindowRect(curHwnd, &wr) && ::PtInRect(&wr, pt)) {
                // Small screens (CI runners) put the cursor over the docked gallery, which
                // correctly pauses auto-hide; move it outside before signalling the leave.
                const int outX = (wr.left - 40 >= ::GetSystemMetrics(SM_XVIRTUALSCREEN)) ? wr.left - 40 : wr.right + 40;
                ::SetCursorPos(outX, wr.top + 10);
                ::SendMessageW(curHwnd, WM_MOUSELEAVE, 0, 0);
                sentLeaveHint = true;
            }
        }
    }

    ASSERT_TRUE(hiddenFired);
    ASSERT_TRUE(!gallery.IsVisible());
    ASSERT_EQ(pellic::GdiplusScope::ActiveRefCount(), size_t{0});
}

double QueryMillisNow() {
    static LARGE_INTEGER freq{};
    if (freq.QuadPart == 0) {
        ::QueryPerformanceFrequency(&freq);
    }
    LARGE_INTEGER now{};
    ::QueryPerformanceCounter(&now);
    return static_cast<double>(now.QuadPart) * 1000.0 / static_cast<double>(freq.QuadPart);
}

void ClearDirectoryFiles(const std::filesystem::path& dir) {
    std::error_code ec;
    std::filesystem::create_directories(dir, ec);
    for (const auto& entry : std::filesystem::directory_iterator(dir, ec)) {
        if (entry.is_regular_file()) {
            std::error_code removeEc;
            std::filesystem::remove(entry.path(), removeEc);
        }
    }
}

size_t CountThumbCacheFiles(const std::filesystem::path& dir) {
    size_t count = 0;
    std::error_code ec;
    for (const auto& entry : std::filesystem::directory_iterator(dir, ec)) {
        if (entry.is_regular_file() && entry.path().extension() == L".bin") {
            ++count;
        }
    }
    return count;
}

// 3840x2160 captures: large enough that a full-resolution GDI+ decode costs ~100 ms each.
std::vector<std::wstring> SeedLargeJpegs(const std::filesystem::path& dir, int count) {
    std::filesystem::create_directories(dir);
    ClearDirectoryFiles(dir);
    const std::filesystem::path patternDir = dir / L"patterns";
    ClearDirectoryFiles(patternDir);

    const int imgW = 3840;
    const int imgH = 2160;
    std::vector<std::filesystem::path> patterns;
    for (int variant = 0; variant < 3; ++variant) {
        const std::filesystem::path path = patternDir / (L"pattern_" + std::to_wstring(variant) + L".jpg");
        auto img = pellic::ImageBuffer::Create(imgW, imgH);
        if (img.Empty()) {
            continue;
        }
        for (int y = 0; y < imgH; ++y) {
            uint8_t* row = img.Pixels() + static_cast<size_t>(y) * static_cast<size_t>(img.Stride());
            const int band = (y * 3) / imgH;
            for (int x = 0; x < imgW; ++x) {
                const bool bright = (((x / 240) + (y / 240)) % 2) == 0;
                uint8_t b = bright ? 238 : 30;
                uint8_t g = bright ? 224 : 38;
                uint8_t r = bright ? 206 : 52;
                if (band == 1) {
                    r = 244;
                    g = 122;
                    b = 58;
                } else if (band == 2) {
                    r = 64;
                    g = 198;
                    b = 242;
                }
                row[static_cast<size_t>(x) * 4 + 0] = b;
                row[static_cast<size_t>(x) * 4 + 1] = g;
                row[static_cast<size_t>(x) * 4 + 2] = r;
                row[static_cast<size_t>(x) * 4 + 3] = 0xFF;
            }
        }
        img.SaveAsJpeg(path.wstring(), 92);
        patterns.push_back(path);
    }

    std::vector<std::wstring> paths;
    for (int i = 0; i < count; ++i) {
        wchar_t name[64]{};
        std::swprintf(name, std::size(name), L"Pellic_20260401_10%04d.jpg", i);
        const std::filesystem::path target = dir / name;
        std::error_code ec;
        if (!patterns.empty()) {
            std::filesystem::copy_file(
                patterns[static_cast<size_t>(i) % patterns.size()],
                target,
                std::filesystem::copy_options::overwrite_existing,
                ec);
        }
        std::error_code timeEc;
        std::filesystem::last_write_time(
            target,
            std::filesystem::file_time_type(std::filesystem::file_time_type::duration(
                133200000000000000ll + static_cast<int64_t>(i) * 10000000000ll)),
            timeEc);
        paths.push_back(target.wstring());
    }
    return paths;
}

pellic::ImageBuffer CaptureWindowPixels(HWND hwnd) {
    if (!hwnd || !::IsWindow(hwnd)) {
        return {};
    }
    RECT rc{};
    if (!::GetWindowRect(hwnd, &rc)) {
        return {};
    }
    const int w = static_cast<int>(rc.right - rc.left);
    const int h = static_cast<int>(rc.bottom - rc.top);
    if (w <= 0 || h <= 0) {
        return {};
    }

    pellic::ImageBuffer buf = pellic::ImageBuffer::Create(w, h);
    if (buf.Empty()) {
        return {};
    }

    HDC screenDC = ::GetDC(nullptr);
    pellic::UniqueHDC memDC(::CreateCompatibleDC(screenDC ? screenDC : nullptr));
    if (screenDC) {
        ::ReleaseDC(nullptr, screenDC);
    }
    if (!memDC) {
        return {};
    }

    HGDIOBJ oldBmp = ::SelectObject(memDC.get(), buf.Bitmap());
    const size_t totalBytes = static_cast<size_t>(buf.Stride()) * static_cast<size_t>(h);
    std::memset(buf.Pixels(), 0, totalBytes);
    if (!::PrintWindow(hwnd, memDC.get(), PW_RENDERFULLCONTENT)) {
        std::memset(buf.Pixels(), 0, totalBytes);
        ::SendMessageW(
            hwnd,
            WM_PRINT,
            reinterpret_cast<WPARAM>(memDC.get()),
            PRF_CLIENT | PRF_NONCLIENT | PRF_CHILDREN | PRF_ERASEBKGND);
    }
    ::GdiFlush();
    ::SelectObject(memDC.get(), oldBmp);
    return buf;
}

bool RectHasBrightPixel(const pellic::ImageBuffer& buf, const RECT& rc, int threshold) {
    if (buf.Empty()) {
        return false;
    }
    const int x0 = (std::max)(0, static_cast<int>(rc.left));
    const int y0 = (std::max)(0, static_cast<int>(rc.top));
    const int x1 = (std::min)(buf.Width(), static_cast<int>(rc.right));
    const int y1 = (std::min)(buf.Height(), static_cast<int>(rc.bottom));
    for (int y = y0; y < y1; ++y) {
        const uint8_t* row = buf.Pixels() + static_cast<size_t>(y) * static_cast<size_t>(buf.Stride());
        for (int x = x0; x < x1; ++x) {
            const uint8_t b = row[static_cast<size_t>(x) * 4 + 0];
            const uint8_t g = row[static_cast<size_t>(x) * 4 + 1];
            const uint8_t r = row[static_cast<size_t>(x) * 4 + 2];
            if (b >= threshold || g >= threshold || r >= threshold) {
                return true;
            }
        }
    }
    return false;
}

// Thumbnail well of the oldest card (top-left), in client coordinates.
bool GetFirstCardWellRect(HWND hwnd, RECT& outRect) {
    if (!hwnd || !::IsWindow(hwnd)) {
        return false;
    }
    RECT clientRc{};
    if (!::GetClientRect(hwnd, &clientRc)) {
        return false;
    }
    const int clientW = static_cast<int>(clientRc.right - clientRc.left);
    const float dpi = pellic::GetWindowDpiScale(hwnd);
    const int headerH = pellic::ScaleDip(44, dpi);
    const int padLeft = pellic::ScaleDip(12, dpi);
    const int padRight = pellic::ScaleDip(14, dpi);
    const int padTop = pellic::ScaleDip(12, dpi);
    const int gap = pellic::ScaleDip(10, dpi);
    const int inset = pellic::ScaleDip(5, dpi);
    const int wellH = pellic::ScaleDip(98, dpi);
    const int availW = (std::max)(0, clientW - padLeft - padRight);
    const int cardW = (std::max)(40, (availW - gap * 2) / 3);

    outRect.left = padLeft + inset;
    outRect.top = headerH + padTop + inset;
    outRect.right = padLeft + cardW - inset;
    outRect.bottom = outRect.top + wellH;
    return outRect.right > outRect.left && outRect.bottom > outRect.top;
}

struct GalleryShowTiming {
    bool shown = false;
    double firstFrameMs = 0.0;
    double allThumbnailsMs = 0.0;
    size_t pendingAfterShow = 0;
};

GalleryShowTiming ShowGalleryMeasured(
    pellic::GalleryWindow& gallery,
    HINSTANCE hInst,
    const pellic::GalleryCallbacks& cb,
    DWORD timeoutMs) {
    GalleryShowTiming timing;
    const double start = QueryMillisNow();
    timing.shown = gallery.Show(hInst, nullptr, cb, false);
    timing.firstFrameMs = QueryMillisNow() - start;
    timing.pendingAfterShow = gallery.PendingThumbnailCount();

    const double deadline = start + static_cast<double>(timeoutMs);
    while (timing.shown && gallery.PendingThumbnailCount() > 0 && QueryMillisNow() < deadline) {
        PumpMessages(5);
    }
    timing.allThumbnailsMs = QueryMillisNow() - start;
    return timing;
}

double MedianOf3(double a, double b, double c) {
    double values[3] = {a, b, c};
    std::sort(values, values + 3);
    return values[1];
}

void TestGalleryThumbnailLoadTiming(HINSTANCE hInst, const std::filesystem::path& baseTmpDir) {
    std::printf("Running TestGalleryThumbnailLoadTiming...\n");

    const std::filesystem::path shotsDir = baseTmpDir / L"large_shots";
    const std::filesystem::path thumbsDir = baseTmpDir / L"large_thumbs";
    const std::vector<std::wstring> seeded = SeedLargeJpegs(shotsDir, 15);
    ASSERT_EQ(seeded.size(), size_t{15});

    pellic::SetStorageDirOverrideForTest(shotsDir.wstring());
    pellic::SetThumbnailCacheDirOverrideForTest(thumbsDir.wstring());
    ClearDirectoryFiles(thumbsDir);
    ASSERT_EQ(CountThumbCacheFiles(thumbsDir), size_t{0});

    pellic::GalleryWindow gallery;
    pellic::GalleryCallbacks cb;
    RECT wellRc{};

    // Cold: empty disk cache each time, so every visible card needs a real decode.
    // Three runs because a single sample is easily disturbed by unrelated machine activity.
    std::vector<GalleryShowTiming> coldRuns;
    for (int run = 0; run < 3; ++run) {
        ClearDirectoryFiles(thumbsDir);
        const GalleryShowTiming timing = ShowGalleryMeasured(gallery, hInst, cb, 20000);
        coldRuns.push_back(timing);
        ASSERT_TRUE(timing.shown);
        ASSERT_TRUE(timing.pendingAfterShow > 0);
        ASSERT_TRUE(CountThumbCacheFiles(thumbsDir) > 0);

        if (run == 0) {
            ASSERT_TRUE(GetFirstCardWellRect(gallery.Handle(), wellRc));
            const pellic::ImageBuffer frame = CaptureWindowPixels(gallery.Handle());
            ASSERT_TRUE(!frame.Empty());
            ASSERT_TRUE(RectHasBrightPixel(frame, wellRc, 150));
        }

        gallery.HideAndRelease();
        PumpMessages(20);
        ASSERT_TRUE(!gallery.IsVisible());
        ASSERT_EQ(gallery.PendingThumbnailCount(), size_t{0});
        ASSERT_EQ(pellic::GdiplusScope::ActiveRefCount(), size_t{0});
    }

    const double coldFirstFrame = MedianOf3(
        coldRuns[0].firstFrameMs, coldRuns[1].firstFrameMs, coldRuns[2].firstFrameMs);
    const double coldAllThumbs = MedianOf3(
        coldRuns[0].allThumbnailsMs, coldRuns[1].allThumbnailsMs, coldRuns[2].allThumbnailsMs);

    // Warm: same sources with a populated disk cache; nothing may be decoded or rewritten.
    const size_t cachedFiles = CountThumbCacheFiles(thumbsDir);
    std::vector<GalleryShowTiming> warmRuns;
    for (int run = 0; run < 3; ++run) {
        const GalleryShowTiming timing = ShowGalleryMeasured(gallery, hInst, cb, 20000);
        warmRuns.push_back(timing);
        ASSERT_TRUE(timing.shown);
        ASSERT_TRUE(timing.pendingAfterShow > 0);

        if (run == 2) {
            const pellic::ImageBuffer frame = CaptureWindowPixels(gallery.Handle());
            ASSERT_TRUE(!frame.Empty());
            ASSERT_TRUE(RectHasBrightPixel(frame, wellRc, 150));
        }

        gallery.HideAndRelease();
        PumpMessages(20);
        ASSERT_EQ(gallery.PendingThumbnailCount(), size_t{0});
        ASSERT_EQ(pellic::GdiplusScope::ActiveRefCount(), size_t{0});
    }

    const double warmFirstFrame = MedianOf3(
        warmRuns[0].firstFrameMs, warmRuns[1].firstFrameMs, warmRuns[2].firstFrameMs);
    const double warmAllThumbs = MedianOf3(
        warmRuns[0].allThumbnailsMs, warmRuns[1].allThumbnailsMs, warmRuns[2].allThumbnailsMs);

    ASSERT_EQ(CountThumbCacheFiles(thumbsDir), cachedFiles);

    std::printf(
        "  cold: first frame %.1f ms (runs %.1f/%.1f/%.1f), all visible thumbnails %.1f ms (runs %.1f/%.1f/%.1f)\n",
        coldFirstFrame,
        coldRuns[0].firstFrameMs,
        coldRuns[1].firstFrameMs,
        coldRuns[2].firstFrameMs,
        coldAllThumbs,
        coldRuns[0].allThumbnailsMs,
        coldRuns[1].allThumbnailsMs,
        coldRuns[2].allThumbnailsMs);
    std::printf(
        "  warm: first frame %.1f ms (runs %.1f/%.1f/%.1f), all visible thumbnails %.1f ms (runs %.1f/%.1f/%.1f, %zu cached files)\n",
        warmFirstFrame,
        warmRuns[0].firstFrameMs,
        warmRuns[1].firstFrameMs,
        warmRuns[2].firstFrameMs,
        warmAllThumbs,
        warmRuns[0].allThumbnailsMs,
        warmRuns[1].allThumbnailsMs,
        warmRuns[2].allThumbnailsMs,
        cachedFiles);

    // The frame must be complete immediately: painting never waits on decoding.
    ASSERT_TRUE(coldFirstFrame < 250.0);
    ASSERT_TRUE(warmFirstFrame < 250.0);
    ASSERT_TRUE(coldAllThumbs < 15000.0);
    ASSERT_TRUE(warmAllThumbs < 1500.0);
    // warm vs cold ordering is load-sensitive; the cache-file-count check proves warm runs skip decoding.

    pellic::SetStorageDirOverrideForTest(baseTmpDir.wstring());
    pellic::SetThumbnailCacheDirOverrideForTest(L"");
}

// A poster helper that is still running must never delay hiding the gallery: the worker kills
// the helper it started and the join returns at once. The helper is a fake that sleeps 30 s.
void TestGalleryHideWithPosterInFlight(HINSTANCE hInst, const std::filesystem::path& baseTmpDir) {
    std::printf("Running TestGalleryHideWithPosterInFlight...\n");
    const std::filesystem::path dir = baseTmpDir / L"poster_inflight";
    std::error_code ec;
    std::filesystem::remove_all(dir, ec);
    std::filesystem::create_directories(dir);
    for (int i = 0; i < 3; ++i) {
        std::ofstream((dir / (L"clip" + std::to_wstring(i) + L".mp4")).wstring(), std::ios::binary) << "not a real mp4";
    }
    pellic::SetStorageDirOverrideForTest(dir.wstring());
    pellic::SetThumbnailCacheDirOverrideForTest((dir / L"thumbs").wstring());
    ::SetEnvironmentVariableW(
        L"PELLIC_POSTER_HELPER_CMD", L"powershell.exe -NoProfile -NonInteractive -Command Start-Sleep -Seconds 30 #");

    {
        pellic::GalleryWindow gallery;
        pellic::GalleryCallbacks cb;
        ASSERT_TRUE(gallery.Show(hInst, nullptr, cb, false));
        PumpMessages(1200);  // the worker has started the (fake) helper by now
        ASSERT_TRUE(gallery.PendingThumbnailCount() > 0);

        const double start = QueryMillisNow();
        gallery.HideAndRelease();
        const double hideMs = QueryMillisNow() - start;
        std::printf("  hide with a poster helper in flight: %.1f ms\n", hideMs);
        ASSERT_TRUE(hideMs < 400.0);
        ASSERT_EQ(gallery.PendingThumbnailCount(), size_t{0});
    }

    ::SetEnvironmentVariableW(L"PELLIC_POSTER_HELPER_CMD", nullptr);
    pellic::SetStorageDirOverrideForTest(baseTmpDir.wstring());
    pellic::SetThumbnailCacheDirOverrideForTest(L"");
}

void TestEditorWindowLiveE2E(
    HINSTANCE hInst,
    const std::vector<std::wstring>& seededPaths,
    const std::filesystem::path& screenshotsDir,
    pellic::UiLanguage language) {
    std::printf("Running TestEditorWindowLiveE2E (%s)...\n",
                language == pellic::UiLanguage::English ? "en" : "ja");
    pellic::SetUiLanguageOverrideForTest(language);
    const std::wstring targetPath = seededPaths[0];

    std::vector<uint8_t> beforeBytes;
    ASSERT_TRUE(ReadAllFileBytes(targetPath, beforeBytes));

    pellic::EditorWindow editor;
    bool overwriteSavedFired = false;
    std::wstring overwritePath;
    bool overwriteIsCopy = true;
    bool copySavedFired = false;
    std::wstring copyPath;
    bool copyIsCopy = false;
    bool closedFired = false;

    pellic::EditorCallbacks cb;
    cb.onSaved = [&](const std::wstring& savedPath, bool isCopy) {
        if (isCopy) {
            copySavedFired = true;
            copyPath = savedPath;
            copyIsCopy = true;
        } else {
            overwriteSavedFired = true;
            overwritePath = savedPath;
            overwriteIsCopy = false;
        }
    };
    cb.onClosed = [&]() {
        closedFired = true;
    };

    ASSERT_TRUE(editor.Open(hInst, nullptr, targetPath, cb));
    ASSERT_TRUE(editor.IsOpen());
    HWND hwnd = editor.Handle();
    ASSERT_TRUE(hwnd != nullptr && ::IsWindow(hwnd));
    PumpMessages(60);

    RECT clientRc{};
    ASSERT_TRUE(::GetClientRect(hwnd, &clientRc) != FALSE);
    const int clientW = static_cast<int>(clientRc.right - clientRc.left);
    const int clientH = static_cast<int>(clientRc.bottom - clientRc.top);
    const float dpi = pellic::GetWindowDpiScale(hwnd);

    const int tbH = pellic::ScaleDip(52, dpi);
    const int pad = pellic::ScaleDip(20, dpi);
    const int availW = (std::max)(1, clientW - pad * 2);
    const int availH = (std::max)(1, (clientH - tbH) - pad * 2);
    const float zoom = std::clamp(
        (std::min)(static_cast<float>(availW) / 640.0f, static_cast<float>(availH) / 400.0f),
        0.05f,
        1.0f);
    const float dispW = 640.0f * zoom;
    const float dispH = 400.0f * zoom;
    const float imgLeft = static_cast<float>(clientW) * 0.5f - dispW * 0.5f;
    const float imgTop = static_cast<float>(tbH + clientH) * 0.5f - dispH * 0.5f;

    auto imgToClient = [&](int ix, int iy) -> POINT {
        return POINT{
            static_cast<LONG>(std::lround(imgLeft + static_cast<float>(ix) * zoom)),
            static_cast<LONG>(std::lround(imgTop + static_cast<float>(iy) * zoom))};
    };

    auto dragOnCanvas = [&](POINT a, POINT b) {
        ::SendMessageW(hwnd, WM_LBUTTONDOWN, MK_LBUTTON, MAKELPARAM(a.x, a.y));
        ::SendMessageW(hwnd, WM_MOUSEMOVE, MK_LBUTTON, MAKELPARAM(b.x, b.y));
        ::SendMessageW(hwnd, WM_LBUTTONUP, 0, MAKELPARAM(b.x, b.y));
        PumpMessages(20);
    };

    auto getWindowTitle = [&]() -> std::wstring {
        wchar_t buf[256]{};
        ::GetWindowTextW(hwnd, buf, static_cast<int>(std::size(buf)));
        return buf;
    };

    // 0. Default mode is Preview/Pan: left-drag does NOT add any annotation
    dragOnCanvas(imgToClient(100, 100), imgToClient(250, 200));
    ASSERT_TRUE(getWindowTitle().find(L'\u2022') == std::wstring::npos);

    // Wheel zoom in + left-drag pan -> capture editor_preview.png
    POINT wheelScreen{clientW / 2, tbH + (clientH - tbH) / 2};
    ::ClientToScreen(hwnd, &wheelScreen);
    ::SendMessageW(hwnd, WM_MOUSEWHEEL, MAKEWPARAM(0, WHEEL_DELTA * 4), MAKELPARAM(wheelScreen.x, wheelScreen.y));
    ::SendMessageW(hwnd, WM_MOUSEWHEEL, MAKEWPARAM(0, WHEEL_DELTA * 4), MAKELPARAM(wheelScreen.x, wheelScreen.y));
    PumpMessages(20);

    dragOnCanvas(
        POINT{clientW / 2 + 80, tbH + (clientH - tbH) / 2 + 60},
        POINT{clientW / 2 - 40, tbH + (clientH - tbH) / 2 - 30});
    ASSERT_TRUE(getWindowTitle().find(L'\u2022') == std::wstring::npos);

    const std::wstring previewPng = (screenshotsDir / ScreenshotName(L"editor_preview", language)).wstring();
    ASSERT_TRUE(SaveWindowSnapshotPng(hwnd, previewPng));
    ASSERT_TRUE(std::filesystem::exists(previewPng));

    // Reset fit zoom ('0') before drawing annotations
    ::SendMessageW(hwnd, WM_KEYDOWN, '0', 0);
    PumpMessages(20);

    // 1. Switch to Rectangle ('R') and draw filled red rectangle
    ::SendMessageW(hwnd, WM_KEYDOWN, 'R', 0);
    PumpMessages(10);
    dragOnCanvas(imgToClient(48, 44), imgToClient(228, 162));
    ASSERT_TRUE(getWindowTitle().find(L'\u2022') != std::wstring::npos);

    // 1b. The new rectangle is selected: dragging its body moves it, dragging a handle
    // resizes it, Ctrl+Z undoes the resize, and a right click drops the selection.
    POINT clientOrigin{0, 0};
    ::ClientToScreen(hwnd, &clientOrigin);
    RECT winRc{};
    ASSERT_TRUE(::GetWindowRect(hwnd, &winRc) != FALSE);
    auto isRedAt = [&](int ix, int iy) -> bool {
        PumpMessages(10);
        const pellic::ImageBuffer shot = CaptureWindowPixels(hwnd);
        if (shot.Empty()) {
            return false;
        }
        const POINT c = imgToClient(ix, iy);
        const int x = static_cast<int>(c.x + clientOrigin.x - winRc.left);
        const int y = static_cast<int>(c.y + clientOrigin.y - winRc.top);
        if (x < 0 || y < 0 || x >= shot.Width() || y >= shot.Height()) {
            return false;
        }
        const uint8_t* px = shot.Pixels() + static_cast<size_t>(y) * static_cast<size_t>(shot.Stride()) +
                            static_cast<size_t>(x) * 4;
        return px[2] >= 170 && px[1] <= 90 && px[0] <= 90;
    };
    auto pressCtrl = [&](WPARAM key) {
        BYTE origKeys[256]{};
        ::GetKeyboardState(origKeys);
        BYTE modKeys[256]{};
        std::memcpy(modKeys, origKeys, sizeof(modKeys));
        modKeys[VK_CONTROL] = 0x80;
        modKeys[VK_SHIFT] = 0x00;
        ::SetKeyboardState(modKeys);
        ::SendMessageW(hwnd, WM_KEYDOWN, key, 0);
        ::SetKeyboardState(origKeys);
        PumpMessages(20);
    };
    ASSERT_TRUE(isRedAt(138, 103));
    dragOnCanvas(imgToClient(138, 103), imgToClient(138, 303));
    ASSERT_TRUE(!isRedAt(138, 103));
    ASSERT_TRUE(isRedAt(138, 303));
    ASSERT_TRUE(!isRedAt(270, 380));
    dragOnCanvas(imgToClient(228, 362), imgToClient(300, 392));
    ASSERT_TRUE(isRedAt(270, 380));
    {
        const POINT empty = imgToClient(600, 30);
        ::SendMessageW(hwnd, WM_RBUTTONDOWN, MK_RBUTTON, MAKELPARAM(empty.x, empty.y));
        ::SendMessageW(hwnd, WM_RBUTTONUP, 0, MAKELPARAM(empty.x, empty.y));
        PumpMessages(10);
    }
    ASSERT_TRUE(isRedAt(270, 380));
    pressCtrl('Z');
    ASSERT_TRUE(!isRedAt(270, 380));
    ASSERT_TRUE(isRedAt(138, 303));
    // Delete removes the selected rectangle; Ctrl+Z brings it back.
    dragOnCanvas(imgToClient(138, 303), imgToClient(138, 303));
    ::SendMessageW(hwnd, WM_KEYDOWN, VK_DELETE, 0);
    PumpMessages(10);
    ASSERT_TRUE(!isRedAt(138, 303));
    pressCtrl('Z');
    ASSERT_TRUE(isRedAt(138, 303));

    // 2. Mosaic style ('M' keeps the Rectangle tool) and drag a rectangular mosaic
    ::SendMessageW(hwnd, WM_KEYDOWN, 'M', 0);
    PumpMessages(10);
    dragOnCanvas(imgToClient(255, 72), imgToClient(475, 218));

    // 3. Switch to Ellipse ('E'): the mosaic style carries over, so this drags a round mosaic
    ::SendMessageW(hwnd, WM_KEYDOWN, 'E', 0);
    PumpMessages(10);
    dragOnCanvas(imgToClient(380, 225), imgToClient(565, 370));

    // 3b. Text ('T'): a click opens an edit box, Shift+Enter starts a new line, Enter
    // commits it as a text annotation; a double click re-opens it and Esc leaves it as is.
    auto redPixelsIn = [&](int ix0, int iy0, int ix1, int iy1) -> int {
        PumpMessages(10);
        const pellic::ImageBuffer shot = CaptureWindowPixels(hwnd);
        if (shot.Empty()) {
            return 0;
        }
        const POINT a = imgToClient(ix0, iy0);
        const POINT b = imgToClient(ix1, iy1);
        const int ox = static_cast<int>(clientOrigin.x - winRc.left);
        const int oy = static_cast<int>(clientOrigin.y - winRc.top);
        int count = 0;
        for (int y = (std::max)(0, static_cast<int>(a.y) + oy); y < (std::min)(shot.Height(), static_cast<int>(b.y) + oy); ++y) {
            const uint8_t* row = shot.Pixels() + static_cast<size_t>(y) * static_cast<size_t>(shot.Stride());
            for (int x = (std::max)(0, static_cast<int>(a.x) + ox); x < (std::min)(shot.Width(), static_cast<int>(b.x) + ox); ++x) {
                const uint8_t* px = row + static_cast<size_t>(x) * 4;
                if (px[2] >= 170 && px[1] <= 90 && px[0] <= 90) {
                    ++count;
                }
            }
        }
        return count;
    };
    ::SendMessageW(hwnd, WM_KEYDOWN, 'T', 0);
    PumpMessages(10);
    {
        const POINT at = imgToClient(250, 232);
        ::SendMessageW(hwnd, WM_LBUTTONDOWN, MK_LBUTTON, MAKELPARAM(at.x, at.y));
        ::SendMessageW(hwnd, WM_LBUTTONUP, 0, MAKELPARAM(at.x, at.y));
        PumpMessages(10);
    }
    HWND textEdit = ::FindWindowExW(hwnd, nullptr, L"EDIT", nullptr);
    ASSERT_TRUE(textEdit != nullptr);
    auto typeChars = [&](const wchar_t* text) {
        for (; *text; ++text) {
            ::SendMessageW(textEdit, WM_CHAR, static_cast<WPARAM>(*text), 0);
        }
    };
    auto pressEnter = [&](bool withShift) {
        BYTE origKeys[256]{};
        ::GetKeyboardState(origKeys);
        BYTE modKeys[256]{};
        std::memcpy(modKeys, origKeys, sizeof(modKeys));
        modKeys[VK_SHIFT] = withShift ? 0x80 : 0x00;
        modKeys[VK_CONTROL] = 0x00;
        ::SetKeyboardState(modKeys);
        ::SendMessageW(textEdit, WM_KEYDOWN, VK_RETURN, 0);
        ::SendMessageW(textEdit, WM_CHAR, L'\r', 0);
        ::SetKeyboardState(origKeys);
        PumpMessages(20);
    };
    typeChars(L"Pellic");
    pressEnter(true);
    typeChars(L"OK");
    {
        wchar_t buf[64]{};
        ::GetWindowTextW(textEdit, buf, static_cast<int>(std::size(buf)));
        ASSERT_TRUE(std::wstring(buf) == L"Pellic\r\nOK");
    }
    ASSERT_TRUE(SaveWindowSnapshotPng(hwnd, (screenshotsDir / ScreenshotName(L"editor_text", language)).wstring()));
    pressEnter(false);
    ASSERT_TRUE(!::IsWindow(textEdit));
    ASSERT_TRUE(redPixelsIn(250, 236, 330, 258) > 20);
    ASSERT_TRUE(redPixelsIn(250, 274, 290, 296) > 10);
    {
        const POINT on = imgToClient(262, 246);
        ::SendMessageW(hwnd, WM_LBUTTONDBLCLK, MK_LBUTTON, MAKELPARAM(on.x, on.y));
        PumpMessages(10);
        textEdit = ::FindWindowExW(hwnd, nullptr, L"EDIT", nullptr);
        ASSERT_TRUE(textEdit != nullptr);
        wchar_t buf[64]{};
        ::GetWindowTextW(textEdit, buf, static_cast<int>(std::size(buf)));
        ASSERT_TRUE(std::wstring(buf) == L"Pellic\r\nOK");
        ::SendMessageW(textEdit, WM_KEYDOWN, VK_ESCAPE, 0);
        PumpMessages(20);
        ASSERT_TRUE(!::IsWindow(textEdit));
        ASSERT_TRUE(redPixelsIn(250, 236, 330, 258) > 20);
    }

    PumpMessages(30);
    const std::wstring editorPng = (screenshotsDir / ScreenshotName(L"editor", language)).wstring();
    ASSERT_TRUE(SaveWindowSnapshotPng(hwnd, editorPng));
    ASSERT_TRUE(std::filesystem::exists(editorPng));

    // 4. Overwrite Save via Ctrl+S: written as "<name>_edit.jpg", the unedited file removed
    const std::wstring expectedOverwritePath = pellic::EditedOverwritePath(targetPath);
    ASSERT_TRUE(expectedOverwritePath != targetPath);
    {
        BYTE origKeys[256]{};
        ::GetKeyboardState(origKeys);
        BYTE modKeys[256]{};
        std::memcpy(modKeys, origKeys, sizeof(modKeys));
        modKeys[VK_CONTROL] = 0x80;
        modKeys[VK_SHIFT] = 0x00;
        ::SetKeyboardState(modKeys);
        ::SendMessageW(hwnd, WM_KEYDOWN, 'S', 0);
        ::SetKeyboardState(origKeys);
        PumpMessages(30);
    }

    ASSERT_TRUE(overwriteSavedFired);
    ASSERT_EQ(overwritePath, expectedOverwritePath);
    ASSERT_TRUE(!overwriteIsCopy);
    ASSERT_TRUE(!std::filesystem::exists(targetPath));
    ASSERT_TRUE(pellic::IsEditedCaptureName(overwritePath));

    std::vector<uint8_t> afterBytes;
    ASSERT_TRUE(ReadAllFileBytes(overwritePath, afterBytes));
    ASSERT_TRUE(afterBytes.size() > 1000);
    ASSERT_EQ(afterBytes[0], uint8_t{0xFF});
    ASSERT_EQ(afterBytes[1], uint8_t{0xD8});
    ASSERT_TRUE(afterBytes != beforeBytes);

    // 5. Save Copy via Ctrl+Shift+S
    {
        BYTE origKeys[256]{};
        ::GetKeyboardState(origKeys);
        BYTE modKeys[256]{};
        std::memcpy(modKeys, origKeys, sizeof(modKeys));
        modKeys[VK_CONTROL] = 0x80;
        modKeys[VK_SHIFT] = 0x80;
        ::SetKeyboardState(modKeys);
        ::SendMessageW(hwnd, WM_KEYDOWN, 'S', 0);
        ::SetKeyboardState(origKeys);
        PumpMessages(30);
    }

    ASSERT_TRUE(copySavedFired);
    ASSERT_TRUE(copyIsCopy);
    ASSERT_NE(copyPath, targetPath);
    ASSERT_TRUE(std::filesystem::exists(copyPath));

    std::vector<uint8_t> copyBytes;
    ASSERT_TRUE(ReadAllFileBytes(copyPath, copyBytes));
    ASSERT_TRUE(copyBytes.size() > 1000);
    ASSERT_EQ(copyBytes[0], uint8_t{0xFF});
    ASSERT_EQ(copyBytes[1], uint8_t{0xD8});

    // 6. CloseAndRelease
    editor.CloseAndRelease();
    PumpMessages(30);
    ASSERT_TRUE(closedFired);
    ASSERT_TRUE(!editor.IsOpen());
    ASSERT_EQ(pellic::GdiplusScope::ActiveRefCount(), size_t{0});
}

void TestSettingsWindowLiveE2E(
    HINSTANCE hInst,
    const std::filesystem::path& screenshotsDir,
    pellic::UiLanguage language) {
    std::printf("Running TestSettingsWindowLiveE2E (%s)...\n",
                language == pellic::UiLanguage::English ? "en" : "ja");
    pellic::SetUiLanguageOverrideForTest(language);
    pellic::SettingsWindow settingsWnd;
    int changedCount = 0;
    pellic::AppSettings lastSettings{};
    bool closedFired = false;

    pellic::SettingsCallbacks cb;
    cb.onSettingsChanged = [&](const pellic::AppSettings& updated) {
        ++changedCount;
        lastSettings = updated;
    };
    cb.onClosed = [&]() {
        closedFired = true;
    };

    const pellic::AppSettings initial{false, 7000u, true, false};
    ASSERT_TRUE(settingsWnd.Open(hInst, nullptr, initial, false, cb));
    ASSERT_TRUE(settingsWnd.IsOpen());
    HWND hwnd = settingsWnd.Handle();
    ASSERT_TRUE(hwnd != nullptr && ::IsWindow(hwnd));
    PumpMessages(60);

    const std::wstring settingsPng = (screenshotsDir / ScreenshotName(L"settings", language)).wstring();
    ASSERT_TRUE(SaveWindowSnapshotPng(hwnd, settingsPng));
    ASSERT_TRUE(std::filesystem::exists(settingsPng));

    // The window never exceeds its monitor's work area.
    {
        HMONITOR mon = ::MonitorFromWindow(hwnd, MONITOR_DEFAULTTOPRIMARY);
        ASSERT_TRUE(mon != nullptr);
        MONITORINFO mi{};
        mi.cbSize = sizeof(mi);
        ASSERT_TRUE(::GetMonitorInfoW(mon, &mi) != FALSE);
        RECT winRcTmp{};
        ASSERT_TRUE(::GetWindowRect(hwnd, &winRcTmp) != FALSE);
        ASSERT_TRUE(winRcTmp.bottom - winRcTmp.top <= mi.rcWork.bottom - mi.rcWork.top);
        ASSERT_TRUE(winRcTmp.right - winRcTmp.left <= mi.rcWork.right - mi.rcWork.left);
    }

    RECT clientRc{};
    ASSERT_TRUE(::GetClientRect(hwnd, &clientRc) != FALSE);
    int clientW = static_cast<int>(clientRc.right - clientRc.left);
    int clientH = static_cast<int>(clientRc.bottom - clientRc.top);
    const float dpi = pellic::GetWindowDpiScale(hwnd);
    namespace sl = pellic::settings_layout;

    const int padX = pellic::ScaleDip(sl::kOuterPadXDip, dpi);
    const int cardPadX = pellic::ScaleDip(sl::kCardPadXDip, dpi);
    const int toggleW = pellic::ScaleDip(44, dpi);
    const int toggleX = (clientW - padX) - cardPadX - toggleW / 2;
    const int rowHpx = pellic::ScaleDip(sl::kRowHeightDip, dpi);
    const int contentPx = pellic::ScaleDip(sl::ContentHeightDip(), dpi);

    // Tracked mirror of the window's scroll offset (only keyboard/wheel/drag
    // actions below change it, and each updates this mirror deterministically).
    int scrollPxNow = 0;
    auto rowCenterY = [&](int row) {
        return pellic::ScaleDip(sl::SettingRowTopDip(row), dpi) + rowHpx / 2 - scrollPxNow;
    };

    auto clickAt = [&](int x, int y) {
        ::SendMessageW(hwnd, WM_LBUTTONDOWN, MK_LBUTTON, MAKELPARAM(x, y));
        ::SendMessageW(hwnd, WM_LBUTTONUP, 0, MAKELPARAM(x, y));
        PumpMessages(20);
    };

    auto refreshClient = [&]() {
        RECT rc{};
        ::GetClientRect(hwnd, &rc);
        clientW = static_cast<int>(rc.right - rc.left);
        clientH = static_cast<int>(rc.bottom - rc.top);
        if (contentPx <= clientH) {
            scrollPxNow = 0;
        } else if (scrollPxNow > contentPx - clientH) {
            scrollPxNow = contentPx - clientH;
        }
    };

    auto scrollToTop = [&]() {
        ::SendMessageW(hwnd, WM_KEYDOWN, VK_HOME, 0);
        PumpMessages(20);
        scrollPxNow = 0;
    };

    auto scrollToBottom = [&]() {
        ::SendMessageW(hwnd, WM_KEYDOWN, VK_END, 0);
        PumpMessages(20);
        scrollPxNow = (std::max)(0, contentPx - clientH);
    };

    // Scroll `row` into view when it is off-screen and return its center Y.
    auto rowCenterVisibleY = [&](int row) {
        int y = rowCenterY(row);
        if (y < 0 || y >= clientH) {
            const int contentCy = pellic::ScaleDip(sl::SettingRowTopDip(row), dpi) + rowHpx / 2;
            if (contentCy - scrollPxNow >= clientH) {
                scrollToBottom();
            } else {
                scrollToTop();
            }
            y = rowCenterY(row);
        }
        return y;
    };

    // Click a row's toggle, scrolling it into view first when it is off-screen.
    auto clickRowToggle = [&](int row) {
        clickAt(toggleX, rowCenterVisibleY(row));
    };

    const int inset = pellic::ScaleDip(3, dpi);
    const int segW = pellic::ScaleDip(42, dpi);
    const int segGap = pellic::ScaleDip(2, dpi);
    const int trackW = inset * 2 + 4 * segW + 3 * segGap;
    const int trackLeft = (clientW - padX) - cardPadX - trackW;
    const int row2Cy = rowCenterY(2);

    // Gallery auto-show toggle (row 1) gates the auto-hide segments (row 2): while it is
    // off, a segment click changes nothing.
    clickRowToggle(1);
    ASSERT_EQ(changedCount, 1);
    ASSERT_TRUE(!lastSettings.galleryAutoShow);
    const std::wstring galleryOffPng = (screenshotsDir / ScreenshotName(L"settings_gallery_auto_show_off", language)).wstring();
    ASSERT_TRUE(SaveWindowSnapshotPng(hwnd, galleryOffPng));
    ASSERT_TRUE(std::filesystem::exists(galleryOffPng));
    clickAt(trackLeft + inset + segW / 2, row2Cy);
    ASSERT_EQ(changedCount, 1);
    ASSERT_EQ(lastSettings.galleryAutoHideMs, 7000u);
    clickRowToggle(1);
    ASSERT_EQ(changedCount, 2);
    ASSERT_TRUE(lastSettings.galleryAutoShow);

    // Click "5秒" segment (index 0)
    clickAt(trackLeft + inset + segW / 2, row2Cy);
    ASSERT_EQ(changedCount, 3);
    ASSERT_EQ(lastSettings.galleryAutoHideMs, 5000u);

    // Click "オフ" segment (index 3)
    clickAt(trackLeft + inset + 3 * (segW + segGap) + segW / 2, row2Cy);
    ASSERT_EQ(changedCount, 4);
    ASSERT_EQ(lastSettings.galleryAutoHideMs, 0u);

    // Click startup toggle on row 3
    clickRowToggle(3);
    ASSERT_EQ(changedCount, 5);
    ASSERT_TRUE(lastSettings.launchAtStartup);

    // Nested snap toggles (rows 6/7/8 in the snap card): the regions toggle is inert
    // while the master snap toggle is off, and the small-elements toggle is inert
    // while regions is off.
    ASSERT_TRUE(lastSettings.snapEnabled && lastSettings.snapRegions && lastSettings.snapSmallElements);
    clickRowToggle(6);
    ASSERT_EQ(changedCount, 6);
    ASSERT_TRUE(!lastSettings.snapEnabled);
    clickRowToggle(7);
    ASSERT_EQ(changedCount, 6);
    clickRowToggle(6);
    ASSERT_EQ(changedCount, 7);
    ASSERT_TRUE(lastSettings.snapEnabled);
    clickRowToggle(7);
    ASSERT_EQ(changedCount, 8);
    ASSERT_TRUE(!lastSettings.snapRegions);
    clickRowToggle(8);
    ASSERT_EQ(changedCount, 8);
    clickRowToggle(7);
    ASSERT_EQ(changedCount, 9);
    ASSERT_TRUE(lastSettings.snapRegions);
    clickRowToggle(8);
    ASSERT_EQ(changedCount, 10);
    ASSERT_TRUE(!lastSettings.snapSmallElements);

    scrollToTop();

    // Shrink the window so the content overflows and scrolling is required.
    RECT winBefore{};
    ASSERT_TRUE(::GetWindowRect(hwnd, &winBefore) != FALSE);
    RECT clientBefore{};
    ASSERT_TRUE(::GetClientRect(hwnd, &clientBefore) != FALSE);
    const int targetClientH = pellic::ScaleDip(400, dpi);
    const int newWinH = (winBefore.bottom - winBefore.top) - (clientBefore.bottom - clientBefore.top) + targetClientH;
    ASSERT_TRUE(::SetWindowPos(
                    hwnd, nullptr, winBefore.left, winBefore.top, winBefore.right - winBefore.left, newWinH,
                    SWP_NOZORDER) != FALSE);
    PumpMessages(60);
    refreshClient();
    ASSERT_TRUE(clientH < contentPx);
    ASSERT_EQ(scrollPxNow, 0);

    // Mouse wheel: two notches down, then click the lossless toggle (row 5) at
    // its scrolled offset.
    {
        POINT center{clientW / 2, clientH / 2};
        ASSERT_TRUE(::ClientToScreen(hwnd, &center) != FALSE);
        for (int i = 0; i < 2; ++i) {
            ::SendMessageW(
                hwnd, WM_MOUSEWHEEL, MAKEWPARAM(0, static_cast<WORD>(-120)), MAKELPARAM(center.x, center.y));
        }
        PumpMessages(20);
        scrollPxNow = 2 * pellic::ScaleDip(sl::kWheelStepDip, dpi);
    }
    clickAt(toggleX, rowCenterY(5));
    ASSERT_EQ(changedCount, 11);
    ASSERT_TRUE(lastSettings.imageFormat == pellic::ImageFormat::Png);

    // End key: the last hotkey row must be reachable at the bottom.
    scrollToBottom();
    const std::wstring scrolledPng = (screenshotsDir / ScreenshotName(L"settings_scrolled", language)).wstring();
    ASSERT_TRUE(SaveWindowSnapshotPng(hwnd, scrolledPng));
    ASSERT_TRUE(std::filesystem::exists(scrolledPng));

    const int hotkeyRow5Cy = pellic::ScaleDip(sl::HotkeyRowTopDip(5), dpi) +
                             pellic::ScaleDip(sl::kHotkeyRowDip, dpi) / 2 - scrollPxNow;
    ASSERT_TRUE(hotkeyRow5Cy >= 0 && hotkeyRow5Cy < clientH);
    // Field center X (mirrors GetHotkeyFieldRect in settings_window.cpp).
    const int resetSize = pellic::ScaleDip(24, dpi);
    const int resetRight = (clientW - padX) - cardPadX + pellic::ScaleDip(4, dpi);
    const int fieldRight = (resetRight - resetSize) - pellic::ScaleDip(6, dpi);
    const int fieldCenterX = fieldRight - pellic::ScaleDip(150, dpi) / 2;
    clickAt(fieldCenterX, hotkeyRow5Cy);  // begins key capture on the last row
    ASSERT_TRUE(settingsWnd.IsOpen());
    ::SendMessageW(hwnd, WM_KEYDOWN, VK_ESCAPE, 0);  // cancels capture, must not close
    PumpMessages(20);
    ASSERT_TRUE(settingsWnd.IsOpen());
    ASSERT_EQ(changedCount, 11);

    // Scrollbar drag: grab the thumb (at the bottom after End) and drag it up.
    {
        const int trackTop = pellic::ScaleDip(4, dpi);
        const int trackH = clientH - 2 * pellic::ScaleDip(4, dpi);
        const int minThumb = pellic::ScaleDip(24, dpi);
        const int thumbH = sl::ScrollThumbSizePx(trackH, contentPx, clientH, minThumb);
        const int thumbTop = sl::ScrollThumbTopPx(trackTop, trackH, contentPx, clientH, scrollPxNow, minThumb);
        const int thumbCenterX = clientW - pellic::ScaleDip(4, dpi) - pellic::ScaleDip(6, dpi) / 2;
        const int grabY = thumbTop + thumbH / 2;
        const int dragY = trackTop + pellic::ScaleDip(10, dpi);
        ::SendMessageW(hwnd, WM_LBUTTONDOWN, MK_LBUTTON, MAKELPARAM(thumbCenterX, grabY));
        ::SendMessageW(hwnd, WM_MOUSEMOVE, MK_LBUTTON, MAKELPARAM(thumbCenterX, dragY));
        ::SendMessageW(hwnd, WM_LBUTTONUP, 0, MAKELPARAM(thumbCenterX, dragY));
        PumpMessages(20);
        scrollToTop();  // thumb near the top; Home makes the offset exact
    }
    clickRowToggle(3);  // startup back off, at scroll 0
    ASSERT_EQ(changedCount, 12);
    ASSERT_TRUE(!lastSettings.launchAtStartup);

    // Restore the original window height.
    ::SetWindowPos(
        hwnd, nullptr, winBefore.left, winBefore.top, winBefore.right - winBefore.left,
        winBefore.bottom - winBefore.top, SWP_NOZORDER);
    PumpMessages(40);

    // The language row (the last row of the general card): a click changes the setting and the
    // visible text at once, with no restart. It sits below the test override, so the override is
    // cleared for these clicks and restored afterwards for the caller.
    const int langItemW = pellic::ScaleDip(sl::kLanguageSegmentWidthDip, dpi);
    const int langGap = pellic::ScaleDip(sl::kLanguageSegmentGapDip, dpi);
    const int langInset = pellic::ScaleDip(sl::kLanguageSegmentInsetDip, dpi);
    const int langTrackW = langInset * 2 + sl::kLanguageSegmentCount * langItemW +
                           (sl::kLanguageSegmentCount - 1) * langGap;
    const int langTrackLeft = (clientW - padX) - cardPadX - langTrackW;
    auto clickLanguageSegment = [&](int index) {
        clickAt(langTrackLeft + langInset + index * (langItemW + langGap) + langItemW / 2,
                rowCenterVisibleY(4));
    };
    auto windowTitle = [&]() -> std::wstring {
        wchar_t buf[256]{};
        ::GetWindowTextW(hwnd, buf, static_cast<int>(std::size(buf)));
        return buf;
    };

    pellic::SetUiLanguageOverrideForTest(std::nullopt);
    const pellic::UiLanguage detectedBefore = pellic::CurrentUiLanguage();

    clickLanguageSegment(2);  // "English"
    ASSERT_EQ(changedCount, 13);
    ASSERT_TRUE(lastSettings.language == pellic::UiLanguagePreference::English);
    ASSERT_TRUE(pellic::CurrentUiLanguage() == pellic::UiLanguage::English);
    ASSERT_EQ(windowTitle(), std::wstring(L"Pellic Settings"));

    clickLanguageSegment(1);  // the Japanese segment reads in Japanese in both languages
    ASSERT_EQ(changedCount, 14);
    ASSERT_TRUE(lastSettings.language == pellic::UiLanguagePreference::Japanese);
    ASSERT_TRUE(pellic::CurrentUiLanguage() == pellic::UiLanguage::Japanese);
    ASSERT_EQ(windowTitle(), std::wstring(L"Pellic 設定"));

    clickLanguageSegment(0);  // back to auto: the Windows display language decides again
    ASSERT_EQ(changedCount, 15);
    ASSERT_TRUE(lastSettings.language == pellic::UiLanguagePreference::Auto);
    ASSERT_TRUE(pellic::CurrentUiLanguage() == detectedBefore);
    ASSERT_EQ(windowTitle(), std::wstring(pellic::UiText(pellic::UiTextId::SettingsTitle)));
    // The caller renders its screenshots in `language`.
    pellic::SetUiLanguageOverrideForTest(language);

    settingsWnd.CloseAndRelease();
    PumpMessages(20);
    ASSERT_TRUE(closedFired);
    ASSERT_TRUE(!settingsWnd.IsOpen());
    ASSERT_EQ(pellic::GdiplusScope::ActiveRefCount(), size_t{0});
}

// An already-open gallery and an editor with an unsaved edit follow a language change: both repaint
// and re-measure in place, with no reopening, the editor keeps its work and the gallery its selection,
// and switching back renders exactly what was there before. The settings callback below is the one
// PellicApp installs (apply the language, then refresh the open windows).
// The Store build's settings window: no elevation row, no gap, and nothing to hit where it was.
void TestPackagedSettingsWindowE2E(
    HINSTANCE hInst,
    const std::filesystem::path& screenshotsDir,
    pellic::UiLanguage language) {
    std::printf("Running TestPackagedSettingsWindowE2E (%s)...\n",
                language == pellic::UiLanguage::English ? "en" : "ja");
    namespace sl = pellic::settings_layout;
    pellic::SetUiLanguageOverrideForTest(language);
    pellic::SetPackagedOverrideForTest(true);

    pellic::SettingsWindow settingsWnd;
    int elevationRequests = 0;
    int changedCount = 0;
    pellic::AppSettings lastSettings{};
    pellic::SettingsCallbacks cb;
    cb.onRequestElevationChange = [&](bool) {
        ++elevationRequests;
        return true;
    };
    cb.onSettingsChanged = [&](const pellic::AppSettings& updated) {
        ++changedCount;
        lastSettings = updated;
    };

    const pellic::AppSettings initial{false, 7000u, true, false};
    ASSERT_TRUE(settingsWnd.Open(hInst, nullptr, initial, false, cb));
    const HWND hwnd = settingsWnd.Handle();
    ASSERT_TRUE(hwnd != nullptr);
    PumpMessages(60);
    ASSERT_TRUE(SaveWindowSnapshotPng(
        hwnd, (screenshotsDir / ScreenshotName(L"settings_packaged", language)).wstring()));

    const float dpi = pellic::GetWindowDpiScale(hwnd);
    RECT client{};
    ASSERT_TRUE(::GetClientRect(hwnd, &client) != FALSE);
    ASSERT_TRUE(client.bottom <= pellic::ScaleDip(sl::ContentHeightDip(true), dpi));

    // The first visible row is the gallery toggle, where the elevation toggle used to be.
    const int x = static_cast<int>(client.right) - pellic::ScaleDip(sl::kOuterPadXDip, dpi) -
                  pellic::ScaleDip(sl::kCardPadXDip, dpi) - pellic::ScaleDip(8, dpi);
    const int y = pellic::ScaleDip(sl::SettingRowTopDip(1, true), dpi) +
                  pellic::ScaleDip(sl::kRowHeightDip, dpi) / 2;
    ::SendMessageW(hwnd, WM_LBUTTONDOWN, MK_LBUTTON, MAKELPARAM(x, y));
    ::SendMessageW(hwnd, WM_LBUTTONUP, 0, MAKELPARAM(x, y));
    PumpMessages(20);
    ASSERT_EQ(elevationRequests, 0);
    ASSERT_EQ(changedCount, 1);
    ASSERT_TRUE(!lastSettings.galleryAutoShow);
    ASSERT_TRUE(!lastSettings.captureElevatedApps);

    settingsWnd.CloseAndRelease();
    pellic::SetPackagedOverrideForTest(std::nullopt);
}

void TestLanguageFollowsOpenWindows(
    HINSTANCE hInst,
    const std::vector<std::wstring>& seededPaths,
    const std::filesystem::path& tmpDir) {
    std::printf("Running TestLanguageFollowsOpenWindows...\n");
    // The language row sits below the test override, so these checks drive the real setting.
    pellic::SetUiLanguageOverrideForTest(std::nullopt);
    pellic::ApplyUiLanguagePreference(pellic::UiLanguagePreference::Japanese);
    pellic::AppSettings settings;
    settings.language = pellic::UiLanguagePreference::Japanese;

    pellic::GalleryWindow gallery;
    const pellic::GalleryCallbacks galleryCb{};
    ASSERT_TRUE(gallery.Show(hInst, nullptr, galleryCb, false));
    PumpMessages(60);

    pellic::EditorWindow editor;
    const pellic::EditorCallbacks editorCb{};
    ASSERT_TRUE(editor.Open(hInst, nullptr, seededPaths[0], editorCb));
    PumpMessages(60);

    pellic::SettingsWindow settingsWnd;
    int changedCount = 0;
    pellic::AppSettings lastSettings{};
    pellic::SettingsCallbacks settingsCb;
    settingsCb.onSettingsChanged = [&](const pellic::AppSettings& updated) {
        ++changedCount;
        lastSettings = updated;
        pellic::ApplyUiLanguagePreference(updated.language);
        gallery.RefreshLanguage();
        editor.RefreshLanguage();
    };
    ASSERT_TRUE(settingsWnd.Open(hInst, nullptr, settings, false, settingsCb));
    PumpMessages(60);

    const HWND galleryHwnd = gallery.Handle();
    const HWND editorHwnd = editor.Handle();
    const HWND settingsHwnd = settingsWnd.Handle();
    ASSERT_TRUE(galleryHwnd != nullptr && editorHwnd != nullptr && settingsHwnd != nullptr);

    const auto windowTitle = [](HWND wnd) {
        wchar_t buf[256]{};
        ::GetWindowTextW(wnd, buf, static_cast<int>(std::size(buf)));
        return std::wstring(buf);
    };
    const auto snapshot = [&](HWND wnd, const wchar_t* name) {
        const std::wstring path = (tmpDir / name).wstring();
        std::vector<uint8_t> bytes;
        ASSERT_TRUE(SaveWindowSnapshotPng(wnd, path));
        ASSERT_TRUE(ReadAllFileBytes(path, bytes));
        return bytes;
    };

    // An unsaved edit in the editor: the rectangle tool and one drag inside the canvas, so the title
    // carries the dirty dot from here on.
    const float editorDpi = pellic::GetWindowDpiScale(editorHwnd);
    RECT editorClient{};
    ASSERT_TRUE(::GetClientRect(editorHwnd, &editorClient) != FALSE);
    const int editorCx = static_cast<int>(editorClient.right) / 2;
    const int editorCy = static_cast<int>(editorClient.bottom) / 2 +
                         pellic::ScaleDip(26, editorDpi);  // below the toolbar
    ::SendMessageW(editorHwnd, WM_KEYDOWN, 'R', 0);
    ::SendMessageW(editorHwnd, WM_LBUTTONDOWN, MK_LBUTTON, MAKELPARAM(editorCx - 60, editorCy - 40));
    ::SendMessageW(editorHwnd, WM_MOUSEMOVE, MK_LBUTTON, MAKELPARAM(editorCx + 60, editorCy + 40));
    ::SendMessageW(editorHwnd, WM_LBUTTONUP, 0, MAKELPARAM(editorCx + 60, editorCy + 40));
    PumpMessages(40);
    const std::wstring dirtyTitle = windowTitle(editorHwnd);
    ASSERT_TRUE(dirtyTitle.find(L'\u2022') != std::wstring::npos);

    // A selection in the gallery: the oldest card (top-left).
    {
        RECT galleryClient{};
        ASSERT_TRUE(::GetClientRect(galleryHwnd, &galleryClient) != FALSE);
        const float galleryDpi = pellic::GetWindowDpiScale(galleryHwnd);
        const int clientW = static_cast<int>(galleryClient.right);
        const int headerH = pellic::ScaleDip(44, galleryDpi);
        const int padLeft = pellic::ScaleDip(12, galleryDpi);
        const int padRight = pellic::ScaleDip(14, galleryDpi);
        const int padTop = pellic::ScaleDip(12, galleryDpi);
        const int gap = pellic::ScaleDip(10, galleryDpi);
        const int availW = (std::max)(0, clientW - padLeft - padRight);
        const int cardW = (std::max)(40, (availW - gap * 2) / 3);
        const int cardH = pellic::ScaleDip(129, galleryDpi);
        const int cardX = padLeft + cardW / 2;
        const int cardY = headerH + padTop + cardH / 2;
        ::SendMessageW(galleryHwnd, WM_LBUTTONDOWN, MK_LBUTTON, MAKELPARAM(cardX, cardY));
        ::SendMessageW(galleryHwnd, WM_LBUTTONUP, 0, MAKELPARAM(cardX, cardY));
        PumpMessages(30);
        ASSERT_EQ(gallery.SelectedPaths().size(), size_t{1});
    }

    const std::vector<uint8_t> editorJapanese =
        snapshot(editorHwnd, L"language_follows_editor_ja.png");

    // The settings window's own language row (row 4, the last of the general card).
    const float settingsDpi = pellic::GetWindowDpiScale(settingsHwnd);
    RECT settingsClient{};
    ASSERT_TRUE(::GetClientRect(settingsHwnd, &settingsClient) != FALSE);
    const int settingsW = static_cast<int>(settingsClient.right);
    const int settingsH = static_cast<int>(settingsClient.bottom);
    const int padX = pellic::ScaleDip(pellic::settings_layout::kOuterPadXDip, settingsDpi);
    const int cardPadX = pellic::ScaleDip(pellic::settings_layout::kCardPadXDip, settingsDpi);
    const int langItemW = pellic::ScaleDip(pellic::settings_layout::kLanguageSegmentWidthDip, settingsDpi);
    const int langGap = pellic::ScaleDip(pellic::settings_layout::kLanguageSegmentGapDip, settingsDpi);
    const int langInset = pellic::ScaleDip(pellic::settings_layout::kLanguageSegmentInsetDip, settingsDpi);
    const int langTrackW = langInset * 2 +
                           pellic::settings_layout::kLanguageSegmentCount * langItemW +
                           (pellic::settings_layout::kLanguageSegmentCount - 1) * langGap;
    const int langTrackLeft = (settingsW - padX) - cardPadX - langTrackW;
    // Scroll the row into view when the content is taller than the client, then click inside it.
    const int contentH = pellic::ScaleDip(pellic::settings_layout::ContentHeightDip(), settingsDpi);
    const int langRowCy = pellic::ScaleDip(pellic::settings_layout::SettingRowTopDip(4), settingsDpi) +
                          pellic::ScaleDip(pellic::settings_layout::kRowHeightDip, settingsDpi) / 2;
    if (contentH > settingsH) {
        ::SendMessageW(settingsHwnd, WM_KEYDOWN, VK_END, 0);
        PumpMessages(20);
    }
    const int langRowY = (std::min)(langRowCy - (std::max)(0, contentH - settingsH),
                                    settingsH - pellic::ScaleDip(8, settingsDpi));
    const auto clickLanguageSegment = [&](int index) {
        const int x = langTrackLeft + langInset + index * (langItemW + langGap) + langItemW / 2;
        ::SendMessageW(settingsHwnd, WM_LBUTTONDOWN, MK_LBUTTON, MAKELPARAM(x, langRowY));
        ::SendMessageW(settingsHwnd, WM_LBUTTONUP, 0, MAKELPARAM(x, langRowY));
        PumpMessages(40);
    };

    clickLanguageSegment(2);  // "English"
    ASSERT_EQ(changedCount, 1);
    ASSERT_TRUE(lastSettings.language == pellic::UiLanguagePreference::English);
    ASSERT_TRUE(pellic::CurrentUiLanguage() == pellic::UiLanguage::English);
    ASSERT_EQ(windowTitle(settingsHwnd), std::wstring(L"Pellic Settings"));
    // The same windows are still open, so nothing was reopened, and the unsaved edit survived.
    ASSERT_TRUE(gallery.Handle() == galleryHwnd && editor.Handle() == editorHwnd);
    ASSERT_EQ(windowTitle(editorHwnd), dirtyTitle);
    ASSERT_EQ(gallery.SelectedPaths().size(), size_t{1});
    const std::vector<uint8_t> editorEnglish =
        snapshot(editorHwnd, L"language_follows_editor_en.png");
    ASSERT_TRUE(editorEnglish != editorJapanese);  // the editor redrew its toolbar in English

    clickLanguageSegment(1);  // the Japanese segment reads in Japanese in both languages
    ASSERT_EQ(changedCount, 2);
    ASSERT_TRUE(lastSettings.language == pellic::UiLanguagePreference::Japanese);
    ASSERT_TRUE(pellic::CurrentUiLanguage() == pellic::UiLanguage::Japanese);
    ASSERT_EQ(windowTitle(settingsHwnd), std::wstring(L"Pellic \u8a2d\u5b9a"));
    ASSERT_EQ(windowTitle(editorHwnd), dirtyTitle);
    // Back to Japanese renders exactly the earlier image: no stale text and no lost state.
    ASSERT_TRUE(snapshot(editorHwnd, L"language_follows_editor_ja2.png") == editorJapanese);
    ASSERT_EQ(gallery.SelectedPaths().size(), size_t{1});

    // The gallery draws no text of its own next to captures, so its own evidence is the empty state
    // ("New capture"): an empty profile shows a button whose label is in the interface language.
    gallery.HideAndRelease();
    PumpMessages(30);
    const std::filesystem::path emptyProfile = tmpDir / L"language_follows_empty";
    std::error_code ec;
    std::filesystem::create_directories(emptyProfile, ec);
    pellic::SetStorageDirOverrideForTest(emptyProfile.wstring());
    ASSERT_TRUE(gallery.Show(hInst, nullptr, galleryCb, false));
    PumpMessages(60);
    const std::vector<uint8_t> galleryJapanese =
        snapshot(gallery.Handle(), L"language_follows_gallery_ja.png");
    clickLanguageSegment(2);  // English again: the open empty gallery redraws in place
    ASSERT_TRUE(lastSettings.language == pellic::UiLanguagePreference::English);
    const std::vector<uint8_t> galleryEnglish =
        snapshot(gallery.Handle(), L"language_follows_gallery_en.png");
    ASSERT_TRUE(galleryEnglish != galleryJapanese);
    clickLanguageSegment(1);  // and back
    ASSERT_TRUE(lastSettings.language == pellic::UiLanguagePreference::Japanese);
    ASSERT_TRUE(snapshot(gallery.Handle(), L"language_follows_gallery_ja2.png") == galleryJapanese);
    pellic::SetStorageDirOverrideForTest(tmpDir.wstring());

    settingsWnd.CloseAndRelease();
    editor.CloseAndRelease();
    gallery.HideAndRelease();
    PumpMessages(30);
    ASSERT_TRUE(!settingsWnd.IsOpen() && !editor.IsOpen() && !gallery.IsVisible());
    pellic::ApplyUiLanguagePreference(pellic::UiLanguagePreference::Auto);
    ASSERT_EQ(pellic::GdiplusScope::ActiveRefCount(), size_t{0});
}

// Drives the real Pellic.exe coordinator (test IPC + window messages sent to its overlay): start the
// region capture, snap and click, then expect the gallery to show the new capture. The process must
// survive the whole flow (regression: first screenshot of a fresh process crashed in
// GalleryWindow::Show). Only window messages are used, so no input desktop is required.
struct CoordinatorFlowStep {
    DWORD pid;
    HWND found;
};

HWND FindProcessWindow(const wchar_t* className, DWORD pid) {
    CoordinatorFlowStep step{pid, nullptr};
    // Top-level windows of the class; EnumWindows is enough (the coordinator is a hidden top-level).
    struct Ctx {
        const wchar_t* cls;
        CoordinatorFlowStep* step;
    } ctx{className, &step};
    ::EnumWindows(
        [](HWND wnd, LPARAM lp) -> BOOL {
            auto* c = reinterpret_cast<Ctx*>(lp);
            wchar_t cls[96]{};
            ::GetClassNameW(wnd, cls, static_cast<int>(std::size(cls)));
            if (::wcscmp(cls, c->cls) != 0) {
                return TRUE;
            }
            DWORD wpid = 0;
            ::GetWindowThreadProcessId(wnd, &wpid);
            if (wpid == c->step->pid) {
                c->step->found = wnd;
                return FALSE;
            }
            return TRUE;
        },
        reinterpret_cast<LPARAM>(&ctx));
    return step.found;
}

HWND WaitProcessWindow(const wchar_t* className, DWORD pid, HANDLE process, int timeoutMs) {
    const ULONGLONG end = ::GetTickCount64() + static_cast<ULONGLONG>(timeoutMs);
    while (::GetTickCount64() < end) {
        if (HWND wnd = FindProcessWindow(className, pid)) {
            return wnd;
        }
        if (::WaitForSingleObject(process, 25) == WAIT_OBJECT_0) {
            return nullptr;
        }
    }
    return nullptr;
}

void TestCoordinatorCaptureFlowE2E(const std::filesystem::path& baseTmpDir) {
    std::printf("Running TestCoordinatorCaptureFlowE2E...\n");
    constexpr UINT kStartCapture = WM_APP + 1;
    constexpr UINT kExit = WM_APP + 5;
    constexpr UINT kHideGallery = WM_APP + 3;
    constexpr UINT kShowGallery = WM_APP + 2;

    const std::filesystem::path exe = GetExeDir() / L"Pellic.exe";
    ASSERT_TRUE(std::filesystem::exists(exe));
    const std::filesystem::path dir = baseTmpDir / L"coordinator_flow";
    std::error_code ec;
    std::filesystem::create_directories(dir / L"pics", ec);
    const std::wstring settings = (dir / L"settings.ini").wstring();
    const std::wstring storage = (dir / L"pics").wstring();
    // Start from defaults every run: a previous run's gallery_auto_show=0 round would
    // otherwise leak into the auto-show-on rounds below.
    std::filesystem::remove(settings, ec);

    // The child inherits this: without an input desktop the screen read fails, so it gets a gray frame.
    ::SetEnvironmentVariableW(L"PELLIC_TEST_BLANK_SCREEN", L"1");

    // A real top-level window with a pane and a button: the overlay snaps to it, so the element probe
    // helper process (UI Automation) is started and answers, as on a real desktop.
    const HINSTANCE hInst = ::GetModuleHandleW(nullptr);
    WNDCLASSW wc{};
    wc.lpfnWndProc = ::DefWindowProcW;
    wc.hInstance = hInst;
    wc.lpszClassName = L"Pellic_CoordinatorFlowTest";
    wc.hbrBackground = reinterpret_cast<HBRUSH>(COLOR_WINDOW + 1);
    ::RegisterClassW(&wc);
    HWND target = ::CreateWindowExW(WS_EX_TOPMOST, wc.lpszClassName, L"flow test", WS_POPUP | WS_VISIBLE, 100, 60, 800,
                                    560, nullptr, nullptr, hInst, nullptr);
    ASSERT_TRUE(target != nullptr);
    HWND pane = ::CreateWindowExW(0, wc.lpszClassName, L"", WS_CHILD | WS_VISIBLE, 100, 100, 600, 360, target,
                                  reinterpret_cast<HMENU>(2), hInst, nullptr);
    ::CreateWindowExW(0, L"BUTTON", L"OK", WS_CHILD | WS_VISIBLE | BS_PUSHBUTTON, 20, 20, 100, 40, target,
                      reinterpret_cast<HMENU>(1), hInst, nullptr);
    PumpMessages(50);
    RECT paneRect{};
    ::GetWindowRect(pane, &paneRect);
    const POINT inPane{paneRect.left + 300, paneRect.top + 180};

    for (int round = 0; round < 4; ++round) {
        // Round 3 runs with gallery_auto_show=0: the capture must be saved without the
        // gallery opening, and opening it manually afterwards must list the new file.
        const bool autoShowOff = (round == 3);
        std::error_code flowEc;
        size_t picsBefore = 0;
        if (autoShowOff) {
            std::ofstream out(std::filesystem::path(settings), std::ios::binary | std::ios::trunc);
            out << "gallery_auto_show=0\r\n";
            out.close();
            for (const auto& entry : std::filesystem::directory_iterator(dir / L"pics", flowEc)) {
                (void)entry;
                ++picsBefore;
            }
        }
        std::wstring cmd = L"\"" + exe.wstring() + L"\" --enable-test-ipc --allow-multi-instance --no-auto-elevate" +
                           L" --storage-dir=\"" + storage + L"\" --settings-path=\"" + settings + L"\"";
        STARTUPINFOW si{};
        si.cb = sizeof(si);
        PROCESS_INFORMATION pi{};
        ASSERT_TRUE(::CreateProcessW(nullptr, cmd.data(), nullptr, nullptr, FALSE, 0, nullptr, nullptr, &si, &pi) != FALSE);
        ::CloseHandle(pi.hThread);

        HWND coord = WaitProcessWindow(L"Pellic_Coordinator_Wnd", pi.dwProcessId, pi.hProcess, 8000);
        if (coord == nullptr) {
            ::TerminateProcess(pi.hProcess, 1);
            ::CloseHandle(pi.hProcess);
        }
        ASSERT_TRUE(coord != nullptr);

        ::PostMessageW(coord, kStartCapture, 0, 0);
        HWND overlay = WaitProcessWindow(L"Pellic_CaptureOverlay_Wnd", pi.dwProcessId, pi.hProcess, 8000);
        bool ok = overlay != nullptr;
        bool survived = false;
        bool galleryShown = false;
        if (ok) {
            RECT vr{};
            ::GetWindowRect(overlay, &vr);
            const int w = vr.right - vr.left;
            const int h = vr.bottom - vr.top;
            // Hover (starts the element probe helper), let an answer arrive, then click or drag.
            (void)w;
            (void)h;
            const int ox = inPane.x - vr.left;
            const int oy = inPane.y - vr.top;
            for (int i = 0; i < 12; ++i) {
                ::SendMessageTimeoutW(overlay, WM_MOUSEMOVE, 0, MAKELPARAM(ox + i * 3, oy + i * 2), SMTO_ABORTIFHUNG, 2000, nullptr);
                PumpMessages(80);  // the window must answer the helper's UI Automation queries
            }
            if (round == 1) {
                const LPARAM a = MAKELPARAM(ox - 200, oy - 100);
                const LPARAM b = MAKELPARAM(ox + 100, oy + 80);
                ::SendMessageW(overlay, WM_LBUTTONDOWN, MK_LBUTTON, a);
                ::SendMessageW(overlay, WM_MOUSEMOVE, MK_LBUTTON, b);
                ::SendMessageW(overlay, WM_LBUTTONUP, 0, b);
            } else {
                const LPARAM p = MAKELPARAM(ox, oy);
                ::SendMessageW(overlay, WM_LBUTTONDOWN, MK_LBUTTON, p);
                ::SendMessageW(overlay, WM_LBUTTONUP, 0, p);
            }
            if (autoShowOff) {
                // Wait until the new file lands in the storage dir, then confirm the gallery
                // stayed closed; opening it manually must then show it (listing the file).
                size_t picsNow = picsBefore;
                const ULONGLONG end = ::GetTickCount64() + 8000;
                while (::GetTickCount64() < end) {
                    if (::WaitForSingleObject(pi.hProcess, 50) == WAIT_OBJECT_0) {
                        break;
                    }
                    survived = true;
                    picsNow = 0;
                    flowEc.clear();
                    for (const auto& entry : std::filesystem::directory_iterator(dir / L"pics", flowEc)) {
                        (void)entry;
                        ++picsNow;
                    }
                    if (picsNow > picsBefore) {
                        break;
                    }
                    PumpMessages(20);
                }
                if (picsNow > picsBefore && survived) {
                    PumpMessages(100);  // a wrongly-opening gallery would appear by now
                    ASSERT_TRUE(FindProcessWindow(L"Pellic_Gallery_Wnd", pi.dwProcessId) == nullptr);
                    ::SendMessageTimeoutW(coord, kShowGallery, 0, 0, SMTO_ABORTIFHUNG, 3000, nullptr);
                    galleryShown = WaitProcessWindow(L"Pellic_Gallery_Wnd", pi.dwProcessId, pi.hProcess, 8000) != nullptr;
                }
                if (::WaitForSingleObject(pi.hProcess, 0) == WAIT_OBJECT_0) {
                    survived = false;
                }
                if (survived) {
                    ::SendMessageTimeoutW(coord, kHideGallery, 0, 0, SMTO_ABORTIFHUNG, 3000, nullptr);
                }
            } else {
                // The capture is saved, then the gallery window (class from gallery_window.cpp) shows.
                const ULONGLONG end = ::GetTickCount64() + 8000;
                while (::GetTickCount64() < end) {
                    if (::WaitForSingleObject(pi.hProcess, 50) == WAIT_OBJECT_0) {
                        break;
                    }
                    survived = true;
                    if (FindProcessWindow(L"Pellic_Gallery_Wnd", pi.dwProcessId) != nullptr) {
                        galleryShown = true;
                        break;
                    }
                }
                if (::WaitForSingleObject(pi.hProcess, 0) == WAIT_OBJECT_0) {
                    survived = false;
                }
                if (survived) {
                    // Hide, then take a second capture in the same process.
                    ::SendMessageTimeoutW(coord, kHideGallery, 0, 0, SMTO_ABORTIFHUNG, 3000, nullptr);
                }
            }
        }
        DWORD code = STILL_ACTIVE;
        ::GetExitCodeProcess(pi.hProcess, &code);
        if (::WaitForSingleObject(pi.hProcess, 0) != WAIT_OBJECT_0) {
            ::PostMessageW(coord, kExit, 0, 0);
            if (::WaitForSingleObject(pi.hProcess, 4000) != WAIT_OBJECT_0) {
                ::TerminateProcess(pi.hProcess, 1);
                ::WaitForSingleObject(pi.hProcess, 2000);
            }
        }
        ::CloseHandle(pi.hProcess);
        std::printf("  round %d: overlay=%d survived=%d gallery=%d exit=0x%08lX\n", round, ok, survived, galleryShown, code);
        if (!(ok && survived && galleryShown)) {
            ::DestroyWindow(target);
            ::UnregisterClassW(wc.lpszClassName, hInst);
        }
        ASSERT_TRUE(ok);
        ASSERT_TRUE(survived);
        ASSERT_TRUE(galleryShown);
    }
    ::DestroyWindow(target);
    ::UnregisterClassW(wc.lpszClassName, hInst);
}

// Width of `text` in pixels for a UI font of `dipSize`, drawn the way the windows draw it (single
// line, no wrapping, no trimming).
float MeasureTextPx(HDC dc, const wchar_t* text, float scale, int dipSize, int weight) {
    pellic::UniqueHFont font = pellic::theme::CreateUiFont(scale, dipSize, weight);
    Gdiplus::Graphics g(dc);
    g.SetTextRenderingHint(Gdiplus::TextRenderingHintClearTypeGridFit);
    Gdiplus::Font gdiFont(dc, font.get());
    Gdiplus::StringFormat format;
    format.SetFormatFlags(Gdiplus::StringFormatFlagsNoWrap |
                          Gdiplus::StringFormatFlagsMeasureTrailingSpaces);
    Gdiplus::RectF bounds;
    g.MeasureString(text, -1, &gdiFont, Gdiplus::PointF(0.0f, 0.0f), &format, &bounds);
    return bounds.Width;
}

// Rectangles of the editor toolbar items that are shown. They are read from the toolbar's tooltip
// control, which holds the same rects the toolbar paints and hit-tests with.
std::vector<RECT> VisibleToolbarRectsForTest(HWND editorHwnd) {
    std::vector<RECT> rects;
    for (HWND tip = nullptr; (tip = ::FindWindowExW(nullptr, tip, TOOLTIPS_CLASSW, nullptr)) != nullptr;) {
        if (::GetParent(tip) != editorHwnd) {
            continue;
        }
        const LRESULT count = ::SendMessageW(tip, TTM_GETTOOLCOUNT, 0, 0);
        for (LRESULT i = 0; i < count; ++i) {
            TTTOOLINFOW ti{};
            ti.cbSize = sizeof(ti);
            ti.hwnd = editorHwnd;
            ti.uId = static_cast<UINT_PTR>(i);
            if (::SendMessageW(tip, TTM_GETTOOLINFOW, 0, reinterpret_cast<LPARAM>(&ti)) != 0 &&
                ti.rect.right > ti.rect.left) {
                rects.push_back(ti.rect);
            }
        }
        break;
    }
    return rects;
}

// Shape tool in fill style (the widest toolbar row). At the minimum window width (700 DIP outer) both
// 84 DIP save buttons must stay inside the client area and clear of the tool row; at a wide width the
// regular 10 DIP side margin and 6 DIP gap between the save buttons must hold.
void TestEditorSaveButtonsFitMinWidth(HINSTANCE hInst, const std::vector<std::wstring>& seededPaths) {
    std::printf("Running TestEditorSaveButtonsFitMinWidth...\n");
    pellic::EditorWindow editor;
    pellic::EditorCallbacks cb;
    ASSERT_TRUE(editor.Open(hInst, nullptr, seededPaths[0], cb));
    ASSERT_TRUE(editor.IsOpen());
    HWND hwnd = editor.Handle();
    ASSERT_TRUE(hwnd != nullptr && ::IsWindow(hwnd));
    PumpMessages(60);
    const float dpi = pellic::GetWindowDpiScale(hwnd);
    ::SendMessageW(hwnd, WM_KEYDOWN, 'R', 0);  // Rectangle tool, fill style (not mosaic)
    PumpMessages(20);

    // Sets the outer width and returns the resulting client width.
    auto resizeOuter = [&](int outerW) -> int {
        RECT wr{};
        ::GetWindowRect(hwnd, &wr);
        ::SetWindowPos(
            hwnd, nullptr, 0, 0, outerW, wr.bottom - wr.top, SWP_NOMOVE | SWP_NOZORDER | SWP_NOACTIVATE);
        PumpMessages(60);
        RECT client{};
        ::GetClientRect(hwnd, &client);
        return static_cast<int>(client.right - client.left);
    };

    const int minClientW = resizeOuter(pellic::ScaleDip(700, dpi));
    ASSERT_TRUE(minClientW <= pellic::ScaleDip(690, dpi));  // the narrow case: about 680 DIP client
    std::vector<RECT> items = VisibleToolbarRectsForTest(hwnd);
    ASSERT_TRUE(!items.empty());
    std::vector<RECT> saves;
    int rightmost = 0;
    for (const RECT& rc : items) {
        ASSERT_TRUE(rc.left >= 0 && rc.right <= minClientW);
        if (rc.right - rc.left == pellic::ScaleDip(84, dpi)) {
            saves.push_back(rc);
        }
        rightmost = (std::max)(rightmost, static_cast<int>(rc.right));
    }
    for (size_t a = 0; a < items.size(); ++a) {
        for (size_t b = a + 1; b < items.size(); ++b) {
            RECT overlap{};
            ASSERT_TRUE(!::IntersectRect(&overlap, &items[a], &items[b]));
        }
    }
    ASSERT_TRUE(saves.size() == 2);
    ASSERT_TRUE(rightmost <= minClientW - pellic::ScaleDip(8, dpi));

    const int wideClientW = resizeOuter(pellic::ScaleDip(900, dpi));
    items = VisibleToolbarRectsForTest(hwnd);
    ASSERT_TRUE(!items.empty());
    saves.clear();
    int leftmost = wideClientW;
    for (const RECT& rc : items) {
        if (rc.right - rc.left == pellic::ScaleDip(84, dpi)) {
            saves.push_back(rc);
        }
        leftmost = (std::min)(leftmost, static_cast<int>(rc.left));
    }
    ASSERT_TRUE(saves.size() == 2);
    std::sort(saves.begin(), saves.end(), [](const RECT& a, const RECT& b) { return a.left < b.left; });
    ASSERT_TRUE(saves[1].right == wideClientW - pellic::ScaleDip(10, dpi));
    ASSERT_TRUE(saves[1].left - saves[0].right == pellic::ScaleDip(6, dpi));
    ASSERT_TRUE(leftmost == pellic::ScaleDip(10, dpi));

    editor.CloseAndRelease();
    ASSERT_TRUE(!editor.IsOpen());
}

// English is wider than Japanese, and the settings rows, the segmented control, the status pill, the
// hotkey rows and the editor/gallery buttons all keep fixed DIP widths, so a label that overflows
// would be clipped or ellipsised. The widths below mirror what those windows compute from
// settings_layout.h and the editor/gallery toolbar constants; each label is measured with the real UI
// font at 100 %, 150 % and 200 % scale (font and rects scale together, so this catches a label that
// is too wide, not just a rounding difference).
void TestUiTextFitsItsControls(HINSTANCE hInst) {
    std::printf("Running TestUiTextFitsItsControls...\n");
    (void)hInst;

    struct FitCheck {
        pellic::UiTextId id;
        float availableDip;
        int fontDip;
        int weight;
    };

    // Settings card: 500 DIP client, 16 DIP outer pad, 16 DIP card pad, 44 DIP toggle and 52 DIP pill
    // on the right; 4x42 DIP segmented track for the auto-hide row and 3x58 DIP for the language row;
    // 150 DIP hotkey field plus a 24 DIP reset button for the hotkey rows; seven 22 DIP swatches for
    // the guide colour row.
    constexpr float languageItemWidth = pellic::settings_layout::kLanguageSegmentWidthDip;
    constexpr float languageTrackWidth =
        2.0f * pellic::settings_layout::kLanguageSegmentInsetDip +
        pellic::settings_layout::kLanguageSegmentCount * languageItemWidth +
        (pellic::settings_layout::kLanguageSegmentCount - 1) * pellic::settings_layout::kLanguageSegmentGapDip;
    const FitCheck checks[] = {
        {pellic::UiTextId::SettingsGalleryAutoShow, 382.0f, 13, FW_MEDIUM},
        {pellic::UiTextId::SettingsGalleryAutoHide, 228.0f, 13, FW_MEDIUM},
        {pellic::UiTextId::SettingsLaunchAtStartup, 382.0f, 13, FW_MEDIUM},
        {pellic::UiTextId::SettingsLosslessPng, 382.0f, 13, FW_MEDIUM},
        {pellic::UiTextId::SettingsSnapping, 382.0f, 13, FW_MEDIUM},
        {pellic::UiTextId::SettingsSnapRegions, 364.0f, 13, FW_MEDIUM},
        {pellic::UiTextId::SettingsSnapSmallElements, 346.0f, 13, FW_MEDIUM},
        {pellic::UiTextId::SettingsGuideColor, 212.0f, 13, FW_MEDIUM},
        {pellic::UiTextId::SettingsAutoHide5s, 36.0f, 12, FW_MEDIUM},
        {pellic::UiTextId::SettingsAutoHide7s, 36.0f, 12, FW_MEDIUM},
        {pellic::UiTextId::SettingsAutoHide10s, 36.0f, 12, FW_MEDIUM},
        {pellic::UiTextId::SettingsAutoHideOff, 36.0f, 12, FW_MEDIUM},
        // Language row: the label keeps the space left of the track, each item its own width.
        {pellic::UiTextId::SettingsLanguage, 468.0f - languageTrackWidth - 42.0f, 13, FW_MEDIUM},
        {pellic::UiTextId::SettingsLanguageAuto, languageItemWidth - 6.0f, 12, FW_MEDIUM},
        {pellic::UiTextId::SettingsHotkeyPressKey, 140.0f, 11, FW_SEMIBOLD},
        {pellic::UiTextId::SettingsHotkeyDuplicate, 140.0f, 11, FW_SEMIBOLD},
        {pellic::UiTextId::SettingsHotkeyUnavailable, 140.0f, 11, FW_SEMIBOLD},
        {pellic::UiTextId::SettingsHotkeyCaptureRegion, 234.0f, 12, FW_MEDIUM},
        {pellic::UiTextId::SettingsHotkeyCaptureActiveDisplay, 234.0f, 12, FW_MEDIUM},
        {pellic::UiTextId::SettingsHotkeyCaptureAllDisplays, 234.0f, 12, FW_MEDIUM},
        {pellic::UiTextId::SettingsHotkeyRecordRegion, 234.0f, 12, FW_MEDIUM},
        {pellic::UiTextId::SettingsHotkeyRecordActiveDisplay, 234.0f, 12, FW_MEDIUM},
        {pellic::UiTextId::SettingsHotkeyRecordAllDisplays, 234.0f, 12, FW_MEDIUM},
        // Editor: 84 DIP save buttons less 8 DIP side padding = 76 DIP for the label, 68 DIP Apply / 86 DIP Cancel.
        // The Japanese "Overwrite" label reaches 68.6 in the wider fallback font of machines without the
        // Japanese UI fonts (the CI image), which fits the 76 DIP label area.
        {pellic::UiTextId::EditorSaveOverwrite, 76.0f, 12, FW_NORMAL},
        {pellic::UiTextId::EditorSaveCopy, 76.0f, 12, FW_BOLD},
        {pellic::UiTextId::EditorCropApply, 60.0f, 12, FW_BOLD},
        {pellic::UiTextId::EditorCropCancel, 78.0f, 12, FW_NORMAL},
        // Gallery: 132 DIP empty-state capture button (12 DIP semibold).
        {pellic::UiTextId::GalleryNewCapture, 116.0f, 12, FW_SEMIBOLD},
    };

    pellic::GdiplusScope gdip;
    ASSERT_TRUE(gdip.IsActive());
    pellic::UniqueHDC dc(::CreateCompatibleDC(nullptr));
    ASSERT_TRUE(dc.get() != nullptr);

    for (const pellic::UiLanguage language :
         {pellic::UiLanguage::Japanese, pellic::UiLanguage::English}) {
        pellic::SetUiLanguageOverrideForTest(language);

        // Row 0 shares its row with the elevation pill, which the window widens to the widest status
        // label (52 DIP in Japanese, wider for "Standard"), so the label loses exactly that much.
        const std::wstring standard = pellic::UiText(pellic::UiTextId::SettingsStatusStandard);
        const float pillDip = (std::max)(
            52.0f, MeasureTextPx(dc.get(), standard.c_str(), 1.0f, 11, FW_SEMIBOLD) + 16.0f);
        ASSERT_TRUE(pillDip <= 96.0f);
        const std::wstring elevatedLabel = pellic::UiText(pellic::UiTextId::SettingsCaptureElevated);
        for (const float scale : {1.0f, 1.5f, 2.0f}) {
            const float measured =
                MeasureTextPx(dc.get(), elevatedLabel.c_str(), scale, 13, FW_MEDIUM);
            ASSERT_TRUE(measured <= (320.0f - (pillDip - 52.0f)) * scale);
        }

        // The two language names are written in their own language in both interface languages, so
        // they are measured here rather than looked up in the table.
        for (const wchar_t* languageName : {L"\u65e5\u672c\u8a9e", L"English"}) {
            for (const float scale : {1.0f, 1.5f, 2.0f}) {
                const float measured = MeasureTextPx(dc.get(), languageName, scale, 12, FW_MEDIUM);
                if (measured > (languageItemWidth - 6.0f) * scale) {
                    std::printf("  overflow: language name at scale %.2f: %.1f > %.1f\\n", scale,
                                measured, (languageItemWidth - 6.0f) * scale);
                }
                ASSERT_TRUE(measured <= (languageItemWidth - 6.0f) * scale);
            }
        }

        for (const FitCheck& check : checks) {
            const std::wstring text = pellic::UiText(check.id);
            for (const float scale : {1.0f, 1.5f, 2.0f}) {
                const float measured = MeasureTextPx(
                    dc.get(), text.c_str(), scale, check.fontDip, check.weight);
                const float available = check.availableDip * scale;
                if (measured > available) {
                    std::printf("  overflow: id=%d scale=%.2f measured=%.1f available=%.1f\n",
                                static_cast<int>(check.id), scale, measured, available);
                }
                ASSERT_TRUE(measured <= available);
            }
        }
    }
    pellic::SetUiLanguageOverrideForTest(pellic::UiLanguage::Japanese);
}

}  // namespace

int main() {
    if (TryRunHungWindowChild()) {
        return 0;
    }
    ::SetProcessDpiAwarenessContext(DPI_AWARENESS_CONTEXT_PER_MONITOR_AWARE_V2);
    const HRESULT oleHr = ::OleInitialize(nullptr);

    INITCOMMONCONTROLSEX icc{};
    icc.dwSize = sizeof(icc);
    icc.dwICC = ICC_WIN95_CLASSES;
    ::InitCommonControlsEx(&icc);

    const HINSTANCE hInst = ::GetModuleHandleW(nullptr);
    const std::filesystem::path screenshotsDir = ParseScreenshotsDir();
    const std::filesystem::path tmpDir = GetExeDir() / L"ui_test_tmp";
    pellic::SetStorageDirOverrideForTest(tmpDir.wstring());
    // Element snapping starts `Pellic.exe --element-probe`; never let it start this test binary.
    pellic::SetElementProbeHelperExeForTest((GetExeDir() / L"Pellic.exe").wstring());

    if (OnlyHungProbeRequested()) {
        TestElementProbeHungProcess(hInst);
        std::printf("\nUI E2E summary: %d checks, %d failed\n", g_totalChecks, g_failedChecks);
        return g_failedChecks == 0 ? 0 : 1;
    }

    TestCaptureOverlayLiveE2E(hInst, screenshotsDir);
    TestOverlayActivationGrace(hInst);
    TestHoverStaysOnContentArea(hInst);
    TestPrefetchPartialSnapshotFallsBack(hInst);
    TestElementSnapE2E(hInst);
    TestElementProbeReplyTimeout(hInst);
    TestProbeFastAnswerBeforeSnapshot(hInst);
    TestSnapshotBudgetKeepsEntries(hInst);
    TestSnapshotWalkInterruptedByRequest(hInst);
    TestLateSnapshotDoesNotMoveHighlight(hInst);
    TestSlowRectFirstAnswer(hInst, L"Chrome_WidgetWin_1", L"chromium-class");
    TestSlowRectFirstAnswer(hInst, L"Pellic_SlowRectTest", L"plain");
    TestDescentPreliminaryAnswers(hInst);
    TestPreliminaryFirstFrame(hInst);
    TestLateHelperPartialFirstFrame(hInst);
    TestRevealCapExtensionAndInterim(hInst);
    TestRevealPreparedFirstFrame(hInst);
    TestElementProbeRegistrationDelay(hInst);
    TestElementProbeHungProcess(hInst);
    TestElementPrefetchE2E(hInst);
    // Both interface languages are rendered, so the screenshots and the checks never depend on
    // the display language of the machine running the tests. The images are seeded per pass
    // because the editor pass overwrites the first one.
    for (const pellic::UiLanguage language :
         {pellic::UiLanguage::Japanese, pellic::UiLanguage::English}) {
        const std::vector<std::wstring> seededPaths = SeedTestJpegs(tmpDir);
        TestGalleryWindowLiveE2E(hInst, seededPaths, screenshotsDir, language);
        TestEditorWindowLiveE2E(hInst, seededPaths, screenshotsDir, language);
        TestSettingsWindowLiveE2E(hInst, screenshotsDir, language);
        TestPackagedSettingsWindowE2E(hInst, screenshotsDir, language);
    }
    // A live language change with a gallery and an editor already open.
    TestLanguageFollowsOpenWindows(hInst, SeedTestJpegs(tmpDir), tmpDir);
    TestEditorSaveButtonsFitMinWidth(hInst, SeedTestJpegs(tmpDir));
    TestUiTextFitsItsControls(hInst);
    TestGalleryThumbnailLoadTiming(hInst, tmpDir);
    TestGalleryHideWithPosterInFlight(hInst, tmpDir);
    TestCoordinatorCaptureFlowE2E(tmpDir);

    pellic::SetUiLanguageOverrideForTest(std::nullopt);
    pellic::SetStorageDirOverrideForTest(L"");
    if (oleHr == S_OK || oleHr == S_FALSE) {
        ::OleUninitialize();
    }

    std::printf(
        "\nUI E2E summary: %d checks, %d failed\n",
        g_totalChecks,
        g_failedChecks);
    return g_failedChecks == 0 ? 0 : 1;
}
