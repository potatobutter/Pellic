#include <windows.h>
#include <objidl.h>
#include <psapi.h>
#include <shellapi.h>

#include <cmath>
#include <cstdio>
#include <cstring>
#include <filesystem>
#include <fstream>
#include <optional>
#include <string>
#include <vector>

#include "ci_env.h"
#include "core/bar_placement.h"
#include "core/capture_keys.h"
#include "core/element_probe.h"
#include "core/element_snap.h"
#include "core/file_drop.h"
#include "core/gdiplus_scope.h"
#include "core/guide_color.h"
#include "core/hotkeys.h"
#include "core/image_buffer.h"
#include "core/image_format.h"
#include "core/log.h"
#include "core/memory_trim.h"
#include "core/migration.h"
#include "core/monitor_select.h"
#include "core/package_identity.h"
#include "core/portable.h"
#include "core/record_args.h"
#include "core/record_options.h"
#include "core/settings.h"
#include "core/startup_task.h"
#include "core/storage.h"
#include "core/thumbnail_cache.h"
#include "core/ui_text.h"
#include "core/window_snap.h"
#include "ui/capture_overlay.h"
#include "ui/editor_window.h"
#include "ui/ole_drag_drop.h"
#include "ui/settings_layout.h"
#include "ui/theme.h"
#include "util/win_utils.h"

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

std::filesystem::path GetBuildTestTmpDir() {
    wchar_t exePath[MAX_PATH * 4]{};
    const DWORD len = ::GetModuleFileNameW(nullptr, exePath, static_cast<DWORD>(std::size(exePath)));
    std::filesystem::path dir = (len > 0)
        ? std::filesystem::path(exePath).parent_path() / L"test_tmp"
        : std::filesystem::current_path() / L"test_tmp";
    std::filesystem::create_directories(dir);
    return dir;
}

void SetPixelBGRA(pellic::ImageBuffer& buf, int x, int y, uint8_t b, uint8_t g, uint8_t r, uint8_t a) {
    uint8_t* p = buf.Pixels() + static_cast<size_t>(y) * static_cast<size_t>(buf.Stride()) + static_cast<size_t>(x) * 4;
    p[0] = b;
    p[1] = g;
    p[2] = r;
    p[3] = a;
}

void GetPixelBGRA(const pellic::ImageBuffer& buf, int x, int y, uint8_t& b, uint8_t& g, uint8_t& r, uint8_t& a) {
    const uint8_t* p = buf.Pixels() + static_cast<size_t>(y) * static_cast<size_t>(buf.Stride()) + static_cast<size_t>(x) * 4;
    b = p[0];
    g = p[1];
    r = p[2];
    a = p[3];
}

// The overlay is a member of PellicApp; a translation unit built against a stale header would place
// (and write) its members elsewhere than capture_overlay.cpp does.
void TestClassLayoutAgreesAcrossTranslationUnits() {
    std::printf("Running TestClassLayoutAgreesAcrossTranslationUnits...\n");
    ASSERT_EQ(sizeof(pellic::CaptureOverlay), pellic::CaptureOverlayObjectSize());
}

void TestWinUtilsAndTheme() {
    std::printf("Running TestWinUtilsAndTheme...\n");
    const std::string utf8 = "Pellic-\xE3\x83\x86\xE3\x82\xB9\xE3\x83\x88";
    const std::wstring wide = pellic::Utf8ToWide(utf8);
    ASSERT_TRUE(!wide.empty());
    ASSERT_EQ(pellic::WideToUtf8(wide), utf8);
    ASSERT_EQ(pellic::ScaleDip(100, 1.5f), 150);

    pellic::GdiplusScope scope;
    ASSERT_TRUE(scope.IsActive());
    const Gdiplus::Color accent = pellic::theme::ToGdiplusColor(pellic::theme::kAccent, 200);
    ASSERT_EQ(accent.GetA(), 200);
    ASSERT_EQ(accent.GetR(), 0x3B);
    ASSERT_EQ(accent.GetG(), 0x82);
    ASSERT_EQ(accent.GetB(), 0xF6);

    Gdiplus::GraphicsPath path;
    pellic::theme::AddRoundedRect(path, 0.0f, 0.0f, 100.0f, 40.0f, 8.0f);
    ASSERT_TRUE(path.GetPointCount() > 0);
}

void TestGdiplusScopeAndMemoryTrim() {
    std::printf("Running TestGdiplusScopeAndMemoryTrim...\n");
    ASSERT_EQ(pellic::GdiplusScope::ActiveRefCount(), size_t{0});
    {
        pellic::GdiplusScope outer;
        ASSERT_TRUE(outer.IsActive());
        ASSERT_EQ(pellic::GdiplusScope::ActiveRefCount(), size_t{1});
        {
            pellic::GdiplusScope inner;
            ASSERT_TRUE(inner.IsActive());
            ASSERT_EQ(pellic::GdiplusScope::ActiveRefCount(), size_t{2});
        }
        ASSERT_EQ(pellic::GdiplusScope::ActiveRefCount(), size_t{1});
    }
    ASSERT_EQ(pellic::GdiplusScope::ActiveRefCount(), size_t{0});

    pellic::TrimIdleMemory();
    const pellic::MemoryStats stats = pellic::QueryProcessMemoryStats();
    ASSERT_TRUE(stats.workingSetBytes > 0);
    ASSERT_TRUE(stats.privateBytes > 0);
}

void TestImageBufferOperations() {
    std::printf("Running TestImageBufferOperations...\n");
    auto buf = pellic::ImageBuffer::Create(8, 6);
    ASSERT_TRUE(!buf.Empty());
    ASSERT_EQ(buf.Width(), 8);
    ASSERT_EQ(buf.Height(), 6);
    ASSERT_EQ(buf.Stride(), 32);

    // Paint distinct pixels
    for (int y = 0; y < 6; ++y) {
        for (int x = 0; x < 8; ++x) {
            SetPixelBGRA(buf, x, y, static_cast<uint8_t>(x * 20), static_cast<uint8_t>(y * 30), 100, 255);
        }
    }

    // Clone check
    auto cloned = buf.Clone();
    ASSERT_EQ(cloned.Width(), 8);
    ASSERT_EQ(cloned.Height(), 6);
    uint8_t b = 0, g = 0, r = 0, a = 0;
    GetPixelBGRA(cloned, 3, 2, b, g, r, a);
    ASSERT_EQ(b, 60);
    ASSERT_EQ(g, 60);
    ASSERT_EQ(r, 100);
    ASSERT_EQ(a, 255);

    // Crop with out-of-bounds clamping
    auto cropped = buf.Crop(RECT{-5, 1, 4, 10});
    ASSERT_EQ(cropped.Width(), 4);
    ASSERT_EQ(cropped.Height(), 5);
    GetPixelBGRA(cropped, 2, 1, b, g, r, a);
    // Maps to (2, 2) in original
    ASSERT_EQ(b, 40);
    ASSERT_EQ(g, 60);
    ASSERT_EQ(r, 100);
    ASSERT_EQ(a, 255);

    // Empty/invalid crop
    auto emptyCrop = buf.Crop(RECT{10, 10, 20, 20});
    ASSERT_TRUE(emptyCrop.Empty());

    // Mosaic check: set a 2x2 block in (2,2)-(4,4) with known values, verify exact average and untouched outside
    auto mosaic = pellic::ImageBuffer::Create(6, 6);
    for (int y = 0; y < 6; ++y) {
        for (int x = 0; x < 6; ++x) {
            SetPixelBGRA(mosaic, x, y, 10, 20, 30, 255);
        }
    }
    SetPixelBGRA(mosaic, 2, 2, 0, 40, 80, 255);
    SetPixelBGRA(mosaic, 3, 2, 20, 60, 100, 255);
    SetPixelBGRA(mosaic, 2, 3, 40, 80, 120, 255);
    SetPixelBGRA(mosaic, 3, 3, 60, 100, 140, 255);
    // Average = (30, 70, 110, 255)
    mosaic.ApplyMosaic(RECT{2, 2, 4, 4}, 2);
    for (int y = 2; y < 4; ++y) {
        for (int x = 2; x < 4; ++x) {
            GetPixelBGRA(mosaic, x, y, b, g, r, a);
            ASSERT_EQ(b, 30);
            ASSERT_EQ(g, 70);
            ASSERT_EQ(r, 110);
            ASSERT_EQ(a, 255);
        }
    }
    // Untouched pixel outside mosaic rect
    GetPixelBGRA(mosaic, 1, 1, b, g, r, a);
    ASSERT_EQ(b, 10);
    ASSERT_EQ(g, 20);
    ASSERT_EQ(r, 30);
    ASSERT_EQ(a, 255);

    // Elliptical mosaic: a checkerboard in a 16x16 rect with one 16 px cell. Pixels inside
    // the inscribed circle become the average of the inside pixels only; the corners
    // (outside the circle) keep their checkerboard values.
    auto round = pellic::ImageBuffer::Create(16, 16);
    for (int y = 0; y < 16; ++y) {
        for (int x = 0; x < 16; ++x) {
            const uint8_t v = ((x + y) % 2 == 0) ? 0 : 200;
            SetPixelBGRA(round, x, y, v, v, v, 255);
        }
    }
    round.ApplyMosaic(RECT{0, 0, 16, 16}, 16, true);
    GetPixelBGRA(round, 8, 8, b, g, r, a);
    ASSERT_TRUE(b > 80 && b < 120);  // averaged (about 100)
    uint8_t b2 = 0, g2 = 0, r2 = 0, a2 = 0;
    GetPixelBGRA(round, 7, 8, b2, g2, r2, a2);
    ASSERT_EQ(b2, b);  // one flat value inside
    GetPixelBGRA(round, 0, 0, b, g, r, a);
    ASSERT_EQ(b, 0);  // corner outside the circle untouched
    GetPixelBGRA(round, 15, 0, b, g, r, a);
    ASSERT_EQ(b, 200);
}

void TestImageSaveLoadThumbnailAndNoLock() {
    std::printf("Running TestImageSaveLoadThumbnailAndNoLock...\n");
    const std::filesystem::path tmpDir = GetBuildTestTmpDir();
    const std::wstring jpgPath = (tmpDir / L"roundtrip_test.jpg").wstring();

    auto src = pellic::ImageBuffer::Create(200, 100);
    ASSERT_TRUE(!src.Empty());
    for (int y = 0; y < 100; ++y) {
        for (int x = 0; x < 200; ++x) {
            SetPixelBGRA(src, x, y, 240, 120, 30, 255);
        }
    }

    ASSERT_TRUE(src.SaveAsJpeg(jpgPath, 92));

    auto loaded = pellic::ImageBuffer::LoadFromFile(jpgPath);
    ASSERT_TRUE(!loaded.Empty());
    ASSERT_EQ(loaded.Width(), 200);
    ASSERT_EQ(loaded.Height(), 100);

    // Verify file handle is NOT locked after LoadFromFile by opening exclusively and overwriting
    {
        HANDLE hExcl = ::CreateFileW(jpgPath.c_str(), GENERIC_WRITE, 0, nullptr, OPEN_EXISTING, FILE_ATTRIBUTE_NORMAL, nullptr);
        ASSERT_NE(hExcl, INVALID_HANDLE_VALUE);
        if (hExcl != INVALID_HANDLE_VALUE) {
            ::CloseHandle(hExcl);
        }
    }
    ASSERT_TRUE(src.SaveAsJpeg(jpgPath, 88));

    auto thumb = pellic::ImageBuffer::LoadThumbnail(jpgPath, 80, 80);
    ASSERT_TRUE(!thumb.Empty());
    ASSERT_EQ(thumb.Width(), 80);
    ASSERT_EQ(thumb.Height(), 40);

    // Verify file handle is NOT locked after LoadThumbnail by overwriting immediately
    ASSERT_TRUE(src.SaveAsJpeg(jpgPath, 92));
    ASSERT_EQ(pellic::GdiplusScope::ActiveRefCount(), size_t{0});
}

double QueryNowMs() {
    static LARGE_INTEGER freq{};
    if (freq.QuadPart == 0) {
        ::QueryPerformanceFrequency(&freq);
    }
    LARGE_INTEGER now{};
    ::QueryPerformanceCounter(&now);
    return static_cast<double>(now.QuadPart) * 1000.0 / static_cast<double>(freq.QuadPart);
}

std::wstring CreateLargeTestJpeg(const std::filesystem::path& tmpDir, const wchar_t* name, int w, int h) {
    const std::wstring path = (tmpDir / name).wstring();
    auto img = pellic::ImageBuffer::Create(w, h);
    if (img.Empty()) {
        return path;
    }
    for (int y = 0; y < h; ++y) {
        uint8_t* row = img.Pixels() + static_cast<size_t>(y) * static_cast<size_t>(img.Stride());
        for (int x = 0; x < w; ++x) {
            const uint8_t gradX = static_cast<uint8_t>((x * 255) / (w > 1 ? (w - 1) : 1));
            const uint8_t gradY = static_cast<uint8_t>((y * 255) / (h > 1 ? (h - 1) : 1));
            const bool checker = (((x / 96) + (y / 96)) % 2) == 0;
            row[static_cast<size_t>(x) * 4 + 0] = checker ? gradX : static_cast<uint8_t>(gradX / 3);
            row[static_cast<size_t>(x) * 4 + 1] = gradY;
            row[static_cast<size_t>(x) * 4 + 2] = checker ? static_cast<uint8_t>(235 - gradY / 2) : static_cast<uint8_t>(gradY / 4);
            row[static_cast<size_t>(x) * 4 + 3] = 0xFF;
        }
    }
    img.SaveAsJpeg(path, 92);
    return path;
}

// Reference implementation of the previous GDI+ thumbnail path (full decode + bicubic draw).
pellic::ImageBuffer LoadGdiplusReferenceThumbnail(const std::wstring& path, int maxWidth, int maxHeight) {
    pellic::GdiplusScope scope;
    if (!scope.IsActive()) {
        return {};
    }
    Gdiplus::Bitmap src(path.c_str(), FALSE);
    if (src.GetLastStatus() != Gdiplus::Ok) {
        return {};
    }
    const int srcW = static_cast<int>(src.GetWidth());
    const int srcH = static_cast<int>(src.GetHeight());
    if (srcW <= 0 || srcH <= 0) {
        return {};
    }
    const double scaleX = static_cast<double>(maxWidth) / static_cast<double>(srcW);
    const double scaleY = static_cast<double>(maxHeight) / static_cast<double>(srcH);
    const double scale = (std::min)(1.0, (std::min)(scaleX, scaleY));
    const int dstW = (std::max)(1, static_cast<int>(static_cast<double>(srcW) * scale + 0.5));
    const int dstH = (std::max)(1, static_cast<int>(static_cast<double>(srcH) * scale + 0.5));

    auto out = pellic::ImageBuffer::Create(dstW, dstH);
    if (out.Empty()) {
        return {};
    }
    Gdiplus::Bitmap dst(dstW, dstH, out.Stride(), PixelFormat32bppARGB, out.Pixels());
    if (dst.GetLastStatus() != Gdiplus::Ok) {
        return {};
    }
    Gdiplus::Graphics g(&dst);
    g.SetInterpolationMode(Gdiplus::InterpolationModeHighQualityBicubic);
    g.SetPixelOffsetMode(Gdiplus::PixelOffsetModeHighQuality);
    g.SetCompositingMode(Gdiplus::CompositingModeSourceCopy);
    g.SetSmoothingMode(Gdiplus::SmoothingModeHighQuality);
    if (g.DrawImage(&src, Gdiplus::Rect(0, 0, dstW, dstH), 0, 0, srcW, srcH, Gdiplus::UnitPixel) != Gdiplus::Ok) {
        return {};
    }
    return out;
}

double MeanChannelDifference(const pellic::ImageBuffer& a, const pellic::ImageBuffer& b) {
    if (a.Empty() || b.Empty() || a.Width() != b.Width() || a.Height() != b.Height()) {
        return 1000.0;
    }
    double total = 0.0;
    size_t samples = 0;
    for (int y = 0; y < a.Height(); ++y) {
        const uint8_t* ra = a.Pixels() + static_cast<size_t>(y) * static_cast<size_t>(a.Stride());
        const uint8_t* rb = b.Pixels() + static_cast<size_t>(y) * static_cast<size_t>(b.Stride());
        for (int x = 0; x < a.Width(); ++x) {
            for (int c = 0; c < 3; ++c) {
                total += std::abs(static_cast<int>(ra[static_cast<size_t>(x) * 4 + c]) -
                                  static_cast<int>(rb[static_cast<size_t>(x) * 4 + c]));
                ++samples;
            }
        }
    }
    return samples == 0 ? 1000.0 : total / static_cast<double>(samples);
}

std::vector<std::wstring> LoadedModuleNames() {
    std::vector<HMODULE> modules(1024);
    DWORD needed = 0;
    if (!::K32EnumProcessModules(
            ::GetCurrentProcess(),
            modules.data(),
            static_cast<DWORD>(modules.size() * sizeof(HMODULE)),
            &needed)) {
        return {};
    }
    size_t count = static_cast<size_t>(needed) / sizeof(HMODULE);
    if (count > modules.size()) {
        count = modules.size();
    }
    std::vector<std::wstring> names;
    names.reserve(count);
    for (size_t i = 0; i < count; ++i) {
        wchar_t buf[MAX_PATH]{};
        if (::K32GetModuleBaseNameW(::GetCurrentProcess(), modules[i], buf, static_cast<DWORD>(std::size(buf))) > 0) {
            names.emplace_back(buf);
        }
    }
    return names;
}

void TestWicThumbnailFastDecode() {
    std::printf("Running TestWicThumbnailFastDecode...\n");
    const std::filesystem::path tmpDir = GetBuildTestTmpDir();
    const std::wstring bigPath = CreateLargeTestJpeg(tmpDir, L"wic_large_7680x2160.jpg", 7680, 2160);
    ASSERT_TRUE(std::filesystem::exists(bigPath));

    // Aspect-fit into 160x120 must produce 160x45 (7680x2160 is 32:9) and never upscale.
    const double tWic0 = QueryNowMs();
    auto thumb = pellic::ImageBuffer::LoadThumbnail(bigPath, 160, 120);
    const double wicMs = QueryNowMs() - tWic0;
    ASSERT_TRUE(!thumb.Empty());
    ASSERT_EQ(thumb.Width(), 160);
    ASSERT_EQ(thumb.Height(), 45);

    const double tGdip0 = QueryNowMs();
    auto reference = LoadGdiplusReferenceThumbnail(bigPath, 160, 120);
    const double gdiplusMs = QueryNowMs() - tGdip0;
    ASSERT_TRUE(!reference.Empty());
    ASSERT_EQ(reference.Width(), thumb.Width());
    ASSERT_EQ(reference.Height(), thumb.Height());

    const double meanDiff = MeanChannelDifference(thumb, reference);
    std::printf(
        "  7680x2160 -> 160x45: WIC %.1f ms, GDI+ full decode %.1f ms, mean channel diff %.2f\n",
        wicMs,
        gdiplusMs,
        meanDiff);
    ASSERT_TRUE(meanDiff < 8.0);

    // No upscaling when the requested box exceeds the source size.
    auto noScale = pellic::ImageBuffer::LoadThumbnail(bigPath, 20000, 20000);
    ASSERT_TRUE(!noScale.Empty());
    ASSERT_EQ(noScale.Width(), 7680);
    ASSERT_EQ(noScale.Height(), 2160);

    // Narrow box: width is the limiting dimension, height follows the source aspect.
    auto narrow = pellic::ImageBuffer::LoadThumbnail(bigPath, 40, 400);
    ASSERT_TRUE(!narrow.Empty());
    ASSERT_EQ(narrow.Width(), 40);
    ASSERT_EQ(narrow.Height(), 11);

    // Missing / undecodable files return an empty buffer.
    ASSERT_TRUE(pellic::ImageBuffer::LoadThumbnail((tmpDir / L"does_not_exist.jpg").wstring(), 80, 80).Empty());
    const std::wstring junkPath = (tmpDir / L"wic_junk.jpg").wstring();
    {
        std::FILE* f = nullptr;
        if (::_wfopen_s(&f, junkPath.c_str(), L"wb") == 0 && f) {
            const char junk[] = "not an image at all";
            std::fwrite(junk, 1, sizeof(junk) - 1, f);
            std::fclose(f);
        }
    }
    ASSERT_TRUE(pellic::ImageBuffer::LoadThumbnail(junkPath, 80, 80).Empty());

    // WIC must not drag in GPU / DirectX user-mode drivers.
    const std::vector<std::wstring> modules = LoadedModuleNames();
    ASSERT_TRUE(!modules.empty());
    std::vector<std::wstring> forbiddenFound;
    for (const auto& name : modules) {
        for (const wchar_t* bad : {L"d3d11.dll", L"d3d12.dll", L"dxgi.dll", L"d3d10warp.dll", L"nvwgf2umx.dll"}) {
            if (::_wcsicmp(name.c_str(), bad) == 0) {
                forbiddenFound.emplace_back(name);
            }
        }
    }
    std::printf("  loaded modules after WIC decode: %zu (forbidden: %zu)\n", modules.size(), forbiddenFound.size());
    ASSERT_TRUE(forbiddenFound.empty());

    ASSERT_EQ(pellic::GdiplusScope::ActiveRefCount(), size_t{0});
}

size_t CountCacheBinFiles(const std::filesystem::path& dir) {
    size_t count = 0;
    std::error_code ec;
    for (const auto& entry : std::filesystem::directory_iterator(dir, ec)) {
        if (entry.is_regular_file() && entry.path().extension() == L".bin") {
            ++count;
        }
    }
    return count;
}

pellic::ImageBuffer MakeTestThumb(int w, int h) {
    auto buf = pellic::ImageBuffer::Create(w, h);
    for (int y = 0; y < h && !buf.Empty(); ++y) {
        for (int x = 0; x < w; ++x) {
            SetPixelBGRA(
                buf,
                x,
                y,
                static_cast<uint8_t>(x * 5),
                static_cast<uint8_t>(y * 7),
                static_cast<uint8_t>(255 - x),
                static_cast<uint8_t>(200 + (x % 55)));
        }
    }
    return buf;
}

void TestThumbnailDiskCache() {
    std::printf("Running TestThumbnailDiskCache...\n");
    const std::filesystem::path dir =
        GetBuildTestTmpDir() / (L"thumb_cache_" + std::to_wstring(::GetTickCount64()));
    std::filesystem::create_directories(dir);
    pellic::SetThumbnailCacheDirOverrideForTest(dir.wstring());
    ASSERT_EQ(pellic::GetThumbnailCacheDir(), dir.wstring());

    const std::wstring source = (GetBuildTestTmpDir() / L"cache_source.jpg").wstring();
    ASSERT_TRUE(pellic::ImageBuffer::Create(64, 32).SaveAsJpeg(source, 90));
    const uint64_t mtime = 133100000000000000ull;
    const uint64_t size = 4096;

    // Miss on an empty cache.
    ASSERT_TRUE(pellic::LoadCachedThumbnail(source, mtime, size, 40, 20).Empty());

    // Store then hit, with the pixels and alpha preserved exactly.
    auto thumb = MakeTestThumb(40, 20);
    ASSERT_TRUE(!thumb.Empty());
    ASSERT_TRUE(pellic::StoreCachedThumbnail(source, mtime, size, thumb, 40, 20));
    ASSERT_EQ(CountCacheBinFiles(dir), size_t{1});
    ASSERT_TRUE(std::filesystem::exists(
        pellic::GetThumbnailCacheFilePath(source, mtime, size, 40, 20)));

    auto hit = pellic::LoadCachedThumbnail(source, mtime, size, 40, 20);
    ASSERT_TRUE(!hit.Empty());
    ASSERT_EQ(hit.Width(), 40);
    ASSERT_EQ(hit.Height(), 20);
    bool pixelsMatch = true;
    for (int y = 0; y < 20 && pixelsMatch; ++y) {
        for (int x = 0; x < 40; ++x) {
            uint8_t b1 = 0, g1 = 0, r1 = 0, a1 = 0;
            uint8_t b2 = 0, g2 = 0, r2 = 0, a2 = 0;
            GetPixelBGRA(thumb, x, y, b1, g1, r1, a1);
            GetPixelBGRA(hit, x, y, b2, g2, r2, a2);
            if (b1 != b2 || g1 != g2 || r1 != r2 || a1 != a2) {
                pixelsMatch = false;
                break;
            }
        }
    }
    ASSERT_TRUE(pixelsMatch);

    // No leftover temp files after an atomic store.
    size_t tempFiles = 0;
    for (const auto& entry : std::filesystem::directory_iterator(dir)) {
        if (entry.is_regular_file() && entry.path().wstring().find(L".tmp") != std::wstring::npos) {
            ++tempFiles;
        }
    }
    ASSERT_EQ(tempFiles, size_t{0});

    // Any key component change misses.
    ASSERT_TRUE(pellic::LoadCachedThumbnail(source, mtime + 1, size, 40, 20).Empty());
    ASSERT_TRUE(pellic::LoadCachedThumbnail(source, mtime, size + 1, 40, 20).Empty());
    ASSERT_TRUE(pellic::LoadCachedThumbnail(source, mtime, size, 80, 20).Empty());
    ASSERT_TRUE(pellic::LoadCachedThumbnail(source, mtime, size, 40, 40).Empty());

    // A corrupt entry is ignored instead of being returned as garbage.
    const std::wstring cachePath = pellic::GetThumbnailCacheFilePath(source, mtime, size, 40, 20);
    {
        HANDLE h = ::CreateFileW(cachePath.c_str(), GENERIC_WRITE, 0, nullptr, CREATE_ALWAYS, FILE_ATTRIBUTE_NORMAL, nullptr);
        ASSERT_NE(h, INVALID_HANDLE_VALUE);
        if (h != INVALID_HANDLE_VALUE) {
            const char junk[] = "PLC1-corrupt-header-payload";
            DWORD written = 0;
            ::WriteFile(h, junk, sizeof(junk) - 1, &written, nullptr);
            ::CloseHandle(h);
        }
    }
    ASSERT_TRUE(pellic::LoadCachedThumbnail(source, mtime, size, 40, 20).Empty());

    // Truncated entry (header only) is also ignored.
    ASSERT_TRUE(pellic::StoreCachedThumbnail(source, mtime, size, thumb, 40, 20));
    ASSERT_TRUE(!pellic::LoadCachedThumbnail(source, mtime, size, 40, 20).Empty());
    {
        HANDLE h = ::CreateFileW(cachePath.c_str(), GENERIC_WRITE, 0, nullptr, OPEN_EXISTING, FILE_ATTRIBUTE_NORMAL, nullptr);
        ASSERT_NE(h, INVALID_HANDLE_VALUE);
        if (h != INVALID_HANDLE_VALUE) {
            LARGE_INTEGER shorten{};
            shorten.QuadPart = 20;
            ::SetFilePointerEx(h, shorten, nullptr, FILE_BEGIN);
            ::SetEndOfFile(h);
            ::CloseHandle(h);
        }
    }
    ASSERT_TRUE(pellic::LoadCachedThumbnail(source, mtime, size, 40, 20).Empty());

    // Deleting a capture drops every cached size for it.
    ASSERT_TRUE(pellic::StoreCachedThumbnail(source, mtime, size, thumb, 40, 20));
    ASSERT_TRUE(pellic::StoreCachedThumbnail(source, mtime, size, thumb, 20, 10));
    ASSERT_EQ(CountCacheBinFiles(dir), size_t{2});
    pellic::RemoveCachedThumbnailsForSource(source);
    ASSERT_EQ(CountCacheBinFiles(dir), size_t{0});
    ASSERT_TRUE(pellic::LoadCachedThumbnail(source, mtime, size, 40, 20).Empty());

    // A different capture keeps its own entries.
    const std::wstring otherSource = (GetBuildTestTmpDir() / L"cache_source_other.jpg").wstring();
    ASSERT_TRUE(pellic::StoreCachedThumbnail(otherSource, mtime, size, thumb, 40, 20));
    ASSERT_TRUE(pellic::StoreCachedThumbnail(source, mtime, size, thumb, 40, 20));
    pellic::RemoveCachedThumbnailsForSource(source);
    ASSERT_EQ(CountCacheBinFiles(dir), size_t{1});
    ASSERT_TRUE(!pellic::LoadCachedThumbnail(otherSource, mtime, size, 40, 20).Empty());

    // Pruning keeps the newest maxFiles entries (first call in this process is not throttled).
    for (int i = 0; i < 12; ++i) {
        const std::wstring path = (GetBuildTestTmpDir() / (L"prune_source_" + std::to_wstring(i) + L".jpg")).wstring();
        ASSERT_TRUE(pellic::StoreCachedThumbnail(path, mtime, size, thumb, 40, 20));
    }
    const size_t beforePrune = CountCacheBinFiles(dir);
    ASSERT_TRUE(beforePrune > 5);
    pellic::PruneThumbnailCache(5);
    ASSERT_EQ(CountCacheBinFiles(dir), size_t{5});

    pellic::SetThumbnailCacheDirOverrideForTest(L"");
}

void CheckSingleFileDrop(HGLOBAL data, const std::wstring& path) {
    ASSERT_NE(data, nullptr);
    if (!data) {
        return;
    }
    auto drop = reinterpret_cast<HDROP>(data);
    ASSERT_EQ(::DragQueryFileW(drop, 0xFFFFFFFF, nullptr, 0), 1u);
    std::vector<wchar_t> name(path.size() + 1);
    ASSERT_EQ(::DragQueryFileW(drop, 0, name.data(), static_cast<UINT>(name.size())), path.size());
    ASSERT_EQ(std::wstring(name.data()), path);
}

void TestClipboardCopy() {
    std::printf("Running TestClipboardCopy...\n");
    // Exercise the same Unicode file list on CI without touching the system clipboard.
    const std::wstring path = (GetBuildTestTmpDir() / L"スクショ 01.png").wstring();
    const std::wstring empty;
    ASSERT_TRUE(!pellic::CreateFileDrop({&empty, 1}));
    auto files = pellic::CreateFileDrop({&path, 1});
    CheckSingleFileDrop(files.get(), path);

    if (pellic_test::SkipInteractive()) {
        pellic_test::ReportSkip("system clipboard round trip");
        return;
    }
    auto buf = pellic::ImageBuffer::Create(16, 12);
    ASSERT_TRUE(!buf.Empty());
    SetPixelBGRA(buf, 0, 0, 11, 22, 33, 255);        // top-left
    SetPixelBGRA(buf, 15, 11, 44, 55, 66, 255);     // bottom-right

    HWND owner = ::CreateWindowExW(0, L"STATIC", L"", 0, 0, 0, 0, 0, HWND_MESSAGE, nullptr, nullptr, nullptr);
    ASSERT_NE(owner, nullptr);
    ASSERT_TRUE(buf.SaveAsPng(path));
    ASSERT_TRUE(buf.CopyToClipboard(owner, path));
    ASSERT_TRUE(::IsClipboardFormatAvailable(CF_DIB) != FALSE);
    ASSERT_TRUE(::IsClipboardFormatAvailable(CF_HDROP) != FALSE);

    if (::OpenClipboard(nullptr)) {
        CheckSingleFileDrop(::GetClipboardData(CF_HDROP), path);
        HANDLE hData = ::GetClipboardData(CF_DIB);
        ASSERT_NE(hData, nullptr);
        if (hData) {
            const void* ptr = ::GlobalLock(hData);
            ASSERT_NE(ptr, nullptr);
            if (ptr) {
                const auto* bih = static_cast<const BITMAPINFOHEADER*>(ptr);
                ASSERT_EQ(bih->biWidth, 16);
                ASSERT_EQ(bih->biHeight, 12);
                ASSERT_EQ(bih->biBitCount, 24);
                ASSERT_EQ(bih->biCompression, static_cast<DWORD>(BI_RGB));

                // Bottom-up 24bpp: row 0 in DIB is y = 11 (bottom row of image)
                const size_t dibStride = ((16 * 3 + 3) / 4) * 4;
                const auto* pixels = static_cast<const uint8_t*>(ptr) + bih->biSize;
                const auto* bottomRight = pixels + 15 * 3;
                ASSERT_EQ(bottomRight[0], 44);
                ASSERT_EQ(bottomRight[1], 55);
                ASSERT_EQ(bottomRight[2], 66);

                const auto* topLeft = pixels + 11 * dibStride;
                ASSERT_EQ(topLeft[0], 11);
                ASSERT_EQ(topLeft[1], 22);
                ASSERT_EQ(topLeft[2], 33);

                ::GlobalUnlock(hData);
            }
        }
        ::CloseClipboard();
    } else {
        ASSERT_TRUE(false);
    }

    // A failed save or an image-only copy must not leave the previous file on the clipboard.
    ASSERT_TRUE(buf.CopyToClipboard(owner));
    ASSERT_TRUE(::IsClipboardFormatAvailable(CF_DIB) != FALSE);
    ASSERT_TRUE(::IsClipboardFormatAvailable(CF_HDROP) == FALSE);
    ::DestroyWindow(owner);
    std::filesystem::remove(path);
}

void WriteDummyFileWithTime(const std::wstring& path, ULONGLONG fileTimeValue) {
    HANDLE h = ::CreateFileW(path.c_str(), GENERIC_WRITE, 0, nullptr, CREATE_ALWAYS, FILE_ATTRIBUTE_NORMAL, nullptr);
    ASSERT_NE(h, INVALID_HANDLE_VALUE);
    if (h != INVALID_HANDLE_VALUE) {
        const char data[] = "test";
        DWORD written = 0;
        ::WriteFile(h, data, 4, &written, nullptr);
        FILETIME ft{};
        ft.dwLowDateTime = static_cast<DWORD>(fileTimeValue & 0xFFFFFFFFULL);
        ft.dwHighDateTime = static_cast<DWORD>((fileTimeValue >> 32) & 0xFFFFFFFFULL);
        ::SetFileTime(h, &ft, &ft, &ft);
        ::CloseHandle(h);
    }
}

