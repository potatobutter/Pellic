#pragma once

#include <windows.h>

#include <cstdint>
#include <string>
#include <vector>

#include "core/image_format.h"
#include "util/win_utils.h"

namespace pellic {

class ImageBuffer {
public:
    ImageBuffer() noexcept = default;
    ~ImageBuffer();

    ImageBuffer(const ImageBuffer&) = delete;
    ImageBuffer& operator=(const ImageBuffer&) = delete;

    ImageBuffer(ImageBuffer&& other) noexcept;
    ImageBuffer& operator=(ImageBuffer&& other) noexcept;

    void Reset() noexcept;

    static ImageBuffer Create(int width, int height);
    static ImageBuffer CaptureVirtualScreen(RECT& outVirtualRect);
    // Tests on a session without an input desktop (BitBlt of the screen fails): when enabled, a
    // failed screen read yields an opaque mid-gray buffer instead of an empty one.
    static void SetBlankScreenFallbackForTest(bool enabled) noexcept;
    static ImageBuffer LoadFromFile(const std::wstring& path);
    static ImageBuffer LoadThumbnail(const std::wstring& path, int maxWidth, int maxHeight);

    ImageBuffer Clone() const;
    bool SaveAsJpeg(const std::wstring& path, int quality = 92) const;
    bool SaveAsPng(const std::wstring& path) const;
    // Saves in the given format (JPEG quality 92 for Jpeg); the caller picks a path whose
    // extension matches the format, e.g. via GenerateNewCapturePath or ImageFormatForPath.
    bool SaveAs(const std::wstring& path, ImageFormat format) const;
    ImageBuffer Crop(const RECT& localRect) const;
    ImageBuffer CropAndStitchMonitors(
        const RECT& virtualRect,
        const RECT& selectedScreenRect,
        const std::vector<RECT>& monitorRects) const;
    // Pixelates localRect in blockSize cells. With ellipse, only pixels inside the ellipse
    // inscribed in localRect change, and each cell averages only those pixels.
    void ApplyMosaic(const RECT& localRect, int blockSize, bool ellipse = false);
    // A saved screenshot can also be pasted as a file. A failed file copy leaves the DIB available.
    bool CopyToClipboard(HWND owner = nullptr, const std::wstring& savedPath = {}) const;

    HBITMAP Bitmap() const noexcept { return bitmap_.get(); }
    uint8_t* Pixels() noexcept { return pixels_; }
    const uint8_t* Pixels() const noexcept { return pixels_; }
    int Width() const noexcept { return width_; }
    int Height() const noexcept { return height_; }
    int Stride() const noexcept { return stride_; }
    bool Empty() const noexcept { return !bitmap_ || pixels_ == nullptr || width_ <= 0 || height_ <= 0; }

private:
    UniqueHBitmap bitmap_;
    uint8_t* pixels_ = nullptr;
    int width_ = 0;
    int height_ = 0;
    int stride_ = 0;
};

}  // namespace pellic
