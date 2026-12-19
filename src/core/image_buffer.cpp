#include "core/image_buffer.h"

#include <objidl.h>
#include <gdiplus.h>
#include <shlwapi.h>
#include <wincodec.h>

#include <wrl/client.h>

#include <algorithm>
#include <climits>
#include <cmath>
#include <cstring>
#include <memory>
#include <utility>
#include <vector>

#include "core/file_drop.h"
#include "core/gdiplus_scope.h"

namespace pellic {

namespace {

struct ScopedFileHandle {
    HANDLE handle = INVALID_HANDLE_VALUE;
    ~ScopedFileHandle() {
        if (handle != INVALID_HANDLE_VALUE) {
            ::CloseHandle(handle);
        }
    }
};

struct ScopedIStream {
    IStream* ptr = nullptr;
    ~ScopedIStream() {
        if (ptr) {
            ptr->Release();
        }
    }
};

bool ReadFileBytes(const std::wstring& path, std::vector<uint8_t>& outBytes) {
    outBytes.clear();
    ScopedFileHandle file;
    file.handle = ::CreateFileW(
        path.c_str(),
        GENERIC_READ,
        FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE,
        nullptr,
        OPEN_EXISTING,
        FILE_ATTRIBUTE_NORMAL,
        nullptr);
    if (file.handle == INVALID_HANDLE_VALUE) {
        return false;
    }

    LARGE_INTEGER fileSize{};
    if (!::GetFileSizeEx(file.handle, &fileSize) || fileSize.QuadPart <= 0) {
        return false;
    }
    if (fileSize.QuadPart > static_cast<LONGLONG>(256LL * 1024LL * 1024LL)) {
        return false;
    }

    outBytes.resize(static_cast<size_t>(fileSize.QuadPart));
    size_t totalRead = 0;
    while (totalRead < outBytes.size()) {
        const size_t remaining = outBytes.size() - totalRead;
        const DWORD chunk = static_cast<DWORD>((std::min)(remaining, static_cast<size_t>(16u * 1024u * 1024u)));
        DWORD bytesRead = 0;
        if (!::ReadFile(file.handle, outBytes.data() + totalRead, chunk, &bytesRead, nullptr)) {
            outBytes.clear();
            return false;
        }
        if (bytesRead == 0) {
            break;
        }
        totalRead += bytesRead;
    }
    outBytes.resize(totalRead);
    return !outBytes.empty();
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

struct ScopedComApartment {
    HRESULT hr = E_FAIL;
    bool initialized = false;

    ScopedComApartment() noexcept {
        hr = ::CoInitializeEx(nullptr, COINIT_MULTITHREADED);
        initialized = (hr == S_OK || hr == S_FALSE);
    }

    ~ScopedComApartment() {
        if (initialized) {
            ::CoUninitialize();
        }
    }

    ScopedComApartment(const ScopedComApartment&) = delete;
    ScopedComApartment& operator=(const ScopedComApartment&) = delete;

    // RPC_E_CHANGED_MODE means COM is already initialized on this thread (e.g. STA UI thread).
    bool Usable() const noexcept {
        return SUCCEEDED(hr) || hr == RPC_E_CHANGED_MODE;
    }
};

struct ThumbFitSize {
    int width = 0;
    int height = 0;
};

ThumbFitSize ComputeThumbFitSize(int srcW, int srcH, int maxWidth, int maxHeight) noexcept {
    ThumbFitSize fit{};
    if (srcW <= 0 || srcH <= 0 || maxWidth <= 0 || maxHeight <= 0) {
        return fit;
    }
    const double scaleX = static_cast<double>(maxWidth) / static_cast<double>(srcW);
    const double scaleY = static_cast<double>(maxHeight) / static_cast<double>(srcH);
    const double scale = (std::min)(1.0, (std::min)(scaleX, scaleY));
    fit.width = (std::max)(1, static_cast<int>(static_cast<double>(srcW) * scale + 0.5));
    fit.height = (std::max)(1, static_cast<int>(static_cast<double>(srcH) * scale + 0.5));
    return fit;
}

// Fast path: WIC decodes JPEG at a reduced DCT scale (1/2 .. 1/8) chosen as the closest
// supported size at or above the target, then a single high-quality scale reaches the final size.
// Returns an empty buffer when WIC cannot handle the file so the caller can fall back to GDI+.
ImageBuffer LoadThumbnailWithWic(const std::wstring& path, int maxWidth, int maxHeight) {
    using Microsoft::WRL::ComPtr;

    ScopedComApartment com;
    if (!com.Usable()) {
        return {};
    }

    ComPtr<IWICImagingFactory> factory;
    if (FAILED(::CoCreateInstance(
            CLSID_WICImagingFactory,
            nullptr,
            CLSCTX_INPROC_SERVER,
            IID_PPV_ARGS(&factory))) ||
        !factory) {
        return {};
    }

    ComPtr<IWICBitmapDecoder> decoder;
    if (FAILED(factory->CreateDecoderFromFilename(
            path.c_str(),
            nullptr,
            GENERIC_READ,
            WICDecodeMetadataCacheOnDemand,
            &decoder)) ||
        !decoder) {
        return {};
    }

    ComPtr<IWICBitmapFrameDecode> frame;
    if (FAILED(decoder->GetFrame(0, &frame)) || !frame) {
        return {};
    }

    UINT srcW = 0;
    UINT srcH = 0;
    if (FAILED(frame->GetSize(&srcW, &srcH)) || srcW == 0 || srcH == 0) {
        return {};
    }

    const ThumbFitSize fit = ComputeThumbFitSize(
        static_cast<int>(srcW),
        static_cast<int>(srcH),
        maxWidth,
        maxHeight);
    if (fit.width <= 0 || fit.height <= 0) {
        return {};
    }

    ComPtr<IWICBitmapSource> source;
    if (FAILED(frame.As(&source)) || !source) {
        return {};
    }

    UINT decodeW = srcW;
    UINT decodeH = srcH;
    ComPtr<IWICBitmapSourceTransform> transform;
    if (SUCCEEDED(source.As(&transform)) && transform) {
        UINT closestW = static_cast<UINT>(fit.width);
        UINT closestH = static_cast<UINT>(fit.height);
        if (SUCCEEDED(transform->GetClosestSize(&closestW, &closestH)) &&
            closestW > 0 && closestH > 0) {
            decodeW = closestW;
            decodeH = closestH;
        } else {
            transform.Reset();
        }
    }

    const UINT decodeStride = decodeW * 4u;
    std::vector<uint8_t> scratch(static_cast<size_t>(decodeStride) * static_cast<size_t>(decodeH));
    if (scratch.empty()) {
        return {};
    }

    if (transform) {
        WICPixelFormatGUID dstFormat = GUID_WICPixelFormat32bppBGRA;
        const WICRect decodeRect{0, 0, static_cast<INT>(decodeW), static_cast<INT>(decodeH)};
        if (FAILED(transform->CopyPixels(
                &decodeRect,
                decodeW,
                decodeH,
                &dstFormat,
                WICBitmapTransformRotate0,
                decodeStride,
                static_cast<UINT>(scratch.size()),
                scratch.data()))) {
            return {};
        }
    } else {
        const WICRect srcRect{0, 0, static_cast<INT>(srcW), static_cast<INT>(srcH)};
        if (FAILED(source->CopyPixels(
                &srcRect,
                decodeStride,
                static_cast<UINT>(scratch.size()),
                scratch.data()))) {
            return {};
        }
        decodeW = srcW;
        decodeH = srcH;
    }

    ImageBuffer out = ImageBuffer::Create(fit.width, fit.height);
    if (out.Empty()) {
        return {};
    }

    const size_t dstStride = static_cast<size_t>(out.Stride());
    const size_t dstRowBytes = static_cast<size_t>(fit.width) * 4u;

    if (decodeW == static_cast<UINT>(fit.width) && decodeH == static_cast<UINT>(fit.height)) {
        for (int y = 0; y < fit.height; ++y) {
            std::memcpy(
                out.Pixels() + static_cast<size_t>(y) * dstStride,
                scratch.data() + static_cast<size_t>(y) * static_cast<size_t>(decodeStride),
                dstRowBytes);
        }
        return out;
    }

    ComPtr<IWICBitmap> intermediate;
    if (FAILED(factory->CreateBitmapFromMemory(
            decodeW,
            decodeH,
            GUID_WICPixelFormat32bppBGRA,
            decodeStride,
            static_cast<UINT>(scratch.size()),
            scratch.data(),
            &intermediate)) ||
        !intermediate) {
        return {};
    }

    ComPtr<IWICBitmapScaler> scaler;
    if (FAILED(factory->CreateBitmapScaler(&scaler)) || !scaler) {
        return {};
    }
    if (FAILED(scaler->Initialize(
            intermediate.Get(),
            static_cast<UINT>(fit.width),
            static_cast<UINT>(fit.height),
            WICBitmapInterpolationModeHighQualityCubic))) {
        return {};
    }

    const WICRect finalRect{0, 0, fit.width, fit.height};
    if (FAILED(scaler->CopyPixels(
            &finalRect,
            static_cast<UINT>(dstStride),
            static_cast<UINT>(dstStride * static_cast<size_t>(fit.height)),
            out.Pixels()))) {
        return {};
    }

    return out;
}

ImageBuffer LoadThumbnailWithGdiplus(const std::wstring& path, int maxWidth, int maxHeight) {
    std::vector<uint8_t> bytes;
    if (!ReadFileBytes(path, bytes)) {
        return {};
    }
    if (bytes.size() > UINT_MAX) {
        return {};
    }

    ScopedIStream stream;
    stream.ptr = ::SHCreateMemStream(bytes.data(), static_cast<UINT>(bytes.size()));
    if (!stream.ptr) {
        return {};
    }

    GdiplusScope gdip;
    if (!gdip.IsActive()) {
        return {};
    }

    Gdiplus::Bitmap src(stream.ptr, FALSE);
    if (src.GetLastStatus() != Gdiplus::Ok) {
        return {};
    }

    const int srcW = static_cast<int>(src.GetWidth());
    const int srcH = static_cast<int>(src.GetHeight());
    if (srcW <= 0 || srcH <= 0) {
        return {};
    }

    const ThumbFitSize fit = ComputeThumbFitSize(srcW, srcH, maxWidth, maxHeight);
    if (fit.width <= 0 || fit.height <= 0) {
        return {};
    }

    ImageBuffer out = ImageBuffer::Create(fit.width, fit.height);
    if (out.Empty()) {
        return {};
    }

    Gdiplus::Bitmap dst(fit.width, fit.height, out.Stride(), PixelFormat32bppARGB, out.Pixels());
    if (dst.GetLastStatus() != Gdiplus::Ok) {
        return {};
    }

    Gdiplus::Graphics g(&dst);
    g.SetInterpolationMode(Gdiplus::InterpolationModeHighQualityBicubic);
    g.SetPixelOffsetMode(Gdiplus::PixelOffsetModeHighQuality);
    g.SetCompositingMode(Gdiplus::CompositingModeSourceCopy);
    g.SetSmoothingMode(Gdiplus::SmoothingModeHighQuality);
    if (g.DrawImage(&src, Gdiplus::Rect(0, 0, fit.width, fit.height), 0, 0, srcW, srcH, Gdiplus::UnitPixel) != Gdiplus::Ok) {
        return {};
    }
    return out;
}

}  // namespace

ImageBuffer::~ImageBuffer() {
    Reset();
}

ImageBuffer::ImageBuffer(ImageBuffer&& other) noexcept
    : bitmap_(std::move(other.bitmap_)),
      pixels_(std::exchange(other.pixels_, nullptr)),
      width_(std::exchange(other.width_, 0)),
      height_(std::exchange(other.height_, 0)),
      stride_(std::exchange(other.stride_, 0)) {}

ImageBuffer& ImageBuffer::operator=(ImageBuffer&& other) noexcept {
    if (this != &other) {
        Reset();
        bitmap_ = std::move(other.bitmap_);
        pixels_ = std::exchange(other.pixels_, nullptr);
        width_ = std::exchange(other.width_, 0);
        height_ = std::exchange(other.height_, 0);
        stride_ = std::exchange(other.stride_, 0);
    }
    return *this;
}

void ImageBuffer::Reset() noexcept {
    bitmap_.reset();
    pixels_ = nullptr;
    width_ = 0;
    height_ = 0;
    stride_ = 0;
}

ImageBuffer ImageBuffer::Create(int width, int height) {
    if (width <= 0 || height <= 0) {
        return {};
    }
    const int64_t stride64 = static_cast<int64_t>(width) * 4;
    const int64_t totalBytes64 = stride64 * static_cast<int64_t>(height);
    if (stride64 > INT_MAX || totalBytes64 > INT_MAX) {
        return {};
    }

    BITMAPINFO bmi{};
    bmi.bmiHeader.biSize = sizeof(BITMAPINFOHEADER);
    bmi.bmiHeader.biWidth = width;
    bmi.bmiHeader.biHeight = -height;  // top-down
    bmi.bmiHeader.biPlanes = 1;
    bmi.bmiHeader.biBitCount = 32;
    bmi.bmiHeader.biCompression = BI_RGB;

    void* bits = nullptr;
    UniqueHBitmap hbmp(::CreateDIBSection(nullptr, &bmi, DIB_RGB_COLORS, &bits, nullptr, 0));
    if (!hbmp || !bits) {
        return {};
    }

    ImageBuffer buf;
    buf.bitmap_ = std::move(hbmp);
    buf.pixels_ = static_cast<uint8_t*>(bits);
    buf.width_ = width;
    buf.height_ = height;
    buf.stride_ = static_cast<int>(stride64);
    std::memset(buf.pixels_, 0, static_cast<size_t>(totalBytes64));
    return buf;
}

ImageBuffer ImageBuffer::Clone() const {
    if (Empty()) {
        return {};
    }
    ImageBuffer copy = Create(width_, height_);
    if (copy.Empty()) {
        return {};
    }
    const size_t totalBytes = static_cast<size_t>(stride_) * static_cast<size_t>(height_);
    std::memcpy(copy.pixels_, pixels_, totalBytes);
    return copy;
}

namespace {
bool g_blankScreenFallbackForTest = false;
}  // namespace

void ImageBuffer::SetBlankScreenFallbackForTest(bool enabled) noexcept {
    g_blankScreenFallbackForTest = enabled;
}

ImageBuffer ImageBuffer::CaptureVirtualScreen(RECT& outVirtualRect) {
    const int vx = ::GetSystemMetrics(SM_XVIRTUALSCREEN);
    const int vy = ::GetSystemMetrics(SM_YVIRTUALSCREEN);
    const int vw = ::GetSystemMetrics(SM_CXVIRTUALSCREEN);
    const int vh = ::GetSystemMetrics(SM_CYVIRTUALSCREEN);
    outVirtualRect = RECT{vx, vy, vx + vw, vy + vh};

    ImageBuffer buf = Create(vw, vh);
    if (buf.Empty()) {
        return {};
    }

    HDC screenDC = ::GetDC(nullptr);
    if (!screenDC) {
        return {};
    }

    UniqueHDC memDC(::CreateCompatibleDC(screenDC));
    if (!memDC) {
        ::ReleaseDC(nullptr, screenDC);
        return {};
    }

    HGDIOBJ oldObj = ::SelectObject(memDC.get(), buf.Bitmap());
    const BOOL ok = ::BitBlt(
        memDC.get(),
        0,
        0,
        vw,
        vh,
        screenDC,
        vx,
        vy,
        SRCCOPY | CAPTUREBLT);
    ::SelectObject(memDC.get(), oldObj);
    ::ReleaseDC(nullptr, screenDC);
    ::GdiFlush();

    if (!ok) {
        if (!g_blankScreenFallbackForTest) {
            return {};
        }
        std::memset(buf.pixels_, 0x60, static_cast<size_t>(buf.stride_) * static_cast<size_t>(buf.height_));
    }

    // Ensure opaque alpha across all captured pixels so AlphaBlend / GDI+ never leaves transparent holes.
    for (int y = 0; y < buf.height_; ++y) {
        uint8_t* row = buf.pixels_ + static_cast<size_t>(y) * static_cast<size_t>(buf.stride_);
        for (int x = 0; x < buf.width_; ++x) {
            row[static_cast<size_t>(x) * 4 + 3] = 0xFF;
        }
    }
    return buf;
}

ImageBuffer ImageBuffer::LoadFromFile(const std::wstring& path) {
    if (path.empty()) {
        return {};
    }

    std::vector<uint8_t> bytes;
    if (!ReadFileBytes(path, bytes)) {
        return {};
    }

    if (bytes.size() > UINT_MAX) {
        return {};
    }

    ScopedIStream stream;
    stream.ptr = ::SHCreateMemStream(bytes.data(), static_cast<UINT>(bytes.size()));
    if (!stream.ptr) {
        return {};
    }

    GdiplusScope gdip;
    if (!gdip.IsActive()) {
        return {};
    }

    Gdiplus::Bitmap bmp(stream.ptr, FALSE);
    if (bmp.GetLastStatus() != Gdiplus::Ok) {
        return {};
    }

    const int w = static_cast<int>(bmp.GetWidth());
    const int h = static_cast<int>(bmp.GetHeight());
    if (w <= 0 || h <= 0) {
        return {};
    }

    ImageBuffer out = Create(w, h);
    if (out.Empty()) {
        return {};
    }

    Gdiplus::Rect lockRect(0, 0, w, h);
    Gdiplus::BitmapData data{};
    if (bmp.LockBits(&lockRect, Gdiplus::ImageLockModeRead, PixelFormat32bppARGB, &data) != Gdiplus::Ok) {
        return {};
    }

    const auto* srcBase = static_cast<const uint8_t*>(data.Scan0);
    const int srcStride = data.Stride;
    const size_t rowBytes = static_cast<size_t>(w) * 4;
    for (int y = 0; y < h; ++y) {
        const uint8_t* srcRow = (srcStride >= 0)
            ? (srcBase + static_cast<size_t>(y) * static_cast<size_t>(srcStride))
            : (srcBase + static_cast<size_t>(h - 1 - y) * static_cast<size_t>(-srcStride));
        uint8_t* dstRow = out.pixels_ + static_cast<size_t>(y) * static_cast<size_t>(out.stride_);
        std::memcpy(dstRow, srcRow, rowBytes);
    }

    bmp.UnlockBits(&data);
    return out;
}

ImageBuffer ImageBuffer::LoadThumbnail(const std::wstring& path, int maxWidth, int maxHeight) {
    if (path.empty() || maxWidth <= 0 || maxHeight <= 0) {
        return {};
    }

    ImageBuffer fast = LoadThumbnailWithWic(path, maxWidth, maxHeight);
    if (!fast.Empty()) {
        return fast;
    }
    return LoadThumbnailWithGdiplus(path, maxWidth, maxHeight);
}

namespace {

// Encodes to a temp file next to the destination, then renames over it, so a failed or
// interrupted save never leaves a truncated file at the destination path.
bool SaveEncodedToFile(const ImageBuffer& buf, const wchar_t* mimeType, INT pixelFormat,
                       Gdiplus::EncoderParameters* encoderParams, const std::wstring& path) {
    const std::wstring tmpPath = path + L".tmp";

    bool savedTmp = false;
    {
        GdiplusScope gdip;
        if (!gdip.IsActive()) {
            return false;
        }

        CLSID encoderClsid{};
        if (!GetEncoderClsid(mimeType, encoderClsid)) {
            return false;
        }

        Gdiplus::Bitmap bmp(
            buf.Width(),
            buf.Height(),
            buf.Stride(),
            pixelFormat,
            const_cast<uint8_t*>(buf.Pixels()));
        if (bmp.GetLastStatus() != Gdiplus::Ok) {
            return false;
        }

        savedTmp = (bmp.Save(tmpPath.c_str(), &encoderClsid, encoderParams) == Gdiplus::Ok);
    }

    if (!savedTmp) {
        ::DeleteFileW(tmpPath.c_str());
        return false;
    }

    if (!::MoveFileExW(tmpPath.c_str(), path.c_str(), MOVEFILE_REPLACE_EXISTING | MOVEFILE_WRITE_THROUGH)) {
        ::DeleteFileW(tmpPath.c_str());
        return false;
    }

    return true;
}

}  // namespace

bool ImageBuffer::SaveAsJpeg(const std::wstring& path, int quality) const {
    if (Empty() || path.empty()) {
        return false;
    }

    ULONG qualityValue = static_cast<ULONG>(std::clamp(quality, 1, 100));
    Gdiplus::EncoderParameters encoderParams{};
    encoderParams.Count = 1;
    encoderParams.Parameter[0].Guid = Gdiplus::EncoderQuality;
    encoderParams.Parameter[0].Type = Gdiplus::EncoderParameterValueTypeLong;
    encoderParams.Parameter[0].NumberOfValues = 1;
    encoderParams.Parameter[0].Value = &qualityValue;

    return SaveEncodedToFile(*this, L"image/jpeg", PixelFormat32bppRGB, &encoderParams, path);
}

bool ImageBuffer::SaveAsPng(const std::wstring& path) const {
    if (Empty() || path.empty()) {
        return false;
    }

    // Screenshots are opaque: 32bppRGB ignores the alpha byte (GDI drawing in the editor can
    // leave it at 0), so the PNG never comes out transparent. Colour channels are lossless.
    return SaveEncodedToFile(*this, L"image/png", PixelFormat32bppRGB, nullptr, path);
}

bool ImageBuffer::SaveAs(const std::wstring& path, ImageFormat format) const {
    return format == ImageFormat::Png ? SaveAsPng(path) : SaveAsJpeg(path, 92);
}

ImageBuffer ImageBuffer::Crop(const RECT& localRect) const {
    if (Empty()) {
        return {};
    }

    const int left = std::clamp(static_cast<int>(localRect.left), 0, width_);
    const int top = std::clamp(static_cast<int>(localRect.top), 0, height_);
    const int right = std::clamp(static_cast<int>(localRect.right), 0, width_);
    const int bottom = std::clamp(static_cast<int>(localRect.bottom), 0, height_);
    if (right <= left || bottom <= top) {
        return {};
    }

    const int cropW = right - left;
    const int cropH = bottom - top;
    ImageBuffer out = Create(cropW, cropH);
    if (out.Empty()) {
        return {};
    }

    const size_t copyBytes = static_cast<size_t>(cropW) * 4;
    const size_t srcOffsetX = static_cast<size_t>(left) * 4;
    for (int y = 0; y < cropH; ++y) {
        const uint8_t* srcRow = pixels_ + static_cast<size_t>(top + y) * static_cast<size_t>(stride_) + srcOffsetX;
        uint8_t* dstRow = out.pixels_ + static_cast<size_t>(y) * static_cast<size_t>(out.stride_);
        std::memcpy(dstRow, srcRow, copyBytes);
    }
    return out;
}

ImageBuffer ImageBuffer::CropAndStitchMonitors(
    const RECT& virtualRect,
    const RECT& selectedScreenRect,
    const std::vector<RECT>& monitorRects) const {
    if (Empty() ||
        selectedScreenRect.right <= selectedScreenRect.left ||
        selectedScreenRect.bottom <= selectedScreenRect.top) {
        return {};
    }

    RECT localFallback = selectedScreenRect;
    ::OffsetRect(&localFallback, -virtualRect.left, -virtualRect.top);

    std::vector<RECT> intersected;
    intersected.reserve(monitorRects.size());
    for (const RECT& mon : monitorRects) {
        if (mon.right <= mon.left || mon.bottom <= mon.top) {
            continue;
        }
        RECT inter{};
        if (::IntersectRect(&inter, &selectedScreenRect, &mon) &&
            (inter.right - inter.left) >= 1 &&
            (inter.bottom - inter.top) >= 1) {
            intersected.push_back(mon);
        }
    }

    if (intersected.size() <= 1) {
        return Crop(localFallback);
    }

    bool allIdenticalVertical = true;
    for (size_t i = 1; i < intersected.size(); ++i) {
        if (intersected[i].top != intersected[0].top ||
            intersected[i].bottom != intersected[0].bottom) {
            allIdenticalVertical = false;
            break;
        }
    }
    if (allIdenticalVertical) {
        return Crop(localFallback);
    }

    std::sort(intersected.begin(), intersected.end(), [](const RECT& a, const RECT& b) {
        if (a.left != b.left) {
            return a.left < b.left;
        }
        return a.top < b.top;
    });

    constexpr LONG kFullHeightTolerancePx = 32;
    bool fullHeightAcrossMonitors = false;
    for (const RECT& mon : intersected) {
        if (selectedScreenRect.top <= mon.top + kFullHeightTolerancePx &&
            selectedScreenRect.bottom >= mon.bottom - kFullHeightTolerancePx) {
            fullHeightAcrossMonitors = true;
            break;
        }
    }

    struct MonitorSlice {
        RECT localSrcRect{};
        int srcW = 0;
        int srcH = 0;
        int scaledW = 0;
    };

    std::vector<MonitorSlice> slices;
    slices.reserve(intersected.size());
    int targetH = 0;

    for (const RECT& mon : intersected) {
        const LONG x0 = (std::max)(selectedScreenRect.left, mon.left);
        const LONG x1 = (std::min)(selectedScreenRect.right, mon.right);
        const LONG y0 = fullHeightAcrossMonitors
            ? mon.top
            : (std::max)(selectedScreenRect.top, mon.top);
        const LONG y1 = fullHeightAcrossMonitors
            ? mon.bottom
            : (std::min)(selectedScreenRect.bottom, mon.bottom);
        if (x1 <= x0 || y1 <= y0) {
            continue;
        }

        const int lx0 = std::clamp(static_cast<int>(x0 - virtualRect.left), 0, width_);
        const int ly0 = std::clamp(static_cast<int>(y0 - virtualRect.top), 0, height_);
        const int lx1 = std::clamp(static_cast<int>(x1 - virtualRect.left), 0, width_);
        const int ly1 = std::clamp(static_cast<int>(y1 - virtualRect.top), 0, height_);
        if (lx1 <= lx0 || ly1 <= ly0) {
            continue;
        }

        MonitorSlice slice;
        slice.localSrcRect = RECT{lx0, ly0, lx1, ly1};
        slice.srcW = lx1 - lx0;
        slice.srcH = ly1 - ly0;
        targetH = (std::max)(targetH, slice.srcH);
        slices.push_back(slice);
    }

    if (slices.empty() || targetH <= 0) {
        return Crop(localFallback);
    }

    int64_t totalW64 = 0;
    bool needsUpscale = false;
    for (auto& slice : slices) {
        if (slice.srcH == targetH) {
            slice.scaledW = slice.srcW;
        } else {
            needsUpscale = true;
            const double ratio = static_cast<double>(targetH) / static_cast<double>(slice.srcH);
            const long w = std::lround(static_cast<double>(slice.srcW) * ratio);
            slice.scaledW = (std::max)(1, static_cast<int>(w));
        }
        totalW64 += static_cast<int64_t>(slice.scaledW);
    }

    if (totalW64 <= 0 || totalW64 > INT_MAX) {
        return {};
    }

    const int totalW = static_cast<int>(totalW64);
    ImageBuffer out = Create(totalW, targetH);
    if (out.Empty()) {
        return {};
    }

    // Copy native-height slices directly with zero resampling.
    int dstX = 0;
    for (const auto& slice : slices) {
        if (slice.srcH == targetH) {
            const size_t copyBytes = static_cast<size_t>(slice.srcW) * 4;
            const size_t srcOffsetX = static_cast<size_t>(slice.localSrcRect.left) * 4;
            const size_t dstOffsetX = static_cast<size_t>(dstX) * 4;
            for (int y = 0; y < targetH; ++y) {
                const uint8_t* srcRow =
                    pixels_ +
                    static_cast<size_t>(slice.localSrcRect.top + y) * static_cast<size_t>(stride_) +
                    srcOffsetX;
                uint8_t* dstRow =
                    out.pixels_ +
                    static_cast<size_t>(y) * static_cast<size_t>(out.stride_) +
                    dstOffsetX;
                std::memcpy(dstRow, srcRow, copyBytes);
            }
        }
        dstX += slice.scaledW;
    }

    if (needsUpscale) {
        GdiplusScope gdip;
        if (!gdip.IsActive()) {
            return {};
        }

        Gdiplus::Bitmap dstBmp(totalW, targetH, out.stride_, PixelFormat32bppARGB, out.pixels_);
        if (dstBmp.GetLastStatus() != Gdiplus::Ok) {
            return {};
        }

        Gdiplus::Graphics g(&dstBmp);
        g.SetInterpolationMode(Gdiplus::InterpolationModeHighQualityBicubic);
        g.SetPixelOffsetMode(Gdiplus::PixelOffsetModeHighQuality);
        g.SetCompositingMode(Gdiplus::CompositingModeSourceCopy);
        g.SetSmoothingMode(Gdiplus::SmoothingModeHighQuality);

        Gdiplus::ImageAttributes imgAttrs;
        imgAttrs.SetWrapMode(Gdiplus::WrapModeTileFlipXY);

        dstX = 0;
        for (const auto& slice : slices) {
            if (slice.srcH < targetH) {
                ImageBuffer sliceBuf = Crop(slice.localSrcRect);
                if (sliceBuf.Empty()) {
                    return {};
                }
                for (int y = 0; y < sliceBuf.Height(); ++y) {
                    uint8_t* row = sliceBuf.Pixels() + static_cast<size_t>(y) * static_cast<size_t>(sliceBuf.Stride());
                    for (int x = 0; x < sliceBuf.Width(); ++x) {
                        row[static_cast<size_t>(x) * 4 + 3] = 0xFF;
                    }
                }

                Gdiplus::Bitmap sliceBmp(
                    sliceBuf.Width(),
                    sliceBuf.Height(),
                    sliceBuf.Stride(),
                    PixelFormat32bppARGB,
                    sliceBuf.Pixels());
                if (sliceBmp.GetLastStatus() != Gdiplus::Ok) {
                    return {};
                }

                const Gdiplus::Rect dstRect(dstX, 0, slice.scaledW, targetH);
                g.SetClip(dstRect);
                if (g.DrawImage(
                        &sliceBmp,
                        dstRect,
                        0,
                        0,
                        sliceBuf.Width(),
                        sliceBuf.Height(),
                        Gdiplus::UnitPixel,
                        &imgAttrs) != Gdiplus::Ok) {
                    return {};
                }
            }
            dstX += slice.scaledW;
        }
    }

    // Guarantee opaque alpha (0xFF) across the stitched output.
    for (int y = 0; y < out.height_; ++y) {
        uint8_t* row = out.pixels_ + static_cast<size_t>(y) * static_cast<size_t>(out.stride_);
        for (int x = 0; x < out.width_; ++x) {
            row[static_cast<size_t>(x) * 4 + 3] = 0xFF;
        }
    }

    return out;
}

void ImageBuffer::ApplyMosaic(const RECT& localRect, int blockSize, bool ellipse) {
    if (Empty() || blockSize <= 1) {
        return;
    }
    // Ellipse inscribed in the requested (unclamped) rectangle; pixel centres inside it.
    const double ecx = (static_cast<double>(localRect.left) + static_cast<double>(localRect.right)) * 0.5;
    const double ecy = (static_cast<double>(localRect.top) + static_cast<double>(localRect.bottom)) * 0.5;
    const double erx = (std::max)(0.5, std::abs(static_cast<double>(localRect.right - localRect.left)) * 0.5);
    const double ery = (std::max)(0.5, std::abs(static_cast<double>(localRect.bottom - localRect.top)) * 0.5);
    const auto inside = [&](int x, int y) noexcept {
        if (!ellipse) {
            return true;
        }
        const double dx = (static_cast<double>(x) + 0.5 - ecx) / erx;
        const double dy = (static_cast<double>(y) + 0.5 - ecy) / ery;
        return dx * dx + dy * dy <= 1.0;
    };

    const int left = std::clamp(static_cast<int>(localRect.left), 0, width_);
    const int top = std::clamp(static_cast<int>(localRect.top), 0, height_);
    const int right = std::clamp(static_cast<int>(localRect.right), 0, width_);
    const int bottom = std::clamp(static_cast<int>(localRect.bottom), 0, height_);
    if (right <= left || bottom <= top) {
        return;
    }

    for (int by = top; by < bottom; by += blockSize) {
        const int cellBottom = (std::min)(by + blockSize, bottom);
        for (int bx = left; bx < right; bx += blockSize) {
            const int cellRight = (std::min)(bx + blockSize, right);
            uint64_t sumB = 0;
            uint64_t sumG = 0;
            uint64_t sumR = 0;
            uint64_t sumA = 0;
            uint64_t count = 0;

            for (int y = by; y < cellBottom; ++y) {
                const uint8_t* row = pixels_ + static_cast<size_t>(y) * static_cast<size_t>(stride_);
                for (int x = bx; x < cellRight; ++x) {
                    if (!inside(x, y)) {
                        continue;
                    }
                    const size_t idx = static_cast<size_t>(x) * 4;
                    sumB += row[idx + 0];
                    sumG += row[idx + 1];
                    sumR += row[idx + 2];
                    sumA += row[idx + 3];
                    ++count;
                }
            }

            if (count == 0) {
                continue;
            }

            const uint8_t avgB = static_cast<uint8_t>(sumB / count);
            const uint8_t avgG = static_cast<uint8_t>(sumG / count);
            const uint8_t avgR = static_cast<uint8_t>(sumR / count);
            const uint8_t avgA = static_cast<uint8_t>(sumA / count);

            for (int y = by; y < cellBottom; ++y) {
                uint8_t* row = pixels_ + static_cast<size_t>(y) * static_cast<size_t>(stride_);
                for (int x = bx; x < cellRight; ++x) {
                    if (!inside(x, y)) {
                        continue;
                    }
                    const size_t idx = static_cast<size_t>(x) * 4;
                    row[idx + 0] = avgB;
                    row[idx + 1] = avgG;
                    row[idx + 2] = avgR;
                    row[idx + 3] = avgA;
                }
            }
        }
    }
}

bool ImageBuffer::CopyToClipboard(HWND owner, const std::wstring& savedPath) const {
    if (Empty()) {
        return false;
    }

    const size_t dstStride = ((static_cast<size_t>(width_) * 3 + 3) / 4) * 4;
    const size_t imageBytes = dstStride * static_cast<size_t>(height_);
    const size_t totalBytes = sizeof(BITMAPINFOHEADER) + imageBytes;

    UniqueHGlobal dib(::GlobalAlloc(GMEM_MOVEABLE, totalBytes));
    if (!dib) {
        return false;
    }

    void* locked = ::GlobalLock(dib.get());
    if (!locked) {
        return false;
    }

    auto* header = static_cast<BITMAPINFOHEADER*>(locked);
    std::memset(header, 0, sizeof(BITMAPINFOHEADER));
    header->biSize = sizeof(BITMAPINFOHEADER);
    header->biWidth = width_;
    header->biHeight = height_;  // positive = bottom-up DIB
    header->biPlanes = 1;
    header->biBitCount = 24;
    header->biCompression = BI_RGB;
    header->biSizeImage = static_cast<DWORD>(imageBytes);

    auto* dstBase = static_cast<uint8_t*>(locked) + sizeof(BITMAPINFOHEADER);
    for (int dstY = 0; dstY < height_; ++dstY) {
        const int srcY = height_ - 1 - dstY;
        const uint8_t* srcRow = pixels_ + static_cast<size_t>(srcY) * static_cast<size_t>(stride_);
        uint8_t* dstRow = dstBase + static_cast<size_t>(dstY) * dstStride;
        for (int x = 0; x < width_; ++x) {
            const size_t s = static_cast<size_t>(x) * 4;
            const size_t d = static_cast<size_t>(x) * 3;
            dstRow[d + 0] = srcRow[s + 0];
            dstRow[d + 1] = srcRow[s + 1];
            dstRow[d + 2] = srcRow[s + 2];
        }
        for (size_t pad = static_cast<size_t>(width_) * 3; pad < dstStride; ++pad) {
            dstRow[pad] = 0;
        }
    }

    ::GlobalUnlock(dib.get());
    auto files = CreateFileDrop({&savedPath, 1});

    bool opened = false;
    for (int attempt = 0; attempt < 10; ++attempt) {
        if (::OpenClipboard(owner)) {
            opened = true;
            break;
        }
        ::Sleep(10);
    }
    if (!opened) {
        return false;
    }

    // Publish the pixels first for applications that use the first format they understand.
    if (!::EmptyClipboard() || !::SetClipboardData(CF_DIB, dib.get())) {
        ::CloseClipboard();
        return false;
    }
    dib.release();

    bool complete = savedPath.empty();
    if (files && ::SetClipboardData(CF_HDROP, files.get())) {
        files.release();
        complete = true;
    }
    ::CloseClipboard();
    return complete;
}

}  // namespace pellic