void TestStorage() {
    std::printf("Running TestStorage...\n");
    const std::filesystem::path storageDir =
        GetBuildTestTmpDir() / (L"storage_" + std::to_wstring(::GetTickCount64()));
    pellic::SetStorageDirOverrideForTest(storageDir.wstring());

    const std::wstring resolvedDir = pellic::GetPicturesPellicDir();
    ASSERT_EQ(resolvedDir, storageDir.wstring());
    ASSERT_TRUE(std::filesystem::exists(storageDir));

    // Collision-safe naming
    const std::wstring p0 = pellic::GenerateNewCapturePath();
    ASSERT_TRUE(p0.find(L"Pellic_") != std::wstring::npos);
    ASSERT_TRUE(p0.ends_with(L".jpg"));
    WriteDummyFileWithTime(p0, 133000000000000000ULL);

    const std::wstring p1 = pellic::GenerateNewCapturePath();
    ASSERT_NE(p1, p0);
    ASSERT_TRUE(p1.ends_with(L"_01.jpg"));
    WriteDummyFileWithTime(p1, 133000000010000000ULL);

    const std::wstring p2 = pellic::GenerateNewCapturePath();
    ASSERT_TRUE(p2.ends_with(L"_02.jpg"));

    const std::wstring pEdit = pellic::GenerateNewCapturePath(L"_edit");
    ASSERT_TRUE(pEdit.ends_with(L"_edit.jpg"));

    // Edited images are told apart by name; an overwrite save adds "_edit" once.
    ASSERT_TRUE(pellic::IsEditedCaptureName(L"Pellic_20260401_100001_edit.jpg"));
    ASSERT_TRUE(pellic::IsEditedCaptureName(L"C:\\x\\My EDITED shot.PNG"));
    ASSERT_TRUE(!pellic::IsEditedCaptureName(L"Pellic_20260401_100001.jpg"));
    ASSERT_TRUE(!pellic::IsEditedCaptureName(L"C:\\edits\\shot.jpg"));
    ASSERT_TRUE(!pellic::IsEditedCaptureName(L"shot.edit"));
    {
        const std::wstring plain = (storageDir / L"shot.png").wstring();
        ASSERT_EQ(pellic::EditedOverwritePath(plain), (storageDir / L"shot_edit.png").wstring());
        WriteDummyFileWithTime((storageDir / L"shot_edit.png").wstring(), 133000000005000000ULL);
        ASSERT_EQ(pellic::EditedOverwritePath(plain), (storageDir / L"shot_edit_01.png").wstring());
        ASSERT_EQ(pellic::EditedOverwritePath(pEdit), pEdit);
        std::filesystem::remove(storageDir / L"shot_edit.png");
    }

    // ListCaptures ordering & filtering
    const std::wstring pngPath = (storageDir / L"alpha.PNG").wstring();
    const std::wstring jpegPath = (storageDir / L"beta.jpeg").wstring();
    const std::wstring txtPath = (storageDir / L"ignore.txt").wstring();
    WriteDummyFileWithTime(pngPath, 133000000020000000ULL);
    WriteDummyFileWithTime(jpegPath, 133000000030000000ULL);
    WriteDummyFileWithTime(txtPath, 133000000090000000ULL);
    std::filesystem::create_directories(storageDir / L"subdir.jpg");

    const auto items = pellic::ListCaptures();
    ASSERT_EQ(items.size(), size_t{4});
    if (items.size() == 4) {
        ASSERT_EQ(items[0].fileName, L"beta.jpeg");
        ASSERT_EQ(items[1].fileName, L"alpha.PNG");
        ASSERT_TRUE(!items[0].edited);
        ASSERT_TRUE(items[0].modifiedTime >= items[1].modifiedTime);
        ASSERT_TRUE(items[1].modifiedTime >= items[2].modifiedTime);
        ASSERT_TRUE(items[2].modifiedTime >= items[3].modifiedTime);
    }

    WriteDummyFileWithTime(pEdit, 133000000040000000ULL);
    {
        bool sawEdited = false;
        for (const auto& item : pellic::ListCaptures()) {
            if (item.path == pEdit) {
                sawEdited = item.edited;
            } else {
                ASSERT_TRUE(!item.edited);
            }
        }
        ASSERT_TRUE(sawEdited);
    }

    pellic::SetStorageDirOverrideForTest(L"");
}

std::filesystem::path MakeScratchDir(const wchar_t* tag) {
    const std::filesystem::path dir =
        GetBuildTestTmpDir() / (std::wstring(tag) + L"_" + std::to_wstring(::GetTickCount64()));
    std::filesystem::create_directories(dir);
    return dir;
}

void WriteTextFile(const std::wstring& path, const std::string& text) {
    HANDLE h = ::CreateFileW(path.c_str(), GENERIC_WRITE, 0, nullptr, CREATE_ALWAYS, FILE_ATTRIBUTE_NORMAL, nullptr);
    ASSERT_NE(h, INVALID_HANDLE_VALUE);
    if (h != INVALID_HANDLE_VALUE) {
        DWORD written = 0;
        ::WriteFile(h, text.data(), static_cast<DWORD>(text.size()), &written, nullptr);
        ::CloseHandle(h);
    }
}

std::string ReadTextFile(const std::wstring& path) {
    std::string text;
    HANDLE h = ::CreateFileW(path.c_str(), GENERIC_READ, FILE_SHARE_READ, nullptr, OPEN_EXISTING, FILE_ATTRIBUTE_NORMAL, nullptr);
    if (h == INVALID_HANDLE_VALUE) {
        return text;
    }
    char buf[256]{};
    DWORD read = 0;
    if (::ReadFile(h, buf, sizeof(buf) - 1, &read, nullptr) && read > 0) {
        text.assign(buf, read);
    }
    ::CloseHandle(h);
    return text;
}

// The whole test tree lives under HKCU\Software\PellicTests so the real Run key is never touched.
constexpr wchar_t kTestRunKeyTree[] = L"Software\\PellicTests";
constexpr wchar_t kTestRunSubKey[] = L"Software\\PellicTests\\Run";

void ResetTestRunKeyTree() {
    HKEY key = nullptr;
    if (::RegOpenKeyExW(HKEY_CURRENT_USER, kTestRunKeyTree, 0, KEY_ALL_ACCESS, &key) == ERROR_SUCCESS) {
        ::RegDeleteTreeW(key, nullptr);
        ::RegCloseKey(key);
        ::RegDeleteKeyW(HKEY_CURRENT_USER, kTestRunKeyTree);
    }
}

bool WriteTestRunValue(const wchar_t* valueName, const std::wstring& value) {
    HKEY key = nullptr;
    if (::RegCreateKeyExW(
            HKEY_CURRENT_USER,
            kTestRunSubKey,
            0,
            nullptr,
            REG_OPTION_NON_VOLATILE,
            KEY_SET_VALUE,
            nullptr,
            &key,
            nullptr) != ERROR_SUCCESS) {
        return false;
    }
    const DWORD byteSize = static_cast<DWORD>((value.size() + 1) * sizeof(wchar_t));
    const LONG res = ::RegSetValueExW(
        key,
        valueName,
        0,
        REG_SZ,
        reinterpret_cast<const BYTE*>(value.c_str()),
        byteSize);
    ::RegCloseKey(key);
    return res == ERROR_SUCCESS;
}

bool ReadTestRunValue(const wchar_t* valueName, std::wstring& out) {
    HKEY key = nullptr;
    if (::RegOpenKeyExW(HKEY_CURRENT_USER, kTestRunSubKey, 0, KEY_QUERY_VALUE, &key) != ERROR_SUCCESS) {
        return false;
    }
    wchar_t buf[512]{};
    DWORD size = static_cast<DWORD>(sizeof(buf));
    DWORD type = 0;
    const LONG res = ::RegQueryValueExW(key, valueName, nullptr, &type, reinterpret_cast<BYTE*>(buf), &size);
    ::RegCloseKey(key);
    if (res != ERROR_SUCCESS) {
        return false;
    }
    out = buf;
    return true;
}

void TestLegacyMigration() {
    std::printf("Running TestLegacyMigration...\n");

    // Legacy names written by the previous product name.
    const std::wstring legacyFolder = L"ScreenX";
    const std::wstring legacyRunValue = L"ScreenX";
    const std::wstring currentFolder = pellic::PicturesFolderName();

    // 1. The capture folder is renamed in place, without copying.
    {
        const std::filesystem::path root = MakeScratchDir(L"migrate_rename");
        const std::filesystem::path legacyDir = root / legacyFolder;
        std::filesystem::create_directories(legacyDir);
        const std::wstring legacyCapture = (legacyDir / L"ScreenX_20260101_101010.jpg").wstring();
        WriteTextFile(legacyCapture, "capture");

        pellic::MigrationPaths paths;
        paths.picturesParentDir = root.wstring();
        paths.migrateScheduledTask = false;

        const pellic::MigrationResult result = pellic::MigrateLegacyProfile(paths, false, false);
        ASSERT_TRUE(result.picturesRenamed);
        ASSERT_TRUE(!result.legacyPicturesLeftInPlace);
        ASSERT_TRUE(std::filesystem::exists(root / currentFolder / L"ScreenX_20260101_101010.jpg"));
        ASSERT_TRUE(!std::filesystem::exists(legacyDir));

        // 2. Renamed captures stay in the gallery and new captures use the current prefix.
        pellic::SetStorageDirOverrideForTest((root / currentFolder).wstring());
        const auto items = pellic::ListCaptures();
        ASSERT_EQ(items.size(), size_t{1});
        if (items.size() == 1) {
            ASSERT_EQ(items[0].fileName, L"ScreenX_20260101_101010.jpg");
        }
        const std::wstring newCapture = pellic::GenerateNewCapturePath();
        ASSERT_TRUE(newCapture.find(L"Pellic_") != std::wstring::npos);
        pellic::SetStorageDirOverrideForTest(L"");
    }

    // 3. An existing capture folder wins; the legacy folder is left untouched.
    {
        const std::filesystem::path root = MakeScratchDir(L"migrate_keep");
        std::filesystem::create_directories(root / legacyFolder);
        std::filesystem::create_directories(root / currentFolder);
        WriteTextFile((root / legacyFolder / L"legacy.jpg").wstring(), "legacy");
        WriteTextFile((root / currentFolder / L"current.jpg").wstring(), "current");

        pellic::MigrationPaths paths;
        paths.picturesParentDir = root.wstring();
        paths.migrateScheduledTask = false;

        const pellic::MigrationResult result = pellic::MigrateLegacyProfile(paths, false, false);
        ASSERT_TRUE(!result.picturesRenamed);
        ASSERT_TRUE(result.legacyPicturesLeftInPlace);
        ASSERT_TRUE(std::filesystem::exists(root / legacyFolder / L"legacy.jpg"));
        ASSERT_TRUE(std::filesystem::exists(root / currentFolder / L"current.jpg"));
    }

    // 4. A failed rename leaves the legacy folder (and every file in it) untouched.
    {
        const std::filesystem::path root = MakeScratchDir(L"migrate_fail");
        std::filesystem::create_directories(root / legacyFolder);
        WriteTextFile((root / legacyFolder / L"capture.jpg").wstring(), "capture");

        pellic::MigrationPaths paths;
        paths.picturesParentDir = root.wstring();
        paths.migrateScheduledTask = false;

        pellic::MigrationOps failingOps;
        failingOps.moveDirectory = [](const std::wstring&, const std::wstring&) { return false; };

        const pellic::MigrationResult result = pellic::MigrateLegacyProfile(paths, false, false, failingOps);
        ASSERT_TRUE(!result.picturesRenamed);
        ASSERT_TRUE(result.legacyPicturesLeftInPlace);
        ASSERT_TRUE(std::filesystem::exists(root / legacyFolder / L"capture.jpg"));
        ASSERT_TRUE(!std::filesystem::exists(root / currentFolder));
    }

    // 5. settings.ini is copied; the thumbnail cache is not, and the old profile folder stays.
    {
        const std::filesystem::path root = MakeScratchDir(L"migrate_settings");
        std::filesystem::create_directories(root / legacyFolder / L"thumbs");
        WriteTextFile((root / legacyFolder / L"settings.ini").wstring(), "launch_at_startup=1\r\n");
        WriteTextFile((root / legacyFolder / L"thumbs" / L"entry.bin").wstring(), "thumb");

        pellic::MigrationPaths paths;
        paths.localAppDataDir = root.wstring();
        paths.migrateScheduledTask = false;

        const pellic::MigrationResult result = pellic::MigrateLegacyProfile(paths, false, false);
        ASSERT_TRUE(result.settingsCopied);
        ASSERT_TRUE(std::filesystem::exists(root / currentFolder / L"settings.ini"));
        ASSERT_EQ(ReadTextFile((root / currentFolder / L"settings.ini").wstring()),
                  std::string("launch_at_startup=1\r\n"));
        ASSERT_TRUE(std::filesystem::exists(root / legacyFolder / L"settings.ini"));
        ASSERT_TRUE(std::filesystem::exists(root / legacyFolder / L"thumbs" / L"entry.bin"));
        ASSERT_TRUE(!std::filesystem::exists(root / currentFolder / L"thumbs"));
    }

    // 6. An existing settings.ini is never overwritten.
    {
        const std::filesystem::path root = MakeScratchDir(L"migrate_settings_keep");
        std::filesystem::create_directories(root / legacyFolder);
        std::filesystem::create_directories(root / currentFolder);
        WriteTextFile((root / legacyFolder / L"settings.ini").wstring(), "old");
        WriteTextFile((root / currentFolder / L"settings.ini").wstring(), "new");

        pellic::MigrationPaths paths;
        paths.localAppDataDir = root.wstring();
        paths.migrateScheduledTask = false;

        const pellic::MigrationResult result = pellic::MigrateLegacyProfile(paths, false, false);
        ASSERT_TRUE(!result.settingsCopied);
        ASSERT_EQ(ReadTextFile((root / currentFolder / L"settings.ini").wstring()), std::string("new"));
    }

    // 7. Autostart moves from the legacy Run value to the current one.
    {
        ResetTestRunKeyTree();
        ASSERT_TRUE(WriteTestRunValue(legacyRunValue.c_str(), L"\"C:\\Old\\ScreenX.exe\""));

        pellic::MigrationPaths paths;
        paths.runSubKey = kTestRunSubKey;
        paths.exePath = L"C:\\Apps\\Pellic.exe";
        paths.migrateScheduledTask = false;

        const pellic::MigrationResult result = pellic::MigrateLegacyProfile(paths, true, false);
        ASSERT_TRUE(result.legacyAutostartRemoved);
        ASSERT_TRUE(result.autostartRewritten);

        std::wstring value;
        ASSERT_TRUE(!ReadTestRunValue(legacyRunValue.c_str(), value));
        ASSERT_TRUE(ReadTestRunValue(pellic::AutostartRunValueName(), value));
        ASSERT_EQ(value, std::wstring(L"\"C:\\Apps\\Pellic.exe\""));

        // Running again is a no-op: nothing legacy is left to remove.
        const pellic::MigrationResult again = pellic::MigrateLegacyProfile(paths, true, false);
        ASSERT_TRUE(!again.legacyAutostartRemoved);
        ASSERT_TRUE(!again.autostartRewritten);
        ASSERT_TRUE(ReadTestRunValue(pellic::AutostartRunValueName(), value));
        ASSERT_EQ(value, std::wstring(L"\"C:\\Apps\\Pellic.exe\""));
        ResetTestRunKeyTree();
    }

    // 8. With autostart turned off the legacy entry is dropped and nothing is registered again.
    {
        ResetTestRunKeyTree();
        ASSERT_TRUE(WriteTestRunValue(legacyRunValue.c_str(), L"\"C:\\Old\\ScreenX.exe\""));

        pellic::MigrationPaths paths;
        paths.runSubKey = kTestRunSubKey;
        paths.exePath = L"C:\\Apps\\Pellic.exe";
        paths.migrateScheduledTask = false;

        const pellic::MigrationResult result = pellic::MigrateLegacyProfile(paths, false, false);
        ASSERT_TRUE(result.legacyAutostartRemoved);
        ASSERT_TRUE(!result.autostartRewritten);

        std::wstring value;
        ASSERT_TRUE(!ReadTestRunValue(legacyRunValue.c_str(), value));
        ASSERT_TRUE(!ReadTestRunValue(pellic::AutostartRunValueName(), value));
        ResetTestRunKeyTree();
    }
}

void TestWindowSnap() {
    std::printf("Running TestWindowSnap...\n");
    std::vector<pellic::WindowSnapRect> mockRects = {
        {reinterpret_cast<HWND>(1), RECT{100, 100, 300, 300}},  // topmost
        {reinterpret_cast<HWND>(2), RECT{50, 50, 400, 400}},    // underneath
    };

    RECT hit{};
    ASSERT_TRUE(pellic::FindWindowAtPoint(mockRects, POINT{150, 150}, hit));
    ASSERT_EQ(hit.left, 100);
    ASSERT_EQ(hit.right, 300);

    ASSERT_TRUE(pellic::FindWindowAtPoint(mockRects, POINT{60, 60}, hit));
    ASSERT_EQ(hit.left, 50);
    ASSERT_EQ(hit.right, 400);

    ASSERT_TRUE(!pellic::FindWindowAtPoint(mockRects, POINT{10, 10}, hit));

    // Class filter (pure): the desktop classes stay excluded, both taskbar classes are kept.
    ASSERT_TRUE(pellic::IsExcludedDesktopClassName(L"Progman"));
    ASSERT_TRUE(pellic::IsExcludedDesktopClassName(L"WorkerW"));
    ASSERT_TRUE(!pellic::IsExcludedDesktopClassName(L"Shell_TrayWnd"));
    ASSERT_TRUE(!pellic::IsExcludedDesktopClassName(L"Shell_SecondaryTrayWnd"));
    ASSERT_TRUE(!pellic::IsExcludedDesktopClassName(L"SomeWindow"));
    ASSERT_TRUE(pellic::IsTaskbarClassName(L"Shell_TrayWnd"));
    ASSERT_TRUE(pellic::IsTaskbarClassName(L"Shell_SecondaryTrayWnd"));
    ASSERT_TRUE(!pellic::IsTaskbarClassName(L"Progman"));
    ASSERT_TRUE(!pellic::IsTaskbarClassName(L"WorkerW"));
    ASSERT_TRUE(!pellic::IsTaskbarClassName(L""));

    // Auto-hidden taskbar: only a 1-2 px reveal strip (or nothing) is on the monitor.
    {
        const RECT mon{0, 0, 2560, 1440};
        const RECT shown{0, 1392, 2560, 1440};        // 48 px bottom taskbar
        const RECT strip2{0, 1438, 2560, 1486};       // 2 px visible, rest below the monitor
        const RECT strip1{0, 1439, 2560, 1487};       // 1 px visible
        const RECT offscreen{0, 1440, 2560, 1488};    // fully below the monitor
        const RECT leftShown{0, 0, 48, 1440};         // vertical taskbar
        const RECT leftStrip{-46, 0, 2, 1440};        // 2 px visible at the left edge
        ASSERT_TRUE(pellic::IsVisibleTaskbarRect(shown, mon));
        ASSERT_TRUE(!pellic::IsVisibleTaskbarRect(strip2, mon));
        ASSERT_TRUE(!pellic::IsVisibleTaskbarRect(strip1, mon));
        ASSERT_TRUE(!pellic::IsVisibleTaskbarRect(offscreen, mon));
        ASSERT_TRUE(pellic::IsVisibleTaskbarRect(leftShown, mon));
        ASSERT_TRUE(!pellic::IsVisibleTaskbarRect(leftStrip, mon));
        ASSERT_TRUE(!pellic::IsVisibleTaskbarRect(RECT{0, 0, 0, 0}, mon));
        // Unknown monitor: the rect itself is judged.
        ASSERT_TRUE(pellic::IsVisibleTaskbarRect(shown, RECT{}));
        ASSERT_TRUE(!pellic::IsVisibleTaskbarRect(RECT{0, 1438, 2560, 1440}, RECT{}));  // 2 px tall itself

        // Rect choice: visible beats off-screen; ties go to DWM; missing sources fall back.
        const RECT dwmShown{0, 1392, 2560, 1440};
        const RECT winShown{0, 1392, 2560, 1440};
        const RECT dwmOff{0, 1440, 2560, 1488};
        { const RECT got = pellic::ChooseTaskbarRect(dwmShown, true, winShown, true, mon); ASSERT_TRUE(::EqualRect(&got, &dwmShown) != FALSE); }
        { const RECT got = pellic::ChooseTaskbarRect(dwmOff, true, winShown, true, mon); ASSERT_TRUE(::EqualRect(&got, &winShown) != FALSE); }
        { const RECT got = pellic::ChooseTaskbarRect(dwmShown, true, dwmOff, true, mon); ASSERT_TRUE(::EqualRect(&got, &dwmShown) != FALSE); }
        { const RECT got = pellic::ChooseTaskbarRect(RECT{}, false, winShown, true, mon); ASSERT_TRUE(::EqualRect(&got, &winShown) != FALSE); }
        { const RECT got = pellic::ChooseTaskbarRect(dwmShown, true, RECT{}, false, mon); ASSERT_TRUE(::EqualRect(&got, &dwmShown) != FALSE); }
        { const RECT got = pellic::ChooseTaskbarRect(RECT{}, false, RECT{}, false, mon); ASSERT_TRUE(got.right == 0 && got.bottom == 0); }
    }

    // Taskbar sub-windows fully on the taskbar strip are dropped and never steal the hover.
    {
        const RECT taskbar{0, 1392, 2560, 1440};
        const RECT island{100, 1392, 900, 1440};      // XAML island hosted in the taskbar
        const RECT tray{2276, 1392, 2560, 1440};      // tray notify area
        const RECT flyout{100, 900, 900, 1394};       // overflow flyout above the taskbar (kept)
        ASSERT_TRUE(pellic::RectFullyContains(taskbar, island));
        ASSERT_TRUE(pellic::RectFullyContains(taskbar, taskbar));
        ASSERT_TRUE(!pellic::RectFullyContains(taskbar, flyout));
        ASSERT_TRUE(!pellic::RectFullyContains(taskbar, RECT{}));

        std::vector<pellic::WindowSnapRect> rects = {
            {reinterpret_cast<HWND>(10), island, false},
            {reinterpret_cast<HWND>(11), flyout, false},
            {reinterpret_cast<HWND>(12), taskbar, true},
            {reinterpret_cast<HWND>(13), tray, false},
        };
        pellic::RemoveTaskbarSubWindows(rects);
        ASSERT_EQ(rects.size(), size_t{2});  // flyout + taskbar remain; island/tray dropped
        ASSERT_TRUE(rects[0].hwnd == reinterpret_cast<HWND>(11));
        ASSERT_TRUE(rects[1].isTaskbar);

        // Hovering the strip snaps to the taskbar once its sub-windows are dropped.
        ASSERT_TRUE(pellic::FindWindowAtPoint(rects, POINT{500, 1420}, hit));
        ASSERT_EQ(hit.top, 1392);
        ASSERT_EQ(hit.bottom, 1440);
        // A fullscreen window covering the taskbar wins over the hidden taskbar below it.
        std::vector<pellic::WindowSnapRect> fullscreen = {
            {reinterpret_cast<HWND>(20), RECT{0, 0, 2560, 1440}, false},
            {reinterpret_cast<HWND>(12), taskbar, true},
        };
        ASSERT_TRUE(pellic::FindWindowAtPoint(fullscreen, POINT{500, 1420}, hit));
        ASSERT_EQ(hit.top, 0);
        // Hovering the flyout (not on the strip) still snaps to the flyout.
        std::vector<pellic::WindowSnapRect> withFlyout = {
            {reinterpret_cast<HWND>(11), flyout, false},
            {reinterpret_cast<HWND>(12), taskbar, true},
        };
        ASSERT_TRUE(pellic::FindWindowAtPoint(withFlyout, POINT{500, 1000}, hit));
        ASSERT_EQ(hit.top, 900);
    }

    // Live enumeration smoke check
    if (pellic_test::SkipInteractive()) {
        pellic_test::ReportSkip("live window enumeration");
        return;
    }
    const auto liveRects = pellic::CaptureVisibleWindowRects();
    for (const auto& item : liveRects) {
        ASSERT_TRUE(item.rect.right > item.rect.left);
        ASSERT_TRUE(item.rect.bottom > item.rect.top);
    }
}

void TestOleDragDropDataObject() {
    std::printf("Running TestOleDragDropDataObject...\n");
    const std::vector<std::wstring> paths = {
        L"C:\\Temp\\first_shot.jpg",
        L"C:\\Temp\\second_shot.png",
    };

    IDataObject* dataObj = nullptr;
    ASSERT_EQ(pellic::CreateFileDropDataObject(paths, &dataObj), S_OK);
    ASSERT_NE(dataObj, nullptr);
    if (!dataObj) {
        return;
    }

    FORMATETC validFmt{CF_HDROP, nullptr, DVASPECT_CONTENT, -1, TYMED_HGLOBAL};
    FORMATETC invalidFmt{CF_TEXT, nullptr, DVASPECT_CONTENT, -1, TYMED_HGLOBAL};
    ASSERT_EQ(dataObj->QueryGetData(&validFmt), S_OK);
    ASSERT_EQ(dataObj->QueryGetData(&invalidFmt), DV_E_FORMATETC);

    IEnumFORMATETC* enumFmt = nullptr;
    ASSERT_EQ(dataObj->EnumFormatEtc(DATADIR_GET, &enumFmt), S_OK);
    ASSERT_NE(enumFmt, nullptr);
    if (enumFmt) {
        FORMATETC fetched{};
        ULONG count = 0;
        ASSERT_EQ(enumFmt->Next(1, &fetched, &count), S_OK);
        ASSERT_EQ(count, 1ul);
        ASSERT_EQ(fetched.cfFormat, static_cast<CLIPFORMAT>(CF_HDROP));
        ASSERT_EQ(fetched.tymed, static_cast<DWORD>(TYMED_HGLOBAL));
        enumFmt->Release();
    }

    STGMEDIUM medium{};
    ASSERT_EQ(dataObj->GetData(&validFmt, &medium), S_OK);
    ASSERT_EQ(medium.tymed, static_cast<DWORD>(TYMED_HGLOBAL));
    ASSERT_NE(medium.hGlobal, nullptr);
    if (medium.hGlobal) {
        auto hDrop = reinterpret_cast<HDROP>(medium.hGlobal);
        const UINT fileCount = ::DragQueryFileW(hDrop, 0xFFFFFFFF, nullptr, 0);
        ASSERT_EQ(fileCount, 2u);

        wchar_t buf1[MAX_PATH]{};
        wchar_t buf2[MAX_PATH]{};
        ::DragQueryFileW(hDrop, 0, buf1, static_cast<UINT>(std::size(buf1)));
        ::DragQueryFileW(hDrop, 1, buf2, static_cast<UINT>(std::size(buf2)));
        ASSERT_EQ(std::wstring(buf1), paths[0]);
        ASSERT_EQ(std::wstring(buf2), paths[1]);
    }
    ::ReleaseStgMedium(&medium);
    dataObj->Release();
}

void TestEditorRenderComposited() {
    std::printf("Running TestEditorRenderComposited...\n");

    auto fillBase = [](int w, int h, uint8_t b, uint8_t g, uint8_t r) {
        auto buf = pellic::ImageBuffer::Create(w, h);
        for (int y = 0; y < h; ++y) {
            for (int x = 0; x < w; ++x) {
                SetPixelBGRA(buf, x, y, b, g, r, 255);
            }
        }
        return buf;
    };

    uint8_t b = 0, g = 0, r = 0, a = 0;

    // 1. Filled Rectangle draws exact swatch color inside bounds and leaves exterior untouched.
    {
        auto base = fillBase(40, 40, 10, 20, 30);
        pellic::EditorAnnotation rectAnn;
        rectAnn.kind = pellic::EditorTool::Rectangle;
        rectAnn.bounds = RECT{10, 10, 30, 30};
        rectAnn.color = RGB(0xEF, 0x44, 0x44);
        rectAnn.filled = true;

        auto out = pellic::EditorWindow::RenderComposited(base, {rectAnn});
        ASSERT_TRUE(!out.Empty());
        GetPixelBGRA(out, 20, 20, b, g, r, a);
        ASSERT_EQ(b, 0x44);
        ASSERT_EQ(g, 0x44);
        ASSERT_EQ(r, 0xEF);
        ASSERT_EQ(a, 255);

        GetPixelBGRA(out, 5, 5, b, g, r, a);
        ASSERT_EQ(b, 10);
        ASSERT_EQ(g, 20);
        ASSERT_EQ(r, 30);
        ASSERT_EQ(a, 255);

        GetPixelBGRA(out, 35, 35, b, g, r, a);
        ASSERT_EQ(b, 10);
        ASSERT_EQ(g, 20);
        ASSERT_EQ(r, 30);
        ASSERT_EQ(a, 255);
        ASSERT_EQ(pellic::GdiplusScope::ActiveRefCount(), size_t{0});
    }

    // 2. Outline Rectangle draws border and preserves interior center pixel.
    {
        auto base = fillBase(50, 50, 15, 25, 35);
        pellic::EditorAnnotation outlineAnn;
        outlineAnn.kind = pellic::EditorTool::Rectangle;
        outlineAnn.bounds = RECT{10, 10, 40, 40};
        outlineAnn.color = RGB(0x3B, 0x82, 0xF6);
        outlineAnn.strokeWidth = 4;
        outlineAnn.filled = false;

        auto out = pellic::EditorWindow::RenderComposited(base, {outlineAnn});
        ASSERT_TRUE(!out.Empty());
        GetPixelBGRA(out, 25, 10, b, g, r, a);
        ASSERT_EQ(b, 0xF6);
        ASSERT_EQ(g, 0x82);
        ASSERT_EQ(r, 0x3B);
        ASSERT_EQ(a, 255);

        GetPixelBGRA(out, 10, 25, b, g, r, a);
        ASSERT_EQ(b, 0xF6);
        ASSERT_EQ(g, 0x82);
        ASSERT_EQ(r, 0x3B);
        ASSERT_EQ(a, 255);

        GetPixelBGRA(out, 25, 25, b, g, r, a);
        ASSERT_EQ(b, 15);
        ASSERT_EQ(g, 25);
        ASSERT_EQ(r, 35);
        ASSERT_EQ(a, 255);

        GetPixelBGRA(out, 5, 5, b, g, r, a);
        ASSERT_EQ(b, 15);
        ASSERT_EQ(g, 25);
        ASSERT_EQ(r, 35);
        ASSERT_EQ(a, 255);
        ASSERT_EQ(pellic::GdiplusScope::ActiveRefCount(), size_t{0});
    }

    // 3. Filled Ellipse draws center pixel with swatch color and leaves corner outside ellipse untouched.
    {
        auto base = fillBase(60, 60, 40, 50, 60);
        pellic::EditorAnnotation ellipseAnn;
        ellipseAnn.kind = pellic::EditorTool::Ellipse;
        ellipseAnn.bounds = RECT{10, 10, 50, 50};
        ellipseAnn.color = RGB(0x22, 0xC5, 0x5E);
        ellipseAnn.filled = true;

        auto out = pellic::EditorWindow::RenderComposited(base, {ellipseAnn});
        ASSERT_TRUE(!out.Empty());
        GetPixelBGRA(out, 30, 30, b, g, r, a);
        ASSERT_EQ(b, 0x5E);
        ASSERT_EQ(g, 0xC5);
        ASSERT_EQ(r, 0x22);
        ASSERT_EQ(a, 255);

        GetPixelBGRA(out, 11, 11, b, g, r, a);
        ASSERT_EQ(b, 40);
        ASSERT_EQ(g, 50);
        ASSERT_EQ(r, 60);
        ASSERT_EQ(a, 255);
        ASSERT_EQ(pellic::GdiplusScope::ActiveRefCount(), size_t{0});
    }

    // 4. Mosaic averages pixels inside region and respects ordering relative to subsequent shapes.
    {
        auto base = fillBase(40, 40, 10, 20, 30);
        for (int y = 0; y < 16; ++y) {
            for (int x = 0; x < 16; ++x) {
                if (((x + y) & 1) == 0) {
                    SetPixelBGRA(base, x, y, 0, 40, 80, 255);
                } else {
                    SetPixelBGRA(base, x, y, 40, 80, 120, 255);
                }
            }
        }

        pellic::EditorAnnotation mosaicAnn;
        mosaicAnn.kind = pellic::EditorTool::Mosaic;
        mosaicAnn.bounds = RECT{0, 0, 16, 16};
        mosaicAnn.mosaicBlockSize = 8;

        pellic::EditorAnnotation topRectAnn;
        topRectAnn.kind = pellic::EditorTool::Rectangle;
        topRectAnn.bounds = RECT{6, 6, 14, 14};
        topRectAnn.color = RGB(0xF5, 0x9E, 0x0B);
        topRectAnn.filled = true;

        auto out = pellic::EditorWindow::RenderComposited(base, {mosaicAnn, topRectAnn});
        ASSERT_TRUE(!out.Empty());

        // Inside mosaic, outside subsequent rectangle -> averaged (20, 60, 100)
        GetPixelBGRA(out, 2, 2, b, g, r, a);
        ASSERT_EQ(b, 20);
        ASSERT_EQ(g, 60);
        ASSERT_EQ(r, 100);
        ASSERT_EQ(a, 255);

        // Inside both mosaic and subsequent rectangle -> rectangle painted on top
        GetPixelBGRA(out, 10, 10, b, g, r, a);
        ASSERT_EQ(b, 0x0B);
        ASSERT_EQ(g, 0x9E);
        ASSERT_EQ(r, 0xF5);
        ASSERT_EQ(a, 255);

        // Outside both -> untouched
        GetPixelBGRA(out, 30, 30, b, g, r, a);
        ASSERT_EQ(b, 10);
        ASSERT_EQ(g, 20);
        ASSERT_EQ(r, 30);
        ASSERT_EQ(a, 255);

        // Also verify shape -> mosaic order blurs the shapes underneath
        auto base2 = fillBase(24, 24, 0, 0, 0);
        pellic::EditorAnnotation leftRect{
            pellic::EditorTool::Rectangle, RECT{0, 0, 8, 16}, RGB(200, 0, 0), 1, true, 8};
        pellic::EditorAnnotation rightRect{
            pellic::EditorTool::Rectangle, RECT{8, 0, 16, 16}, RGB(0, 0, 200), 1, true, 8};
        pellic::EditorAnnotation fullMosaic{
            pellic::EditorTool::Mosaic, RECT{0, 0, 16, 16}, RGB(0, 0, 0), 1, true, 16};

        auto out2 = pellic::EditorWindow::RenderComposited(base2, {leftRect, rightRect, fullMosaic});
        ASSERT_TRUE(!out2.Empty());
        GetPixelBGRA(out2, 4, 8, b, g, r, a);
        ASSERT_TRUE(r > 50 && r < 150);
        ASSERT_TRUE(b > 50 && b < 150);
        ASSERT_EQ(pellic::GdiplusScope::ActiveRefCount(), size_t{0});
    }
}

