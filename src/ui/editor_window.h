#pragma once

#include <windows.h>

#include <cstdint>
#include <functional>
#include <memory>
#include <string>
#include <vector>

#include "core/image_buffer.h"

namespace pellic {

enum class EditorTool {
    View,
    Crop,
    Rectangle,
    Ellipse,
    Mosaic,  // annotation kind only: the toolbar draws mosaics with the Rectangle / Ellipse tools
    Text
};

struct EditorAnnotation {
    EditorTool kind = EditorTool::Rectangle;  // Rectangle, Ellipse, Mosaic, or Text
    RECT bounds{};                            // Image pixel coordinates (normalized)
    COLORREF color = RGB(0xEF, 0x44, 0x44);
    int strokeWidth = 4;                      // For outline mode
    bool filled = true;                       // Fill vs outline for Rectangle / Ellipse
    int mosaicBlockSize = 14;                 // For Mosaic
    bool ellipse = false;                     // For Mosaic: pixelate only the inscribed ellipse
    std::wstring text;                        // For Text: lines separated by '\n'
    int fontSize = 28;                        // For Text: em size in image pixels
};

struct EditorCallbacks {
    std::function<void(const std::wstring& savedPath, bool isCopy)> onSaved;
    std::function<void()> onClosed;
    // Format for "save as copy" (new files); overwrite keeps the current file's own format.
    // Unset means JPEG.
    std::function<ImageFormat()> imageFormatForNewSave;
};

class EditorWindow {
public:
    EditorWindow();
    ~EditorWindow();

    EditorWindow(const EditorWindow&) = delete;
    EditorWindow& operator=(const EditorWindow&) = delete;

    bool Open(
        HINSTANCE hInst,
        HWND ownerHwnd,
        const std::wstring& imagePath,
        const EditorCallbacks& callbacks);

    void CloseAndRelease();
    // The interface language changed: re-measure the toolbar, re-send the tooltip texts and repaint,
    // keeping the open image and its unsaved annotations as they are.
    void RefreshLanguage();
    bool IsOpen() const noexcept;
    HWND Handle() const noexcept;

    // Pure rendering helper (also used for unit testing)
    static ImageBuffer RenderComposited(
        const ImageBuffer& baseImage,
        const std::vector<EditorAnnotation>& annotations);

private:
    struct Impl;
    static LRESULT CALLBACK WndProc(HWND hwnd, UINT msg, WPARAM wParam, LPARAM lParam);
    std::unique_ptr<Impl> impl_;
};

}  // namespace pellic