void TestSettingsPersistence() {
    std::printf("Running TestSettingsPersistence...\n");
    const std::filesystem::path settingsPath = GetBuildTestTmpDir() / L"settings.ini";
    std::error_code ec;
    std::filesystem::remove(settingsPath, ec);

    pellic::SetSettingsPathOverrideForTest(settingsPath.wstring());
    ASSERT_EQ(pellic::GetSettingsFilePath(), settingsPath.wstring());

    const pellic::AppSettings defaults = pellic::LoadSettings();
    ASSERT_TRUE(!defaults.captureElevatedApps);
    ASSERT_EQ(defaults.galleryAutoHideMs, 7000u);
    ASSERT_TRUE(defaults.galleryAutoShow);  // default on: current behaviour
    ASSERT_TRUE(!defaults.launchAtStartup);
    ASSERT_TRUE(defaults.snapEnabled);  // defaults on: current behaviour
    ASSERT_TRUE(defaults.snapRegions);
    ASSERT_TRUE(defaults.snapSmallElements);  // default on: current behaviour
    ASSERT_TRUE(defaults.guideColor == pellic::GuideColorMode::Default);  // existing users keep the blue
    ASSERT_TRUE(!defaults.stickySnapTarget.active);

    pellic::AppSettings custom;
    custom.captureElevatedApps = true;
    custom.galleryAutoHideMs = 0u;
    custom.launchAtStartup = true;
    ASSERT_TRUE(pellic::SaveSettings(custom));
    ASSERT_TRUE(std::filesystem::exists(settingsPath));

    const pellic::AppSettings loaded = pellic::LoadSettings();
    ASSERT_TRUE(loaded.captureElevatedApps);
    ASSERT_EQ(loaded.galleryAutoHideMs, 0u);
    ASSERT_TRUE(loaded.launchAtStartup);

    pellic::AppSettings second;
    second.captureElevatedApps = false;
    second.galleryAutoHideMs = 10000u;
    second.galleryAutoShow = false;
    second.launchAtStartup = false;
    ASSERT_TRUE(pellic::SaveSettings(second));

    const pellic::AppSettings loadedSecond = pellic::LoadSettings();
    ASSERT_TRUE(!loadedSecond.captureElevatedApps);
    ASSERT_EQ(loadedSecond.galleryAutoHideMs, 10000u);
    ASSERT_TRUE(!loadedSecond.galleryAutoShow);
    ASSERT_TRUE(!loadedSecond.launchAtStartup);

    // Re-enabling the gallery auto-show round-trips back to on.
    second.galleryAutoShow = true;
    ASSERT_TRUE(pellic::SaveSettings(second));
    ASSERT_TRUE(pellic::LoadSettings().galleryAutoShow);

    // Snap settings round-trip: all three toggles off plus a persisted sticky size, then cleared.
    pellic::AppSettings third;
    third.snapEnabled = false;
    third.snapRegions = false;
    third.snapSmallElements = false;
    third.stickySnapTarget = pellic::StickySizeTarget{true, 320, 200};
    ASSERT_TRUE(pellic::SaveSettings(third));
    const pellic::AppSettings loadedThird = pellic::LoadSettings();
    ASSERT_TRUE(!loadedThird.snapEnabled);
    ASSERT_TRUE(!loadedThird.snapRegions);
    ASSERT_TRUE(!loadedThird.snapSmallElements);
    // The sticky target is untouched by the toggles.
    ASSERT_TRUE(loadedThird.stickySnapTarget.active);
    ASSERT_EQ(loadedThird.stickySnapTarget.width, 320);
    ASSERT_EQ(loadedThird.stickySnapTarget.height, 200);

    third.snapEnabled = true;
    third.snapRegions = true;
    third.snapSmallElements = true;
    third.stickySnapTarget = pellic::StickySizeTarget{};
    ASSERT_TRUE(pellic::SaveSettings(third));
    const pellic::AppSettings loadedCleared = pellic::LoadSettings();
    ASSERT_TRUE(loadedCleared.snapEnabled);
    ASSERT_TRUE(loadedCleared.snapRegions);
    ASSERT_TRUE(loadedCleared.snapSmallElements);
    ASSERT_TRUE(!loadedCleared.stickySnapTarget.active);
    ASSERT_EQ(loadedCleared.stickySnapTarget.width, 0);
    ASSERT_EQ(loadedCleared.stickySnapTarget.height, 0);

    // Every guide colour round-trips through settings.ini under its stable lowercase name, and a
    // garbage value falls back to the default blue.
    for (const pellic::GuideColorMode mode : pellic::kGuideColorModes) {
        third.guideColor = mode;
        ASSERT_TRUE(pellic::SaveSettings(third));
        const std::string expectedIni = std::string("guide_color=") + pellic::GuideColorModeIniValue(mode);
        ASSERT_TRUE(ReadTextFile(settingsPath.wstring()).find(expectedIni) != std::string::npos);
        ASSERT_TRUE(pellic::LoadSettings().guideColor == mode);
    }
    WriteTextFile(settingsPath.wstring(), "guide_color=banana\r\n");
    ASSERT_TRUE(pellic::LoadSettings().guideColor == pellic::GuideColorMode::Default);
    third.guideColor = pellic::GuideColorMode::Default;
    ASSERT_TRUE(pellic::SaveSettings(third));

    // An invalid in-memory target (active with a zero side, or dimensions while inactive)
    // saves as none.
    third.stickySnapTarget = pellic::StickySizeTarget{true, 0, 200};
    ASSERT_TRUE(pellic::SaveSettings(third));
    ASSERT_TRUE(!pellic::LoadSettings().stickySnapTarget.active);
    third.stickySnapTarget = pellic::StickySizeTarget{false, 320, 200};
    ASSERT_TRUE(pellic::SaveSettings(third));
    const pellic::AppSettings loadedInvalid = pellic::LoadSettings();
    ASSERT_TRUE(!loadedInvalid.stickySnapTarget.active);
    ASSERT_EQ(loadedInvalid.stickySnapTarget.width, 0);

    // Sticky window target round-trip (snap_sticky_window=1), size kept informationally;
    // a window target with no size at all also round-trips, and clearing drops the kind.
    third.stickySnapTarget = pellic::StickySizeTarget{true, 320, 200, pellic::StickyTargetKind::Window};
    ASSERT_TRUE(pellic::SaveSettings(third));
    { const pellic::AppSettings got = pellic::LoadSettings();
      ASSERT_TRUE(got.stickySnapTarget.active);
      ASSERT_TRUE(got.stickySnapTarget.kind == pellic::StickyTargetKind::Window);
      ASSERT_EQ(got.stickySnapTarget.width, 320);
      ASSERT_EQ(got.stickySnapTarget.height, 200); }
    third.stickySnapTarget = pellic::StickySizeTarget{true, 0, 0, pellic::StickyTargetKind::Window};
    ASSERT_TRUE(pellic::SaveSettings(third));
    { const pellic::AppSettings got = pellic::LoadSettings();
      ASSERT_TRUE(got.stickySnapTarget.active);
      ASSERT_TRUE(got.stickySnapTarget.kind == pellic::StickyTargetKind::Window); }
    third.stickySnapTarget = pellic::StickySizeTarget{};
    ASSERT_TRUE(pellic::SaveSettings(third));
    { const pellic::AppSettings got = pellic::LoadSettings();
      ASSERT_TRUE(!got.stickySnapTarget.active);
      ASSERT_TRUE(got.stickySnapTarget.kind == pellic::StickyTargetKind::Size); }

    // Missing or garbage snap values on disk fall back to the defaults (small on, no target).
    const auto writeIni = [&](const char* text) {
        std::ofstream out(settingsPath, std::ios::binary | std::ios::trunc);
        ASSERT_TRUE(out.is_open());
        out << text;
    };
    writeIni("");
    { const pellic::AppSettings got = pellic::LoadSettings();
      ASSERT_TRUE(got.snapEnabled && got.snapRegions && got.snapSmallElements && !got.stickySnapTarget.active);
      ASSERT_TRUE(got.galleryAutoShow); }
    writeIni("gallery_auto_show=0\r\n");
    ASSERT_TRUE(!pellic::LoadSettings().galleryAutoShow);
    writeIni("gallery_auto_show=banana\r\n");
    ASSERT_TRUE(pellic::LoadSettings().galleryAutoShow);  // garbage keeps the default (on)
    writeIni("snap_enabled=banana\r\nsnap_regions=banana\r\nsnap_small_elements=banana\r\nsnap_sticky_active=banana\r\nsnap_sticky_width=12x3\r\nsnap_sticky_height=-5\r\n");
    { const pellic::AppSettings got = pellic::LoadSettings();
      ASSERT_TRUE(got.snapEnabled && got.snapRegions && got.snapSmallElements && !got.stickySnapTarget.active); }
    writeIni("snap_enabled=0\r\nsnap_regions=0\r\nsnap_small_elements=0\r\n");
    { const pellic::AppSettings got = pellic::LoadSettings();
      ASSERT_TRUE(!got.snapEnabled && !got.snapRegions && !got.snapSmallElements); }
    // The three keys are independent on disk (the nesting is an overlay/UI concern).
    writeIni("snap_enabled=0\r\nsnap_regions=1\r\nsnap_small_elements=1\r\n");
    { const pellic::AppSettings got = pellic::LoadSettings();
      ASSERT_TRUE(!got.snapEnabled && got.snapRegions && got.snapSmallElements); }
    writeIni("snap_enabled=1\r\nsnap_regions=0\r\nsnap_small_elements=1\r\n");
    { const pellic::AppSettings got = pellic::LoadSettings();
      ASSERT_TRUE(got.snapEnabled && !got.snapRegions && got.snapSmallElements); }
    writeIni("snap_sticky_active=1\r\nsnap_sticky_width=0\r\nsnap_sticky_height=200\r\n");
    ASSERT_TRUE(!pellic::LoadSettings().stickySnapTarget.active);
    writeIni("snap_sticky_active=1\r\nsnap_sticky_width=200\r\n");
    ASSERT_TRUE(!pellic::LoadSettings().stickySnapTarget.active);
    writeIni("snap_sticky_active=0\r\nsnap_sticky_width=200\r\nsnap_sticky_height=200\r\n");
    ASSERT_TRUE(!pellic::LoadSettings().stickySnapTarget.active);
    writeIni("snap_sticky_active=1\r\nsnap_sticky_width=99999999999999999999\r\nsnap_sticky_height=200\r\n");
    ASSERT_TRUE(!pellic::LoadSettings().stickySnapTarget.active);
    writeIni("snap_small_elements=0\r\nsnap_sticky_active=1\r\nsnap_sticky_width=111\r\nsnap_sticky_height=222\r\n");
    { const pellic::AppSettings got = pellic::LoadSettings();
      ASSERT_TRUE(!got.snapSmallElements);
      ASSERT_TRUE(got.stickySnapTarget.active);
      ASSERT_TRUE(got.stickySnapTarget.kind == pellic::StickyTargetKind::Size);  // legacy file, no window key
      ASSERT_EQ(got.stickySnapTarget.width, 111);
      ASSERT_EQ(got.stickySnapTarget.height, 222); }
    // Window target on disk: kind wins, a size is not required.
    writeIni("snap_sticky_active=1\r\nsnap_sticky_window=1\r\n");
    { const pellic::AppSettings got = pellic::LoadSettings();
      ASSERT_TRUE(got.stickySnapTarget.active);
      ASSERT_TRUE(got.stickySnapTarget.kind == pellic::StickyTargetKind::Window); }
    writeIni("snap_sticky_active=1\r\nsnap_sticky_window=1\r\nsnap_sticky_width=0\r\nsnap_sticky_height=200\r\n");
    { const pellic::AppSettings got = pellic::LoadSettings();
      ASSERT_TRUE(got.stickySnapTarget.active);
      ASSERT_TRUE(got.stickySnapTarget.kind == pellic::StickyTargetKind::Window); }
    // Garbage window value keeps the size target; window=1 while inactive stays inactive.
    writeIni("snap_sticky_active=1\r\nsnap_sticky_width=111\r\nsnap_sticky_height=222\r\nsnap_sticky_window=banana\r\n");
    { const pellic::AppSettings got = pellic::LoadSettings();
      ASSERT_TRUE(got.stickySnapTarget.active);
      ASSERT_TRUE(got.stickySnapTarget.kind == pellic::StickyTargetKind::Size); }
    writeIni("snap_sticky_active=0\r\nsnap_sticky_window=1\r\nsnap_sticky_width=111\r\nsnap_sticky_height=222\r\n");
    { const pellic::AppSettings got = pellic::LoadSettings();
      ASSERT_TRUE(!got.stickySnapTarget.active);
      ASSERT_TRUE(got.stickySnapTarget.kind == pellic::StickyTargetKind::Size); }

    // Interface language: `auto` (the default), `ja` and `en` round-trip under one stable key, a
    // missing file keeps `auto`, and an unknown or differently-cased value is read the same way as
    // the rest of settings.ini.
    for (const pellic::UiLanguagePreference preference :
         {pellic::UiLanguagePreference::Auto, pellic::UiLanguagePreference::Japanese,
          pellic::UiLanguagePreference::English}) {
        pellic::AppSettings languageSettings;
        languageSettings.language = preference;
        ASSERT_TRUE(pellic::SaveSettings(languageSettings));
        ASSERT_TRUE(
            ReadTextFile(settingsPath.wstring()).find(
                std::string("language=") + pellic::UiLanguagePreferenceIniValue(preference)) !=
            std::string::npos);
        ASSERT_TRUE(pellic::LoadSettings().language == preference);
    }
    writeIni("");
    ASSERT_TRUE(pellic::LoadSettings().language == pellic::UiLanguagePreference::Auto);
    writeIni("language=banana\r\n");
    ASSERT_TRUE(pellic::LoadSettings().language == pellic::UiLanguagePreference::Auto);
    writeIni("language=JA\r\n");
    ASSERT_TRUE(pellic::LoadSettings().language == pellic::UiLanguagePreference::Japanese);
    writeIni("language=en\r\n");
    ASSERT_TRUE(pellic::LoadSettings().language == pellic::UiLanguagePreference::English);
    writeIni("language= auto \r\n");
    ASSERT_TRUE(pellic::LoadSettings().language == pellic::UiLanguagePreference::Auto);
    pellic::UiLanguagePreference parsed = pellic::UiLanguagePreference::Auto;
    ASSERT_TRUE(pellic::ParseUiLanguagePreference("en", parsed) &&
                parsed == pellic::UiLanguagePreference::English);
    parsed = pellic::UiLanguagePreference::English;
    ASSERT_TRUE(!pellic::ParseUiLanguagePreference("japanese", parsed) &&
                parsed == pellic::UiLanguagePreference::English);  // garbage keeps the old value

    // What a child process does: read the file, apply it, then look a text up.
    writeIni("language=en\r\n");
    pellic::SetUiLanguageOverrideForTest(std::nullopt);
    pellic::ApplyUiLanguagePreference(pellic::LoadSettings().language);
    ASSERT_TRUE(std::wstring(pellic::UiText(pellic::UiTextId::SettingsTitle)) == L"Pellic Settings");
    writeIni("language=ja\r\n");
    pellic::ApplyUiLanguagePreference(pellic::LoadSettings().language);
    ASSERT_TRUE(
        std::wstring(pellic::UiText(pellic::UiTextId::SettingsTitle)) == L"Pellic \u8a2d\u5b9a");

    // Leave the process in the default state for the tests after this one.
    pellic::ApplyUiLanguagePreference(pellic::UiLanguagePreference::Auto);
    pellic::SetSettingsPathOverrideForTest(L"");
}

void TestSystemHotkeys() {
    std::printf("Running TestSystemHotkeys...\n");
    using pellic::HotkeyAction;
    pellic::HotkeySet set = pellic::HotkeySet::Defaults();
    const auto defaults = pellic::SystemHotkeysToRegister(set);
    // Every default except the plain PrtScr of the region capture has a modifier.
    ASSERT_EQ(defaults.size(), size_t{5});
    for (const pellic::SystemHotkey& entry : defaults) {
        ASSERT_TRUE(entry.action != HotkeyAction::CaptureRegion);
        ASSERT_TRUE((entry.modifiers & MOD_NOREPEAT) != 0);
        ASSERT_EQ(entry.vk, static_cast<uint32_t>(VK_SNAPSHOT));
    }

    set = pellic::HotkeySet{};
    set[HotkeyAction::CaptureRegion] = pellic::Hotkey{VK_PAUSE, 0};
    set[HotkeyAction::RecordRegion] = pellic::Hotkey{
        'R', pellic::kModCtrl | pellic::kModAlt | pellic::kModShift | pellic::kModWin};
    set[HotkeyAction::CaptureAllDisplays] = pellic::Hotkey{VK_F9, pellic::kModShift};
    const auto chosen = pellic::SystemHotkeysToRegister(set);
    ASSERT_EQ(chosen.size(), size_t{2});
    if (chosen.size() == 2) {
        ASSERT_TRUE(chosen[0].action == HotkeyAction::CaptureAllDisplays);
        ASSERT_EQ(chosen[0].modifiers, static_cast<uint32_t>(MOD_SHIFT | MOD_NOREPEAT));
        ASSERT_TRUE(chosen[1].action == HotkeyAction::RecordRegion);
        ASSERT_EQ(chosen[1].modifiers,
                  static_cast<uint32_t>(MOD_CONTROL | MOD_ALT | MOD_SHIFT | MOD_WIN | MOD_NOREPEAT));
        ASSERT_EQ(chosen[1].vk, static_cast<uint32_t>('R'));
    }

    using pellic::HotkeySource;
    pellic::HotkeyDeduper dedup;
    ASSERT_TRUE(dedup.Accept(HotkeyAction::CaptureRegion, HotkeySource::Hook, 1000));
    ASSERT_TRUE(!dedup.Accept(HotkeyAction::CaptureRegion, HotkeySource::System, 1001));  // same press
    ASSERT_TRUE(dedup.Accept(HotkeyAction::CaptureRegion, HotkeySource::Hook, 1050));     // next press
    ASSERT_TRUE(dedup.Accept(HotkeyAction::RecordRegion, HotkeySource::System, 1051));    // other action
    ASSERT_TRUE(!dedup.Accept(HotkeyAction::RecordRegion, HotkeySource::Hook, 1040));     // either order
    ASSERT_TRUE(dedup.Accept(HotkeyAction::RecordRegion, HotkeySource::Hook, 2000));
    ASSERT_TRUE(dedup.Accept(HotkeyAction::RecordRegion, HotkeySource::System, 2000 + pellic::HotkeyDeduper::kWindowMs));
}

void TestHotkeyModel() {
    std::printf("Running TestHotkeyModel...\n");
    using pellic::Hotkey;
    using pellic::HotkeyAction;
    using pellic::HotkeySet;

    // Defaults: every action has a distinct valid combination.
    const HotkeySet defaults = HotkeySet::Defaults();
    ASSERT_TRUE(!defaults.HasDuplicates());
    ASSERT_EQ(defaults[HotkeyAction::CaptureRegion], (Hotkey{VK_SNAPSHOT, 0}));
    ASSERT_EQ(defaults[HotkeyAction::CaptureActiveDisplay], (Hotkey{VK_SNAPSHOT, pellic::kModCtrl}));
    ASSERT_EQ(defaults[HotkeyAction::CaptureAllDisplays], (Hotkey{VK_SNAPSHOT, pellic::kModCtrl | pellic::kModShift}));
    ASSERT_EQ(defaults[HotkeyAction::RecordRegion], (Hotkey{VK_SNAPSHOT, pellic::kModAlt}));
    ASSERT_EQ(defaults[HotkeyAction::RecordActiveDisplay], (Hotkey{VK_SNAPSHOT, pellic::kModCtrl | pellic::kModAlt}));
    ASSERT_EQ(
        defaults[HotkeyAction::RecordAllDisplays],
        (Hotkey{VK_SNAPSHOT, pellic::kModCtrl | pellic::kModAlt | pellic::kModShift}));
    for (int i = 0; i < pellic::kHotkeyActionCount; ++i) {
        ASSERT_TRUE(pellic::IsValidHotkey(defaults.keys[static_cast<size_t>(i)]));
    }

    // Formatting and parsing round-trip, parsing is case/space tolerant.
    ASSERT_EQ(pellic::FormatHotkey(Hotkey{VK_SNAPSHOT, pellic::kModCtrl | pellic::kModAlt | pellic::kModShift}),
              std::string("Ctrl+Alt+Shift+PrtScr"));
    ASSERT_EQ(pellic::FormatHotkey(Hotkey{'S', pellic::kModCtrl | pellic::kModWin}), std::string("Ctrl+Win+S"));
    ASSERT_EQ(pellic::FormatHotkey(Hotkey{VK_F5, 0}), std::string("F5"));
    ASSERT_EQ(pellic::FormatHotkey(Hotkey{0xE9, pellic::kModAlt}), std::string("Alt+0xe9"));
    for (int i = 0; i < pellic::kHotkeyActionCount; ++i) {
        const Hotkey hk = defaults.keys[static_cast<size_t>(i)];
        const auto parsed = pellic::ParseHotkey(pellic::FormatHotkey(hk));
        ASSERT_TRUE(parsed.has_value());
        ASSERT_TRUE(parsed.has_value() && *parsed == hk);
    }
    const auto loose = pellic::ParseHotkey("  shift + CTRL+ prtscr ");
    ASSERT_TRUE(loose.has_value() && *loose == (Hotkey{VK_SNAPSHOT, pellic::kModCtrl | pellic::kModShift}));
    const auto hex = pellic::ParseHotkey("Alt+0xE9");
    ASSERT_TRUE(hex.has_value() && *hex == (Hotkey{0xE9, pellic::kModAlt}));
    const auto numpad = pellic::ParseHotkey("Ctrl+Num5");
    ASSERT_TRUE(numpad.has_value() && numpad->vk == VK_NUMPAD5);
    ASSERT_TRUE(!pellic::ParseHotkey("").has_value());
    ASSERT_TRUE(!pellic::ParseHotkey("Ctrl+").has_value());
    ASSERT_TRUE(!pellic::ParseHotkey("Ctrl+Alt").has_value());
    ASSERT_TRUE(!pellic::ParseHotkey("Ctrl+A+B").has_value());
    ASSERT_TRUE(!pellic::ParseHotkey("Ctrl+Bogus").has_value());
    ASSERT_TRUE(!pellic::ParseHotkey("Ctrl+0x0").has_value());

    // Validity: modifiers alone, Esc and bare printable keys are refused.
    ASSERT_TRUE(!pellic::IsValidHotkey(Hotkey{0, pellic::kModCtrl}));
    ASSERT_TRUE(!pellic::IsValidHotkey(Hotkey{VK_CONTROL, pellic::kModAlt}));
    ASSERT_TRUE(!pellic::IsValidHotkey(Hotkey{VK_LWIN, 0}));
    ASSERT_TRUE(!pellic::IsValidHotkey(Hotkey{VK_ESCAPE, pellic::kModCtrl}));
    ASSERT_TRUE(!pellic::IsValidHotkey(Hotkey{'A', 0}));
    ASSERT_TRUE(!pellic::IsValidHotkey(Hotkey{'A', pellic::kModShift}));
    ASSERT_TRUE(!pellic::IsValidHotkey(Hotkey{VK_RETURN, 0}));
    ASSERT_TRUE(pellic::IsValidHotkey(Hotkey{'A', pellic::kModCtrl | pellic::kModShift}));
    ASSERT_TRUE(pellic::IsValidHotkey(Hotkey{VK_F9, 0}));
    ASSERT_TRUE(pellic::IsValidHotkey(Hotkey{VK_SNAPSHOT, pellic::kModWin}));
    ASSERT_TRUE(!pellic::IsValidHotkey(Hotkey{VK_SNAPSHOT, 0x10}));

    // Assignment refuses duplicates and invalid keys and leaves the set untouched.
    HotkeySet set = HotkeySet::Defaults();
    HotkeyAction conflict = HotkeyAction::CaptureRegion;
    ASSERT_EQ(pellic::TryAssignHotkey(set, HotkeyAction::CaptureRegion, Hotkey{VK_SNAPSHOT, pellic::kModCtrl}, &conflict),
              pellic::HotkeyAssignResult::Duplicate);
    ASSERT_TRUE(conflict == HotkeyAction::CaptureActiveDisplay);
    ASSERT_EQ(set[HotkeyAction::CaptureRegion], (Hotkey{VK_SNAPSHOT, 0}));
    ASSERT_EQ(pellic::TryAssignHotkey(set, HotkeyAction::CaptureRegion, Hotkey{'A', 0}),
              pellic::HotkeyAssignResult::Invalid);
    ASSERT_EQ(pellic::TryAssignHotkey(set, HotkeyAction::CaptureRegion, Hotkey{VK_F8, 0}),
              pellic::HotkeyAssignResult::Ok);
    ASSERT_EQ(set[HotkeyAction::CaptureRegion], (Hotkey{VK_F8, 0}));
    // Assigning the same combination again to the same action is fine.
    ASSERT_EQ(pellic::TryAssignHotkey(set, HotkeyAction::CaptureRegion, Hotkey{VK_F8, 0}),
              pellic::HotkeyAssignResult::Ok);
    // The freed default can now be taken by another action.
    ASSERT_EQ(pellic::TryAssignHotkey(set, HotkeyAction::RecordRegion, Hotkey{VK_SNAPSHOT, 0}),
              pellic::HotkeyAssignResult::Ok);
    ASSERT_TRUE(!set.HasDuplicates());
    ASSERT_TRUE(set.Find(Hotkey{VK_SNAPSHOT, 0}).has_value() &&
                *set.Find(Hotkey{VK_SNAPSHOT, 0}) == HotkeyAction::RecordRegion);
    ASSERT_TRUE(!set.Find(Hotkey{VK_SNAPSHOT, pellic::kModWin}).has_value());

    // Sanitizing a hand-edited set: invalid and repeated entries are repaired.
    HotkeySet broken = HotkeySet::Defaults();
    broken[HotkeyAction::CaptureActiveDisplay] = Hotkey{'A', 0};                 // invalid -> default
    broken[HotkeyAction::RecordRegion] = broken[HotkeyAction::CaptureRegion];    // duplicate -> default
    const HotkeySet fixed = pellic::SanitizeHotkeySet(broken);
    ASSERT_TRUE(!fixed.HasDuplicates());
    ASSERT_EQ(fixed[HotkeyAction::CaptureActiveDisplay], pellic::DefaultHotkey(HotkeyAction::CaptureActiveDisplay));
    ASSERT_EQ(fixed[HotkeyAction::RecordRegion], pellic::DefaultHotkey(HotkeyAction::RecordRegion));
    // A collision that cannot be repaired locally returns to the defaults.
    HotkeySet stuck = HotkeySet::Defaults();
    stuck[HotkeyAction::CaptureRegion] = pellic::DefaultHotkey(HotkeyAction::CaptureActiveDisplay);
    ASSERT_TRUE(!pellic::SanitizeHotkeySet(stuck).HasDuplicates());
}

void TestRecordSettingsAndHotkeysPersistence() {
    std::printf("Running TestRecordSettingsAndHotkeysPersistence...\n");
    const std::filesystem::path settingsPath = GetBuildTestTmpDir() / L"settings_record.ini";
    std::error_code ec;
    std::filesystem::remove(settingsPath, ec);
    pellic::SetSettingsPathOverrideForTest(settingsPath.wstring());

    // Defaults when the file does not exist.
    const pellic::AppSettings defaults = pellic::LoadSettings();
    ASSERT_TRUE(defaults.hotkeys == pellic::HotkeySet::Defaults());
    ASSERT_TRUE(defaults.record.resolution == pellic::ResolutionPreset::Source);
    ASSERT_EQ(defaults.record.fps, 30);
    ASSERT_TRUE(defaults.record.format == pellic::RecordFormat::Mp4H264);
    ASSERT_TRUE(defaults.record.systemAudio);
    ASSERT_TRUE(!defaults.record.microphone);

    pellic::AppSettings custom;
    custom.hotkeys[pellic::HotkeyAction::CaptureRegion] = pellic::Hotkey{VK_F8, 0};
    custom.hotkeys[pellic::HotkeyAction::RecordAllDisplays] = pellic::Hotkey{'R', pellic::kModCtrl | pellic::kModWin};
    custom.record.resolution = pellic::ResolutionPreset::P720;
    custom.record.fps = 60;
    custom.record.encoder = L"Intel\u00AE Quick Sync Video H.264 Encoder MFT";
    custom.record.format = pellic::RecordFormat::Gif;
    custom.record.systemAudio = false;
    custom.record.microphone = true;
    custom.record.micDeviceId = L"{0.0.1.00000000}.{abcd-1234}";
    custom.record.micGainPercent = 275;
    ASSERT_TRUE(pellic::SaveSettings(custom));

    const pellic::AppSettings loaded = pellic::LoadSettings();
    ASSERT_TRUE(loaded.hotkeys == custom.hotkeys);
    ASSERT_TRUE(loaded.record == custom.record);
    ASSERT_EQ(loaded.record.micGainPercent, 275);

    // An ini edited by hand into a conflicting or invalid state is repaired on load.
    {
        std::ofstream out(settingsPath, std::ios::binary | std::ios::trunc);
        out << "hotkey_capture_region=Ctrl+PrtScr\r\n"
               "hotkey_capture_active_display=Ctrl+PrtScr\r\n"
               "hotkey_record_region=A\r\n"
               "rec_fps=44\r\n"
               "rec_resolution=bogus\r\n"
               "rec_format=gif\r\n"
               "rec_mic_gain=999\r\n";
    }
    const pellic::AppSettings repaired = pellic::LoadSettings();
    ASSERT_TRUE(!repaired.hotkeys.HasDuplicates());
    ASSERT_EQ(repaired.record.micGainPercent, 300);
    ASSERT_EQ(repaired.hotkeys[pellic::HotkeyAction::RecordRegion], pellic::DefaultHotkey(pellic::HotkeyAction::RecordRegion));
    ASSERT_EQ(repaired.record.fps, 30);  // 44 snaps to 30
    ASSERT_TRUE(repaired.record.resolution == pellic::ResolutionPreset::Source);
    ASSERT_TRUE(repaired.record.format == pellic::RecordFormat::Gif);

    pellic::SetSettingsPathOverrideForTest(L"");
}

void TestActiveMonitorSelection() {
    std::printf("Running TestActiveMonitorSelection...\n");
    // Primary 1920x1080 at the origin, a second 2560x1440 to its right and a portrait one on the left.
    const std::vector<RECT> monitors = {
        RECT{0, 0, 1920, 1080},
        RECT{1920, 0, 4480, 1440},
        RECT{-1080, -200, 0, 1720},
    };
    const POINT cursorOnSecond{3000, 500};

    // The monitor with the largest overlap wins, whatever the cursor says.
    const RECT inFirst{100, 100, 900, 700};
    ASSERT_EQ(pellic::SelectActiveMonitorIndex(monitors, &inFirst, cursorOnSecond), 0);
    const RECT onSecond{2000, 100, 3000, 700};
    ASSERT_EQ(pellic::SelectActiveMonitorIndex(monitors, &onSecond, POINT{50, 50}), 1);
    const RECT straddling{1500, 100, 2300, 700};  // 420px on the first, 380px on the second
    ASSERT_EQ(pellic::SelectActiveMonitorIndex(monitors, &straddling, cursorOnSecond), 0);
    const RECT straddlingMoreRight{1800, 100, 3400, 700};
    ASSERT_EQ(pellic::SelectActiveMonitorIndex(monitors, &straddlingMoreRight, POINT{10, 10}), 1);
    // An exact tie goes to the monitor holding the cursor.
    const RECT tie{1820, 100, 2020, 700};
    ASSERT_EQ(pellic::SelectActiveMonitorIndex(monitors, &tie, cursorOnSecond), 1);
    ASSERT_EQ(pellic::SelectActiveMonitorIndex(monitors, &tie, POINT{100, 100}), 0);

    // No usable foreground window: the cursor's monitor.
    ASSERT_EQ(pellic::SelectActiveMonitorIndex(monitors, nullptr, cursorOnSecond), 1);
    ASSERT_EQ(pellic::SelectActiveMonitorIndex(monitors, nullptr, POINT{-500, 400}), 2);
    const RECT empty{10, 10, 10, 10};
    ASSERT_EQ(pellic::SelectActiveMonitorIndex(monitors, &empty, POINT{5000, 100}), 1);   // nearest monitor
    const RECT offscreen{9000, 9000, 9100, 9100};
    ASSERT_EQ(pellic::SelectActiveMonitorIndex(monitors, &offscreen, POINT{50, 50}), 0);
    ASSERT_EQ(pellic::SelectActiveMonitorIndex({}, nullptr, POINT{0, 0}), -1);

    ASSERT_EQ(pellic::PickMonitorByLargestOverlap(RECT{1900, 0, 2000, 50}, monitors), 1);
    ASSERT_EQ(pellic::PickMonitorByLargestOverlap(RECT{9000, 0, 9010, 10}, monitors), -1);

    // The live enumeration agrees with the system.
    std::vector<RECT> work;
    const std::vector<RECT> live = pellic::EnumerateMonitorRects(&work);
    ASSERT_TRUE(!live.empty());
    ASSERT_EQ(live.size(), work.size());
}

void TestControlBarPlacement() {
    std::printf("Running TestControlBarPlacement...\n");
    using pellic::BarSide;
    const RECT work{0, 0, 1920, 1040};  // 1080p monitor with the taskbar excluded
    const SIZE bar{560, 56};
    constexpr int kGap = 12;
    constexpr int kMargin = 16;

    auto inside = [](const RECT& rc, const RECT& outer) {
        return rc.left >= outer.left && rc.top >= outer.top && rc.right <= outer.right && rc.bottom <= outer.bottom;
    };
    auto disjoint = [](const RECT& a, const RECT& b) {
        RECT x{};
        return ::IntersectRect(&x, &a, &b) == FALSE;
    };

    // Plenty of room: below the region, centered on it.
    const RECT mid{500, 200, 1100, 600};
    auto p = pellic::PlaceControlBar(mid, work, bar, kGap, kMargin);
    ASSERT_TRUE(p.side == BarSide::Below);
    ASSERT_EQ(p.rect.top, mid.bottom + kGap);
    ASSERT_EQ(p.rect.right - p.rect.left, bar.cx);
    ASSERT_EQ(p.rect.left + bar.cx / 2, (mid.left + mid.right) / 2);
    ASSERT_TRUE(inside(p.rect, work) && disjoint(p.rect, mid));

    // Not enough room below: above.
    const RECT low{500, 700, 1100, 1030};
    p = pellic::PlaceControlBar(low, work, bar, kGap, kMargin);
    ASSERT_TRUE(p.side == BarSide::Above);
    ASSERT_EQ(p.rect.bottom, low.top - kGap);
    ASSERT_TRUE(inside(p.rect, work) && disjoint(p.rect, low));

    // Region near the left edge: the centered bar is clamped to the work area.
    const RECT leftEdge{0, 200, 120, 400};
    p = pellic::PlaceControlBar(leftEdge, work, bar, kGap, kMargin);
    ASSERT_TRUE(p.side == BarSide::Below);
    ASSERT_EQ(p.rect.left, 0);
    ASSERT_TRUE(inside(p.rect, work));

    // A tall full-width band leaves no room above or below: the bar goes to the side that is free.
    const RECT tall{0, 0, 1000, 1040};
    p = pellic::PlaceControlBar(tall, work, bar, kGap, kMargin);
    ASSERT_TRUE(p.side == BarSide::Right);
    ASSERT_EQ(p.rect.left, tall.right + kGap);
    ASSERT_TRUE(inside(p.rect, work) && disjoint(p.rect, tall));
    const RECT tallRight{920, 0, 1920, 1040};
    p = pellic::PlaceControlBar(tallRight, work, bar, kGap, kMargin);
    ASSERT_TRUE(p.side == BarSide::Left);
    ASSERT_EQ(p.rect.right, tallRight.left - kGap);
    ASSERT_TRUE(inside(p.rect, work) && disjoint(p.rect, tallRight));

    // The whole monitor selected: nothing outside, so the bar sits inside near the bottom edge.
    const RECT whole{0, 0, 1920, 1080};
    p = pellic::PlaceControlBar(whole, work, bar, kGap, kMargin);
    ASSERT_TRUE(p.side == BarSide::Inside);
    ASSERT_TRUE(inside(p.rect, work));
    ASSERT_EQ(p.rect.bottom, work.bottom - kMargin);
    ASSERT_EQ(p.rect.left + bar.cx / 2, 960);

    // A virtual desktop spanning two monitors: the bar belongs to one monitor's work area.
    const RECT secondWork{1920, 0, 4480, 1400};
    const RECT desktop{0, 0, 4480, 1440};
    p = pellic::PlaceControlBar(desktop, secondWork, bar, kGap, kMargin);
    ASSERT_TRUE(p.side == BarSide::Inside);
    ASSERT_TRUE(inside(p.rect, secondWork));

    // A region on the second monitor: placed relative to that work area.
    const RECT onSecond{2500, 300, 3200, 800};
    p = pellic::PlaceControlBar(onSecond, secondWork, bar, kGap, kMargin);
    ASSERT_TRUE(p.side == BarSide::Below);
    ASSERT_TRUE(inside(p.rect, secondWork) && disjoint(p.rect, onSecond));

    // A tiny work area that cannot hold the bar anywhere still yields a rect inside it where possible.
    const RECT tiny{0, 0, 500, 300};
    p = pellic::PlaceControlBar(RECT{50, 50, 450, 250}, tiny, bar, kGap, kMargin);
    ASSERT_TRUE(p.side == BarSide::Inside);
    ASSERT_EQ(p.rect.left, 0);
}

void TestRecordOptionsAndArgs() {
    std::printf("Running TestRecordOptionsAndArgs...\n");
    using pellic::RecordFormat;
    using pellic::ResolutionPreset;

    // Output sizing: aspect kept, never upscaled, even dimensions.
    auto size = [](int w, int h, ResolutionPreset r, RecordFormat f) { return pellic::ComputeOutputSize(w, h, r, f); };
    ASSERT_TRUE(size(1920, 1080, ResolutionPreset::Source, RecordFormat::Mp4H264) == std::make_pair(1920, 1080));
    ASSERT_TRUE(size(1921, 1081, ResolutionPreset::Source, RecordFormat::Mp4H264) == std::make_pair(1920, 1080));
    ASSERT_TRUE(size(2560, 1440, ResolutionPreset::P1080, RecordFormat::Mp4H264) == std::make_pair(1920, 1080));
    ASSERT_TRUE(size(2560, 1440, ResolutionPreset::P720, RecordFormat::Mp4H264) == std::make_pair(1280, 720));
    ASSERT_TRUE(size(2560, 1440, ResolutionPreset::P480, RecordFormat::Mp4H264) == std::make_pair(852, 480));
    ASSERT_TRUE(size(1280, 720, ResolutionPreset::P1080, RecordFormat::Mp4H264) == std::make_pair(1280, 720));  // no upscale
    ASSERT_TRUE(size(1000, 1000, ResolutionPreset::P720, RecordFormat::Mp4H264) == std::make_pair(720, 720));
    ASSERT_TRUE(size(3840, 2160, ResolutionPreset::Source, RecordFormat::Mp4H264) == std::make_pair(3840, 2160));
    ASSERT_TRUE(size(7680, 2160, ResolutionPreset::Source, RecordFormat::Mp4H264) == std::make_pair(4096, 1152));  // H.264 limit
    ASSERT_TRUE(size(7680, 2160, ResolutionPreset::Source, RecordFormat::Mp4Hevc) == std::make_pair(7680, 2160));
    ASSERT_TRUE(size(2560, 1440, ResolutionPreset::Source, RecordFormat::Gif) == std::make_pair(1280, 720));     // GIF cap
    ASSERT_TRUE(size(640, 480, ResolutionPreset::P1080, RecordFormat::Gif) == std::make_pair(640, 480));
    ASSERT_TRUE(size(1, 1, ResolutionPreset::Source, RecordFormat::Mp4H264) == std::make_pair(2, 2));
    {
        const auto odd = size(333, 211, ResolutionPreset::Source, RecordFormat::Mp4H264);
        ASSERT_TRUE(odd.first % 2 == 0 && odd.second % 2 == 0 && odd.first == 332 && odd.second == 210);
    }
    ASSERT_EQ(pellic::NormalizeRecordFps(10), 15);
    ASSERT_EQ(pellic::NormalizeRecordFps(30), 30);
    ASSERT_EQ(pellic::NormalizeRecordFps(59), 60);
    ASSERT_EQ(pellic::EffectiveRecordFps(RecordFormat::Gif, 60), 15);
    ASSERT_EQ(pellic::EffectiveRecordFps(RecordFormat::Mp4H264, 60), 60);

    // Microphone sensitivity is clamped to 0..300 %, and 100 % is the default.
    static_assert(pellic::kMicGainDefault == 100, "100 % is the default microphone sensitivity");
    ASSERT_EQ(pellic::ClampMicGainPercent(-5), 0);
    ASSERT_EQ(pellic::ClampMicGainPercent(137), 137);
    ASSERT_EQ(pellic::ClampMicGainPercent(301), 300);
    ASSERT_EQ(pellic::RecordOptions{}.micGainPercent, 100);

    ResolutionPreset preset{};
    ASSERT_TRUE(pellic::ParseResolutionPreset(pellic::ResolutionPresetIniValue(ResolutionPreset::P480), preset) &&
                preset == ResolutionPreset::P480);
    RecordFormat fmt{};
    ASSERT_TRUE(pellic::ParseRecordFormat(pellic::RecordFormatIniValue(RecordFormat::Mp4Hevc), fmt) &&
                fmt == RecordFormat::Mp4Hevc);
    ASSERT_TRUE(!pellic::ParseRecordFormat("avi", fmt));

    // Session arguments survive the command line unchanged, including awkward paths.
    pellic::RecordSessionArgs args;
    args.rect = RECT{-1920, 40, -100, 1000};
    args.preset = pellic::RecordPreset::AllDisplays;
    args.ownerHwnd = 0x1234ABCDull;
    args.storageDir = L"C:\\Temp\\Pellic Test;dir|with=odd%chars\\\u30c6\u30b9\u30c8";
    args.settingsPath = L"D:\\a b\\settings.ini";
    args.autoStart = true;
    args.autoStopMs = 3000;
    const std::wstring token = pellic::SerializeRecordArgs(args);
    for (const wchar_t c : token) {
        ASSERT_TRUE(c > L' ' && c < 0x7F && c != L'"');
    }
    const auto parsed = pellic::ParseRecordArgs(token);
    ASSERT_TRUE(parsed.has_value());
    if (parsed) {
        ASSERT_TRUE(::EqualRect(&parsed->rect, &args.rect) != FALSE);
        ASSERT_TRUE(parsed->preset == args.preset);
        ASSERT_EQ(parsed->ownerHwnd, args.ownerHwnd);
        ASSERT_EQ(parsed->storageDir, args.storageDir);
        ASSERT_EQ(parsed->settingsPath, args.settingsPath);
        ASSERT_TRUE(parsed->autoStart);
        ASSERT_EQ(parsed->autoStopMs, 3000u);
    }
    // Defaults stay out of the token and round-trip as defaults.
    pellic::RecordSessionArgs minimal;
    minimal.rect = RECT{0, 0, 640, 360};
    const auto minimalParsed = pellic::ParseRecordArgs(pellic::SerializeRecordArgs(minimal));
    ASSERT_TRUE(minimalParsed.has_value() && minimalParsed->storageDir.empty() && !minimalParsed->autoStart &&
                minimalParsed->preset == pellic::RecordPreset::Region && minimalParsed->autoStopMs == 0u);
    // Malformed tokens are rejected.
    ASSERT_TRUE(!pellic::ParseRecordArgs(L"").has_value());
    ASSERT_TRUE(!pellic::ParseRecordArgs(L"p=1").has_value());                    // no rect
    ASSERT_TRUE(!pellic::ParseRecordArgs(L"r=0,0,10").has_value());               // short rect
    ASSERT_TRUE(!pellic::ParseRecordArgs(L"r=0,0,0,0").has_value());              // empty rect
    ASSERT_TRUE(!pellic::ParseRecordArgs(L"r=0,0,10,10|p=7").has_value());        // bad preset
    ASSERT_TRUE(!pellic::ParseRecordArgs(L"r=0,0,10,10|s=%4").has_value());       // truncated escape
    ASSERT_TRUE(!pellic::ParseRecordArgs(L"r=a,b,c,d").has_value());

    std::wstring v;
    std::wstring o;
    int w = 0;
    int h = 0;
    const std::wstring thumbToken = pellic::SerializeVideoThumbArgs(L"C:\\V ideos\\a b.mp4", L"C:\\t\\x.png", 320, 180);
    ASSERT_TRUE(pellic::ParseVideoThumbArgs(thumbToken, v, o, w, h));
    ASSERT_EQ(v, std::wstring(L"C:\\V ideos\\a b.mp4"));
    ASSERT_EQ(o, std::wstring(L"C:\\t\\x.png"));
    ASSERT_TRUE(w == 320 && h == 180);
    ASSERT_TRUE(!pellic::ParseVideoThumbArgs(L"v=abc", v, o, w, h));

    // Batch token: several v/o pairs share w/h; a single-job token is a batch of one.
    std::vector<pellic::VideoThumbJob> jobs{{L"C:\\V ideos\\a b.mp4", L"C:\\t\\1.jpg"}, {L"D:\\\u65e5\u672c|x.mp4", L"C:\\t\\2.jpg"}};
    const std::wstring batchToken = pellic::SerializeVideoThumbBatch(jobs, 224, 141);
    std::vector<pellic::VideoThumbJob> batchParsed;
    ASSERT_TRUE(pellic::ParseVideoThumbBatch(batchToken, batchParsed, w, h));
    ASSERT_TRUE(w == 224 && h == 141 && batchParsed.size() == 2);
    ASSERT_EQ(batchParsed[0].videoPath, jobs[0].videoPath);
    ASSERT_EQ(batchParsed[1].videoPath, jobs[1].videoPath);
    ASSERT_EQ(batchParsed[1].outPath, jobs[1].outPath);
    ASSERT_TRUE(pellic::ParseVideoThumbBatch(thumbToken, batchParsed, w, h) && batchParsed.size() == 1);
    ASSERT_TRUE(!pellic::ParseVideoThumbBatch(L"w=1|h=1|v=a|v=b|o=c", batchParsed, w, h));  // v without o
    ASSERT_TRUE(!pellic::ParseVideoThumbBatch(L"w=1|h=1|o=c", batchParsed, w, h));          // o without v
    ASSERT_TRUE(!pellic::ParseVideoThumbBatch(L"w=1|h=1|v=a", batchParsed, w, h));          // missing o
    ASSERT_TRUE(!pellic::ParseVideoThumbBatch(L"w=1|h=1", batchParsed, w, h));              // no jobs
    ASSERT_TRUE(!pellic::ParseVideoThumbBatch(L"v=a|o=b", batchParsed, w, h));              // no size
}

void TestVideoStorage() {
    std::printf("Running TestVideoStorage...\n");
    namespace fs = std::filesystem;
    const fs::path dir = GetBuildTestTmpDir() / L"video_store";
    std::error_code ec;
    fs::remove_all(dir, ec);
    fs::create_directories(dir);
    pellic::SetStorageDirOverrideForTest(dir.wstring());

    // With an override, recordings share the override folder with the captures.
    ASSERT_EQ(pellic::GetVideosPellicDir(), dir.wstring());
    const std::wstring mp4 = pellic::GenerateNewVideoPath(L".mp4");
    ASSERT_TRUE(mp4.rfind(dir.wstring(), 0) == 0);
    ASSERT_TRUE(mp4.size() > 4 && mp4.substr(mp4.size() - 4) == L".mp4");
    ASSERT_TRUE(pellic::IsVideoPath(mp4));
    ASSERT_TRUE(!pellic::IsVideoPath(L"C:\\x\\a.jpg"));
    ASSERT_TRUE(pellic::IsVideoPath(L"C:\\x\\A.GIF"));

    { std::ofstream(mp4, std::ios::binary) << "x"; }
    const std::wstring second = pellic::GenerateNewVideoPath(L".mp4");
    ASSERT_NE(second, mp4);  // collision-safe suffix
    { std::ofstream(dir / L"Pellic_20260101_000000.jpg", std::ios::binary) << "x"; }
    { std::ofstream(dir / L"Pellic_20260101_000001.gif", std::ios::binary) << "x"; }
    { std::ofstream(dir / L"notes.txt", std::ios::binary) << "x"; }

    int videos = 0;
    int images = 0;
    for (const auto& item : pellic::ListCaptures()) {
        (item.isVideo ? videos : images)++;
    }
    ASSERT_EQ(videos, 2);
    ASSERT_EQ(images, 1);

    pellic::SetStorageDirOverrideForTest(L"");
}

void TestMultiMonitorCropAndStitch() {
    std::printf("Running TestMultiMonitorCropAndStitch...\n");
    // Scaled 1/4 representation of bottom-aligned WQHD + 4K + 4K monitors:
    // Left WQHD: (-640, 180, 0, 540), Center 4K: (0, 0, 960, 540), Right 4K: (960, 0, 1920, 540)
    const RECT virtualRect{-640, 0, 1920, 540};
    const std::vector<RECT> monitors = {
        RECT{-640, 180, 0, 540},
        RECT{0, 0, 960, 540},
        RECT{960, 0, 1920, 540},
    };

    auto vbuf = pellic::ImageBuffer::Create(2560, 540);
    ASSERT_TRUE(!vbuf.Empty());

    auto fillScreenRect = [&](const RECT& sr, uint8_t b, uint8_t g, uint8_t r, uint8_t a) {
        const int x0 = sr.left - virtualRect.left;
        const int y0 = sr.top - virtualRect.top;
        const int x1 = sr.right - virtualRect.left;
        const int y1 = sr.bottom - virtualRect.top;
        for (int y = y0; y < y1; ++y) {
            for (int x = x0; x < x1; ++x) {
                SetPixelBGRA(vbuf, x, y, b, g, r, a);
            }
        }
    };

    // Dead black region above left WQHD: (-640, 0, 0, 180)
    fillScreenRect(RECT{-640, 0, 0, 180}, 0, 0, 0, 255);
    // Valid monitor regions with distinct colors
    fillScreenRect(monitors[0], 220, 140, 40, 255);  // Left WQHD
    fillScreenRect(monitors[1], 60, 200, 50, 255);   // Center 4K
    fillScreenRect(monitors[2], 40, 90, 230, 255);   // Right 4K

    uint8_t b = 0, g = 0, r = 0, a = 0;

    // 1. Left-to-right full drag (-640, 180, 1920, 540) -> 2880 x 540, top of 4K preserved, zero black bars
    {
        auto out = vbuf.CropAndStitchMonitors(virtualRect, RECT{-640, 180, 1920, 540}, monitors);
        ASSERT_EQ(out.Width(), 2880);
        ASSERT_EQ(out.Height(), 540);

        GetPixelBGRA(out, 480, 10, b, g, r, a);
        ASSERT_TRUE(b > 180 && g > 100 && r < 80);
        ASSERT_EQ(a, 255);

        GetPixelBGRA(out, 960 + 480, 10, b, g, r, a);
        ASSERT_EQ(b, 60);
        ASSERT_EQ(g, 200);
        ASSERT_EQ(r, 50);
        ASSERT_EQ(a, 255);

        GetPixelBGRA(out, 1920 + 480, 10, b, g, r, a);
        ASSERT_EQ(b, 40);
        ASSERT_EQ(g, 90);
        ASSERT_EQ(r, 230);
        ASSERT_EQ(a, 255);
    }

    // 2. Right-to-left full drag (-640, 0, 1920, 540) -> 2880 x 540, WQHD upscaled, zero black bars
    {
        auto out = vbuf.CropAndStitchMonitors(virtualRect, RECT{-640, 0, 1920, 540}, monitors);
        ASSERT_EQ(out.Width(), 2880);
        ASSERT_EQ(out.Height(), 540);

        GetPixelBGRA(out, 480, 10, b, g, r, a);
        ASSERT_TRUE(b > 180 && g > 100 && r < 80);
        ASSERT_EQ(a, 255);

        GetPixelBGRA(out, 480, 530, b, g, r, a);
        ASSERT_TRUE(b > 180 && g > 100 && r < 80);
        ASSERT_EQ(a, 255);

        GetPixelBGRA(out, 960 + 100, 100, b, g, r, a);
        ASSERT_EQ(b, 60);
        ASSERT_EQ(g, 200);
        ASSERT_EQ(r, 50);
        ASSERT_EQ(a, 255);
    }

    // 3. Single-monitor drag (100, 100, 400, 300) -> exact 300 x 200 unscaled crop
    {
        auto out = vbuf.CropAndStitchMonitors(virtualRect, RECT{100, 100, 400, 300}, monitors);
        ASSERT_EQ(out.Width(), 300);
        ASSERT_EQ(out.Height(), 200);
        GetPixelBGRA(out, 150, 100, b, g, r, a);
        ASSERT_EQ(b, 60);
        ASSERT_EQ(g, 200);
        ASSERT_EQ(r, 50);
        ASSERT_EQ(a, 255);
    }

    ASSERT_EQ(pellic::GdiplusScope::ActiveRefCount(), size_t{0});
}

}  // namespace

void TestPortableMode() {
    std::printf("Running TestPortableMode...\n");
    namespace fs = std::filesystem;
    const fs::path root = GetBuildTestTmpDir() / L"portable_case";
    std::error_code ec;
    fs::remove_all(root, ec);
    const fs::path exeDir = root / L"app";
    fs::create_directories(exeDir);

    // Every override is cleared first, so the paths below are the real resolution rules.
    pellic::SetSettingsPathOverrideForTest(L"");
    pellic::SetThumbnailCacheDirOverrideForTest(L"");
    pellic::SetStorageDirOverrideForTest(L"");

    // No marker: standard profile, nothing is created under the executable directory.
    ASSERT_TRUE(pellic::PortableDataDirForExeDir(exeDir.wstring()).empty());
    pellic::SetPortableExeDirOverrideForTest(exeDir.wstring());
    ASSERT_TRUE(!pellic::IsPortableMode());
    ASSERT_TRUE(pellic::GetSettingsFilePath().find(exeDir.wstring()) == std::wstring::npos);

    // A directory named "portable" is not a marker.
    fs::create_directories(exeDir / L"portable");
    ASSERT_TRUE(pellic::PortableDataDirForExeDir(exeDir.wstring()).empty());
    fs::remove(exeDir / L"portable", ec);

    // The marker is the extension-less file.
    {
        std::ofstream marker(exeDir / L"portable", std::ios::binary);
        marker << "";
    }
    const fs::path dataDir = exeDir / L"data";
    ASSERT_EQ(pellic::PortableDataDirForExeDir(exeDir.wstring()), dataDir.wstring());
    ASSERT_TRUE(pellic::PortableDataDirForExeDir(L"").empty());
    pellic::SetPortableExeDirOverrideForTest(exeDir.wstring());
    ASSERT_TRUE(pellic::IsPortableMode());

    // Settings and the thumbnail cache move next to the executable.
    ASSERT_EQ(pellic::GetSettingsFilePath(), (dataDir / L"settings.ini").wstring());
    pellic::AppSettings custom;
    custom.galleryAutoHideMs = 10000u;
    custom.launchAtStartup = true;
    ASSERT_TRUE(pellic::SaveSettings(custom));
    ASSERT_TRUE(fs::exists(dataDir / L"settings.ini"));
    const pellic::AppSettings loaded = pellic::LoadSettings();
    ASSERT_EQ(loaded.galleryAutoHideMs, 10000u);
    ASSERT_TRUE(loaded.launchAtStartup);
    ASSERT_EQ(pellic::GetThumbnailCacheDir(), (dataDir / L"thumbs").wstring());
    ASSERT_TRUE(fs::is_directory(dataDir / L"thumbs"));

    // Explicit test overrides still win over portable mode.
    const fs::path forced = root / L"forced.ini";
    pellic::SetSettingsPathOverrideForTest(forced.wstring());
    ASSERT_EQ(pellic::GetSettingsFilePath(), forced.wstring());
    pellic::SetSettingsPathOverrideForTest(L"");

    // The legacy-name migration is skipped entirely (it would otherwise read the real profile).
    const pellic::MigrationResult migration = pellic::MigrateLegacyProfileAtStartup();
    ASSERT_TRUE(!migration.AnyChange());

    // Removing the marker returns to the standard profile.
    fs::remove(exeDir / L"portable", ec);
    pellic::SetPortableExeDirOverrideForTest(exeDir.wstring());
    ASSERT_TRUE(!pellic::IsPortableMode());

    pellic::SetPortableExeDirOverrideForTest(L"");
}

namespace {

// Stands in for the `--startup-task` helper process so nothing real is registered.
class FakeStartupTask final : public pellic::StartupTaskBackend {
public:
    pellic::StartupTaskState state = pellic::StartupTaskState::Disabled;
    int queries = 0;
    int changes = 0;
    bool lastRequest = false;

    pellic::StartupTaskState Query() override {
        ++queries;
        return state;
    }
    pellic::StartupTaskState SetEnabled(bool enabled) override {
        ++changes;
        lastRequest = enabled;
        // DisabledByUser / DisabledByPolicy refuse the change, like Windows does.
        if (state == pellic::StartupTaskState::Disabled && enabled) {
            state = pellic::StartupTaskState::Enabled;
        } else if (pellic::IsStartupTaskEnabled(state) && !enabled && state == pellic::StartupTaskState::Enabled) {
            state = pellic::StartupTaskState::Disabled;
        }
        return state;
    }
};

std::wstring ReadTextFile(const std::filesystem::path& path) {
    std::ifstream in(path, std::ios::binary);
    std::string bytes((std::istreambuf_iterator<char>(in)), std::istreambuf_iterator<char>());
    return pellic::Utf8ToWide(bytes);
}

}  // namespace

constexpr wchar_t kRelaunchProbeArg[] = L"--relaunch-probe";

void TestPackagedSettingsLayout() {
    std::printf("Running TestPackagedSettingsLayout...\n");
    namespace sl = pellic::settings_layout;

    ASSERT_TRUE(sl::IsSettingRowVisible(sl::kElevationRow, false));
    ASSERT_TRUE(!sl::IsSettingRowVisible(sl::kElevationRow, true));
    ASSERT_EQ(sl::CardRowCount(sl::Card::General, true), 4);
    ASSERT_EQ(sl::CardHeightDip(sl::Card::General, true), 4 * sl::kRowHeightDip);

    // No gap: the gallery row takes the hidden row's place, and everything below moves up by
    // exactly one row.
    ASSERT_EQ(sl::SettingRowTopDip(1, true), sl::CardTopDip(sl::Card::General, true));
    for (int row = 1; row < sl::kSettingRowCount; ++row) {
        ASSERT_TRUE(sl::IsSettingRowVisible(row, true));
        ASSERT_EQ(sl::SettingRowTopDip(row, true), sl::SettingRowTopDip(row) - sl::kRowHeightDip);
    }
    for (int i = 0; i < pellic::kHotkeyActionCount; ++i) {
        ASSERT_EQ(sl::HotkeyRowTopDip(i, true), sl::HotkeyRowTopDip(i) - sl::kRowHeightDip);
    }
    ASSERT_EQ(sl::ContentHeightDip(true), sl::ContentHeightDip() - sl::kRowHeightDip);

    // No divider above the card's new first row, and none for the hidden one.
    ASSERT_TRUE(!sl::HasRowDivider(0, true));
    ASSERT_TRUE(!sl::HasRowDivider(1, true));
    ASSERT_TRUE(sl::HasRowDivider(1, false));
    ASSERT_TRUE(sl::HasRowDivider(2, true));
    ASSERT_TRUE(!sl::HasRowDivider(5, true));
    ASSERT_TRUE(!sl::HasRowDivider(6, true));
    ASSERT_TRUE(sl::HasRowDivider(9, true));
}

void TestPackagedMode() {
    std::printf("Running TestPackagedMode...\n");
    namespace fs = std::filesystem;
    const fs::path root = GetBuildTestTmpDir() / L"packaged_case";
    std::error_code ec;
    fs::remove_all(root, ec);
    const fs::path exeDir = root / L"app";
    fs::create_directories(exeDir);
    pellic::SetSettingsPathOverrideForTest(L"");
    pellic::SetThumbnailCacheDirOverrideForTest(L"");
    pellic::SetStorageDirOverrideForTest(L"");

    // Detection: the override wins; without it this (unpackaged) test executable is not packaged.
    pellic::SetPackagedOverrideForTest(true);
    ASSERT_TRUE(pellic::IsPackagedApp());
    pellic::SetPackagedOverrideForTest(false);
    ASSERT_TRUE(!pellic::IsPackagedApp());
    pellic::SetPackagedOverrideForTest(std::nullopt);
    ASSERT_TRUE(!pellic::IsPackagedApp());
    ASSERT_TRUE(pellic::GetPackageFamilyName().empty());

    // Packaged mode never elevates: a capture_elevated_apps=1 left in settings.ini is ignored and
    // the elevated relaunch refuses. (Should the refusal regress, the sentinel argument makes the
    // relaunched test binary exit at once instead of running the suite again.)
    {
        const fs::path ini = root / L"elevated.ini";
        {
            std::ofstream out(ini, std::ios::binary);
            out << "capture_elevated_apps=1\r\n";
        }
        pellic::SetSettingsPathOverrideForTest(ini.wstring());
        pellic::SetPackagedOverrideForTest(false);
        ASSERT_TRUE(pellic::LoadSettings().captureElevatedApps);
        pellic::SetPackagedOverrideForTest(true);
        ASSERT_TRUE(!pellic::LoadSettings().captureElevatedApps);
        ASSERT_TRUE(!pellic::RelaunchElevated(nullptr, kRelaunchProbeArg));
        pellic::SetPackagedOverrideForTest(std::nullopt);
        pellic::SetSettingsPathOverrideForTest(L"");
    }

    // Portable mode is ignored when packaged, even with the marker next to the executable.
    {
        std::ofstream marker(exeDir / L"portable", std::ios::binary);
        marker << "";
    }
    pellic::SetPackagedOverrideForTest(false);
    pellic::SetPortableExeDirOverrideForTest(exeDir.wstring());
    ASSERT_TRUE(pellic::IsPortableMode());
    pellic::SetPackagedOverrideForTest(true);
    pellic::SetPortableExeDirOverrideForTest(exeDir.wstring());
    ASSERT_TRUE(!pellic::IsPortableMode());
    ASSERT_TRUE(pellic::GetPortableDataDir().empty());
    ASSERT_TRUE(pellic::GetSettingsFilePath().find(exeDir.wstring()) == std::wstring::npos);

    // The legacy-name migration decision: skipped when packaged, in portable mode, and with
    // overrides; otherwise it runs. (Only the decision is evaluated; nothing is migrated here.)
    ASSERT_TRUE(!pellic::ShouldMigrateLegacyProfile());
    {
        const pellic::MigrationResult skipped = pellic::MigrateLegacyProfileAtStartup();
        ASSERT_TRUE(!skipped.AnyChange());
    }
    pellic::SetPackagedOverrideForTest(false);
    pellic::SetPortableExeDirOverrideForTest(exeDir.wstring());  // portable detection is cached per process
    ASSERT_TRUE(!pellic::ShouldMigrateLegacyProfile());  // portable marker still present
    fs::remove(exeDir / L"portable", ec);
    pellic::SetPortableExeDirOverrideForTest(exeDir.wstring());
    ASSERT_TRUE(pellic::ShouldMigrateLegacyProfile());
    pellic::SetStorageDirOverrideForTest((root / L"pictures").wstring());
    ASSERT_TRUE(!pellic::ShouldMigrateLegacyProfile());
    pellic::SetStorageDirOverrideForTest(L"");
    pellic::SetSettingsPathOverrideForTest((root / L"settings.ini").wstring());
    ASSERT_TRUE(!pellic::ShouldMigrateLegacyProfile());
    pellic::SetSettingsPathOverrideForTest(L"");
    pellic::SetPortableExeDirOverrideForTest(L"");

    // Autostart routing.
    ASSERT_TRUE(pellic::ChooseAutostartBackend(true) == pellic::AutostartBackend::StartupTask);
    ASSERT_TRUE(pellic::ChooseAutostartBackend(false) == pellic::AutostartBackend::RunKeyOrTask);
    ASSERT_TRUE(pellic::StartupTaskStateFromExitCode(0) == pellic::StartupTaskState::Unavailable);
    ASSERT_TRUE(pellic::StartupTaskStateFromExitCode(2) == pellic::StartupTaskState::DisabledByUser);
    ASSERT_TRUE(pellic::StartupTaskStateFromExitCode(4) == pellic::StartupTaskState::Enabled);
    ASSERT_TRUE(pellic::StartupTaskStateFromExitCode(0xC0000005ul) == pellic::StartupTaskState::Unavailable);
    ASSERT_TRUE(pellic::IsStartupTaskEnabled(pellic::StartupTaskState::EnabledByPolicy));
    ASSERT_TRUE(!pellic::IsStartupTaskEnabled(pellic::StartupTaskState::DisabledByUser));

    // Unpackaged without a backend: the StartupTask is simply unavailable (no helper process).
    pellic::SetPackagedOverrideForTest(false);
    ASSERT_TRUE(pellic::QueryStartupTask() == pellic::StartupTaskState::Unavailable);
    ASSERT_TRUE(pellic::SetStartupTask(true) == pellic::StartupTaskState::Unavailable);

    // Packaged: SyncStartupRegistration goes to the StartupTask and never to the Run key (the guard
    // keeps a routing bug from writing the real HKCU Run value).
    pellic::SetPackagedOverrideForTest(true);
    FakeStartupTask fake;
    pellic::SetStartupTaskBackendForTest(&fake);
    if (pellic::ChooseAutostartBackend(pellic::IsPackagedApp()) == pellic::AutostartBackend::StartupTask) {
        ASSERT_TRUE(pellic::QueryStartupTask() == pellic::StartupTaskState::Disabled);
        ASSERT_TRUE(pellic::SyncStartupRegistration(true, false));
        ASSERT_EQ(fake.changes, 1);
        ASSERT_TRUE(fake.lastRequest);
        ASSERT_TRUE(fake.state == pellic::StartupTaskState::Enabled);
        // The elevated flag changes nothing: there is no elevated autostart in a package.
        ASSERT_TRUE(pellic::SyncStartupRegistration(true, true));
        ASSERT_TRUE(fake.state == pellic::StartupTaskState::Enabled);
        ASSERT_TRUE(pellic::SyncStartupRegistration(false, false));
        ASSERT_TRUE(!fake.lastRequest);
        ASSERT_TRUE(fake.state == pellic::StartupTaskState::Disabled);

        // Turned off by the user / policy: the request is refused and the real state is reported.
        fake.state = pellic::StartupTaskState::DisabledByUser;
        ASSERT_TRUE(!pellic::SyncStartupRegistration(true, false));
        ASSERT_TRUE(fake.state == pellic::StartupTaskState::DisabledByUser);
        fake.state = pellic::StartupTaskState::DisabledByPolicy;
        ASSERT_TRUE(!pellic::SyncStartupRegistration(true, false));
        ASSERT_TRUE(pellic::SetStartupTask(true) == pellic::StartupTaskState::DisabledByPolicy);
    }
    pellic::SetStartupTaskBackendForTest(nullptr);
    pellic::SetPackagedOverrideForTest(std::nullopt);

    // The manifest template agrees with the code on the task id, and asks for neither elevation
    // nor the execution alias that only existed for the elevated relaunch.
    const std::wstring manifest = ReadTextFile(fs::path(PELLIC_SOURCE_DIR) / L"packaging" / L"msix" / L"AppxManifest.xml.in");
    ASSERT_TRUE(!manifest.empty());
    ASSERT_TRUE(manifest.find(std::wstring(L"TaskId=\"") + pellic::kStartupTaskId + L"\"") != std::wstring::npos);
    ASSERT_TRUE(manifest.find(L"allowElevation") == std::wstring::npos);
    ASSERT_TRUE(manifest.find(L"ExecutionAlias") == std::wstring::npos);
    ASSERT_TRUE(manifest.find(L"appExecutionAlias") == std::wstring::npos);
    ASSERT_TRUE(manifest.find(L"Name=\"runFullTrust\"") != std::wstring::npos);
    ASSERT_TRUE(manifest.find(L"Name=\"microphone\"") != std::wstring::npos);
    ASSERT_TRUE(manifest.find(L"Name=\"7D811E17.Pellic\"") != std::wstring::npos);
}

void TestCaptureEscapeKeyDecision() {
    std::printf("Running TestCaptureEscapeKeyDecision...\n");
    // The tray hook swallows Escape (down and up) only while the capture overlay is active, so
    // the cancel reaches the overlay even when it is not the foreground window.
    ASSERT_TRUE(pellic::ShouldSwallowCaptureEscapeKey(VK_ESCAPE, true, false, true));
    ASSERT_TRUE(pellic::ShouldSwallowCaptureEscapeKey(VK_ESCAPE, false, true, true));
    ASSERT_TRUE(!pellic::ShouldSwallowCaptureEscapeKey(VK_ESCAPE, true, false, false));
    ASSERT_TRUE(!pellic::ShouldSwallowCaptureEscapeKey(VK_ESCAPE, false, true, false));
    ASSERT_TRUE(!pellic::ShouldSwallowCaptureEscapeKey(VK_RETURN, true, false, true));
    ASSERT_TRUE(!pellic::ShouldSwallowCaptureEscapeKey('A', true, false, true));
    ASSERT_TRUE(!pellic::ShouldSwallowCaptureEscapeKey(VK_ESCAPE, false, false, true));
}

void TestElementSnapLogic() {
    std::printf("Running TestElementSnapLogic...\n");
    const RECT virt{0, 0, 1920, 1080};
    const RECT win{100, 100, 900, 700};

    // Region kinds may be the default; control kinds are wheel-only; Unknown never counts.
    // Near-duplicate means every edge within 8 DIP of the parent. At most three large region
    // levels are kept below the window, but small elements below them stay in the chain.
    {
        using EK = pellic::ElementKind;
        ASSERT_TRUE(pellic::IsRegionElementKind(EK::Document));
        ASSERT_TRUE(pellic::IsRegionElementKind(EK::Pane));
        ASSERT_TRUE(pellic::IsRegionElementKind(EK::Tree));
        ASSERT_TRUE(!pellic::IsRegionElementKind(EK::Other));
        ASSERT_TRUE(!pellic::IsRegionElementKind(EK::Unknown));
        ASSERT_TRUE(pellic::IsControlElementKind(EK::Button));
        ASSERT_TRUE(pellic::IsControlElementKind(EK::Other));
        ASSERT_TRUE(pellic::IsControlElementKind(EK::TabItem));
        ASSERT_TRUE(!pellic::IsControlElementKind(EK::Document));
        ASSERT_TRUE(!pellic::IsControlElementKind(EK::Unknown));
        ASSERT_TRUE(!pellic::IsControlElementKind(EK::Display));
        ASSERT_TRUE(pellic::IsSnapElementKind(EK::Edit));
        ASSERT_TRUE(!pellic::IsSnapElementKind(EK::Unknown));

        const std::vector<pellic::ElementRect> raw = {
            {{100, 100, 900, 700}, EK::Pane},      // same as the window -> dropped
            {{104, 104, 896, 696}, EK::Pane},      // every edge within 8 px of the window -> near-duplicate
            {{100, 100, 900, 300}, EK::Unknown},   // unknown kind -> dropped
            {{100, 181, 900, 700}, EK::Document},  // content area 81 px shorter than the window -> kept (large 1)
            {{110, 190, 300, 600}, EK::Pane},      // large 2 -> kept
            {{115, 195, 295, 595}, EK::Pane},      // every edge within 8 px of large 2 -> near-duplicate
            {{120, 200, 290, 590}, EK::Group},     // every edge 10 px inside large 2 -> kept (large 3)
            {{130, 210, 280, 580}, EK::Pane},      // would be large 4 -> skipped (max 3 large below the window)
            {{150, 250, 230, 330}, EK::Pane},      // small region below large 3 -> kept (wheel-down only)
            {{152, 252, 228, 328}, EK::Pane},      // every edge within 8 px of the small level -> near-duplicate
            {{170, 270, 230, 272}, EK::Pane},      // 60x2 degenerate (< 4 px side) -> dropped
            {{200, 200, 200, 300}, EK::Pane},      // empty -> dropped
        };
        const auto chain = pellic::BuildElementChain(win, raw, virt);
        ASSERT_EQ(chain.size(), size_t{5});
        ASSERT_TRUE(::EqualRect(&chain[0], &win) != FALSE);
        const RECT content{100, 181, 900, 700};
        const RECT pane{110, 190, 300, 600};
        const RECT group{120, 200, 290, 590};
        const RECT smallLevel{150, 250, 230, 330};
        ASSERT_TRUE(::EqualRect(&chain[1], &content) != FALSE);
        ASSERT_TRUE(::EqualRect(&chain[2], &pane) != FALSE);
        ASSERT_TRUE(::EqualRect(&chain[3], &group) != FALSE);
        ASSERT_TRUE(::EqualRect(&chain[4], &smallLevel) != FALSE);
    }

    // Deep nesting: excess large levels are skipped without cutting off the small tail, and
    // the total kept levels below the window stay within kMaxTotalElementLevelsBelowWindow.
    {
        const RECT bigWin{0, 0, 4000, 4000};
        std::vector<pellic::ElementRect> raw;
        for (int i = 1; i <= 450; ++i) {
            raw.push_back({{10 * i, 10 * i, 4000, 4000}, pellic::ElementKind::Pane});
        }
        const auto chain = pellic::BuildElementChain(bigWin, raw, bigWin, 120);
        ASSERT_EQ(chain.size(), size_t{1} + pellic::kMaxTotalElementLevelsBelowWindow);
        const RECT large3{30, 30, 4000, 4000};
        ASSERT_TRUE(::EqualRect(&chain[3], &large3) != FALSE);  // third large level
        ASSERT_EQ(chain[4].right - chain[4].left, 110L);        // first small level below it
        ASSERT_EQ(chain.back().right - chain.back().left, 30L); // total cap stops the tail
        // The default over the deepest point stays the innermost large level, never a small one.
        const int lv = pellic::DefaultLevelsUp(chain, POINT{3985, 3985}, false, 120);
        { const RECT got = pellic::RectForLevelsUp(chain, lv); ASSERT_TRUE(::EqualRect(&got, &large3) != FALSE); }
        // Wheel-down from the default reaches the smallest kept level.
        ASSERT_EQ(pellic::StepLevelsUp(lv, static_cast<int>(chain.size()), -1), lv - 1);
        { const RECT got = pellic::RectForLevelsUp(chain, 0); ASSERT_TRUE(::EqualRect(&got, &chain.back()) != FALSE); }
    }

    // The minimum size is per side and scales with the monitor DPI (120 DIP). Elements below
    // it stay in the chain; only the default rule skips them.
    {
        ASSERT_EQ(pellic::MinElementSizePx(96), 120);
        ASSERT_EQ(pellic::MinElementSizePx(144), 180);
        ASSERT_EQ(pellic::MinElementSizePx(0), 120);
        constexpr pellic::ElementKind EK = pellic::ElementKind::Pane;
        // 100%: a 119-wide and a 119-high element are kept in the chain, but the default over
        // them is still the window; wheel-down reaches them.
        const auto narrow = pellic::BuildElementChain(win, {{{150, 150, 269, 600}, EK}}, virt, pellic::MinElementSizePx(96));
        ASSERT_EQ(narrow.size(), size_t{2});
        ASSERT_EQ(pellic::DefaultLevelsUp(narrow, POINT{200, 300}, false, 120), 1);
        { const RECT got = pellic::RectForLevelsUp(narrow, 1); ASSERT_TRUE(::EqualRect(&got, &win) != FALSE); }
        { const RECT got = pellic::RectForLevelsUp(narrow, pellic::StepLevelsUp(1, 2, -1)); const RECT narrowRect{150, 150, 269, 600}; ASSERT_TRUE(::EqualRect(&got, &narrowRect) != FALSE); }
        const auto shorty = pellic::BuildElementChain(win, {{{150, 150, 600, 269}, EK}}, virt, pellic::MinElementSizePx(96));
        ASSERT_EQ(shorty.size(), size_t{2});
        ASSERT_EQ(pellic::DefaultLevelsUp(shorty, POINT{300, 200}, false, 120), 1);
        // 450x450 reaches the minimum on both sides and becomes the default.
        const auto large = pellic::BuildElementChain(win, {{{150, 150, 600, 600}, EK}}, virt, pellic::MinElementSizePx(96));
        ASSERT_EQ(large.size(), size_t{2});
        ASSERT_EQ(pellic::DefaultLevelsUp(large, POINT{200, 200}, false, 120), 0);
        // 150%: the minimum is 180 px. A 170-wide element is below it (default: the window at
        // 180, the element itself when the caller passes the 100% minimum), a 180x180 one is not.
        const auto c170 = pellic::BuildElementChain(win, {{{150, 150, 320, 600}, EK}}, virt, pellic::MinElementSizePx(144));
        ASSERT_EQ(c170.size(), size_t{2});
        ASSERT_EQ(pellic::DefaultLevelsUp(c170, POINT{200, 300}, false, pellic::MinElementSizePx(144)), 1);
        ASSERT_EQ(pellic::DefaultLevelsUp(c170, POINT{200, 300}), 0);
        const auto c180 = pellic::BuildElementChain(win, {{{150, 150, 330, 330}, EK}}, virt, pellic::MinElementSizePx(144));
        ASSERT_EQ(c180.size(), size_t{2});
        const RECT keep{150, 150, 330, 330};
        ASSERT_TRUE(::EqualRect(&c180[1], &keep) != FALSE);
        ASSERT_EQ(pellic::DefaultLevelsUp(c180, POINT{200, 200}, false, pellic::MinElementSizePx(144)), 0);
        // The window itself is the default even when it is smaller than the minimum.
        const RECT tiny{10, 10, 100, 80};
        const auto tinyChain = pellic::BuildElementChain(tiny, {{{10, 10, 60, 60}, EK}}, virt, 120);
        ASSERT_EQ(tinyChain.size(), size_t{2});
        ASSERT_EQ(pellic::DefaultLevelsUp(tinyChain, POINT{30, 30}, false, 120), 1);
        { const RECT got = pellic::RectForLevelsUp(tinyChain, 1); ASSERT_TRUE(::EqualRect(&got, &tiny) != FALSE); }
    }

    // Default level: the innermost large region containing the cursor, else the whole window.
    {
        using EK = pellic::ElementKind;
        const std::vector<pellic::ElementRect> big = {{{100, 100, 900, 400}, EK::Document}, {{150, 150, 500, 390}, EK::Pane}};
        const auto chainBig = pellic::BuildElementChain(win, big, virt, 120);
        ASSERT_EQ(chainBig.size(), size_t{3});
        ASSERT_EQ(pellic::DefaultLevelsUp(chainBig, POINT{200, 200}), 0);   // inside the innermost pane
        ASSERT_EQ(pellic::DefaultLevelsUp(chainBig, POINT{700, 150}), 1);   // inside the document only
        ASSERT_EQ(pellic::DefaultLevelsUp(chainBig, POINT{200, 650}), 2);   // inside the window only
        ASSERT_EQ(pellic::DefaultLevelsUp(chainBig, POINT{2000, 2000}), 2); // outside the window
        { const RECT got = pellic::RectForLevelsUp(chainBig, 2); ASSERT_TRUE(::EqualRect(&got, &win) != FALSE); }

        // A small leaf (button) inside a kept pane: the button joins the chain as a
        // wheel-only control level, but the pane is still the default.
        std::vector<pellic::ElementRect> smallLeaf = big;
        smallLeaf.push_back({{160, 160, 220, 190}, EK::Button});  // 60x30 button inside the pane
        const auto chainSmall = pellic::BuildElementChain(win, smallLeaf, virt, 120);
        ASSERT_EQ(chainSmall.size(), size_t{4});  // window, document, pane, button
        const RECT buttonRect{160, 160, 220, 190};
        ASSERT_EQ(pellic::DefaultLevelsUp(chainSmall, POINT{180, 175}), 1);  // the pane
        { const RECT got = pellic::RectForLevelsUp(chainSmall, 1); ASSERT_TRUE(::EqualRect(&got, &chainSmall[2]) != FALSE); }
        { const RECT got = pellic::RectForLevelsUp(chainSmall, pellic::StepLevelsUp(1, 4, -1)); ASSERT_TRUE(::EqualRect(&got, &buttonRect) != FALSE); }

        // The same small leaf as a region kind stays in the chain below the pane: the default
        // is still the pane, wheel-down reaches the small region, wheel-up returns to the pane.
        std::vector<pellic::ElementRect> smallRegion = big;
        smallRegion.push_back({{160, 160, 220, 190}, EK::Pane});  // 60x30 region inside the pane
        const auto chainRegion = pellic::BuildElementChain(win, smallRegion, virt, 120);
        ASSERT_EQ(chainRegion.size(), size_t{4});
        const RECT paneRect{150, 150, 500, 390};
        const RECT smallRect{160, 160, 220, 190};
        ASSERT_EQ(pellic::DefaultLevelsUp(chainRegion, POINT{180, 175}), 1);  // innermost large: the pane
        { const RECT got = pellic::RectForLevelsUp(chainRegion, 1); ASSERT_TRUE(::EqualRect(&got, &paneRect) != FALSE); }
        { const RECT got = pellic::RectForLevelsUp(chainRegion, pellic::StepLevelsUp(1, 4, -1)); ASSERT_TRUE(::EqualRect(&got, &smallRect) != FALSE); }
        { const RECT got = pellic::RectForLevelsUp(chainRegion, pellic::StepLevelsUp(0, 4, 1)); ASSERT_TRUE(::EqualRect(&got, &paneRect) != FALSE); }
        ASSERT_EQ(pellic::DefaultLevelsUp(chainRegion, POINT{700, 150}), 2);   // document only
        ASSERT_EQ(pellic::DefaultLevelsUp(chainRegion, POINT{200, 650}), 3);   // window only
        // Only the window known: nothing to step to.
        ASSERT_EQ(pellic::DefaultLevelsUp(std::vector<RECT>{win}, POINT{200, 200}), 0);
        ASSERT_EQ(pellic::DefaultLevelsUp(std::vector<RECT>{}, POINT{200, 200}), 0);

        // Maximized-browser shape: page cursor -> content area, tab-bar cursor -> whole window.
        // A small region inside the content area does not change that default.
        const RECT browserWin{0, 0, 3840, 2088};
        const RECT browserVirt{0, 0, 3840, 2160};
        const std::vector<pellic::ElementRect> browserRaw = {
            {{0, 181, 3840, 2088}, EK::Document},  // content area (91% of the window height)
            {{500, 500, 560, 540}, EK::Pane},      // small region inside the content area
            {{0, 0, 3840, 181}, EK::Unknown},      // tabs + toolbar + bookmarks bar (dropped)
        };
        const auto browserChain = pellic::BuildElementChain(browserWin, browserRaw, browserVirt, 120);
        ASSERT_EQ(browserChain.size(), size_t{3});
        const RECT content{0, 181, 3840, 2088};
        ASSERT_EQ(pellic::DefaultLevelsUp(browserChain, POINT{1000, 1000}), 1);  // the content area, as before
        { const RECT got = pellic::RectForLevelsUp(browserChain, 1); ASSERT_TRUE(::EqualRect(&got, &content) != FALSE); }
        ASSERT_EQ(pellic::DefaultLevelsUp(browserChain, POINT{520, 520}), 1);    // over the small region: still the content area
        { const RECT got = pellic::RectForLevelsUp(browserChain, 0); const RECT smallPane{500, 500, 560, 540}; ASSERT_TRUE(::EqualRect(&got, &smallPane) != FALSE); }
        ASSERT_EQ(pellic::DefaultLevelsUp(browserChain, POINT{1000, 50}), 2);

        // Explorer shape: the file list is the default over a row; the list item joins the
        // chain as a wheel-only control level, and a small region below it is wheel-only too.
        const std::vector<pellic::ElementRect> explorerRaw = {
            {{120, 180, 900, 700}, EK::Pane},      // list host (large)
            {{140, 220, 880, 680}, EK::List},      // file list (large)
            {{150, 230, 870, 670}, EK::ListItem},  // list item control -> wheel-only level
            {{160, 240, 240, 270}, EK::Group},     // small row group inside the item
        };
        const auto explorerChain = pellic::BuildElementChainLevels(win, explorerRaw, virt, 120);
        ASSERT_EQ(explorerChain.size(), size_t{5});
        const RECT listRect{140, 220, 880, 680};
        const RECT itemRect{150, 230, 870, 670};
        const RECT rowRect{160, 240, 240, 270};
        ASSERT_EQ(pellic::DefaultLevelsUp(explorerChain, POINT{200, 255}), 2);  // the list, as before
        { const RECT got = pellic::RectForLevelsUp(explorerChain, 2); ASSERT_TRUE(::EqualRect(&got, &listRect) != FALSE); }
        { const RECT got = pellic::RectForLevelsUp(explorerChain, pellic::StepLevelsUp(2, 5, -1)); ASSERT_TRUE(::EqualRect(&got, &itemRect) != FALSE); }
        { const RECT got = pellic::RectForLevelsUp(explorerChain, pellic::StepLevelsUp(1, 5, -1)); ASSERT_TRUE(::EqualRect(&got, &rowRect) != FALSE); }
        ASSERT_EQ(pellic::DefaultLevelsUp(explorerChain, POINT{850, 660}), 2);  // list only
        ASSERT_EQ(pellic::DefaultLevelsUp(explorerChain, POINT{110, 120}), 4);  // window only
    }

    // Elements reaching outside the window are clipped to it, and to the virtual screen.
    {
        const std::vector<pellic::ElementRect> raw = {{{50, 150, 1500, 400}, pellic::ElementKind::Pane}};
        const auto chain = pellic::BuildElementChain(win, raw, virt);
        ASSERT_EQ(chain.size(), size_t{2});
        const RECT expected{100, 150, 900, 400};
        ASSERT_TRUE(::EqualRect(&chain[1], &expected) != FALSE);

        const RECT hang{1500, 700, 2100, 1300};  // window partly off the right/bottom edge
        const auto c2 = pellic::BuildElementChain(hang, {{{1550, 750, 2500, 1200}, pellic::ElementKind::Pane}}, virt);
        ASSERT_EQ(c2.size(), size_t{2});
        const RECT w2{1500, 700, 1920, 1080};
        const RECT e2{1550, 750, 1920, 1080};
        ASSERT_TRUE(::EqualRect(&c2[0], &w2) != FALSE);
        ASSERT_TRUE(::EqualRect(&c2[1], &e2) != FALSE);
    }

    // A window entirely outside the virtual screen gives no chain.
    ASSERT_TRUE(pellic::BuildElementChain(RECT{3000, 0, 3200, 200}, {}, virt).empty());

    // Multi-monitor with a negative origin (monitor left of and above the primary).
    {
        const RECT v{-1920, -300, 1920, 1080};
        const RECT w{-1800, -200, -200, 500};
        const auto chain = pellic::BuildElementChain(w, {{{-1900, 0, -100, 300}, pellic::ElementKind::Pane}, {{-1000, 50, -800, 250}, pellic::ElementKind::Pane}}, v);
        ASSERT_EQ(chain.size(), size_t{3});
        const RECT e1{-1800, 0, -200, 300};  // clipped to the window
        ASSERT_TRUE(::EqualRect(&chain[1], &e1) != FALSE);
        const RECT e2{-1000, 50, -800, 250};
        ASSERT_TRUE(::EqualRect(&chain[2], &e2) != FALSE);
        ASSERT_EQ(pellic::InnermostLevelContaining(chain, POINT{-900, 80}), 2);
        ASSERT_EQ(pellic::InnermostLevelContaining(chain, POINT{-1500, 400}), 0);
        ASSERT_EQ(pellic::InnermostLevelContaining(chain, POINT{500, 500}), -1);
    }

    // UI Automation bounds (physical pixels, double precision) -> RECT.
    {
        RECT r{};
        ASSERT_TRUE(pellic::ElementBoundsToRect(10.4, 20.6, 100.2, 50.0, r));
        ASSERT_EQ(r.left, 10L);
        ASSERT_EQ(r.top, 20L);
        ASSERT_EQ(r.right, 111L);
        ASSERT_EQ(r.bottom, 71L);
        ASSERT_TRUE(!pellic::ElementBoundsToRect(0, 0, 0, 10, r));
        ASSERT_TRUE(!pellic::ElementBoundsToRect(0, 0, 10, -3, r));
        ASSERT_TRUE(pellic::ElementBoundsToRect(-1920.0, -50.0, 400.0, 300.0, r));
        ASSERT_EQ(r.left, -1920L);
        ASSERT_TRUE(!pellic::ElementBoundsToRect(0, 0, 1e300, 10, r));
    }

    // Wheel stepping: 0 = smallest, clamped at the window and at the smallest element.
    {
        const std::vector<RECT> chain = {{0, 0, 100, 100}, {10, 10, 90, 90}, {20, 20, 60, 60}};
        ASSERT_EQ(pellic::StepLevelsUp(0, 3, 1), 1);
        ASSERT_EQ(pellic::StepLevelsUp(1, 3, 1), 2);
        ASSERT_EQ(pellic::StepLevelsUp(2, 3, 1), 2);
        ASSERT_EQ(pellic::StepLevelsUp(0, 3, -1), 0);
        ASSERT_EQ(pellic::StepLevelsUp(5, 0, 1), 0);
        { const RECT got = pellic::RectForLevelsUp(chain, 0); ASSERT_TRUE(::EqualRect(&chain[2], &got) != FALSE); }
        { const RECT got = pellic::RectForLevelsUp(chain, 1); ASSERT_TRUE(::EqualRect(&chain[1], &got) != FALSE); }
        { const RECT got = pellic::RectForLevelsUp(chain, 2); ASSERT_TRUE(::EqualRect(&chain[0], &got) != FALSE); }
        { const RECT got = pellic::RectForLevelsUp(chain, 99); ASSERT_TRUE(::EqualRect(&chain[0], &got) != FALSE); }
        // Over the filtered chain (window + two large regions + button control) the wheel
        // starts at the default (the pane), walks down to the button, out to the window
        // and back, clamped at both ends.
        const std::vector<pellic::ElementRect> raw = {{{100, 100, 900, 400}, pellic::ElementKind::Document}, {{150, 150, 500, 390}, pellic::ElementKind::Pane}, {{160, 160, 220, 190}, pellic::ElementKind::Button}};
        const auto fchain = pellic::BuildElementChain(win, raw, virt, 120);
        const int n = static_cast<int>(fchain.size());
        ASSERT_EQ(n, 4);
        int lv = pellic::DefaultLevelsUp(fchain, POINT{200, 200});
        ASSERT_EQ(lv, 1);  // the pane (the button below it is wheel-only)
        lv = pellic::StepLevelsUp(lv, n, -1);
        { const RECT got = pellic::RectForLevelsUp(fchain, lv); ASSERT_TRUE(::EqualRect(&got, &fchain[3]) != FALSE); }  // the button
        lv = pellic::StepLevelsUp(lv, n, -1);
        ASSERT_EQ(lv, 0);  // clamped at the button
        lv = pellic::StepLevelsUp(lv, n, 1);
        { const RECT got = pellic::RectForLevelsUp(fchain, lv); ASSERT_TRUE(::EqualRect(&got, &fchain[2]) != FALSE); }
        lv = pellic::StepLevelsUp(lv, n, 1);
        { const RECT got = pellic::RectForLevelsUp(fchain, lv); ASSERT_TRUE(::EqualRect(&got, &fchain[1]) != FALSE); }
        lv = pellic::StepLevelsUp(lv, n, 1);
        { const RECT got = pellic::RectForLevelsUp(fchain, lv); ASSERT_TRUE(::EqualRect(&got, &fchain[0]) != FALSE); }
        lv = pellic::StepLevelsUp(lv, n, 1);
        ASSERT_EQ(lv, 3);  // clamped at the window
        const RECT none = pellic::RectForLevelsUp(std::vector<RECT>{}, 0);
        ASSERT_TRUE(none.right == 0 && none.bottom == 0);
    }

    // Display level: the whole display above the window, reached only by the wheel.
    {
        using EK = pellic::ElementKind;
        const RECT mon{0, 0, 1920, 1080};
        const std::vector<pellic::ElementRect> raw = {{{100, 100, 900, 400}, EK::Document}, {{150, 150, 500, 390}, EK::Pane}};
        const auto windowChain = pellic::BuildElementChain(win, raw, virt, 120);
        ASSERT_EQ(windowChain.size(), size_t{3});

        const auto chain = pellic::WithDisplayLevel(windowChain, mon, virt);
        ASSERT_EQ(chain.size(), size_t{4});
        ASSERT_TRUE(::EqualRect(&chain[0], &mon) != FALSE);   // display is outermost
        ASSERT_TRUE(::EqualRect(&chain[1], &win) != FALSE);   // then the window
        ASSERT_TRUE(::EqualRect(&chain[3], &windowChain[2]) != FALSE);

        // Idempotent: adding the same display again changes nothing.
        const auto again = pellic::WithDisplayLevel(chain, mon, virt);
        ASSERT_EQ(again.size(), size_t{4});

        // Default is unchanged: innermost region, else the window; never the display.
        ASSERT_EQ(pellic::DefaultLevelsUp(chain, POINT{200, 200}, true), 0);    // innermost pane
        ASSERT_EQ(pellic::DefaultLevelsUp(chain, POINT{700, 150}, true), 1);    // document
        ASSERT_EQ(pellic::DefaultLevelsUp(chain, POINT{200, 650}, true), 2);    // window only
        ASSERT_EQ(pellic::DefaultLevelsUp(chain, POINT{1500, 900}, true), 2);   // display only -> window
        ASSERT_EQ(pellic::DefaultLevelsUp(chain, POINT{3000, 3000}, true), 2);  // outside -> window
        // Without the flag the old behaviour is kept (outermost is the window there).
        ASSERT_EQ(pellic::DefaultLevelsUp(windowChain, POINT{200, 650}), 2);

        // Wheel: up from the innermost walks pane -> document -> window -> display (clamped),
        // down comes back. The display is one step above the window.
        const int n = static_cast<int>(chain.size());
        int lv = pellic::DefaultLevelsUp(chain, POINT{200, 200}, true);
        ASSERT_EQ(lv, 0);
        lv = pellic::StepLevelsUp(lv, n, 1);
        { const RECT got = pellic::RectForLevelsUp(chain, lv); ASSERT_TRUE(::EqualRect(&got, &chain[2]) != FALSE); }
        lv = pellic::StepLevelsUp(lv, n, 1);
        { const RECT got = pellic::RectForLevelsUp(chain, lv); ASSERT_TRUE(::EqualRect(&got, &win) != FALSE); }
        lv = pellic::StepLevelsUp(lv, n, 1);
        { const RECT got = pellic::RectForLevelsUp(chain, lv); ASSERT_TRUE(::EqualRect(&got, &mon) != FALSE); }
        lv = pellic::StepLevelsUp(lv, n, 1);
        ASSERT_EQ(lv, 3);  // clamped at the display
        lv = pellic::StepLevelsUp(lv, n, -1);
        { const RECT got = pellic::RectForLevelsUp(chain, lv); ASSERT_TRUE(::EqualRect(&got, &win) != FALSE); }
        lv = pellic::StepLevelsUp(lv, n, -1);
        lv = pellic::StepLevelsUp(lv, n, -1);
        lv = pellic::StepLevelsUp(lv, n, -1);
        ASSERT_EQ(lv, 0);  // clamped at the innermost

        // A small region below the innermost large one, with the display on top: the default
        // over the small region is still the large pane (never the small one, never the
        // display), wheel-down reaches the small region, wheel-up walks back out to the display.
        {
            std::vector<pellic::ElementRect> rawSmall = raw;
            rawSmall.push_back({{160, 160, 220, 190}, EK::Pane});  // 60x30 region inside the pane
            const auto winChainSmall = pellic::BuildElementChain(win, rawSmall, virt, 120);
            ASSERT_EQ(winChainSmall.size(), size_t{4});
            const auto chainSmall = pellic::WithDisplayLevel(winChainSmall, mon, virt);
            ASSERT_EQ(chainSmall.size(), size_t{5});  // display, window, document, pane, small
            const RECT pane{150, 150, 500, 390};
            const RECT smallRegion{160, 160, 220, 190};
            ASSERT_EQ(pellic::DefaultLevelsUp(chainSmall, POINT{180, 175}, true), 1);  // the pane
            { const RECT got = pellic::RectForLevelsUp(chainSmall, 1); ASSERT_TRUE(::EqualRect(&got, &pane) != FALSE); }
            ASSERT_EQ(pellic::DefaultLevelsUp(chainSmall, POINT{1500, 900}, true), 3);  // display only -> window
            const int ns = static_cast<int>(chainSmall.size());
            int lvs = pellic::DefaultLevelsUp(chainSmall, POINT{180, 175}, true);
            lvs = pellic::StepLevelsUp(lvs, ns, -1);
            { const RECT got = pellic::RectForLevelsUp(chainSmall, lvs); ASSERT_TRUE(::EqualRect(&got, &smallRegion) != FALSE); }
            lvs = pellic::StepLevelsUp(lvs, ns, 1);
            { const RECT got = pellic::RectForLevelsUp(chainSmall, lvs); ASSERT_TRUE(::EqualRect(&got, &pane) != FALSE); }
            lvs = pellic::StepLevelsUp(lvs, ns, 1);
            lvs = pellic::StepLevelsUp(lvs, ns, 1);
            { const RECT got = pellic::RectForLevelsUp(chainSmall, lvs); ASSERT_TRUE(::EqualRect(&got, &win) != FALSE); }
            lvs = pellic::StepLevelsUp(lvs, ns, 1);
            { const RECT got = pellic::RectForLevelsUp(chainSmall, lvs); ASSERT_TRUE(::EqualRect(&got, &mon) != FALSE); }
            ASSERT_EQ(lvs, 4);  // clamped at the display
        }

        // Window-only chain (no element result, Win32 fallback with no kept children, taskbar):
        // wheel up from the window reaches the display in one step and back.
        const auto winOnly = pellic::WithDisplayLevel(std::vector<RECT>{win}, mon, virt);
        ASSERT_EQ(winOnly.size(), size_t{2});
        ASSERT_EQ(pellic::DefaultLevelsUp(winOnly, POINT{200, 200}, true), 0);  // window by default
        { const RECT got = pellic::RectForLevelsUp(winOnly, pellic::StepLevelsUp(0, 2, 1)); ASSERT_TRUE(::EqualRect(&got, &mon) != FALSE); }
        { const RECT got = pellic::RectForLevelsUp(winOnly, pellic::StepLevelsUp(1, 2, -1)); ASSERT_TRUE(::EqualRect(&got, &win) != FALSE); }

        // Skipped when the display equals the window (maximized borderless/fullscreen), when
        // it clips to nothing, and for an empty chain.
        ASSERT_EQ(pellic::WithDisplayLevel(std::vector<RECT>{mon}, mon, virt).size(), size_t{1});
        ASSERT_EQ(pellic::WithDisplayLevel(windowChain, RECT{3000, 0, 3200, 200}, virt).size(), size_t{3});
        ASSERT_TRUE(pellic::WithDisplayLevel(std::vector<RECT>{}, mon, virt).empty());
        // The display is clipped to the virtual screen (a monitor partly outside it).
        const RECT wideMon{-100, -50, 2000, 1200};
        const auto clipped = pellic::WithDisplayLevel(std::vector<RECT>{win}, wideMon, virt);
        ASSERT_EQ(clipped.size(), size_t{2});
        ASSERT_TRUE(::EqualRect(&clipped[0], &virt) != FALSE);
    }

    // Control levels: present in the typed chain, never the default, even when large.
    {
        using EK = pellic::ElementKind;
        const std::vector<pellic::ElementRect> raw = {
            {{100, 181, 900, 700}, EK::Document},  // large region
            {{110, 190, 500, 600}, EK::Pane},      // large region
            {{150, 200, 550, 600}, EK::Edit},      // 400x400 control: large but wheel-only
            {{200, 250, 300, 300}, EK::Text},      // 100x50 text control
        };
        const auto levels = pellic::BuildElementChainLevels(win, raw, virt, 120);
        ASSERT_EQ(levels.size(), size_t{5});
        ASSERT_TRUE(levels[0].kind == EK::Window && levels[0].mayBeDefault);
        ASSERT_TRUE(levels[1].kind == EK::Document && levels[1].mayBeDefault);
        ASSERT_TRUE(levels[2].kind == EK::Pane && levels[2].mayBeDefault);
        ASSERT_TRUE(levels[3].kind == EK::Edit && !levels[3].mayBeDefault);
        ASSERT_TRUE(levels[4].kind == EK::Text && !levels[4].mayBeDefault);
        const RECT paneRect{110, 190, 500, 600};
        const RECT editRect{150, 200, 500, 600};  // clipped to the pane on the right
        const RECT textRect{200, 250, 300, 300};
        // Over the text (or the edit alone) the default is still the pane.
        ASSERT_EQ(pellic::DefaultLevelsUp(levels, POINT{220, 270}), 2);
        { const RECT got = pellic::RectForLevelsUp(levels, pellic::DefaultLevelsUp(levels, POINT{220, 270})); ASSERT_TRUE(::EqualRect(&got, &paneRect) != FALSE); }
        ASSERT_EQ(pellic::DefaultLevelsUp(levels, POINT{400, 400}), 2);  // edit only -> pane
        ASSERT_EQ(pellic::DefaultLevelsUp(levels, POINT{700, 200}), 3);  // document only
        // Wheel-down reaches the edit, then the text.
        { const RECT got = pellic::RectForLevelsUp(levels, pellic::StepLevelsUp(2, 5, -1)); ASSERT_TRUE(::EqualRect(&got, &editRect) != FALSE); }
        { const RECT got = pellic::RectForLevelsUp(levels, pellic::StepLevelsUp(1, 5, -1)); ASSERT_TRUE(::EqualRect(&got, &textRect) != FALSE); }
        // InnermostLevelContaining sees the typed chain too.
        ASSERT_EQ(pellic::InnermostLevelContaining(levels, POINT{220, 270}), 4);
        ASSERT_EQ(pellic::InnermostLevelContaining(levels, POINT{400, 400}), 3);

        // A large control does not consume one of the three large-region slots: after
        // three large regions it is still kept, and the small element below it too.
        const std::vector<pellic::ElementRect> raw2 = {
            {{100, 181, 900, 700}, EK::Document},  // large region 1
            {{110, 190, 800, 690}, EK::Pane},      // large region 2
            {{120, 200, 700, 680}, EK::Group},     // large region 3
            {{150, 250, 650, 650}, EK::ComboBox},  // large control (500x400), kept past the cap
            {{200, 300, 300, 380}, EK::Button},    // small control below it, kept
            {{210, 310, 299, 370}, EK::Text},      // 89x60, kept (edges > 8 px inside the button)
        };
        const auto levels2 = pellic::BuildElementChainLevels(win, raw2, virt, 120);
        ASSERT_EQ(levels2.size(), size_t{7});
        ASSERT_TRUE(levels2[4].kind == EK::ComboBox && !levels2[4].mayBeDefault);
        ASSERT_TRUE(levels2[5].kind == EK::Button && !levels2[5].mayBeDefault);
        ASSERT_EQ(pellic::DefaultLevelsUp(levels2, POINT{250, 340}), 3);  // the group (index 3)
        // Degenerate controls (< 4 px on a side after clipping) are dropped.
        const auto levels3 = pellic::BuildElementChainLevels(
            win, {{{150, 150, 152, 400}, EK::Button}, {{150, 150, 400, 153}, EK::Edit},
                  {{150, 150, 153, 400}, EK::Pane}, {{160, 160, 400, 400}, EK::Button}}, virt, 120);
        ASSERT_EQ(levels3.size(), size_t{2});  // window + the one non-degenerate button
        ASSERT_TRUE(levels3[1].kind == EK::Button);
    }

    // Small elements off (snap_small_elements=0): the pre-8cef067 cut-off -- region kinds
    // only, both sides at least the DPI-scaled minimum, at most three levels below the
    // window. Small regions and every control drop out, so wheel-down stops at the
    // innermost large region; the default rectangle is the same as with small elements on.
    {
        using EK = pellic::ElementKind;
        const std::vector<pellic::ElementRect> raw = {
            {{100, 181, 900, 700}, EK::Document},  // large region 1 (800x519)
            {{110, 190, 500, 600}, EK::Pane},      // large region 2 (390x410)
            {{150, 200, 550, 600}, EK::Edit},      // large control (350x400 after clipping)
            {{160, 210, 480, 590}, EK::Group},     // large region 3 (320x380)
            {{200, 250, 280, 330}, EK::Pane},      // small region (80x80)
            {{210, 260, 270, 290}, EK::Button},    // small control (60x30)
        };
        const RECT groupRect{160, 210, 480, 590};
        const RECT buttonRect{210, 260, 270, 290};
        const auto levelsOn = pellic::BuildElementChainLevels(win, raw, virt, 120, true);
        ASSERT_EQ(levelsOn.size(), size_t{7});
        ASSERT_TRUE(levelsOn[3].kind == EK::Edit && !levelsOn[3].mayBeDefault);
        ASSERT_TRUE(levelsOn[6].kind == EK::Button && ::EqualRect(&levelsOn[6].rect, &buttonRect) != FALSE);

        const auto levelsOff = pellic::BuildElementChainLevels(win, raw, virt, 120, false);
        ASSERT_EQ(levelsOff.size(), size_t{4});  // window + the three large regions only
        ASSERT_TRUE(levelsOff[1].kind == EK::Document && levelsOff[1].mayBeDefault);
        ASSERT_TRUE(levelsOff[2].kind == EK::Pane && levelsOff[2].mayBeDefault);
        ASSERT_TRUE(levelsOff[3].kind == EK::Group && levelsOff[3].mayBeDefault);
        ASSERT_TRUE(::EqualRect(&levelsOff[3].rect, &groupRect) != FALSE);
        // Default over the button: the group in both modes (only the levelsUp numbering differs).
        const POINT onButton{240, 275};
        ASSERT_EQ(pellic::DefaultLevelsUp(levelsOff, onButton), 0);
        { const RECT got = pellic::RectForLevelsUp(levelsOff, pellic::DefaultLevelsUp(levelsOff, onButton)); ASSERT_TRUE(::EqualRect(&got, &groupRect) != FALSE); }
        { const RECT gotOn = pellic::RectForLevelsUp(levelsOn, pellic::DefaultLevelsUp(levelsOn, onButton)); const RECT gotOff = pellic::RectForLevelsUp(levelsOff, pellic::DefaultLevelsUp(levelsOff, onButton)); ASSERT_TRUE(::EqualRect(&gotOn, &gotOff) != FALSE); }
        // Over the tabs/toolbar (window only) the default is the window in both modes.
        { const RECT gotOn = pellic::RectForLevelsUp(levelsOn, pellic::DefaultLevelsUp(levelsOn, POINT{200, 120})); const RECT gotOff = pellic::RectForLevelsUp(levelsOff, pellic::DefaultLevelsUp(levelsOff, POINT{200, 120})); ASSERT_TRUE(::EqualRect(&gotOn, &win) != FALSE && ::EqualRect(&gotOff, &win) != FALSE); }
        // Wheel-down is clamped at the group when off; when on it walks group -> small -> button.
        ASSERT_EQ(pellic::StepLevelsUp(pellic::DefaultLevelsUp(levelsOff, onButton), static_cast<int>(levelsOff.size()), -1), 0);
        { const RECT got = pellic::RectForLevelsUp(levelsOff, 0); ASSERT_TRUE(::EqualRect(&got, &groupRect) != FALSE); }
        { const RECT got = pellic::RectForLevelsUp(levelsOn, pellic::StepLevelsUp(pellic::StepLevelsUp(pellic::DefaultLevelsUp(levelsOn, onButton), 7, -1), 7, -1)); ASSERT_TRUE(::EqualRect(&got, &buttonRect) != FALSE); }

        // The Other catch-all counted as a control, not a region, even before it had siblings.
        const std::vector<pellic::ElementRect> rawOther = {{{150, 150, 600, 600}, EK::Other}};
        ASSERT_EQ(pellic::BuildElementChainLevels(win, rawOther, virt, 120, false).size(), size_t{1});
        const auto otherOn = pellic::BuildElementChainLevels(win, rawOther, virt, 120, true);
        ASSERT_EQ(otherOn.size(), size_t{2});
        ASSERT_TRUE(otherOn[1].kind == EK::Other && !otherOn[1].mayBeDefault);

        // The cut-off uses the DPI-scaled minimum per side: 170 px wide is under 180 (150%)
        // but over 120 (100%).
        const std::vector<pellic::ElementRect> rawNarrow = {{{150, 150, 320, 600}, EK::Pane}};
        ASSERT_EQ(pellic::BuildElementChainLevels(win, rawNarrow, virt, pellic::MinElementSizePx(144), false).size(), size_t{1});
        const auto narrowOff = pellic::BuildElementChainLevels(win, rawNarrow, virt, pellic::MinElementSizePx(96), false);
        ASSERT_EQ(narrowOff.size(), size_t{2});
        ASSERT_TRUE(narrowOff[1].mayBeDefault);
        ASSERT_EQ(pellic::BuildElementChainLevels(win, rawNarrow, virt, pellic::MinElementSizePx(144), true).size(), size_t{2});

        // A fourth large region and the small region below it: on keeps the small tail under
        // the third large region, off stops at the third large region (the old total cap).
        const std::vector<pellic::ElementRect> rawCap = {
            {{100, 181, 900, 700}, EK::Document},
            {{110, 190, 800, 690}, EK::Pane},
            {{120, 200, 700, 680}, EK::Group},
            {{130, 210, 600, 670}, EK::Pane},   // large 4 -> skipped in both modes
            {{200, 300, 280, 380}, EK::Pane},   // small region below it (80x80)
        };
        const RECT large3{120, 200, 700, 680};
        const auto capOn = pellic::BuildElementChainLevels(win, rawCap, virt, 120, true);
        ASSERT_EQ(capOn.size(), size_t{5});
        ASSERT_TRUE(capOn[4].kind == EK::Pane && !capOn[4].mayBeDefault);
        const auto capOff = pellic::BuildElementChainLevels(win, rawCap, virt, 120, false);
        ASSERT_EQ(capOff.size(), size_t{4});
        ASSERT_TRUE(::EqualRect(&capOff[3].rect, &large3) != FALSE);
        { const RECT gotOn = pellic::RectForLevelsUp(capOn, pellic::DefaultLevelsUp(capOn, POINT{240, 340})); const RECT gotOff = pellic::RectForLevelsUp(capOff, pellic::DefaultLevelsUp(capOff, POINT{240, 340})); ASSERT_TRUE(::EqualRect(&gotOn, &large3) != FALSE && ::EqualRect(&gotOff, &large3) != FALSE); }

        // A persisted sticky size below the off cut-off (a 60x30 button chosen while small
        // elements were on) resolves to the closest allowed level: the group, not the button.
        const pellic::StickySizeTarget buttonTarget{true, 60, 30};
        { const RECT got = pellic::RectForLevelsUp(levelsOff, pellic::ResolveLevelsUp(levelsOff, onButton, false, 120, buttonTarget)); ASSERT_TRUE(::EqualRect(&got, &groupRect) != FALSE); }
        { const RECT got = pellic::RectForLevelsUp(levelsOn, pellic::ResolveLevelsUp(levelsOn, onButton, false, 120, buttonTarget)); ASSERT_TRUE(::EqualRect(&got, &buttonRect) != FALSE); }
        // Wheeling down (clamped at the default group) clears a stale small target; wheeling
        // up from the group remembers the pane size.
        pellic::StickySizeTarget offTarget = buttonTarget;
        pellic::UpdateStickyTargetAfterWheel(levelsOff, onButton, false, 120, 0, offTarget);
        ASSERT_TRUE(!offTarget.active);
        pellic::UpdateStickyTargetAfterWheel(levelsOff, onButton, false, 120, 1, offTarget);
        ASSERT_TRUE(offTarget.active && offTarget.width == 390 && offTarget.height == 410);

        // Sanitizing persisted targets: only active with both sides positive survives.
        ASSERT_TRUE(pellic::SanitizeStickySizeTarget(pellic::StickySizeTarget{true, 320, 200}).width == 320);
        ASSERT_TRUE(!pellic::SanitizeStickySizeTarget(pellic::StickySizeTarget{}).active);
        ASSERT_TRUE(!pellic::SanitizeStickySizeTarget(pellic::StickySizeTarget{false, 320, 200}).active);
        ASSERT_TRUE(!pellic::SanitizeStickySizeTarget(pellic::StickySizeTarget{true, 0, 200}).active);
        ASSERT_TRUE(!pellic::SanitizeStickySizeTarget(pellic::StickySizeTarget{true, 320, -1}).active);
    }

    // Sticky wheel size: 1 < 2 = 3 < 4 (2 and 3 are siblings inside 4). Wheeling onto 2
    // remembers its size; crossing the gap over 4 shows 4; reaching 3 snaps to 3.
    {
        const RECT four{0, 0, 1000, 800};        // 1000x800 = "4" (also the window here)
        const RECT two{100, 100, 400, 400};      // 300x300 = "2"
        const RECT one{150, 150, 350, 350};      // 200x200 = "1" inside 2
        const RECT three{500, 100, 800, 400};    // 300x300 = "3"
        const RECT oneIn3{550, 150, 650, 250};   // 100x100 child of 3
        const std::vector<RECT> chain2{four, two, one};
        const std::vector<RECT> chain3{four, three, oneIn3};
        const POINT ptOn2{200, 200};    // inside 1, 2 and 4
        const POINT ptGap{450, 200};    // inside 4 only (2 ends at 400, 3 starts at 500)
        const POINT ptOn3{600, 200};    // inside 1In3, 3 and 4

        pellic::StickySizeTarget target;
        ASSERT_TRUE(!target.active);
        // No target: exactly the default rule (innermost large level, else the window).
        ASSERT_EQ(pellic::ResolveLevelsUp(chain2, ptOn2, false, 120, target), 0);
        { const RECT got = pellic::RectForLevelsUp(chain2, pellic::ResolveLevelsUp(chain2, ptOn2, false, 120, target)); ASSERT_TRUE(::EqualRect(&got, &one) != FALSE); }

        // Wheel up from 1 onto 2: the target becomes the size of 2.
        const int def2 = pellic::DefaultLevelsUp(chain2, ptOn2, false, 120);
        const int lv2 = pellic::StepLevelsUp(def2, 3, 1);
        ASSERT_EQ(lv2, 1);
        { const RECT got = pellic::RectForLevelsUp(chain2, lv2); ASSERT_TRUE(::EqualRect(&got, &two) != FALSE); }
        pellic::UpdateStickyTargetAfterWheel(chain2, ptOn2, false, 120, lv2, target);
        ASSERT_TRUE(target.active && target.width == 300 && target.height == 300);

        // Crossing the gap over 4 with the old chain still in hand: only 4 contains the
        // cursor, so 4 (the closest available) is shown.
        ASSERT_EQ(pellic::ResolveLevelsUp(chain2, ptGap, false, 120, target), 2);
        { const RECT got = pellic::RectForLevelsUp(chain2, pellic::ResolveLevelsUp(chain2, ptGap, false, 120, target)); ASSERT_TRUE(::EqualRect(&got, &four) != FALSE); }
        // Same with the fresh probe chain for the gap point (window only).
        { const RECT got = pellic::RectForLevelsUp(std::vector<RECT>{four}, pellic::ResolveLevelsUp(std::vector<RECT>{four}, ptGap, false, 120, target)); ASSERT_TRUE(::EqualRect(&got, &four) != FALSE); }

        // Reaching 3 snaps to 3 with no wheel input (its size equals the target).
        ASSERT_EQ(pellic::ResolveLevelsUp(chain3, ptOn3, false, 120, target), 1);
        { const RECT got = pellic::RectForLevelsUp(chain3, pellic::ResolveLevelsUp(chain3, ptOn3, false, 120, target)); ASSERT_TRUE(::EqualRect(&got, &three) != FALSE); }

        // Wheeling again updates the target; wheeling back to the default at that point
        // (3 is the default over ptOn3) clears it, and the default rule applies again.
        const int def3 = pellic::DefaultLevelsUp(chain3, ptOn3, false, 120);
        ASSERT_EQ(def3, 1);
        const int lvUp = pellic::StepLevelsUp(def3, 3, 1);  // out to 4
        pellic::UpdateStickyTargetAfterWheel(chain3, ptOn3, false, 120, lvUp, target);
        ASSERT_TRUE(target.active && target.width == 1000 && target.height == 800);
        const int lvBack = pellic::StepLevelsUp(lvUp, 3, -1);  // back to 3 == the default
        pellic::UpdateStickyTargetAfterWheel(chain3, ptOn3, false, 120, lvBack, target);
        ASSERT_TRUE(!target.active);
        // Cleared: back on 2 the default (1) wins again, not the sticky size (2).
        { const RECT got = pellic::RectForLevelsUp(chain2, pellic::ResolveLevelsUp(chain2, ptOn2, false, 120, target)); ASSERT_TRUE(::EqualRect(&got, &one) != FALSE); }

        // Log-scale distance: 2x and 1/2x are equidistant; width and height weigh alike.
        ASSERT_TRUE(std::fabs(pellic::SizeLogDistance(200, 100, 100, 100) - std::log(2.0)) < 1e-12);
        ASSERT_TRUE(std::fabs(pellic::SizeLogDistance(200, 100, 100, 100) - pellic::SizeLogDistance(50, 100, 100, 100)) < 1e-12);
        ASSERT_TRUE(pellic::SizeLogDistance(200, 400, 100, 400) < pellic::SizeLogDistance(100, 100, 100, 400));

        // Tie-breaking prefers the inner level: 600x600 and 150x150 are both a factor 2
        // from the 300x300 target on each side.
        const std::vector<RECT> tieChain{{0, 0, 1200, 1200}, {100, 100, 700, 700}, {200, 200, 350, 350}};
        ASSERT_EQ(pellic::ClosestLevelsUpToSize(tieChain, POINT{250, 250}, 300, 300), 0);
        { const RECT got = pellic::RectForLevelsUp(tieChain, pellic::ClosestLevelsUpToSize(tieChain, POINT{250, 250}, 300, 300)); const RECT inner{200, 200, 350, 350}; ASSERT_TRUE(::EqualRect(&got, &inner) != FALSE); }

        // No level contains the point: closest is -1 and Resolve falls back to the default.
        ASSERT_EQ(pellic::ClosestLevelsUpToSize(chain2, POINT{5000, 5000}, 300, 300), -1);
        ASSERT_EQ(pellic::ClosestLevelsUpToSize(chain2, POINT{200, 200}, 0, 300), -1);
        pellic::StickySizeTarget anyTarget{true, 300, 300};
        ASSERT_EQ(pellic::ResolveLevelsUp(chain2, POINT{5000, 5000}, false, 120, anyTarget), 2);  // the window
    }

    // Sticky targets for the window and the display apply across windows and displays.
    {
        const RECT mon1{0, 0, 1920, 1080};
        const RECT win1{100, 100, 900, 700};    // 800x600
        const RECT pane1{150, 150, 500, 500};   // 350x350
        const std::vector<RECT> chainD{mon1, win1, pane1};
        const POINT pt{200, 200};
        pellic::StickySizeTarget target;
        ASSERT_EQ(pellic::DefaultLevelsUp(chainD, pt, true, 120), 0);  // the pane
        // Wheel up to the window, then to the display.
        pellic::UpdateStickyTargetAfterWheel(chainD, pt, true, 120, 1, target);
        ASSERT_TRUE(target.active && target.width == 800 && target.height == 600);
        pellic::UpdateStickyTargetAfterWheel(chainD, pt, true, 120, 2, target);
        ASSERT_TRUE(target.active && target.width == 1920 && target.height == 1080);
        // Wheeling back down onto the default (the pane) clears it.
        pellic::UpdateStickyTargetAfterWheel(chainD, pt, true, 120, 1, target);
        pellic::UpdateStickyTargetAfterWheel(chainD, pt, true, 120, 0, target);
        ASSERT_TRUE(!target.active);

        // On a second monitor / in another window, a display-size target selects the
        // (new) display level, a window-size target selects that window.
        const RECT mon2{1920, 0, 3840, 1080};
        const RECT win2{2000, 100, 3000, 800};    // 1000x700
        const RECT pane2{2100, 200, 2600, 600};   // 500x400
        const std::vector<RECT> chainOther{mon2, win2, pane2};
        const POINT pt2{2200, 300};
        const pellic::StickySizeTarget displayTarget = pellic::StickyTargetForRect(mon1);
        ASSERT_TRUE(displayTarget.active);
        ASSERT_EQ(pellic::ResolveLevelsUp(chainOther, pt2, true, 120, displayTarget), 2);
        { const RECT got = pellic::RectForLevelsUp(chainOther, pellic::ResolveLevelsUp(chainOther, pt2, true, 120, displayTarget)); ASSERT_TRUE(::EqualRect(&got, &mon2) != FALSE); }
        const pellic::StickySizeTarget windowTarget = pellic::StickyTargetForRect(win1);
        ASSERT_EQ(pellic::ResolveLevelsUp(chainOther, pt2, true, 120, windowTarget), 1);
        { const RECT got = pellic::RectForLevelsUp(chainOther, pellic::ResolveLevelsUp(chainOther, pt2, true, 120, windowTarget)); ASSERT_TRUE(::EqualRect(&got, &win2) != FALSE); }
        // Without a target the other window shows its default (the pane).
        const pellic::StickySizeTarget none;
        ASSERT_EQ(pellic::ResolveLevelsUp(chainOther, pt2, true, 120, none), 0);
        { const RECT got = pellic::RectForLevelsUp(chainOther, pellic::ResolveLevelsUp(chainOther, pt2, true, 120, none)); ASSERT_TRUE(::EqualRect(&got, &pane2) != FALSE); }
        // An empty target rect stays inactive.
        ASSERT_TRUE(!pellic::StickyTargetForRect(RECT{}).active);
    }

    // Sticky window target: wheeling onto the Window level remembers "window", not a
    // size, so every later point selects that chain's Window level -- even where an
    // inner region matches the first window's size exactly (the size trap).
    {
        using EK = pellic::ElementKind;
        const RECT virtBig{0, 0, 4000, 2000};
        const RECT mon1{0, 0, 1920, 1080};
        const RECT win1{100, 100, 1100, 800};     // 1000x700
        const RECT pane1{150, 150, 950, 700};     // 800x550, large region
        const RECT btn1{200, 200, 300, 240};      // 100x40 control
        const std::vector<pellic::ElementRect> raw1 = {{pane1, EK::Pane}, {btn1, EK::Button}};
        const pellic::ElementChain chain1 = pellic::WithDisplayLevel(
            pellic::BuildElementChainLevels(win1, raw1, virt, 120, true), mon1, virt);
        ASSERT_EQ(chain1.size(), size_t{4});  // display, window, pane, button
        const POINT pt1{250, 220};            // on the button; default is the pane
        ASSERT_EQ(pellic::DefaultLevelsUp(chain1, pt1, true, 120), 1);

        // Wheel up onto the window: a window target (size kept informationally).
        pellic::StickySizeTarget target;
        pellic::UpdateStickyTargetAfterWheel(chain1, pt1, true, 120, 2, target);
        ASSERT_TRUE(target.active);
        ASSERT_TRUE(target.kind == pellic::StickyTargetKind::Window);
        ASSERT_EQ(target.width, 1000);
        ASSERT_EQ(target.height, 700);
        // Wheel up again onto the display: a size target again, as before.
        pellic::UpdateStickyTargetAfterWheel(chain1, pt1, true, 120, 3, target);
        ASSERT_TRUE(target.active);
        ASSERT_TRUE(target.kind == pellic::StickyTargetKind::Size);
        ASSERT_EQ(target.width, 1920);
        // Wheel back down onto the window: window target again.
        pellic::UpdateStickyTargetAfterWheel(chain1, pt1, true, 120, 2, target);
        ASSERT_TRUE(target.kind == pellic::StickyTargetKind::Window);
        const pellic::StickySizeTarget windowTarget = target;

        // Another, larger window whose pane is exactly the first window's size: a size
        // target would snap to the pane, the window target must select the window.
        const RECT mon2{1920, 0, 3840, 1080};
        const RECT win2{2000, 100, 3600, 1000};   // 1600x900
        const RECT pane2{2100, 200, 3100, 900};   // 1000x700, exactly win1's size
        const RECT btn2{2200, 300, 2300, 340};
        const std::vector<pellic::ElementRect> raw2 = {{pane2, EK::Pane}, {btn2, EK::Button}};
        const pellic::ElementChain chain2 = pellic::WithDisplayLevel(
            pellic::BuildElementChainLevels(win2, raw2, virtBig, 120, true), mon2, virtBig);
        ASSERT_EQ(chain2.size(), size_t{4});
        const POINT pt2{2250, 320};
        const pellic::StickySizeTarget sizeTrap = pellic::StickyTargetForRect(win1);
        ASSERT_EQ(pellic::ResolveLevelsUp(chain2, pt2, true, 120, sizeTrap), 1);  // the pane (exact size)
        ASSERT_EQ(pellic::ResolveLevelsUp(chain2, pt2, true, 120, windowTarget), 2);
        { const RECT got = pellic::RectForLevelsUp(chain2, pellic::ResolveLevelsUp(chain2, pt2, true, 120, windowTarget)); ASSERT_TRUE(::EqualRect(&got, &win2) != FALSE); }

        // Wheeling down onto a default below the window (the pane) clears it, but
        // landing on the window level keeps window mode even where the window IS the
        // default (one step below the display is always the window, e.g. a taskbar).
        pellic::StickySizeTarget clearing = windowTarget;
        pellic::UpdateStickyTargetAfterWheel(chain2, pt2, true, 120,
                                             pellic::DefaultLevelsUp(chain2, pt2, true, 120), clearing);
        ASSERT_TRUE(!clearing.active);
        const POINT ptToolbar{3400, 950};  // in win2, outside pane2: default is the window
        ASSERT_EQ(pellic::DefaultLevelsUp(chain2, ptToolbar, true, 120), 2);
        pellic::StickySizeTarget fromDisplay = pellic::StickyTargetForRect(mon2);
        pellic::UpdateStickyTargetAfterWheel(chain2, ptToolbar, true, 120, 2, fromDisplay);
        ASSERT_TRUE(fromDisplay.active && fromDisplay.kind == pellic::StickyTargetKind::Window);
        const pellic::ElementChain taskbarChain = pellic::WithDisplayLevel(
            pellic::ElementChain{{RECT{1920, 1040, 3840, 1080}, EK::Window, true}}, mon2, virtBig);
        const POINT ptTaskbar{2500, 1060};
        pellic::StickySizeTarget taskbarTarget = pellic::StickyTargetForRect(mon2);
        pellic::UpdateStickyTargetAfterWheel(taskbarChain, ptTaskbar, true, 120, 0, taskbarTarget);
        ASSERT_TRUE(taskbarTarget.active && taskbarTarget.kind == pellic::StickyTargetKind::Window);
        const std::vector<RECT> taskbarRects = {mon2, RECT{1920, 1040, 3840, 1080}};
        pellic::StickySizeTarget taskbarRectTarget = pellic::StickyTargetForRect(mon2);
        pellic::UpdateStickyTargetAfterWheel(taskbarRects, ptTaskbar, true, 120, 0, taskbarRectTarget);
        ASSERT_TRUE(taskbarRectTarget.active && taskbarRectTarget.kind == pellic::StickyTargetKind::Window);

        // Levels below the window keep size targets: wheel down to the button from the
        // pane default, and down to the pane where the window is the default.
        pellic::UpdateStickyTargetAfterWheel(chain1, pt1, true, 120, 0, target);
        ASSERT_TRUE(target.active);
        ASSERT_TRUE(target.kind == pellic::StickyTargetKind::Size);
        ASSERT_EQ(target.width, 100);
        ASSERT_EQ(target.height, 40);
        const POINT ptBare{1050, 750};  // in win1, outside pane1: default is the window
        pellic::UpdateStickyTargetAfterWheel(chain1, ptBare, true, 120, 1, target);
        ASSERT_TRUE(target.active);
        ASSERT_TRUE(target.kind == pellic::StickyTargetKind::Size);
        ASSERT_EQ(target.width, 800);
        ASSERT_EQ(target.height, 550);

        // Fallbacks: a display-only chain and a point outside the window level resolve
        // exactly like the default rule.
        const pellic::ElementChain displayOnly{{mon1, EK::Display, false}};
        ASSERT_EQ(pellic::ResolveLevelsUp(displayOnly, pt1, true, 120, windowTarget),
                  pellic::DefaultLevelsUp(displayOnly, pt1, true, 120));
        const POINT ptOutsideWin{3700, 1000};  // in mon2, outside win2
        ASSERT_EQ(pellic::ResolveLevelsUp(chain2, ptOutsideWin, true, 120, windowTarget),
                  pellic::DefaultLevelsUp(chain2, ptOutsideWin, true, 120));

        // Window-only chain (snap_regions off shape) and small-elements-off chain:
        // the window target still selects the window level, and wheeling onto it in
        // the small-off chain sets a window target.
        const pellic::ElementChain winOnly = pellic::WithDisplayLevel(
            pellic::ElementChain{{win2, EK::Window, true}}, mon2, virtBig);
        ASSERT_EQ(pellic::ResolveLevelsUp(winOnly, pt2, true, 120, windowTarget), 0);  // innermost = the window
        { const RECT got = pellic::RectForLevelsUp(winOnly, pellic::ResolveLevelsUp(winOnly, pt2, true, 120, windowTarget)); ASSERT_TRUE(::EqualRect(&got, &win2) != FALSE); }
        const pellic::ElementChain smallOff = pellic::WithDisplayLevel(
            pellic::BuildElementChainLevels(win2, raw2, virtBig, 120, false), mon2, virtBig);
        ASSERT_EQ(smallOff.size(), size_t{3});  // display, window, pane (button cut off)
        ASSERT_EQ(pellic::ResolveLevelsUp(smallOff, pt2, true, 120, windowTarget), 1);
        pellic::StickySizeTarget smallOffTarget;
        pellic::UpdateStickyTargetAfterWheel(smallOff, pt2, true, 120, 1, smallOffTarget);
        ASSERT_TRUE(smallOffTarget.active);
        ASSERT_TRUE(smallOffTarget.kind == pellic::StickyTargetKind::Window);

        // Rectangle-only chains: the window level is the position below the display,
        // and wheeling onto it sets a window target there too.
        const std::vector<RECT> rectChain1{mon1, win1, pane1};
        pellic::StickySizeTarget rectTarget;
        pellic::UpdateStickyTargetAfterWheel(rectChain1, pt1, true, 120, 1, rectTarget);
        ASSERT_TRUE(rectTarget.active);
        ASSERT_TRUE(rectTarget.kind == pellic::StickyTargetKind::Window);
        const std::vector<RECT> rectChain2{mon2, win2, pane2};
        ASSERT_EQ(pellic::ResolveLevelsUp(rectChain2, pt2, true, 120, rectTarget), 1);
        { const RECT got = pellic::RectForLevelsUp(rectChain2, pellic::ResolveLevelsUp(rectChain2, pt2, true, 120, rectTarget)); ASSERT_TRUE(::EqualRect(&got, &win2) != FALSE); }
        ASSERT_EQ(pellic::ResolveLevelsUp(rectChain2, ptOutsideWin, true, 120, rectTarget),
                  pellic::DefaultLevelsUp(rectChain2, ptOutsideWin, true, 120));

        // Sanitizing: a window target needs no size (garbage sides drop to 0), an
        // inactive one drops entirely.
        { const auto got = pellic::SanitizeStickySizeTarget(pellic::StickySizeTarget{true, 0, 0, pellic::StickyTargetKind::Window});
          ASSERT_TRUE(got.active && got.kind == pellic::StickyTargetKind::Window); }
        { const auto got = pellic::SanitizeStickySizeTarget(pellic::StickySizeTarget{true, -5, -1, pellic::StickyTargetKind::Window});
          ASSERT_TRUE(got.active && got.width == 0 && got.height == 0); }
        ASSERT_TRUE(!pellic::SanitizeStickySizeTarget(pellic::StickySizeTarget{false, 0, 0, pellic::StickyTargetKind::Window}).active);
    }

    // Snapshot anchor: innermost region, its parent when the chain ends at the region,
    // or the window (-1) when there is no region below it.
    {
        using EK = pellic::ElementKind;
        const std::vector<pellic::ElementRect> none;
        ASSERT_EQ(pellic::SnapshotAnchorIndex(none), -1);
        const std::vector<pellic::ElementRect> justButton{{{0, 0, 80, 40}, EK::Button}};
        ASSERT_EQ(pellic::SnapshotAnchorIndex(justButton), -1);
        const std::vector<pellic::ElementRect> justRegion{{{0, 0, 300, 200}, EK::Pane}};
        ASSERT_EQ(pellic::SnapshotAnchorIndex(justRegion), -1);
        const std::vector<pellic::ElementRect> regionLeaf{{{0, 0, 900, 700}, EK::Document}, {{10, 10, 400, 400}, EK::Pane}};
        ASSERT_EQ(pellic::SnapshotAnchorIndex(regionLeaf), 0);  // ends at the region: anchor at its parent
        const std::vector<pellic::ElementRect> buttonLeaf{{{0, 0, 900, 700}, EK::Document}, {{10, 10, 400, 400}, EK::Pane}, {{20, 20, 100, 60}, EK::Button}};
        ASSERT_EQ(pellic::SnapshotAnchorIndex(buttonLeaf), 1);  // control leaf: anchor is its region
        const std::vector<pellic::ElementRect> listShape{{{0, 0, 900, 700}, EK::List}, {{10, 10, 800, 40}, EK::ListItem}, {{12, 12, 200, 38}, EK::Text}};
        ASSERT_EQ(pellic::SnapshotAnchorIndex(listShape), 0);
        // MSAA duplicate pair: the button's client level is a Pane with the button's own
        // rectangle; the anchor must climb to the containing pane, not the duplicate.
        const std::vector<pellic::ElementRect> dupPair{
            {{0, 0, 900, 700}, EK::Window}, {{10, 10, 500, 500}, EK::Pane},
            {{20, 20, 120, 60}, EK::Pane}, {{20, 20, 120, 60}, EK::Button}};
        ASSERT_EQ(pellic::SnapshotAnchorIndex(dupPair), 1);
        // Duplicate pair under only the window level: the anchor climbs to it.
        const std::vector<pellic::ElementRect> dupWindow{
            {{0, 0, 900, 700}, EK::Window}, {{20, 20, 120, 60}, EK::Pane}, {{20, 20, 120, 60}, EK::Button}};
        ASSERT_EQ(pellic::SnapshotAnchorIndex(dupWindow), 0);
    }

    // Snapshot hit-testing and chain building: siblings inside the anchor resolve locally,
    // the deepest entry wins, and a sticky size picks the same-sized sibling with no probe.
    {
        using EK = pellic::ElementKind;
        using SR = pellic::SnapshotEntry;
        const RECT pane{110, 190, 500, 600};       // anchor (large region)
        const RECT btnA{130, 210, 210, 240};       // 80x30 sibling A
        const RECT btnB{300, 210, 380, 240};       // 80x30 sibling B
        const RECT textB{310, 218, 370, 232};      // text inside B
        const RECT wide{120, 300, 490, 340};       // shallower, larger entry also containing its points
        pellic::ElementSnapshot snap;
        snap.anchorPath = {{{100, 181, 900, 700}, EK::Document}, {pane, EK::Pane}};
        snap.entries = {
            {pane, EK::Pane, -1},
            {btnA, EK::Button, 0},
            {btnB, EK::Button, 0},
            {textB, EK::Text, 2},
            {wide, EK::Pane, 0},
            {RECT{125, 305, 215, 335}, EK::Button, 4},  // 90x30 button inside the wide entry
        };
        const POINT onA{170, 225};
        const POINT onB{340, 225};     // inside textB too
        const POINT onBOnly{305, 215}; // inside btnB only
        const POINT onGap{250, 400};   // inside the anchor, on no child
        const POINT onWideBtn{170, 320};
        const POINT outside{50, 50};
        ASSERT_EQ(pellic::FindSnapshotEntryAt(snap, onA), 1);
        ASSERT_EQ(pellic::FindSnapshotEntryAt(snap, onB), 3);      // deepest wins over btnB
        ASSERT_EQ(pellic::FindSnapshotEntryAt(snap, onBOnly), 2);
        ASSERT_EQ(pellic::FindSnapshotEntryAt(snap, onWideBtn), 5); // deeper beats the wide entry
        ASSERT_EQ(pellic::FindSnapshotEntryAt(snap, onGap), -1);
        ASSERT_EQ(pellic::FindSnapshotEntryAt(snap, outside), -1);

        // Chain for B: window -> document -> pane -> button B -> text (builder rules apply).
        const auto chainB = pellic::BuildElementChainFromSnapshot(win, snap, onB, virt, 120);
        ASSERT_EQ(chainB.size(), size_t{5});
        ASSERT_TRUE(chainB[1].kind == EK::Document && chainB[1].mayBeDefault);
        ASSERT_TRUE(chainB[2].kind == EK::Pane && chainB[2].mayBeDefault);
        ASSERT_TRUE(chainB[3].kind == EK::Button && !chainB[3].mayBeDefault);
        ASSERT_TRUE(::EqualRect(&chainB[3].rect, &btnB) != FALSE);
        ASSERT_TRUE(chainB[4].kind == EK::Text && ::EqualRect(&chainB[4].rect, &textB) != FALSE);
        // Default over B is still the pane (controls are wheel-down only)...
        ASSERT_EQ(pellic::DefaultLevelsUp(chainB, onB), 2);
        // ...but a sticky target sized like sibling A snaps straight onto B (and its text
        // level is not closer), exactly the cached-chain resolution the overlay applies.
        const pellic::StickySizeTarget sizeA = pellic::StickyTargetForRect(btnA);
        ASSERT_EQ(pellic::ClosestLevelsUpToSize(chainB, onB, sizeA.width, sizeA.height), 1);
        { const RECT got = pellic::RectForLevelsUp(chainB, pellic::ClosestLevelsUpToSize(chainB, onB, sizeA.width, sizeA.height)); ASSERT_TRUE(::EqualRect(&got, &btnB) != FALSE); }
        ASSERT_EQ(pellic::ResolveLevelsUp(chainB, onB, false, 120, sizeA), 1);
        // A window target resolves on the snapshot chain too (the TryApplySnapshot path):
        // the chain's Window level wins over the same-sized sibling button.
        { const pellic::StickySizeTarget winTarget{true, 0, 0, pellic::StickyTargetKind::Window};
          ASSERT_EQ(pellic::ResolveLevelsUp(chainB, onB, false, 120, winTarget), 4);
          { const RECT got = pellic::RectForLevelsUp(chainB, pellic::ResolveLevelsUp(chainB, onB, false, 120, winTarget)); ASSERT_TRUE(::EqualRect(&got, &win) != FALSE); }
          pellic::StickySizeTarget wheeled;
          pellic::UpdateStickyTargetAfterWheel(chainB, onB, false, 120, 4, wheeled);
          ASSERT_TRUE(wheeled.active && wheeled.kind == pellic::StickyTargetKind::Window); }
        // With small elements off the snapshot chain stops at the anchor pane: the button
        // and text entries drop out, and a sticky button-size target resolves to the pane
        // (the closest allowed level) instead of snapping onto the sibling button.
        const auto chainSnapOff = pellic::BuildElementChainFromSnapshot(win, snap, onB, virt, 120, false);
        ASSERT_EQ(chainSnapOff.size(), size_t{3});
        ASSERT_TRUE(chainSnapOff[2].kind == EK::Pane && chainSnapOff[2].mayBeDefault);
        ASSERT_TRUE(::EqualRect(&chainSnapOff[2].rect, &pane) != FALSE);
        { const RECT got = pellic::RectForLevelsUp(chainSnapOff, pellic::ResolveLevelsUp(chainSnapOff, onB, false, 120, sizeA)); ASSERT_TRUE(::EqualRect(&got, &pane) != FALSE); }
        // Same through the small wide region entry: off keeps only window -> document -> pane.
        const auto chainWideOff = pellic::BuildElementChainFromSnapshot(win, snap, onWideBtn, virt, 120, false);
        ASSERT_EQ(chainWideOff.size(), size_t{3});
        ASSERT_TRUE(::EqualRect(&chainWideOff.back().rect, &pane) != FALSE);
        // No entry below the anchor at the gap/outside points: no provisional chain.
        ASSERT_TRUE(pellic::BuildElementChainFromSnapshot(win, snap, onGap, virt, 120).empty());
        ASSERT_TRUE(pellic::BuildElementChainFromSnapshot(win, snap, outside, virt, 120).empty());

        // Window anchor (empty anchor path): children hang directly below the window level.
        pellic::ElementSnapshot winSnap;
        winSnap.entries = {{win, EK::Window, -1}, {btnA, EK::Button, 0}, {btnB, EK::Button, 0}};
        const auto winChain = pellic::BuildElementChainFromSnapshot(win, winSnap, onBOnly, virt, 120);
        ASSERT_EQ(winChain.size(), size_t{2});
        ASSERT_TRUE(winChain[0].kind == EK::Window && ::EqualRect(&winChain[1].rect, &btnB) != FALSE);

        // Malformed snapshots never resolve: empty, non-parentless anchor, a parent that
        // is not earlier than its child, and an unknown-kind entry on the winning path.
        pellic::ElementSnapshot empty;
        ASSERT_EQ(pellic::FindSnapshotEntryAt(empty, onA), -1);
        pellic::ElementSnapshot badAnchor = snap;
        badAnchor.entries[0].parent = 0;
        ASSERT_EQ(pellic::FindSnapshotEntryAt(badAnchor, onA), -1);
        pellic::ElementSnapshot badParent = snap;
        badParent.entries[2].parent = 2;
        ASSERT_EQ(pellic::FindSnapshotEntryAt(badParent, onA), -1);
        pellic::ElementSnapshot badKind = snap;
        badKind.entries[1].kind = EK::Unknown;
        ASSERT_EQ(pellic::FindSnapshotEntryAt(badKind, onA), -1);
        ASSERT_TRUE(pellic::BuildElementChainFromSnapshot(win, badKind, onA, virt, 120).empty());

        // A sibling within the near-duplicate band of the anchor is dropped by the builder,
        // leaving the anchor chain (window -> document -> pane) rather than a sliver level.
        pellic::ElementSnapshot dupSnap = snap;
        dupSnap.entries[1] = SR{RECT{112, 192, 498, 598}, EK::Button, 0};
        const auto dupChain = pellic::BuildElementChainFromSnapshot(win, dupSnap, POINT{200, 250}, virt, 120);
        ASSERT_EQ(dupChain.size(), size_t{3});
    }

    // Prefetch ordering: nearest window first (stable for ties), taskbars, HWND-less
    // and empty entries and the already-answered window are skipped.
    {
        const HWND hA = reinterpret_cast<HWND>(0xA1);
        const HWND hB = reinterpret_cast<HWND>(0xB2);
        const HWND hC = reinterpret_cast<HWND>(0xC3);
        const HWND hD = reinterpret_cast<HWND>(0xD4);
        const POINT cursor{100, 100};
        ASSERT_EQ(pellic::DistanceSqPointToRect(cursor, RECT{50, 50, 200, 200}), 0LL);  // inside
        ASSERT_EQ(pellic::DistanceSqPointToRect(cursor, RECT{150, 100, 300, 200}), 2500LL);  // 50 px right
        const std::vector<pellic::WindowSnapRect> windows = {
            {hA, RECT{1000, 1000, 1200, 1200}},                    // far
            {hC, RECT{500, 100, 700, 300}},                        // 400 px right
            {hB, RECT{150, 100, 300, 200}},                        // 50 px right
            {hD, RECT{0, 1050, 200, 1200}, true},                  // taskbar: skipped
            {nullptr, RECT{120, 100, 200, 200}},                  // no HWND: skipped
            {hD, RECT{10, 10, 10, 10}},                            // empty rect: skipped
        };
        const auto ordered = pellic::OrderPrefetchWindows(windows, cursor, hA);
        ASSERT_EQ(ordered.size(), size_t{2});
        ASSERT_TRUE(ordered[0].hwnd == hB);
        ASSERT_TRUE(ordered[1].hwnd == hC);
        // Ties keep the input (z-) order.
        const std::vector<pellic::WindowSnapRect> ties = {
            {hB, RECT{200, 100, 300, 200}},
            {hC, RECT{-100, 100, 0, 200}},
        };
        const auto tieOrdered = pellic::OrderPrefetchWindows(ties, cursor, nullptr);
        ASSERT_EQ(tieOrdered.size(), size_t{2});
        ASSERT_TRUE(tieOrdered[0].hwnd == hB && tieOrdered[1].hwnd == hC);
        // The work list is capped even with more eligible windows than the cap.
        std::vector<pellic::WindowSnapRect> many;
        for (int i = 0; i < 40; ++i) {
            many.push_back({reinterpret_cast<HWND>(static_cast<uintptr_t>(0x1000 + i)),
                            RECT{200 + i * 10, 100, 260 + i * 10, 200}});
        }
        ASSERT_EQ(pellic::OrderPrefetchWindows(many, cursor, nullptr).size(),
                  pellic::kMaxPrefetchedWindows);
    }

    // The window the cursor is in leads the work list (and is not excluded) whatever its
    // distance; the rest stays nearest-first.
    {
        const HWND hCur = reinterpret_cast<HWND>(0xA1);
        const HWND hNear = reinterpret_cast<HWND>(0xB2);
        const HWND hFar = reinterpret_cast<HWND>(0xC3);
        const POINT cursor{100, 100};
        const std::vector<pellic::WindowSnapRect> windows = {
            {hFar, RECT{900, 100, 1000, 200}},
            {hNear, RECT{150, 100, 300, 200}},
            {hCur, RECT{0, 0, 1200, 1000}},  // contains the cursor, but a huge window
        };
        const auto ordered = pellic::OrderPrefetchWindows(windows, cursor, nullptr, hCur);
        ASSERT_EQ(ordered.size(), size_t{3});
        ASSERT_TRUE(ordered[0].hwnd == hCur && ordered[1].hwnd == hNear && ordered[2].hwnd == hFar);
        // Without a first window the distance (0 for the containing window) still decides.
        const auto plain = pellic::OrderPrefetchWindows(windows, cursor, nullptr);
        ASSERT_TRUE(plain[0].hwnd == hCur);
        // A first window that is not in the list changes nothing.
        const auto missing = pellic::OrderPrefetchWindows(windows, cursor, nullptr, reinterpret_cast<HWND>(0x77));
        ASSERT_TRUE(missing[0].hwnd == hCur && missing[1].hwnd == hNear);
        // Excluded wins over first (the legacy "skip the answered window" call).
        const auto excl = pellic::OrderPrefetchWindows(windows, cursor, hCur, hCur);
        ASSERT_EQ(excl.size(), size_t{2});
    }

    // Occlusion filter: windows completely covered by the ones above them in z-order are
    // dropped; partly visible ones (an L-shaped remainder, a strip, a region covered only by
    // several windows together vs one) stay. Front-to-back order, taskbars occlude too.
    {
        const RECT screenVirt{0, 0, 1000, 800};
        const HWND h1 = reinterpret_cast<HWND>(0x11);
        const HWND h2 = reinterpret_cast<HWND>(0x12);
        const HWND h3 = reinterpret_cast<HWND>(0x13);
        const HWND h4 = reinterpret_cast<HWND>(0x14);
        const HWND h5 = reinterpret_cast<HWND>(0x15);
        const HWND h6 = reinterpret_cast<HWND>(0x16);
        const std::vector<pellic::WindowSnapRect> windows = {
            {h1, RECT{0, 0, 1000, 800}},     // fullscreen on top: everything below is hidden...
            {h2, RECT{100, 100, 400, 400}},  // ...covered by h1 alone
            {h3, RECT{0, 0, 10, 10}},        // ...also covered
        };
        const auto onlyTop = pellic::FilterOccludedWindows(windows, screenVirt);
        ASSERT_EQ(onlyTop.size(), size_t{1});
        ASSERT_TRUE(onlyTop[0].hwnd == h1);

        const std::vector<pellic::WindowSnapRect> mixed = {
            {h1, RECT{0, 0, 500, 800}},      // left half
            {h2, RECT{500, 0, 1000, 400}},   // top-right quarter
            {h3, RECT{100, 100, 900, 300}},  // under h1+h2 except nothing? (x 500..900,y 300 edge)
            {h4, RECT{0, 0, 1000, 800}},     // behind: bottom-right quarter still visible
            {h5, RECT{600, 100, 900, 350}},  // inside h2 + slice of bottom-right? y 350 > 400? no: covered by h2 alone
            {h6, RECT{-500, -500, -100, -100}},  // off the virtual screen: invisible
        };
        const auto filtered = pellic::FilterOccludedWindows(mixed, screenVirt);
        // h3 spans y 100..300: x<500 is h1, x>=500 is h2 (y<400): fully covered by h1+h2 together.
        // h5 (y 100..350) is inside h2 (y 0..400). h6 is outside the virtual rect.
        ASSERT_EQ(filtered.size(), size_t{3});
        ASSERT_TRUE(filtered[0].hwnd == h1 && filtered[1].hwnd == h2 && filtered[2].hwnd == h4);

        // A window that sticks out by one pixel stays; a taskbar occludes and is itself kept.
        const std::vector<pellic::WindowSnapRect> edge = {
            {h1, RECT{0, 760, 1000, 800}, true},  // taskbar strip
            {h2, RECT{0, 0, 1000, 760}},          // exactly the rest: visible
            {h3, RECT{0, 0, 1000, 800}},          // covered by taskbar + h2 together
            {h4, RECT{0, 0, 1000, 801}},          // one pixel row beyond the virtual rect: covered
            {h5, RECT{-1, 0, 5, 20}},             // left strip of 1px outside: still covered
        };
        const auto edged = pellic::FilterOccludedWindows(edge, screenVirt);
        ASSERT_EQ(edged.size(), size_t{2});
        ASSERT_TRUE(edged[0].hwnd == h1 && edged[1].hwnd == h2);
        // Empty input and empty rects.
        ASSERT_TRUE(pellic::FilterOccludedWindows({}, screenVirt).empty());
        const std::vector<pellic::WindowSnapRect> emptyRect = {{h1, RECT{5, 5, 5, 50}}};
        ASSERT_TRUE(pellic::FilterOccludedWindows(emptyRect, screenVirt).empty());
    }

    // Partial (frontier) snapshots never resolve a point whose answer is unknown: an
    // unexpanded container containing the point makes it a miss, a complete sibling branch
    // still resolves, and a non-frontier snapshot behaves exactly as before.
    {
        using EK = pellic::ElementKind;
        const RECT winRect{0, 0, 800, 600};
        const RECT leftPane{0, 100, 400, 600};
        const RECT rightPane{400, 100, 800, 600};
        const RECT rightBtn{450, 150, 520, 180};
        pellic::ElementSnapshot snap;
        snap.entries = {
            {winRect, EK::Window, -1},
            {leftPane, EK::Pane, 0},
            {rightPane, EK::Pane, 0},
            {rightBtn, EK::Button, 2},
        };
        // Complete: right-pane points resolve to the pane / the button.
        ASSERT_EQ(pellic::FindSnapshotEntryAt(snap, POINT{600, 300}), 2);
        ASSERT_EQ(pellic::FindSnapshotEntryAt(snap, POINT{470, 160}), 3);
        // Partial: the right pane was queued but not expanded yet. Everything inside it is a
        // miss, including the point over the button found early (the pane's unknown children
        // could be as deep and smaller); the other branch stays resolvable.
        snap.entries[2].frontier = true;
        ASSERT_EQ(pellic::FindSnapshotEntryAt(snap, POINT{600, 300}), -1);
        ASSERT_EQ(pellic::FindSnapshotEntryAt(snap, POINT{470, 160}), -1);
        ASSERT_EQ(pellic::FindSnapshotEntryAt(snap, POINT{100, 300}), 1);
        ASSERT_TRUE(pellic::BuildElementChainFromSnapshot(winRect, snap, POINT{600, 300}, winRect).empty());
        ASSERT_EQ(pellic::BuildElementChainFromSnapshot(winRect, snap, POINT{100, 300}, winRect).size(), size_t{2});
        // A frontier on the left pane instead: its points miss, the right branch resolves.
        snap.entries[2].frontier = false;
        snap.entries[1].frontier = true;
        ASSERT_EQ(pellic::FindSnapshotEntryAt(snap, POINT{100, 300}), -1);
        ASSERT_EQ(pellic::FindSnapshotEntryAt(snap, POINT{600, 300}), 2);
        // The cache stores partial snapshots like any other and replaces them when complete.
        pellic::PrefetchSnapshotCache cache;
        const HWND hWin = reinterpret_cast<HWND>(0xE7);
        ASSERT_TRUE(cache.Put(hWin, winRect, snap));
        ASSERT_TRUE(cache.BuildChain(hWin, POINT{100, 300}, winRect, 120, true).empty());
        snap.entries[1].frontier = false;
        ASSERT_TRUE(cache.Put(hWin, winRect, snap));
        ASSERT_EQ(cache.WindowCount(), size_t{1});
        ASSERT_EQ(cache.BuildChain(hWin, POINT{100, 300}, winRect, 120, true).size(), size_t{2});
    }

    // Prefetch cache: whole-window snapshots resolve any covered point (with the
    // small-elements cut-off), misses stay empty, and every cap rejects cleanly.
    {
        using EK = pellic::ElementKind;
        const HWND hWin = reinterpret_cast<HWND>(0xE5);
        const RECT winRect{100, 100, 900, 700};
        const RECT paneRect{100, 180, 700, 700};
        const RECT btnRect{300, 210, 380, 240};
        pellic::ElementSnapshot snap;
        snap.entries = {
            {winRect, EK::Window, -1},
            {paneRect, EK::Pane, 0},
            {btnRect, EK::Button, 1},
        };
        pellic::PrefetchSnapshotCache cache;
        ASSERT_TRUE(cache.Put(hWin, winRect, snap));
        ASSERT_TRUE(cache.Contains(hWin));
        ASSERT_EQ(cache.WindowCount(), size_t{1});
        ASSERT_EQ(cache.TotalEntries(), size_t{3});
        const POINT onBtn{340, 225};
        const POINT onPane{200, 400};
        const POINT onTitle{400, 120};  // inside the window, on no entry below the anchor
        const auto chainBtn = cache.BuildChain(hWin, onBtn, virt, 120, true);
        ASSERT_EQ(chainBtn.size(), size_t{3});
        ASSERT_TRUE(::EqualRect(&chainBtn[2].rect, &btnRect) != FALSE);
        ASSERT_EQ(pellic::DefaultLevelsUp(chainBtn, onBtn), 1);  // the pane, not the button
        const auto chainPane = cache.BuildChain(hWin, onPane, virt, 120, true);
        ASSERT_EQ(chainPane.size(), size_t{2});
        ASSERT_TRUE(::EqualRect(&chainPane[1].rect, &paneRect) != FALSE);
        ASSERT_TRUE(cache.BuildChain(hWin, onTitle, virt, 120, true).empty());
        ASSERT_TRUE(cache.BuildChain(reinterpret_cast<HWND>(0x99), onBtn, virt, 120, true).empty());
        // Small elements off: the button level drops out of the cached chain too.
        const auto chainOff = cache.BuildChain(hWin, onBtn, virt, 120, false);
        ASSERT_EQ(chainOff.size(), size_t{2});
        ASSERT_TRUE(::EqualRect(&chainOff[1].rect, &paneRect) != FALSE);
        // Rejections: null HWND, anchor-only, malformed parent, oversized snapshot.
        ASSERT_TRUE(!cache.Put(nullptr, winRect, snap));
        pellic::ElementSnapshot anchorOnly;
        anchorOnly.entries = {{winRect, EK::Window, -1}};
        ASSERT_TRUE(!cache.Put(hWin, winRect, anchorOnly));
        pellic::ElementSnapshot badParent = snap;
        badParent.entries[2].parent = 2;
        ASSERT_TRUE(!cache.Put(hWin, winRect, badParent));
        pellic::ElementSnapshot oversized;
        oversized.entries.push_back(pellic::SnapshotEntry{winRect, EK::Window, -1});
        for (size_t i = 1; i <= pellic::kMaxPrefetchSnapshotEntries; ++i) {
            oversized.entries.push_back(pellic::SnapshotEntry{btnRect, EK::Button, 0});
        }
        ASSERT_TRUE(!cache.Put(hWin, winRect, oversized));
        // Replacement re-counts the entry total instead of accumulating.
        pellic::ElementSnapshot bigger = snap;
        bigger.entries.push_back(pellic::SnapshotEntry{RECT{120, 300, 200, 340}, EK::Button, 1});
        ASSERT_TRUE(cache.Put(hWin, winRect, bigger));
        ASSERT_EQ(cache.WindowCount(), size_t{1});
        ASSERT_EQ(cache.TotalEntries(), size_t{4});
        ASSERT_TRUE(cache.Contains(hWin));
        cache.Clear();
        ASSERT_EQ(cache.WindowCount(), size_t{0});
        ASSERT_EQ(cache.TotalEntries(), size_t{0});
        ASSERT_TRUE(!cache.Contains(hWin));
    }

    // The Win32 child fallback tolerates a bad window handle.
    ASSERT_TRUE(pellic::QueryWin32ChildChain(nullptr, POINT{0, 0}).empty());

    // DefaultFixedByPrefix: three distinct large regions below the window fix
    // the default (deeper large regions are skipped, controls/small levels are
    // never the default), but only on an unambiguous path.
    {
        const RECT w{0, 0, 1000, 800};
        const POINT pt{500, 400};
        const std::vector<pellic::ElementRect> threeLarge = {
            {{0, 80, 1000, 800}, pellic::ElementKind::Document},
            {{50, 120, 950, 760}, pellic::ElementKind::Group},
            {{100, 160, 900, 720}, pellic::ElementKind::Pane},
        };
        ASSERT_TRUE(pellic::DefaultFixedByPrefix(w, w, pt, threeLarge, 120, true, true));
        ASSERT_TRUE(!pellic::DefaultFixedByPrefix(w, w, pt, threeLarge, 120, true, false));
        // The complete chain's default is the prefix's third large level, even
        // with a further large region and a control below it.
        std::vector<pellic::ElementRect> deeper = threeLarge;
        deeper.push_back({{150, 200, 850, 680}, pellic::ElementKind::Custom});
        deeper.push_back({{400, 300, 600, 500}, pellic::ElementKind::Button});
        const auto defRect = [&](const std::vector<pellic::ElementRect>& raw) {
            const auto chain = pellic::BuildElementChainLevels(w, raw, w, 120, true);
            return pellic::RectForLevelsUp(chain, pellic::DefaultLevelsUp(chain, pt));
        };
        const RECT third{100, 160, 900, 720};
        const RECT defPrefix = defRect(threeLarge);
        const RECT defDeeper = defRect(deeper);
        ASSERT_TRUE(::EqualRect(&defPrefix, &third) != FALSE);
        ASSERT_TRUE(::EqualRect(&defDeeper, &third) != FALSE);
        // Fewer than three large levels: a deeper large region could still win.
        const std::vector<pellic::ElementRect> twoLarge(threeLarge.begin(), threeLarge.begin() + 2);
        ASSERT_TRUE(!pellic::DefaultFixedByPrefix(w, w, pt, twoLarge, 120, true, true));
        // Equal-rectangle and near-duplicate wrappers are dropped by the
        // builder, so they do not count toward the three.
        const std::vector<pellic::ElementRect> wrappers = {
            {{0, 80, 1000, 800}, pellic::ElementKind::Document},
            {{0, 80, 1000, 800}, pellic::ElementKind::Pane},
            {{2, 82, 998, 798}, pellic::ElementKind::Group},
        };
        ASSERT_TRUE(!pellic::DefaultFixedByPrefix(w, w, pt, wrappers, 120, true, true));
        // A small region and a large control never count: still one large level.
        const std::vector<pellic::ElementRect> smallAndControl = {
            {{0, 80, 1000, 800}, pellic::ElementKind::Document},
            {{450, 350, 550, 450}, pellic::ElementKind::Pane},
            {{200, 200, 800, 600}, pellic::ElementKind::Button},
        };
        ASSERT_TRUE(!pellic::DefaultFixedByPrefix(w, w, pt, smallAndControl, 120, true, true));
        // With small elements off the same three large levels still fix the
        // default; two do not.
        const std::vector<pellic::ElementRect> largeSmallLarge = {
            {{0, 80, 1000, 800}, pellic::ElementKind::Document},
            {{450, 350, 550, 450}, pellic::ElementKind::Pane},
            {{50, 120, 950, 760}, pellic::ElementKind::Group},
            {{100, 160, 900, 720}, pellic::ElementKind::Pane},
        };
        ASSERT_TRUE(pellic::DefaultFixedByPrefix(w, w, pt, largeSmallLarge, 120, false, true));
        ASSERT_TRUE(!pellic::DefaultFixedByPrefix(
            w, w, pt,
            std::vector<pellic::ElementRect>(largeSmallLarge.begin(), largeSmallLarge.begin() + 3),
            120, false, true));
        // Outside the window the default is the window whatever follows.
        ASSERT_TRUE(pellic::DefaultFixedByPrefix(w, w, POINT{1500, 400}, threeLarge, 120, true, true));
    }
}

// ---- Lossless (PNG) saving: own block, kept separate for easy merging ----

bool TestFileHasPrefix(const std::wstring& path, const uint8_t* prefix, size_t count) {
    HANDLE h = ::CreateFileW(path.c_str(), GENERIC_READ, FILE_SHARE_READ, nullptr, OPEN_EXISTING, FILE_ATTRIBUTE_NORMAL, nullptr);
    if (h == INVALID_HANDLE_VALUE) {
        return false;
    }
    uint8_t buf[8]{};
    DWORD read = 0;
    const BOOL ok = ::ReadFile(h, buf, static_cast<DWORD>(count), &read, nullptr);
    ::CloseHandle(h);
    return ok != FALSE && read == count && std::memcmp(buf, prefix, count) == 0;
}

void TestLosslessPngSaving() {
    std::printf("Running TestLosslessPngSaving...\n");
    using pellic::ImageFormat;

    // Format values, extensions and extension-based detection (editor overwrite keeps its format).
    ASSERT_EQ(std::string(pellic::ImageFormatIniValue(ImageFormat::Jpeg)), std::string("jpeg"));
    ASSERT_EQ(std::string(pellic::ImageFormatIniValue(ImageFormat::Png)), std::string("png"));
    ASSERT_EQ(std::wstring(pellic::ImageFormatExtension(ImageFormat::Jpeg)), std::wstring(L".jpg"));
    ASSERT_EQ(std::wstring(pellic::ImageFormatExtension(ImageFormat::Png)), std::wstring(L".png"));

    ImageFormat parsed = ImageFormat::Jpeg;
    ASSERT_TRUE(pellic::ParseImageFormat("png", parsed));
    ASSERT_TRUE(parsed == ImageFormat::Png);
    ASSERT_TRUE(pellic::ParseImageFormat("PNG", parsed));
    ASSERT_TRUE(parsed == ImageFormat::Png);
    ASSERT_TRUE(pellic::ParseImageFormat("jpeg", parsed));
    ASSERT_TRUE(parsed == ImageFormat::Jpeg);
    ASSERT_TRUE(pellic::ParseImageFormat("jpg", parsed));
    ASSERT_TRUE(parsed == ImageFormat::Jpeg);
    parsed = ImageFormat::Png;
    ASSERT_TRUE(!pellic::ParseImageFormat("bogus", parsed));
    ASSERT_TRUE(!pellic::ParseImageFormat("", parsed));

    ASSERT_TRUE(pellic::ImageFormatForPath(L"C:\\shots\\a.png") == ImageFormat::Png);
    ASSERT_TRUE(pellic::ImageFormatForPath(L"C:\\shots\\a.PNG") == ImageFormat::Png);
    ASSERT_TRUE(pellic::ImageFormatForPath(L"C:\\shots\\a.jpg") == ImageFormat::Jpeg);
    ASSERT_TRUE(pellic::ImageFormatForPath(L"C:\\shots\\a.jpeg") == ImageFormat::Jpeg);
    ASSERT_TRUE(pellic::ImageFormatForPath(L"C:\\shots\\a") == ImageFormat::Jpeg);
    ASSERT_TRUE(pellic::ImageFormatForPath(L"") == ImageFormat::Jpeg);

    // Settings: default is JPEG, png round-trips, unknown/missing values fall back to JPEG.
    const std::filesystem::path settingsPath = GetBuildTestTmpDir() / L"lossless_settings.ini";
    std::error_code ec;
    std::filesystem::remove(settingsPath, ec);
    pellic::SetSettingsPathOverrideForTest(settingsPath.wstring());

    ASSERT_TRUE(pellic::LoadSettings().imageFormat == ImageFormat::Jpeg);

    pellic::AppSettings custom;
    custom.imageFormat = ImageFormat::Png;
    ASSERT_TRUE(pellic::SaveSettings(custom));
    ASSERT_TRUE(ReadTextFile(settingsPath.wstring()).find("image_format=png") != std::string::npos);
    ASSERT_TRUE(pellic::LoadSettings().imageFormat == ImageFormat::Png);

    custom.imageFormat = ImageFormat::Jpeg;
    ASSERT_TRUE(pellic::SaveSettings(custom));
    ASSERT_TRUE(ReadTextFile(settingsPath.wstring()).find("image_format=jpeg") != std::string::npos);
    ASSERT_TRUE(pellic::LoadSettings().imageFormat == ImageFormat::Jpeg);

    WriteTextFile(settingsPath.wstring(), "image_format=bogus\r\n");
    ASSERT_TRUE(pellic::LoadSettings().imageFormat == ImageFormat::Jpeg);
    WriteTextFile(settingsPath.wstring(), "capture_elevated_apps=1\r\n");
    ASSERT_TRUE(pellic::LoadSettings().imageFormat == ImageFormat::Jpeg);
    pellic::SetSettingsPathOverrideForTest(L"");

    // Capture file names follow the format, collision-safe, and PNG captures list in the gallery.
    const std::filesystem::path storageDir =
        GetBuildTestTmpDir() / (L"lossless_storage_" + std::to_wstring(::GetTickCount64()));
    pellic::SetStorageDirOverrideForTest(storageDir.wstring());
    const std::wstring png0 = pellic::GenerateNewCapturePath(L"", ImageFormat::Png);
    ASSERT_TRUE(png0.ends_with(L".png"));
    ASSERT_TRUE(png0.find(L"Pellic_") != std::wstring::npos);
    WriteDummyFileWithTime(png0, 133000000020000000ULL);
    const std::wstring png1 = pellic::GenerateNewCapturePath(L"", ImageFormat::Png);
    ASSERT_TRUE(png1.ends_with(L"_01.png"));
    const std::wstring pngEdit = pellic::GenerateNewCapturePath(L"_edit", ImageFormat::Png);
    ASSERT_TRUE(pngEdit.ends_with(L"_edit.png"));
    const std::wstring jpg0 = pellic::GenerateNewCapturePath(L"", ImageFormat::Jpeg);
    ASSERT_TRUE(jpg0.ends_with(L".jpg"));
    ASSERT_TRUE(pellic::GenerateNewCapturePath().ends_with(L".jpg"));  // default stays JPEG

    const auto items = pellic::ListCaptures();
    ASSERT_EQ(items.size(), size_t{1});
    if (items.size() == 1) {
        ASSERT_TRUE(items[0].path == png0);
        ASSERT_TRUE(!items[0].isVideo);
    }
    pellic::SetStorageDirOverrideForTest(L"");

    // PNG round trip is pixel-exact; JPEG 92 of the same pattern is not.
    const std::filesystem::path tmpDir = GetBuildTestTmpDir();
    auto src = pellic::ImageBuffer::Create(37, 23);
    ASSERT_TRUE(!src.Empty());
    for (int y = 0; y < 23; ++y) {
        for (int x = 0; x < 37; ++x) {
            if (((x / 3) + (y / 3)) % 2 == 0) {
                SetPixelBGRA(src, x, y, 10, 200, 30, 255);
            } else {
                SetPixelBGRA(src, x, y, 240, 20, 220, 255);
            }
        }
    }

    const std::wstring pngPath = (tmpDir / L"lossless_roundtrip.png").wstring();
    ASSERT_TRUE(src.SaveAsPng(pngPath));
    const uint8_t kPngMagic[4] = {0x89, 'P', 'N', 'G'};
    ASSERT_TRUE(TestFileHasPrefix(pngPath, kPngMagic, sizeof(kPngMagic)));

    auto pngLoaded = pellic::ImageBuffer::LoadFromFile(pngPath);
    ASSERT_TRUE(!pngLoaded.Empty());
    ASSERT_EQ(pngLoaded.Width(), 37);
    ASSERT_EQ(pngLoaded.Height(), 23);
    bool pngExact = !pngLoaded.Empty();
    for (int y = 0; y < 23 && pngExact; ++y) {
        for (int x = 0; x < 37; ++x) {
            uint8_t sb = 0, sg = 0, sr = 0, sa = 0, lb = 0, lg = 0, lr = 0, la = 0;
            GetPixelBGRA(src, x, y, sb, sg, sr, sa);
            GetPixelBGRA(pngLoaded, x, y, lb, lg, lr, la);
            if (sb != lb || sg != lg || sr != lr || sa != la) {
                pngExact = false;
                break;
            }
        }
    }
    ASSERT_TRUE(pngExact);

    const auto pngThumb = pellic::ImageBuffer::LoadThumbnail(pngPath, 16, 16);
    ASSERT_TRUE(!pngThumb.Empty());

    // SaveAs dispatch and the empty-buffer guard.
    const std::wstring pngPath2 = (tmpDir / L"lossless_dispatch.png").wstring();
    ASSERT_TRUE(src.SaveAs(pngPath2, ImageFormat::Png));
    ASSERT_TRUE(TestFileHasPrefix(pngPath2, kPngMagic, sizeof(kPngMagic)));
    ASSERT_TRUE(!pellic::ImageBuffer().SaveAsPng(pngPath));

    const std::wstring jpgPath = (tmpDir / L"lossless_roundtrip.jpg").wstring();
    ASSERT_TRUE(src.SaveAs(jpgPath, ImageFormat::Jpeg));
    const uint8_t kJpegMagic[2] = {0xFF, 0xD8};
    ASSERT_TRUE(TestFileHasPrefix(jpgPath, kJpegMagic, sizeof(kJpegMagic)));
    auto jpgLoaded = pellic::ImageBuffer::LoadFromFile(jpgPath);
    ASSERT_TRUE(!jpgLoaded.Empty());
    bool jpgExact = !jpgLoaded.Empty();
    for (int y = 0; y < 23 && jpgExact; ++y) {
        for (int x = 0; x < 37; ++x) {
            uint8_t sb = 0, sg = 0, sr = 0, sa = 0, lb = 0, lg = 0, lr = 0, la = 0;
            GetPixelBGRA(src, x, y, sb, sg, sr, sa);
            GetPixelBGRA(jpgLoaded, x, y, lb, lg, lr, la);
            if (sb != lb || sg != lg || sr != lr) {
                jpgExact = false;
                break;
            }
        }
    }
    ASSERT_TRUE(!jpgExact);
    ASSERT_EQ(pellic::GdiplusScope::ActiveRefCount(), size_t{0});
}

void TestGuideColor() {
    std::printf("Running TestGuideColor...\n");
    using pellic::GuideColorMode;

    // Every mode has a stable lowercase ini name, and parsing accepts any case and padding.
    struct KnownValue {
        GuideColorMode mode;
        const char* name;
    };
    const KnownValue known[] = {
        {GuideColorMode::Default, "default"},
        {GuideColorMode::System, "system"},
        {GuideColorMode::Red, "red"},
        {GuideColorMode::Green, "green"},
        {GuideColorMode::Yellow, "yellow"},
        {GuideColorMode::Pink, "pink"},
        {GuideColorMode::White, "white"},
    };
    for (const KnownValue& entry : known) {
        ASSERT_EQ(std::string(pellic::GuideColorModeIniValue(entry.mode)), std::string(entry.name));
        GuideColorMode parsed = GuideColorMode::Default;
        ASSERT_TRUE(pellic::ParseGuideColorMode(entry.name, parsed));
        ASSERT_TRUE(parsed == entry.mode);
        std::string upper = entry.name;
        for (char& ch : upper) {
            ch = (ch >= 'a' && ch <= 'z') ? static_cast<char>(ch - 'a' + 'A') : ch;
        }
        ASSERT_TRUE(pellic::ParseGuideColorMode("  " + upper + "\r\n", parsed));
        ASSERT_TRUE(parsed == entry.mode);
    }

    // Unknown text keeps the previous value and reports failure.
    GuideColorMode mode = GuideColorMode::Pink;
    ASSERT_TRUE(!pellic::ParseGuideColorMode("bogus", mode));
    ASSERT_TRUE(mode == GuideColorMode::Pink);
    ASSERT_TRUE(!pellic::ParseGuideColorMode("", mode));
    ASSERT_TRUE(mode == GuideColorMode::Pink);
    ASSERT_TRUE(!pellic::ParseGuideColorMode("grey", mode));

    // The settings-window swatch order: default, system, then the five presets.
    const volatile int swatchModes = pellic::kGuideColorModeCount;
    ASSERT_EQ(swatchModes, 7);
    ASSERT_TRUE(pellic::kGuideColorModes.size() == static_cast<size_t>(swatchModes));
    ASSERT_TRUE(pellic::kGuideColorModes[0] == GuideColorMode::Default);
    ASSERT_TRUE(pellic::kGuideColorModes[1] == GuideColorMode::System);
    ASSERT_TRUE(pellic::kGuideColorModes[6] == GuideColorMode::White);
    for (const GuideColorMode listed : pellic::kGuideColorModes) {
        bool seen = false;
        for (const KnownValue& entry : known) {
            seen = seen || (entry.mode == listed);
        }
        ASSERT_TRUE(seen);
    }

    // Channel conversion: DWM AccentColor is ABGR, DwmGetColorizationColor is ARGB.
    const COLORREF fromAbgr = pellic::ColorRefFromAbgr(0xFFF6823Bu);
    ASSERT_TRUE(GetRValue(fromAbgr) == 0x3B && GetGValue(fromAbgr) == 0x82 && GetBValue(fromAbgr) == 0xF6);
    const COLORREF fromArgb = pellic::ColorRefFromArgb(0xC43B82F6u);
    ASSERT_TRUE(GetRValue(fromArgb) == 0x3B && GetGValue(fromArgb) == 0x82 && GetBValue(fromArgb) == 0xF6);

    // Lighten: 0 keeps, 100 is white, 50 is halfway, out-of-range is clamped.
    const COLORREF base = RGB(0x20, 0x40, 0x80);
    ASSERT_TRUE(pellic::LightenColor(base, 0) == base);
    ASSERT_TRUE(pellic::LightenColor(base, 100) == RGB(255, 255, 255));
    ASSERT_TRUE(pellic::LightenColor(base, 500) == RGB(255, 255, 255));
    ASSERT_TRUE(pellic::LightenColor(base, -5) == base);
    const COLORREF half = pellic::LightenColor(RGB(0, 0, 0), 50);
    ASSERT_TRUE(GetRValue(half) == 128 && GetGValue(half) == 128 && GetBValue(half) == 128);

    // Default pair is the app blue, unchanged.
    const pellic::GuideColors def = pellic::DefaultGuideColors();
    ASSERT_TRUE(def.accent == RGB(0x3B, 0x82, 0xF6) && def.hover == RGB(0x60, 0xA5, 0xFA));
    ASSERT_TRUE(pellic::ResolveGuideColors(GuideColorMode::Default).accent == def.accent);
    ASSERT_TRUE(pellic::ResolveGuideColors(GuideColorMode::Default).hover == def.hover);
    ASSERT_TRUE(pellic::GuideColorPresetAccent(GuideColorMode::Default) == def.accent);

    // Each preset keeps its exact accent, and the system/default swatches fall back to the blue.
    ASSERT_TRUE(pellic::GuideColorPresetAccent(GuideColorMode::Red) == RGB(0xEF, 0x44, 0x44));
    ASSERT_TRUE(pellic::GuideColorPresetAccent(GuideColorMode::Green) == RGB(0x22, 0xC5, 0x5E));
    ASSERT_TRUE(pellic::GuideColorPresetAccent(GuideColorMode::Yellow) == RGB(0xEA, 0xB3, 0x08));
    ASSERT_TRUE(pellic::GuideColorPresetAccent(GuideColorMode::Pink) == RGB(0xEC, 0x48, 0x99));
    ASSERT_TRUE(pellic::GuideColorPresetAccent(GuideColorMode::White) == RGB(255, 255, 255));
    ASSERT_TRUE(pellic::GuideColorPresetAccent(GuideColorMode::System) == def.accent);

    // A preset resolves to its own accent (none is dark enough to be lifted) with a derived hover.
    const GuideColorMode presets[] = {
        GuideColorMode::Red,
        GuideColorMode::Green,
        GuideColorMode::Yellow,
        GuideColorMode::Pink,
        GuideColorMode::White,
    };
    for (const GuideColorMode preset : presets) {
        const pellic::GuideColors colors = pellic::ResolveGuideColors(preset);
        ASSERT_TRUE(colors.accent == pellic::GuideColorPresetAccent(preset));
        ASSERT_TRUE(colors.hover == pellic::LightenColor(colors.accent, 18));
        ASSERT_TRUE(GetRValue(colors.hover) >= GetRValue(colors.accent));
        ASSERT_TRUE(GetGValue(colors.hover) >= GetGValue(colors.accent));
        ASSERT_TRUE(GetBValue(colors.hover) >= GetBValue(colors.accent));
    }
    // White is the extreme: the hover cannot get lighter, so it stays equal.
    const pellic::GuideColors white = pellic::ResolveGuideColors(GuideColorMode::White);
    ASSERT_TRUE(white.accent == RGB(255, 255, 255) && white.hover == RGB(255, 255, 255));

    // A very dark accent is lifted so the lines stay visible on the dimmed screen.
    const pellic::GuideColors derived = pellic::GuideColorsFromAccent(RGB(0xE0, 0x30, 0x30));
    ASSERT_TRUE(derived.accent == RGB(0xE0, 0x30, 0x30));
    ASSERT_TRUE(GetRValue(derived.hover) > 0xE0 && GetGValue(derived.hover) > 0x30 && GetBValue(derived.hover) > 0x30);
    const pellic::GuideColors dark = pellic::GuideColorsFromAccent(RGB(0, 0, 0x30));
    ASSERT_TRUE(dark.accent != RGB(0, 0, 0x30));
    ASSERT_TRUE(GetBValue(dark.hover) > GetBValue(dark.accent));

    // System mode always yields some colour (registry, DWM or the blue fallback). The hover is at
    // least as bright in every channel - equal when the accent is already white.
    const pellic::GuideColors sys = pellic::ResolveGuideColors(GuideColorMode::System);
    ASSERT_TRUE(GetRValue(sys.hover) >= GetRValue(sys.accent));
    ASSERT_TRUE(GetGValue(sys.hover) >= GetGValue(sys.accent));
    ASSERT_TRUE(GetBValue(sys.hover) >= GetBValue(sys.accent));
}

void TestSettingsLayout() {
    std::printf("Running TestSettingsLayout...\n");
    namespace sl = pellic::settings_layout;

    // Grouped cards: general (5 rows, the interface language last), saving (1), snap (4), hotkeys (6).
    ASSERT_EQ(sl::CardRowCount(sl::Card::General), 5);
    ASSERT_EQ(sl::CardRowCount(sl::Card::Saving), 1);
    ASSERT_EQ(sl::CardRowCount(sl::Card::Snap), 4);
    ASSERT_EQ(sl::CardRowCount(sl::Card::Hotkey), pellic::kHotkeyActionCount);
    const volatile int settingRowCount = sl::kSettingRowCount;
    ASSERT_EQ(settingRowCount, 10);
    ASSERT_EQ(sl::CardHeightDip(sl::Card::General), 5 * sl::kRowHeightDip);
    ASSERT_EQ(sl::CardHeightDip(sl::Card::Snap), 4 * sl::kRowHeightDip);
    const volatile int rowHeightDip = sl::kRowHeightDip;
    ASSERT_TRUE(rowHeightDip >= 44 && rowHeightDip <= 48);

    // Rows are contiguous inside their card; cards stack with one gap each.
    ASSERT_EQ(sl::SettingRowTopDip(0), sl::kOuterPadTopDip);
    ASSERT_EQ(sl::SettingRowTopDip(1), sl::SettingRowTopDip(0) + sl::kRowHeightDip);
    ASSERT_EQ(sl::SettingRowTopDip(2), sl::SettingRowTopDip(1) + sl::kRowHeightDip);
    ASSERT_EQ(sl::SettingRowTopDip(3), sl::SettingRowTopDip(2) + sl::kRowHeightDip);
    ASSERT_EQ(sl::SettingRowTopDip(4), sl::SettingRowTopDip(3) + sl::kRowHeightDip);  // language row
    ASSERT_EQ(sl::SettingRowTopDip(5), sl::CardTopDip(sl::Card::Saving));
    ASSERT_EQ(sl::SettingRowTopDip(6), sl::CardTopDip(sl::Card::Snap));
    ASSERT_EQ(sl::SettingRowTopDip(8), sl::CardTopDip(sl::Card::Snap) + 2 * sl::kRowHeightDip);
    ASSERT_EQ(sl::SettingRowTopDip(9), sl::CardTopDip(sl::Card::Snap) + 3 * sl::kRowHeightDip);
    ASSERT_EQ(sl::CardTopDip(sl::Card::Saving),
              sl::CardTopDip(sl::Card::General) + sl::CardHeightDip(sl::Card::General) + sl::kCardGapDip);
    ASSERT_EQ(sl::HotkeyRowTopDip(0), sl::CardTopDip(sl::Card::Hotkey) + sl::kHotkeyCardPadDip);
    ASSERT_EQ(sl::HotkeyRowTopDip(5), sl::HotkeyRowTopDip(0) + 5 * sl::kHotkeyRowDip);

    // Content height ends exactly at the last hotkey row plus pad.
    ASSERT_EQ(sl::ContentHeightDip(),
              sl::HotkeyRowTopDip(5) + sl::kHotkeyRowDip + sl::kHotkeyCardPadDip + sl::kOuterPadBottomDip);
    // The compact layout is far shorter than the old one-card-per-setting form, even with the
    // language row added.
    ASSERT_TRUE(sl::ContentHeightDip() == 744);
    ASSERT_TRUE(sl::ContentHeightDip() < 760);

    // Scroll clamping.
    ASSERT_EQ(sl::MaxScrollPx(1000, 400), 600);
    ASSERT_EQ(sl::MaxScrollPx(400, 400), 0);
    ASSERT_EQ(sl::MaxScrollPx(300, 400), 0);
    ASSERT_EQ(sl::ClampScrollPx(-50, 1000, 400), 0);
    ASSERT_EQ(sl::ClampScrollPx(300, 1000, 400), 300);
    ASSERT_EQ(sl::ClampScrollPx(9999, 1000, 400), 600);
    ASSERT_EQ(sl::ClampScrollPx(300, 400, 400), 0);

    // DPI rescale keeps the same content in view.
    ASSERT_EQ(sl::RescaleScrollPx(150, 100, 125), 187);
    ASSERT_EQ(sl::RescaleScrollPx(150, 125, 100), 120);
    ASSERT_EQ(sl::RescaleScrollPx(150, 0, 100), 150);

    // Thumb size/top and the inverse mapping agree at both ends and in between.
    const int content = 1200;
    const int viewport = 400;
    const int trackTop = 10;
    const int track = 380;
    const int minThumb = 24;
    const int thumb = sl::ScrollThumbSizePx(track, content, viewport, minThumb);
    ASSERT_TRUE(thumb >= minThumb && thumb < track);
    ASSERT_EQ(sl::ScrollThumbTopPx(trackTop, track, content, viewport, 0, minThumb), trackTop);
    ASSERT_EQ(sl::ScrollThumbTopPx(trackTop, track, content, viewport, 800, minThumb), trackTop + track - thumb);
    ASSERT_EQ(sl::ScrollForThumbTopPx(trackTop, track, content, viewport, trackTop, minThumb), 0);
    ASSERT_EQ(sl::ScrollForThumbTopPx(trackTop, track, content, viewport, trackTop + track - thumb, minThumb), 800);
    const int midTop = sl::ScrollThumbTopPx(trackTop, track, content, viewport, 400, minThumb);
    const int midBack = sl::ScrollForThumbTopPx(trackTop, track, content, viewport, midTop, minThumb);
    ASSERT_TRUE(midBack >= 380 && midBack <= 420);
    // No overflow: the thumb fills the track.
    ASSERT_EQ(sl::ScrollThumbSizePx(track, 400, 400, minThumb), track);
    ASSERT_EQ(sl::ScrollThumbTopPx(trackTop, track, 400, 400, 100, minThumb), trackTop);
    ASSERT_EQ(sl::ScrollForThumbTopPx(trackTop, track, 400, 400, trackTop + 100, minThumb), 0);

    // Window fitting leaves a margin and never exceeds the work area.
    ASSERT_EQ(sl::FitWindowExtentPx(900, 1040, 12), 900);
    ASSERT_EQ(sl::FitWindowExtentPx(1200, 1040, 12), 1040 - 24);
    ASSERT_EQ(sl::FitWindowExtentPx(1200, 1040, 0), 1040);
    ASSERT_TRUE(sl::FitWindowExtentPx(1200, 1040, 12) <= 1040);

    // Guide colour swatches: one round cell per mode, right-aligned and vertically centred in
    // row 8, spaced so the selected ring cannot touch its neighbour.
    const volatile int swatchCount = pellic::kGuideColorModeCount;
    ASSERT_EQ(swatchCount, 7);
    const volatile int swatchSize = sl::kGuideSwatchSizeDip;
    const volatile int swatchGap = sl::kGuideSwatchGapDip;
    ASSERT_TRUE(swatchSize >= 18 && swatchSize <= 26);
    ASSERT_TRUE(swatchGap >= 6 && swatchGap <= 12);
    ASSERT_TRUE(swatchSize < sl::kRowHeightDip);
    const int swatchRowWidth = swatchCount * swatchSize + (swatchCount - 1) * swatchGap;
    const volatile int cardInnerLeft = sl::kOuterPadXDip + sl::kCardPadXDip;
    const volatile int cardInnerRight = sl::kClientWidthDip - sl::kOuterPadXDip - sl::kCardPadXDip;
    // The row fits in the card at 100% DPI and still leaves room for the label.
    ASSERT_TRUE(cardInnerRight - swatchRowWidth > cardInnerLeft + 120);
    const int rowTop = sl::SettingRowTopDip(8);
    const int rowH = sl::kRowHeightDip;
    const sl::SwatchRect firstSwatch =
        sl::SwatchRectIn(rowTop, rowH, cardInnerRight, 0, swatchCount, swatchSize, swatchGap);
    const sl::SwatchRect secondSwatch =
        sl::SwatchRectIn(rowTop, rowH, cardInnerRight, 1, swatchCount, swatchSize, swatchGap);
    const sl::SwatchRect lastSwatch =
        sl::SwatchRectIn(rowTop, rowH, cardInnerRight, swatchCount - 1, swatchCount, swatchSize, swatchGap);
    ASSERT_EQ(lastSwatch.right, cardInnerRight);  // flush with the card padding
    ASSERT_EQ(firstSwatch.left, cardInnerRight - swatchRowWidth);
    ASSERT_EQ(lastSwatch.left, firstSwatch.left + (swatchCount - 1) * (swatchSize + swatchGap));
    ASSERT_EQ(firstSwatch.right - firstSwatch.left, swatchSize);
    ASSERT_TRUE(firstSwatch.left >= cardInnerLeft);
    // Even gaps between neighbours; the same vertical position for the whole row.
    ASSERT_EQ(secondSwatch.left - firstSwatch.right, swatchGap);
    ASSERT_EQ(secondSwatch.top, firstSwatch.top);
    ASSERT_EQ(lastSwatch.top, firstSwatch.top);
    // Vertically centred in the row band.
    const int leading = firstSwatch.top - rowTop;
    const int trailing = rowTop + rowH - firstSwatch.bottom;
    ASSERT_TRUE(leading >= 6 && trailing >= 6);
    ASSERT_TRUE(leading - trailing <= 1 && trailing - leading <= 1);
    // The index is clamped, so a stale hit index cannot step outside the row.
    ASSERT_EQ(sl::SwatchRectIn(rowTop, rowH, cardInnerRight, 99, swatchCount, swatchSize, swatchGap).left,
              lastSwatch.left);
    ASSERT_EQ(sl::SwatchRectIn(rowTop, rowH, cardInnerRight, -3, swatchCount, swatchSize, swatchGap).left,
              firstSwatch.left);
    // An empty row draws nothing.
    const sl::SwatchRect noSwatches =
        sl::SwatchRectIn(rowTop, rowH, cardInnerRight, 0, 0, swatchSize, swatchGap);
    ASSERT_EQ(noSwatches.right - noSwatches.left, 0);
    // The metrics scale with DPI: at 150% the row grows by the same factor and stays flush.
    const sl::SwatchRect scaledFirst =
        sl::SwatchRectIn(0, rowH * 3 / 2, cardInnerRight * 3 / 2, 0, swatchCount,
                         swatchSize * 3 / 2, swatchGap * 3 / 2);
    const sl::SwatchRect scaledLast =
        sl::SwatchRectIn(0, rowH * 3 / 2, cardInnerRight * 3 / 2, swatchCount - 1, swatchCount,
                         swatchSize * 3 / 2, swatchGap * 3 / 2);
    ASSERT_EQ(scaledLast.bottom - scaledLast.top, swatchSize * 3 / 2);
    ASSERT_EQ(scaledLast.right, cardInnerRight * 3 / 2);
    ASSERT_EQ(scaledLast.right - scaledFirst.left, swatchRowWidth * 3 / 2);

    // Language row (the last general-card row): a three-item segmented track, right-aligned and flush
    // with the card padding like the auto-hide track, with room left for the label.
    const volatile int languageSegments = sl::kLanguageSegmentCount;
    ASSERT_EQ(languageSegments, 3);
    const volatile int languageItemW = sl::kLanguageSegmentWidthDip;
    const volatile int languageItemH = sl::kLanguageSegmentHeightDip;
    const volatile int languageInset = sl::kLanguageSegmentInsetDip;
    const volatile int languageGap = sl::kLanguageSegmentGapDip;
    ASSERT_TRUE(languageItemW >= 54 && languageItemW <= 64);  // "English" fits at 200 %
    const int languageTrackW =
        languageInset * 2 + languageSegments * languageItemW + (languageSegments - 1) * languageGap;
    const int languageRowTop = sl::SettingRowTopDip(4);
    const sl::SwatchRect languageTrack = sl::SegmentTrackIn(
        languageRowTop, rowH, cardInnerRight, languageSegments, languageItemW, languageItemH,
        languageGap, languageInset);
    ASSERT_EQ(languageTrack.right, cardInnerRight);
    ASSERT_EQ(languageTrack.right - languageTrack.left, languageTrackW);
    ASSERT_EQ(languageTrack.top - languageRowTop, languageRowTop + rowH - languageTrack.bottom);
    ASSERT_TRUE(languageTrack.left >= cardInnerLeft + 150);  // room for the language label
    const sl::SwatchRect firstItem = sl::SegmentItemIn(
        languageTrack, 0, languageSegments, languageItemW, languageItemH, languageGap, languageInset);
    const sl::SwatchRect secondItem = sl::SegmentItemIn(
        languageTrack, 1, languageSegments, languageItemW, languageItemH, languageGap, languageInset);
    const sl::SwatchRect lastItem = sl::SegmentItemIn(
        languageTrack, languageSegments - 1, languageSegments, languageItemW, languageItemH,
        languageGap, languageInset);
    ASSERT_EQ(firstItem.left, languageTrack.left + languageInset);
    ASSERT_EQ(firstItem.top, languageTrack.top + languageInset);
    ASSERT_EQ(firstItem.right - firstItem.left, languageItemW);
    ASSERT_EQ(secondItem.left - firstItem.right, languageGap);
    ASSERT_EQ(lastItem.right, languageTrack.right - languageInset);
    ASSERT_EQ(lastItem.top, firstItem.top);
    // The index is clamped, and an empty control has no width to hit.
    ASSERT_EQ(sl::SegmentItemIn(languageTrack, 99, languageSegments, languageItemW, languageItemH,
                                languageGap, languageInset).left,
              lastItem.left);
    ASSERT_EQ(sl::SegmentItemIn(languageTrack, -4, languageSegments, languageItemW, languageItemH,
                                languageGap, languageInset).left,
              firstItem.left);
    const sl::SwatchRect emptyTrack = sl::SegmentTrackIn(
        languageRowTop, rowH, cardInnerRight, 0, languageItemW, languageItemH, languageGap,
        languageInset);
    ASSERT_EQ(emptyTrack.right - emptyTrack.left, 0);
    // The same helper lays out the four-item gallery auto-hide track unchanged.
    const sl::SwatchRect autoHideTrack =
        sl::SegmentTrackIn(sl::SettingRowTopDip(2), rowH, cardInnerRight, 4, 42, languageItemH,
                           languageGap, languageInset);
    ASSERT_EQ(autoHideTrack.right, cardInnerRight);
    ASSERT_EQ(autoHideTrack.right - autoHideTrack.left, languageInset * 2 + 4 * 42 + 3 * languageGap);
}

namespace {

bool g_crashDumpWritten = false;
std::wstring* g_crashDumpPath = nullptr;

int CrashDumpTestFilter(EXCEPTION_POINTERS* ep) {
    g_crashDumpWritten = pellic::WriteCrashDump(ep, g_crashDumpPath);
    return EXCEPTION_EXECUTE_HANDLER;
}

// No C++ objects here: __try cannot share a function with objects that need unwinding.
void RaiseExceptionForCrashDumpTest() {
    __try {
        ::RaiseException(0xE0504C31, 0, 0, nullptr);
    } __except (CrashDumpTestFilter(GetExceptionInformation())) {
    }
}

std::string ReadFileText(const std::filesystem::path& path) {
    std::ifstream in(path, std::ios::binary);
    return std::string((std::istreambuf_iterator<char>(in)), std::istreambuf_iterator<char>());
}

}  // namespace

void TestLogging() {
    std::printf("Running TestLogging...\n");
    ASSERT_TRUE(pellic::FormatErrorCode(5) == L"error 5 (0x00000005)");
    ASSERT_TRUE(pellic::LogFileNameOf(L"C:\\a\\b\\Pellic_1.jpg") == L"Pellic_1.jpg");

    // A storage-dir override keeps logs next to it, never in the real profile.
    const std::filesystem::path storageDir = GetBuildTestTmpDir() / (L"logstore_" + std::to_wstring(::GetTickCount64()));
    pellic::SetStorageDirOverrideForTest(storageDir.wstring());
    ASSERT_TRUE(pellic::GetLogDir() == (storageDir / L"logs").wstring());
    pellic::SetStorageDirOverrideForTest(L"");

    const std::filesystem::path dir = GetBuildTestTmpDir() / (L"logs_" + std::to_wstring(::GetTickCount64()));
    pellic::SetLogDirOverrideForTest(dir.wstring());
    ASSERT_TRUE(pellic::GetLogDir() == dir.wstring());
    ASSERT_TRUE(std::filesystem::is_directory(dir));

    pellic::SetLogProcessRole(L"test");
    ::SetLastError(1234);
    pellic::LogError(L"unit", L"hello\nworld");
    ASSERT_EQ(::GetLastError(), DWORD{1234});
    {
        const std::string text = ReadFileText(dir / L"pellic.log");
        ASSERT_TRUE(text.find("[test ") != std::string::npos);
        ASSERT_TRUE(text.find("ERROR unit: hello world\r\n") != std::string::npos);
    }

    // Rotation keeps the file under the cap and the previous part as pellic.1.log.
    pellic::SetLogMaxBytesForTest(400);
    for (int i = 0; i < 20; ++i) {
        pellic::LogInfo(L"unit", L"rotation line " + std::to_wstring(i));
    }
    ASSERT_TRUE(std::filesystem::exists(dir / L"pellic.1.log"));
    ASSERT_TRUE(std::filesystem::file_size(dir / L"pellic.log") <= 400);
    ASSERT_TRUE(ReadFileText(dir / L"pellic.log").find("rotation line 19") != std::string::npos);
    pellic::SetLogMaxBytesForTest(0);

    // Crash dump: a real minidump plus a log line naming it.
    std::wstring dumpPath;
    g_crashDumpPath = &dumpPath;
    g_crashDumpWritten = false;
    RaiseExceptionForCrashDumpTest();
    g_crashDumpPath = nullptr;
    ASSERT_TRUE(g_crashDumpWritten);
    ASSERT_TRUE(!dumpPath.empty() && std::filesystem::exists(dumpPath));
    if (!dumpPath.empty() && std::filesystem::exists(dumpPath)) {
        const std::string head = ReadFileText(dumpPath).substr(0, 4);
        ASSERT_TRUE(head == "MDMP");
    }
    {
        const std::string text = ReadFileText(dir / L"pellic.log");
        ASSERT_TRUE(text.find("unhandled exception error 3763358769 (0xE0504C31)") != std::string::npos);
        ASSERT_TRUE(text.find(", dump crash-") != std::string::npos);
    }

    // Pruning keeps the newest dumps (names sort by time).
    for (int i = 1; i <= 6; ++i) {
        std::ofstream(dir / (L"crash-20200101-00000" + std::to_wstring(i) + L"-1.dmp")) << "x";
    }
    pellic::PruneCrashDumps(dir.wstring(), 3);
    int remaining = 0;
    for (const auto& entry : std::filesystem::directory_iterator(dir)) {
        const std::wstring name = entry.path().filename().wstring();
        if (name.starts_with(L"crash-") && name.ends_with(L".dmp")) {
            ++remaining;
        }
    }
    ASSERT_EQ(remaining, 3);
    ASSERT_TRUE(!std::filesystem::exists(dir / L"crash-20200101-000001-1.dmp"));

    pellic::SetLogProcessRole(L"pellic");
    pellic::SetLogDirOverrideForTest(L"");
}

void TestUiText() {
    // Start without a setting so the checks below see the Windows display language.
    pellic::ApplyUiLanguagePreference(pellic::UiLanguagePreference::Auto);
    pellic::SetUiLanguageOverrideForTest(std::nullopt);

    // The first preferred UI language decides: only a Japanese tag selects Japanese, and an empty
    // list falls back to the Windows default UI language.
    const LANGID japaneseId = MAKELANGID(LANG_JAPANESE, SUBLANG_DEFAULT);
    const LANGID englishId = MAKELANGID(LANG_ENGLISH, SUBLANG_ENGLISH_US);
    ASSERT_TRUE(pellic::ChooseUiLanguage({L"ja-JP"}, englishId) == pellic::UiLanguage::Japanese);
    ASSERT_TRUE(pellic::ChooseUiLanguage({L"ja"}, englishId) == pellic::UiLanguage::Japanese);
    ASSERT_TRUE(pellic::ChooseUiLanguage({L"JA-jp"}, englishId) == pellic::UiLanguage::Japanese);
    ASSERT_TRUE(pellic::ChooseUiLanguage({L"ja-JP", L"en-US"}, englishId) == pellic::UiLanguage::Japanese);
    ASSERT_TRUE(pellic::ChooseUiLanguage({L"en-US"}, japaneseId) == pellic::UiLanguage::English);
    ASSERT_TRUE(pellic::ChooseUiLanguage({L"en-US", L"ja-JP"}, japaneseId) == pellic::UiLanguage::English);
    ASSERT_TRUE(pellic::ChooseUiLanguage({L"fr-FR"}, japaneseId) == pellic::UiLanguage::English);
    ASSERT_TRUE(pellic::ChooseUiLanguage({}, japaneseId) == pellic::UiLanguage::Japanese);
    ASSERT_TRUE(pellic::ChooseUiLanguage({}, englishId) == pellic::UiLanguage::English);
    ASSERT_TRUE(pellic::ChooseUiLanguage({L""}, japaneseId) == pellic::UiLanguage::Japanese);

    // Every id has both languages filled in, the English column carries no Japanese characters, and
    // no entry falls back to the same text in both languages (which would mean an untranslated row).
    const auto containsJapanese = [](const std::wstring& text) {
        for (const wchar_t c : text) {
            const bool japanese = (c >= 0x3040 && c <= 0x30FF) ||   // hiragana / katakana
                                  (c >= 0x3400 && c <= 0x4DBF) ||   // CJK extension A
                                  (c >= 0x4E00 && c <= 0x9FFF) ||   // CJK unified ideographs
                                  (c >= 0xFF01 && c <= 0xFF60) ||   // full-width forms
                                  (c >= 0xFFE0 && c <= 0xFFE6);     // full-width signs
            if (japanese) {
                return true;
            }
        }
        return false;
    };
    int checkedIds = 0;
    for (int i = 0; i < static_cast<int>(pellic::UiTextId::Count); ++i) {
        const auto id = static_cast<pellic::UiTextId>(i);
        pellic::SetUiLanguageOverrideForTest(pellic::UiLanguage::Japanese);
        const std::wstring japanese = pellic::UiText(id);
        pellic::SetUiLanguageOverrideForTest(pellic::UiLanguage::English);
        const std::wstring english = pellic::UiText(id);
        ASSERT_TRUE(!japanese.empty());
        ASSERT_TRUE(!english.empty());
        ASSERT_TRUE(english != japanese);
        ASSERT_TRUE(!containsJapanese(english));
        ++checkedIds;
    }
    ASSERT_EQ(checkedIds, static_cast<int>(pellic::UiTextId::Count));

    // The Japanese column is the 1.0.0 wording verbatim; the English column follows Windows
    // conventions. Both come from the same table, so a lookup cannot drift between languages.
    pellic::SetUiLanguageOverrideForTest(pellic::UiLanguage::Japanese);
    ASSERT_TRUE(std::wstring(pellic::UiText(pellic::UiTextId::TrayExit)) == L"\u7d42\u4e86");
    ASSERT_TRUE(std::wstring(pellic::UiText(pellic::UiTextId::TraySettings)) == L"\u8a2d\u5b9a...");
    ASSERT_TRUE(std::wstring(pellic::UiText(pellic::UiTextId::TrayAbout)) ==
                L"Pellic \u306b\u3064\u3044\u3066");
    pellic::SetUiLanguageOverrideForTest(pellic::UiLanguage::English);
    ASSERT_TRUE(std::wstring(pellic::UiText(pellic::UiTextId::TrayExit)) == L"Exit");
    ASSERT_TRUE(std::wstring(pellic::UiText(pellic::UiTextId::TraySettings)) == L"Settings...");
    ASSERT_TRUE(std::wstring(pellic::UiText(pellic::UiTextId::TrayAbout)) == L"About Pellic");
    ASSERT_TRUE(std::wstring(pellic::UiText(pellic::UiTextId::SettingsCaptureElevated)) ==
                L"Capture over elevated apps");
    ASSERT_TRUE(std::wstring(pellic::UiText(pellic::UiTextId::EditorSaveCopy)) == L"Save copy");
    ASSERT_TRUE(std::wstring(pellic::UiText(pellic::UiTextId::EditorSaveOverwrite)) == L"Overwrite");

    // Without an override the language is the one resolved from this machine's display language.
    pellic::SetUiLanguageOverrideForTest(std::nullopt);
    const pellic::UiLanguage detected = pellic::CurrentUiLanguage();
    ASSERT_TRUE(detected == pellic::UiLanguage::Japanese || detected == pellic::UiLanguage::English);

    // The setting comes first, then the Windows display language, and the test override stays above
    // both: `ja` wins over an English Windows, `en` over a Japanese one, `auto` goes back to the
    // detection, and the override beats whatever the setting says.
    pellic::ApplyUiLanguagePreference(pellic::UiLanguagePreference::Japanese);
    ASSERT_TRUE(pellic::CurrentUiLanguage() == pellic::UiLanguage::Japanese);
    ASSERT_TRUE(std::wstring(pellic::UiText(pellic::UiTextId::TrayExit)) == L"\u7d42\u4e86");
    pellic::ApplyUiLanguagePreference(pellic::UiLanguagePreference::English);
    ASSERT_TRUE(pellic::CurrentUiLanguage() == pellic::UiLanguage::English);
    ASSERT_TRUE(std::wstring(pellic::UiText(pellic::UiTextId::TrayExit)) == L"Exit");
    pellic::SetUiLanguageOverrideForTest(pellic::UiLanguage::Japanese);
    ASSERT_TRUE(pellic::CurrentUiLanguage() == pellic::UiLanguage::Japanese);
    ASSERT_TRUE(std::wstring(pellic::UiText(pellic::UiTextId::TrayExit)) == L"\u7d42\u4e86");
    pellic::SetUiLanguageOverrideForTest(std::nullopt);
    ASSERT_TRUE(pellic::CurrentUiLanguage() == pellic::UiLanguage::English);
    pellic::ApplyUiLanguagePreference(pellic::UiLanguagePreference::Auto);
    ASSERT_TRUE(pellic::CurrentUiLanguage() == detected);
    ASSERT_TRUE(std::wstring(pellic::UiLanguageCode(pellic::UiLanguage::Japanese)) == L"ja");
    ASSERT_TRUE(std::wstring(pellic::UiLanguageCode(pellic::UiLanguage::English)) == L"en");
}

int main(int argc, char** argv) {
    if (argc > 1 && std::strcmp(argv[1], "--relaunch-probe") == 0) {
        return 0;  // see TestPackagedMode
    }
    TestClassLayoutAgreesAcrossTranslationUnits();
    TestWinUtilsAndTheme();
    TestGdiplusScopeAndMemoryTrim();
    TestImageBufferOperations();
    TestImageSaveLoadThumbnailAndNoLock();
    TestWicThumbnailFastDecode();
    TestClipboardCopy();
    TestStorage();
    TestLegacyMigration();
    TestThumbnailDiskCache();
    TestWindowSnap();
    TestOleDragDropDataObject();
    TestEditorRenderComposited();
    TestSettingsPersistence();
    TestGuideColor();
    TestSettingsLayout();
    TestMultiMonitorCropAndStitch();
    TestPortableMode();
    TestPackagedSettingsLayout();
    TestPackagedMode();
    TestHotkeyModel();
    TestSystemHotkeys();
    TestRecordSettingsAndHotkeysPersistence();
    TestActiveMonitorSelection();
    TestControlBarPlacement();
    TestRecordOptionsAndArgs();
    TestVideoStorage();
    TestCaptureEscapeKeyDecision();
    TestElementSnapLogic();
    TestLosslessPngSaving();
    TestUiText();
    TestLogging();

    std::printf("\nSummary: %d checks, %d failed\n", g_totalChecks, g_failedChecks);
    return (g_failedChecks == 0) ? 0 : 1;
}
