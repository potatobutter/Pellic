#include "ui/editor_window.h"

#include <windows.h>
#include <objidl.h>
#include <gdiplus.h>
#include <commctrl.h>
#include <windowsx.h>

#include <algorithm>
#include <array>
#include <cmath>
#include <cstddef>
#include <cstdint>
#include <deque>
#include <optional>
#include <string>
#include <utility>
#include <vector>

#include "core/gdiplus_scope.h"
#include "core/log.h"
#include "core/storage.h"
#include "core/ui_text.h"
#include "ui/theme.h"
#include "util/win_utils.h"

namespace pellic {

namespace {

constexpr wchar_t kEditorWindowClass[] = L"Pellic_Editor_Wnd";
constexpr int kDefaultWidthDip = 980;
constexpr int kDefaultHeightDip = 700;
constexpr int kMinWidthDip = 700;
constexpr int kMinHeightDip = 480;
constexpr int kToolbarHeightDip = 52;
constexpr int kCanvasPaddingDip = 20;
constexpr float kMaxZoom = 8.0f;
constexpr COLORREF kCanvasBgColor = theme::RgbHex(0x0F, 0x11, 0x15);

constexpr size_t kMaxUndoSteps = 25;
constexpr size_t kMaxHistoryBitmapBytes = static_cast<size_t>(128) * 1024 * 1024;
constexpr UINT_PTR kToastTimerId = 1;
constexpr UINT kToastTimerIntervalMs = 25;
constexpr ULONGLONG kToastDurationMs = 1800;
constexpr ULONGLONG kToastFadeMs = 260;

constexpr std::array<COLORREF, 6> kSwatchColors = {
    theme::kSwatchRed,
    theme::kSwatchAmber,
    theme::kSwatchGreen,
    theme::kSwatchBlue,
    theme::kSwatchWhite,
    theme::kSwatchBlack,
};

constexpr std::array<UiTextId, 6> kSwatchTooltipIds = {
    UiTextId::EditorColorRed,
    UiTextId::EditorColorAmber,
    UiTextId::EditorColorGreen,
    UiTextId::EditorColorBlue,
    UiTextId::EditorColorWhite,
    UiTextId::EditorColorBlack,
};

constexpr std::array<int, 3> kStrokeWidths = {2, 4, 8};
constexpr std::array<int, 3> kMosaicBlockSizes = {8, 14, 22};
constexpr std::array<int, 3> kTextSizes = {18, 28, 44};

constexpr UINT kMsgTextEditCommit = WM_APP + 61;  // lParam: the edit control
constexpr UINT kMsgTextEditCancel = WM_APP + 62;  // lParam: the edit control
constexpr UINT_PTR kTextEditSubclassId = 1;

enum class ToolbarItemId {
    ToolView = 0,
    ToolCrop,
    ToolRectangle,
    ToolEllipse,
    ToolText,
    StyleFill,
    StyleOutline,
    StyleMosaic,
    Swatch0,
    Swatch1,
    Swatch2,
    Swatch3,
    Swatch4,
    Swatch5,
    SizeS,
    SizeM,
    SizeL,
    Undo,
    Redo,
    SaveCopy,
    SaveOverwrite,
    Count
};

// How the Rectangle / Ellipse tools draw: a filled shape, an outline, or a mosaic of the area.
enum class ShapeStyle {
    Fill = 0,
    Outline,
    Mosaic
};

enum class DragMode {
    None = 0,
    Pan,
    DrawShape,
    DrawMosaic,
    CropCreate,
    CropAdjust,
    CropButton,
    ToolbarButton,
    EditAnnotation
};

enum class CropHandle {
    None = 0,
    Move,
    TopLeft,
    Top,
    TopRight,
    Right,
    BottomRight,
    Bottom,
    BottomLeft,
    Left
};

enum class CropButtonId {
    None = 0,
    Apply,
    Cancel
};

RECT NormalizeRect(RECT rc) noexcept {
    if (rc.left > rc.right) {
        std::swap(rc.left, rc.right);
    }
    if (rc.top > rc.bottom) {
        std::swap(rc.top, rc.bottom);
    }
    return rc;
}

RECT ClampRectToImage(RECT rc, int imgW, int imgH) noexcept {
    rc = NormalizeRect(rc);
    rc.left = std::clamp(static_cast<int>(rc.left), 0, imgW);
    rc.top = std::clamp(static_cast<int>(rc.top), 0, imgH);
    rc.right = std::clamp(static_cast<int>(rc.right), 0, imgW);
    rc.bottom = std::clamp(static_cast<int>(rc.bottom), 0, imgH);
    return rc;
}

bool RectEquals(const RECT& a, const RECT& b) noexcept {
    return a.left == b.left && a.top == b.top && a.right == b.right && a.bottom == b.bottom;
}

// Applies a resize-handle drag (current image point curIx/curIy) to rc, keeping at least
// minSize on each side. Shared by the crop rectangle and annotation resizing.
template <typename Handle>
RECT ResizeRectByHandle(RECT rc, Handle handle, int curIx, int curIy, int minSize) noexcept {
    switch (handle) {
    case Handle::TopLeft:
        rc.left = (std::min)(curIx, static_cast<int>(rc.right) - minSize);
        rc.top = (std::min)(curIy, static_cast<int>(rc.bottom) - minSize);
        break;
    case Handle::Top:
        rc.top = (std::min)(curIy, static_cast<int>(rc.bottom) - minSize);
        break;
    case Handle::TopRight:
        rc.right = (std::max)(curIx, static_cast<int>(rc.left) + minSize);
        rc.top = (std::min)(curIy, static_cast<int>(rc.bottom) - minSize);
        break;
    case Handle::Right:
        rc.right = (std::max)(curIx, static_cast<int>(rc.left) + minSize);
        break;
    case Handle::BottomRight:
        rc.right = (std::max)(curIx, static_cast<int>(rc.left) + minSize);
        rc.bottom = (std::max)(curIy, static_cast<int>(rc.top) + minSize);
        break;
    case Handle::Bottom:
        rc.bottom = (std::max)(curIy, static_cast<int>(rc.top) + minSize);
        break;
    case Handle::BottomLeft:
        rc.left = (std::min)(curIx, static_cast<int>(rc.right) - minSize);
        rc.bottom = (std::max)(curIy, static_cast<int>(rc.top) + minSize);
        break;
    case Handle::Left:
        rc.left = (std::min)(curIx, static_cast<int>(rc.right) - minSize);
        break;
    default:
        break;
    }
    return rc;
}

// Whether image point (fx, fy) hits an annotation: filled shapes and mosaics anywhere
// inside their own area, outlines only near their stroke (tol image px around it), so
// clicks inside an outline still reach what is below.
bool AnnotationContainsPoint(const EditorAnnotation& ann, double fx, double fy, double tol) noexcept {
    const RECT rc = NormalizeRect(ann.bounds);
    const double l = rc.left, t = rc.top, r = rc.right, b = rc.bottom;
    const bool solid = ann.kind == EditorTool::Mosaic || ann.filled;
    const bool ellipse = ann.kind == EditorTool::Ellipse || (ann.kind == EditorTool::Mosaic && ann.ellipse);
    const double half = solid ? 0.0 : (static_cast<double>((std::max)(1, ann.strokeWidth)) * 0.5 + tol);
    if (fx < l - half - tol || fx > r + half + tol || fy < t - half - tol || fy > b + half + tol) {
        return false;
    }
    if (!ellipse) {
        if (solid) {
            return fx >= l && fx <= r && fy >= t && fy <= b;
        }
        const bool insideInner = fx > l + half && fx < r - half && fy > t + half && fy < b - half;
        return !insideInner;
    }
    const double cx = (l + r) * 0.5, cy = (t + b) * 0.5;
    const double rx = (std::max)(0.5, (r - l) * 0.5), ry = (std::max)(0.5, (b - t) * 0.5);
    const auto norm = [&](double ex, double ey) {
        const double dx = (fx - cx) / ex, dy = (fy - cy) / ey;
        return dx * dx + dy * dy;
    };
    if (solid) {
        return norm(rx, ry) <= 1.0;
    }
    if (norm(rx + half, ry + half) > 1.0) {
        return false;
    }
    return rx <= half || ry <= half || norm(rx - half, ry - half) >= 1.0;
}

std::wstring ExtractFileName(const std::wstring& path) {
    const size_t pos = path.find_last_of(L"\\/");
    if (pos == std::wstring::npos) {
        return path;
    }
    return path.substr(pos + 1);
}

size_t BufferByteSize(const ImageBuffer& buf) noexcept {
    if (buf.Empty()) {
        return 0;
    }
    return static_cast<size_t>(buf.Stride()) * static_cast<size_t>(buf.Height());
}

// Text annotations: bold UI font, em size in image pixels, typographic layout (no padding)
// so the drawn text starts exactly at bounds.left / bounds.top like the edit control did.
void ConfigureTextFormat(Gdiplus::StringFormat& fmt) {
    fmt.SetFormatFlags(
        fmt.GetFormatFlags() | Gdiplus::StringFormatFlagsMeasureTrailingSpaces | Gdiplus::StringFormatFlagsNoClip);
}

std::wstring TextForLayout(const std::wstring& text) {
    // A trailing empty line (Shift+Enter at the end) still takes room.
    if (text.empty() || text.back() == L'\n') {
        return text + L" ";
    }
    return text;
}

SIZE MeasureTextAnnotation(const std::wstring& text, int fontSize) {
    Gdiplus::Bitmap bmp(1, 1, PixelFormat32bppARGB);
    Gdiplus::Graphics g(&bmp);
    g.SetTextRenderingHint(Gdiplus::TextRenderingHintAntiAlias);
    Gdiplus::FontFamily family(theme::ResolvePreferredUiFontName());
    Gdiplus::Font font(&family, static_cast<Gdiplus::REAL>(fontSize), Gdiplus::FontStyleBold, Gdiplus::UnitPixel);
    Gdiplus::StringFormat fmt(Gdiplus::StringFormat::GenericTypographic());
    ConfigureTextFormat(fmt);
    const std::wstring layout = TextForLayout(text);
    Gdiplus::RectF box;
    g.MeasureString(layout.c_str(), static_cast<INT>(layout.size()), &font, Gdiplus::PointF(0.0f, 0.0f), &fmt, &box);
    return SIZE{
        static_cast<LONG>(std::ceil(box.Width)) + 1,
        static_cast<LONG>(std::ceil(box.Height)) + 1};
}

void DrawTextAnnotation(Gdiplus::Graphics& g, const EditorAnnotation& ann) {
    if (ann.text.empty()) {
        return;
    }
    g.SetTextRenderingHint(Gdiplus::TextRenderingHintAntiAlias);
    Gdiplus::FontFamily family(theme::ResolvePreferredUiFontName());
    Gdiplus::Font font(&family, static_cast<Gdiplus::REAL>(ann.fontSize), Gdiplus::FontStyleBold, Gdiplus::UnitPixel);
    Gdiplus::StringFormat fmt(Gdiplus::StringFormat::GenericTypographic());
    ConfigureTextFormat(fmt);
    Gdiplus::SolidBrush brush(theme::ToGdiplusColor(ann.color, 255));
    const RECT rc = NormalizeRect(ann.bounds);
    g.DrawString(
        ann.text.c_str(),
        static_cast<INT>(ann.text.size()),
        &font,
        Gdiplus::PointF(static_cast<Gdiplus::REAL>(rc.left), static_cast<Gdiplus::REAL>(rc.top)),
        &fmt,
        &brush);
}

// Text bounds after resizing from start with a handle: the font scales with the drag and
// the box keeps the corner / edge opposite the handle.
RECT ScaledTextBounds(const RECT& start, const RECT& dragged, int startFontSize, bool horizontalOnly, bool anchorRight,
                      bool anchorBottom, const std::wstring& text, int& outFontSize) {
    const double startW = (std::max)(1L, start.right - start.left);
    const double startH = (std::max)(1L, start.bottom - start.top);
    const double scale = horizontalOnly ? static_cast<double>(dragged.right - dragged.left) / startW
                                        : static_cast<double>(dragged.bottom - dragged.top) / startH;
    outFontSize = std::clamp(static_cast<int>(std::lround(static_cast<double>(startFontSize) * scale)), 6, 600);
    const SIZE size = MeasureTextAnnotation(text, outFontSize);
    RECT rc{};
    rc.left = anchorRight ? start.right - size.cx : start.left;
    rc.top = anchorBottom ? start.bottom - size.cy : start.top;
    rc.right = rc.left + size.cx;
    rc.bottom = rc.top + size.cy;
    return rc;
}

void DrawShapeWithGraphics(
    Gdiplus::Graphics& g,
    const EditorAnnotation& ann,
    const Gdiplus::RectF& rectF,
    float strokeWidth) {
    if (rectF.Width <= 0.0f || rectF.Height <= 0.0f) {
        return;
    }

    const Gdiplus::Color color = theme::ToGdiplusColor(ann.color, 255);
    if (ann.kind == EditorTool::Rectangle) {
        if (ann.filled) {
            Gdiplus::SolidBrush brush(color);
            g.FillRectangle(&brush, rectF);
        } else {
            Gdiplus::Pen pen(color, (std::max)(1.0f, strokeWidth));
            pen.SetLineJoin(Gdiplus::LineJoinMiter);
            g.DrawRectangle(&pen, rectF);
        }
    } else if (ann.kind == EditorTool::Ellipse) {
        if (ann.filled) {
            Gdiplus::SolidBrush brush(color);
            g.FillEllipse(&brush, rectF);
        } else {
            Gdiplus::Pen pen(color, (std::max)(1.0f, strokeWidth));
            g.DrawEllipse(&pen, rectF);
        }
    }
}

struct UndoEntry {
    bool hasBaseImage = false;
    ImageBuffer baseImage;
    std::vector<EditorAnnotation> annotations;
    bool dirty = false;
};

struct ToolbarButtonInfo {
    RECT rect{};
    bool visible = false;
    bool enabled = true;
};

}  // namespace

struct EditorWindow::Impl {
    HWND hwnd = nullptr;
    HWND tooltipHwnd = nullptr;
    HINSTANCE hInst = nullptr;
    float dpiScale = 1.0f;
    bool closing = false;
    bool mouseTracked = false;

    std::optional<GdiplusScope> gdipScope;
    std::wstring currentPath;
    std::wstring fileName;
    EditorCallbacks callbacks;

    ImageBuffer baseImage;
    ImageBuffer cachedPreview;
    ImageBuffer backBuffer;
    std::vector<EditorAnnotation> annotations;
    std::deque<UndoEntry> undoStack;
    std::deque<UndoEntry> redoStack;
    bool dirty = false;

    // Tool & style state
    EditorTool currentTool = EditorTool::View;
    ShapeStyle shapeStyle = ShapeStyle::Fill;
    int selectedSwatch = 0;
    int strokeSizeIndex = 1;  // M (4px)
    int mosaicSizeIndex = 1;  // M (14px)
    int textSizeIndex = 1;    // M (28px)

    // Text being typed: a child EDIT over the canvas. textEditIndex is the annotation being
    // re-edited (hidden from the preview meanwhile), or -1 for a new text at textEditAnchor.
    HWND textEdit = nullptr;
    HFONT textEditFont = nullptr;
    HBRUSH textEditBrush = nullptr;      // pattern of the canvas under the edit: no visible box
    HBITMAP textEditBgBitmap = nullptr;
    int textEditIndex = -1;
    POINT textEditAnchor{};
    COLORREF textEditColor = RGB(0xEF, 0x44, 0x44);
    int textEditFontSize = 28;
    int dragStartFontSize = 0;

    // Canvas viewport & zoom/pan state
    bool fitMode = true;
    float zoom = 1.0f;
    float panX = 0.0f;
    float panY = 0.0f;
    bool spaceDown = false;
    bool panByMiddleButton = false;

    // Drag / interaction state
    DragMode dragMode = DragMode::None;
    POINT dragStartClient{};
    POINT dragCurrentClient{};
    int dragStartImgX = 0;
    int dragStartImgY = 0;
    float panStartX = 0.0f;
    float panStartY = 0.0f;
    RECT dragPreviewRect{};
    bool hasDragPreviewRect = false;

    // Crop state
    bool hasCropRect = false;
    RECT cropRect{};
    CropHandle activeCropHandle = CropHandle::None;
    RECT dragStartCropRect{};
    double dragStartImgFloatX = 0.0;
    double dragStartImgFloatY = 0.0;
    RECT cropApplyRect{};
    RECT cropCancelRect{};
    CropButtonId hoverCropButton = CropButtonId::None;
    CropButtonId pressedCropButton = CropButtonId::None;

    // Selected annotation (click to select; drag its body to move, its handles to resize).
    // Only annotations of this editing session: saved files are flat images.
    int selectedAnnotation = -1;
    CropHandle annotationHandle = CropHandle::None;
    RECT dragStartAnnotationBounds{};

    // Toolbar state
    std::array<ToolbarButtonInfo, static_cast<size_t>(ToolbarItemId::Count)> toolbarItems{};
    std::array<int, 2> dividerX{};
    int hoverToolbarItem = -1;
    int pressedToolbarItem = -1;

    // Toast feedback state
    bool toastVisible = false;
    bool toastIsError = false;
    std::wstring toastText;
    ULONGLONG toastStartTick = 0;

    int Scaled(int dip) const noexcept {
        return ScaleDip(dip, dpiScale);
    }

    int ToolbarHeightPx() const noexcept {
        return Scaled(kToolbarHeightDip);
    }

    int CurrentStrokeWidth() const noexcept {
        return kStrokeWidths[static_cast<size_t>(std::clamp(strokeSizeIndex, 0, 2))];
    }

    int CurrentMosaicBlockSize() const noexcept {
        return kMosaicBlockSizes[static_cast<size_t>(std::clamp(mosaicSizeIndex, 0, 2))];
    }

    bool IsShapeTool() const noexcept {
        return currentTool == EditorTool::Rectangle || currentTool == EditorTool::Ellipse;
    }

    bool MosaicMode() const noexcept {
        return IsShapeTool() && shapeStyle == ShapeStyle::Mosaic;
    }

    int CurrentSizeIndex() const noexcept {
        if (currentTool == EditorTool::Text) {
            return textSizeIndex;
        }
        return MosaicMode() ? mosaicSizeIndex : strokeSizeIndex;
    }

    int CurrentTextSize() const noexcept {
        return kTextSizes[static_cast<size_t>(std::clamp(textSizeIndex, 0, 2))];
    }

    COLORREF CurrentColor() const noexcept {
        return kSwatchColors[static_cast<size_t>(std::clamp(selectedSwatch, 0, 5))];
    }

    RECT ClientRect() const noexcept {
        RECT rc{};
        if (hwnd) {
            ::GetClientRect(hwnd, &rc);
        }
        return rc;
    }

    RECT CanvasRect() const noexcept {
        RECT rc = ClientRect();
        rc.top = (std::min)(rc.bottom, static_cast<LONG>(ToolbarHeightPx()));
        return rc;
    }

    float ComputeFitZoom() const noexcept {
        if (baseImage.Empty()) {
            return 1.0f;
        }
        const RECT canvas = CanvasRect();
        const int pad = Scaled(kCanvasPaddingDip);
        const int availW = (std::max)(1, static_cast<int>(canvas.right - canvas.left) - pad * 2);
        const int availH = (std::max)(1, static_cast<int>(canvas.bottom - canvas.top) - pad * 2);
        const float zx = static_cast<float>(availW) / static_cast<float>(baseImage.Width());
        const float zy = static_cast<float>(availH) / static_cast<float>(baseImage.Height());
        return std::clamp((std::min)(zx, zy), 0.05f, 1.0f);
    }

    float MinZoom() const noexcept {
        return (std::min)(0.25f, ComputeFitZoom());
    }

    void ClampPan() noexcept {
        if (baseImage.Empty()) {
            panX = 0.0f;
            panY = 0.0f;
            return;
        }
        const RECT canvas = CanvasRect();
        const float canvasW = static_cast<float>((std::max)(1L, canvas.right - canvas.left));
        const float canvasH = static_cast<float>((std::max)(1L, canvas.bottom - canvas.top));
        const float cx = static_cast<float>(canvas.left) + canvasW * 0.5f;
        const float cy = static_cast<float>(canvas.top) + canvasH * 0.5f;
        const float pad = static_cast<float>(Scaled(kCanvasPaddingDip));
        const float dispW = static_cast<float>(baseImage.Width()) * zoom;
        const float dispH = static_cast<float>(baseImage.Height()) * zoom;

        if (dispW <= (std::max)(1.0f, canvasW - pad * 2.0f)) {
            panX = 0.0f;
        } else {
            const float minLeft = static_cast<float>(canvas.right) - pad - dispW;
            const float maxLeft = static_cast<float>(canvas.left) + pad;
            float imgLeft = cx + panX - dispW * 0.5f;
            imgLeft = std::clamp(imgLeft, minLeft, maxLeft);
            panX = imgLeft + dispW * 0.5f - cx;
        }

        if (dispH <= (std::max)(1.0f, canvasH - pad * 2.0f)) {
            panY = 0.0f;
        } else {
            const float minTop = static_cast<float>(canvas.bottom) - pad - dispH;
            const float maxTop = static_cast<float>(canvas.top) + pad;
            float imgTop = cy + panY - dispH * 0.5f;
            imgTop = std::clamp(imgTop, minTop, maxTop);
            panY = imgTop + dispH * 0.5f - cy;
        }
    }

    void ApplyZoomOrFit() noexcept {
        if (fitMode) {
            zoom = ComputeFitZoom();
            panX = 0.0f;
            panY = 0.0f;
        } else {
            zoom = std::clamp(zoom, MinZoom(), kMaxZoom);
            ClampPan();
        }
    }

    Gdiplus::RectF ImageScreenRectF() const noexcept {
        const RECT canvas = CanvasRect();
        const float cx = static_cast<float>(canvas.left + canvas.right) * 0.5f;
        const float cy = static_cast<float>(canvas.top + canvas.bottom) * 0.5f;
        const float dispW = static_cast<float>(baseImage.Width()) * zoom;
        const float dispH = static_cast<float>(baseImage.Height()) * zoom;
        return Gdiplus::RectF(cx + panX - dispW * 0.5f, cy + panY - dispH * 0.5f, dispW, dispH);
    }

    RECT ImageScreenRect() const noexcept {
        const Gdiplus::RectF r = ImageScreenRectF();
        return RECT{
            static_cast<LONG>(std::lround(r.X)),
            static_cast<LONG>(std::lround(r.Y)),
            static_cast<LONG>(std::lround(r.X + r.Width)),
            static_cast<LONG>(std::lround(r.Y + r.Height))};
    }

    Gdiplus::RectF ImageToScreenRectF(const RECT& imgRect) const noexcept {
        const Gdiplus::RectF imgScreen = ImageScreenRectF();
        return Gdiplus::RectF(
            imgScreen.X + static_cast<float>(imgRect.left) * zoom,
            imgScreen.Y + static_cast<float>(imgRect.top) * zoom,
            static_cast<float>(imgRect.right - imgRect.left) * zoom,
            static_cast<float>(imgRect.bottom - imgRect.top) * zoom);
    }

    RECT ImageToScreenRect(const RECT& imgRect) const noexcept {
        const Gdiplus::RectF r = ImageToScreenRectF(imgRect);
        return RECT{
            static_cast<LONG>(std::lround(r.X)),
            static_cast<LONG>(std::lround(r.Y)),
            static_cast<LONG>(std::lround(r.X + r.Width)),
            static_cast<LONG>(std::lround(r.Y + r.Height))};
    }

    void ScreenToImageFloat(int clientX, int clientY, double& outX, double& outY) const noexcept {
        const Gdiplus::RectF imgScreen = ImageScreenRectF();
        const double z = (zoom > 0.0001f) ? static_cast<double>(zoom) : 1.0;
        outX = (static_cast<double>(clientX) - static_cast<double>(imgScreen.X)) / z;
        outY = (static_cast<double>(clientY) - static_cast<double>(imgScreen.Y)) / z;
    }

    POINT ScreenToImageClamped(int clientX, int clientY) const noexcept {
        double fx = 0.0;
        double fy = 0.0;
        ScreenToImageFloat(clientX, clientY, fx, fy);
        const int ix = std::clamp(static_cast<int>(std::lround(fx)), 0, baseImage.Width());
        const int iy = std::clamp(static_cast<int>(std::lround(fy)), 0, baseImage.Height());
        return POINT{ix, iy};
    }

    void RebuildPreview() {
        if (textEditIndex >= 0 && textEditIndex < static_cast<int>(annotations.size())) {
            std::vector<EditorAnnotation> visible = annotations;
            visible.erase(visible.begin() + textEditIndex);
            cachedPreview = EditorWindow::RenderComposited(baseImage, visible);
            return;
        }
        cachedPreview = EditorWindow::RenderComposited(baseImage, annotations);
    }

    POINT ImagePointToClient(POINT img) const noexcept {
        const RECT rc = ImageToScreenRect(RECT{img.x, img.y, img.x, img.y});
        return POINT{rc.left, rc.top};
    }

    static LRESULT CALLBACK TextEditSubclassProc(
        HWND edit, UINT msg, WPARAM wParam, LPARAM lParam, UINT_PTR, DWORD_PTR) {
        const bool shift = (::GetKeyState(VK_SHIFT) & 0x8000) != 0;
        switch (msg) {
        case WM_KEYDOWN:
            if (wParam == VK_RETURN && !shift) {
                ::PostMessageW(::GetParent(edit), kMsgTextEditCommit, 0, reinterpret_cast<LPARAM>(edit));
                return 0;
            }
            if (wParam == VK_ESCAPE) {
                ::PostMessageW(::GetParent(edit), kMsgTextEditCancel, 0, reinterpret_cast<LPARAM>(edit));
                return 0;
            }
            break;
        case WM_CHAR:
            // Enter commits (Shift+Enter is a new line), Esc cancels: keep their characters out.
            if ((wParam == L'\r' && !shift) || wParam == L'\n' || wParam == 0x1B) {
                return 0;
            }
            break;
        case WM_NCDESTROY:
            ::RemoveWindowSubclass(edit, TextEditSubclassProc, kTextEditSubclassId);
            break;
        default:
            break;
        }
        return ::DefSubclassProc(edit, msg, wParam, lParam);
    }

    static std::wstring ReadWindowText(HWND w) {
        const int len = ::GetWindowTextLengthW(w);
        std::wstring text(static_cast<size_t>((std::max)(0, len)) + 1, L'\0');
        const int got = ::GetWindowTextW(w, text.data(), len + 1);
        text.resize(static_cast<size_t>((std::max)(0, got)));
        return text;
    }

    // Text tool click (index -1, new text at anchor) or double click on a text (re-edit).
    void BeginTextEdit(int index, POINT anchor) {
        CommitTextEdit();
        if (!hwnd || baseImage.Empty()) {
            return;
        }
        std::wstring initial;
        if (index >= 0 && index < static_cast<int>(annotations.size())) {
            const auto& ann = annotations[static_cast<size_t>(index)];
            const RECT rc = NormalizeRect(ann.bounds);
            anchor = POINT{rc.left, rc.top};
            textEditColor = ann.color;
            textEditFontSize = ann.fontSize;
            for (const wchar_t ch : ann.text) {
                if (ch == L'\n') {
                    initial += L"\r\n";
                } else {
                    initial += ch;
                }
            }
        } else {
            index = -1;
            textEditColor = CurrentColor();
            textEditFontSize = CurrentTextSize();
        }
        textEditIndex = index;
        textEditAnchor = anchor;
        selectedAnnotation = -1;

        const int px = (std::max)(6, static_cast<int>(std::lround(static_cast<double>(textEditFontSize) * zoom)));
        textEditFont = ::CreateFontW(
            -px, 0, 0, 0, FW_BOLD, FALSE, FALSE, FALSE, DEFAULT_CHARSET, OUT_DEFAULT_PRECIS, CLIP_DEFAULT_PRECIS,
            ANTIALIASED_QUALITY, DEFAULT_PITCH | FF_DONTCARE, theme::ResolvePreferredUiFontName());
        const POINT pos = ImagePointToClient(anchor);
        textEdit = ::CreateWindowExW(
            0,
            L"EDIT",
            initial.c_str(),
            WS_CHILD | WS_VISIBLE | ES_MULTILINE | ES_AUTOHSCROLL | ES_AUTOVSCROLL | ES_WANTRETURN,
            pos.x,
            pos.y,
            px * 2,
            px + 4,
            hwnd,
            nullptr,
            hInst,
            nullptr);
        if (!textEdit) {
            CancelTextEdit();
            return;
        }
        ::SendMessageW(textEdit, WM_SETFONT, reinterpret_cast<WPARAM>(textEditFont), FALSE);
        ::SendMessageW(textEdit, EM_SETMARGINS, EC_LEFTMARGIN | EC_RIGHTMARGIN, 0);
        ::SetWindowSubclass(textEdit, TextEditSubclassProc, kTextEditSubclassId, 0);
        if (index >= 0) {
            RebuildPreview();
        }
        ResizeTextEdit();
        ::SetFocus(textEdit);
        const int len = ::GetWindowTextLengthW(textEdit);
        ::SendMessageW(textEdit, EM_SETSEL, static_cast<WPARAM>(len), static_cast<LPARAM>(len));
        Invalidate();
    }

    // Grows the edit with its text so it reads like the text that will be drawn.
    void ResizeTextEdit() {
        if (!textEdit) {
            return;
        }
        const std::wstring layout = TextForLayout(ReadWindowText(textEdit));
        HDC dc = ::GetDC(textEdit);
        if (!dc) {
            return;
        }
        HGDIOBJ old = ::SelectObject(dc, textEditFont);
        RECT rc{0, 0, 0, 0};
        ::DrawTextW(dc, layout.c_str(), -1, &rc, DT_CALCRECT | DT_NOPREFIX | DT_EXPANDTABS);
        TEXTMETRICW tm{};
        ::GetTextMetricsW(dc, &tm);
        ::SelectObject(dc, old);
        ::ReleaseDC(textEdit, dc);
        const int w = static_cast<int>(rc.right) + tm.tmAveCharWidth * 2 + 2;
        const int h = (std::max)(static_cast<int>(rc.bottom), static_cast<int>(tm.tmHeight)) + 2;
        const POINT pos = ImagePointToClient(textEditAnchor);
        ::SetWindowPos(textEdit, nullptr, pos.x, pos.y, w, h, SWP_NOZORDER | SWP_NOACTIVATE);
        // Undo the horizontal scroll an edit makes while it was still too narrow.
        DWORD selStart = 0;
        DWORD selEnd = 0;
        ::SendMessageW(textEdit, EM_GETSEL, reinterpret_cast<WPARAM>(&selStart), reinterpret_cast<LPARAM>(&selEnd));
        ::SendMessageW(textEdit, EM_SETSEL, 0, 0);
        ::SendMessageW(textEdit, EM_SETSEL, selStart, selEnd);
        Invalidate();
    }

    void DestroyTextEdit() {
        HWND edit = textEdit;
        textEdit = nullptr;  // first, so the edit's kill-focus notification is ignored
        if (edit && ::IsWindow(edit)) {
            if (::GetFocus() == edit && hwnd) {
                ::SetFocus(hwnd);
            }
            ::DestroyWindow(edit);
        }
        if (textEditFont) {
            ::DeleteObject(textEditFont);
            textEditFont = nullptr;
        }
        ReleaseTextEditBackground();
    }

    void ReleaseTextEditBackground() noexcept {
        if (textEditBrush) {
            ::DeleteObject(textEditBrush);
            textEditBrush = nullptr;
        }
        if (textEditBgBitmap) {
            ::DeleteObject(textEditBgBitmap);
            textEditBgBitmap = nullptr;
        }
    }

    // After each canvas paint: the edit's background becomes a copy of the canvas pixels
    // under it, so typing looks like the text drawn straight onto the image.
    void RefreshTextEditBackground() {
        if (!textEdit || !::IsWindow(textEdit) || backBuffer.Empty()) {
            return;
        }
        RECT er{};
        ::GetWindowRect(textEdit, &er);
        ::MapWindowPoints(nullptr, hwnd, reinterpret_cast<POINT*>(&er), 2);
        const int w = static_cast<int>(er.right - er.left);
        const int h = static_cast<int>(er.bottom - er.top);
        if (w <= 0 || h <= 0) {
            return;
        }
        HDC screen = ::GetDC(hwnd);
        if (!screen) {
            return;
        }
        HBITMAP bmp = ::CreateCompatibleBitmap(screen, w, h);
        UniqueHDC srcDC(::CreateCompatibleDC(screen));
        UniqueHDC dstDC(::CreateCompatibleDC(screen));
        ::ReleaseDC(hwnd, screen);
        if (!bmp || !srcDC || !dstDC) {
            if (bmp) {
                ::DeleteObject(bmp);
            }
            return;
        }
        HGDIOBJ oldSrc = ::SelectObject(srcDC.get(), backBuffer.Bitmap());
        HGDIOBJ oldDst = ::SelectObject(dstDC.get(), bmp);
        ::BitBlt(dstDC.get(), 0, 0, w, h, srcDC.get(), er.left, er.top, SRCCOPY);
        ::SelectObject(dstDC.get(), oldDst);
        ::SelectObject(srcDC.get(), oldSrc);
        HBRUSH brush = ::CreatePatternBrush(bmp);
        if (!brush) {
            ::DeleteObject(bmp);
            return;
        }
        ReleaseTextEditBackground();
        textEditBrush = brush;
        textEditBgBitmap = bmp;
        ::InvalidateRect(textEdit, nullptr, TRUE);
    }

    void CancelTextEdit() {
        const bool wasEditing = textEdit != nullptr || textEditIndex >= 0;
        DestroyTextEdit();
        textEditIndex = -1;
        if (wasEditing) {
            RebuildPreview();
            Invalidate();
        }
    }

    // Turns the typed text into an annotation (one undo step). Empty text adds nothing, or
    // deletes the text being re-edited.
    void CommitTextEdit() {
        if (!textEdit) {
            return;
        }
        const std::wstring raw = ReadWindowText(textEdit);
        DestroyTextEdit();
        const int editing = textEditIndex;
        textEditIndex = -1;

        std::wstring text;
        text.reserve(raw.size());
        for (const wchar_t ch : raw) {
            if (ch != L'\r') {
                text += ch;
            }
        }
        while (!text.empty() && (text.back() == L'\n' || text.back() == L' ' || text.back() == L'\t')) {
            text.pop_back();
        }
        const bool blank = text.find_first_not_of(L" \t\n\u3000") == std::wstring::npos;

        bool changed = false;
        if (editing >= 0 && editing < static_cast<int>(annotations.size())) {
            if (blank) {
                PushUndoAnnotationStep();
                annotations.erase(annotations.begin() + editing);
                changed = true;
            } else if (text != annotations[static_cast<size_t>(editing)].text) {
                PushUndoAnnotationStep();
                auto& ann = annotations[static_cast<size_t>(editing)];
                ann.text = text;
                const SIZE size = MeasureTextAnnotation(text, ann.fontSize);
                const RECT rc = NormalizeRect(ann.bounds);
                ann.bounds = RECT{rc.left, rc.top, rc.left + size.cx, rc.top + size.cy};
                selectedAnnotation = editing;
                changed = true;
            } else {
                selectedAnnotation = editing;
            }
        } else if (!blank) {
            EditorAnnotation ann;
            ann.kind = EditorTool::Text;
            ann.color = textEditColor;
            ann.fontSize = textEditFontSize;
            ann.filled = true;
            ann.text = text;
            const SIZE size = MeasureTextAnnotation(text, ann.fontSize);
            ann.bounds = RECT{textEditAnchor.x, textEditAnchor.y, textEditAnchor.x + size.cx, textEditAnchor.y + size.cy};
            PushUndoAnnotationStep();
            annotations.push_back(std::move(ann));
            selectedAnnotation = static_cast<int>(annotations.size()) - 1;
            changed = true;
        }
        if (changed) {
            dirty = true;
            UpdateToolbarLayout();
            UpdateWindowTitle();
        }
        RebuildPreview();
        Invalidate();
    }

    // The interface language changed: the toolbar is re-measured (its widths come from the labels),
    // the tooltip control's own copies of the texts are re-sent, a tip or toast still showing the old
    // wording is dropped and the canvas repaints. Annotations, undo history and the unsaved state of
    // an open edit are untouched.
    void ApplyLanguage() {
        UpdateToolbarLayout();
        if (tooltipHwnd && ::IsWindow(tooltipHwnd)) {
            ::SendMessageW(tooltipHwnd, TTM_POP, 0, 0);
        }
        if (toastVisible) {
            toastVisible = false;
            if (hwnd && ::IsWindow(hwnd)) {
                ::KillTimer(hwnd, kToastTimerId);
            }
        }
        Invalidate();
    }

    void UpdateWindowTitle() const {
        if (!hwnd) {
            return;
        }
        std::wstring title;
        if (dirty) {
            title = L"\u2022 ";
        }
        title += fileName.empty() ? L"Pellic" : fileName;
        ::SetWindowTextW(hwnd, title.c_str());
    }

    void Invalidate() const noexcept {
        if (hwnd && ::IsWindow(hwnd)) {
            ::InvalidateRect(hwnd, nullptr, FALSE);
        }
    }

    void ShowToast(const std::wstring& message, bool isError) {
        toastText = message;
        toastIsError = isError;
        toastVisible = true;
        toastStartTick = ::GetTickCount64();
        if (hwnd && ::IsWindow(hwnd)) {
            ::SetTimer(hwnd, kToastTimerId, kToastTimerIntervalMs, nullptr);
        }
        Invalidate();
    }

    void TrimHistoryMemory() {
        while (undoStack.size() > kMaxUndoSteps) {
            undoStack.pop_front();
        }
        while (redoStack.size() > kMaxUndoSteps) {
            redoStack.pop_front();
        }

        auto totalHistoryBytes = [&]() -> size_t {
            size_t total = 0;
            for (const auto& entry : undoStack) {
                total += BufferByteSize(entry.baseImage);
            }
            for (const auto& entry : redoStack) {
                total += BufferByteSize(entry.baseImage);
            }
            return total;
        };

        while (totalHistoryBytes() > kMaxHistoryBitmapBytes) {
            if (!redoStack.empty()) {
                redoStack.pop_front();
            } else if (undoStack.size() > 1) {
                undoStack.pop_front();
            } else {
                break;
            }
        }
    }

    void PushUndoAnnotationStep() {
        UndoEntry entry;
        entry.hasBaseImage = false;
        entry.annotations = annotations;
        entry.dirty = dirty;
        undoStack.push_back(std::move(entry));
        redoStack.clear();
        TrimHistoryMemory();
    }

    void PushUndoCropStep(ImageBuffer previousBase) {
        UndoEntry entry;
        entry.hasBaseImage = true;
        entry.baseImage = std::move(previousBase);
        entry.annotations = annotations;
        entry.dirty = dirty;
        undoStack.push_back(std::move(entry));
        redoStack.clear();
        TrimHistoryMemory();
    }

    void UpdateToolbarLayout() {
        const RECT client = ClientRect();
        const int clientW = static_cast<int>(client.right - client.left);
        const int tbH = ToolbarHeightPx();
        const int cy = tbH / 2;

        auto placeItem = [&](ToolbarItemId id, int x, int w, int h, bool enabled = true) {
            auto& item = toolbarItems[static_cast<size_t>(id)];
            item.rect = RECT{x, cy - h / 2, x + w, cy - h / 2 + h};
            item.visible = true;
            item.enabled = enabled;
        };

        // Horizontal spacing of the tool row, in DIP before scaling.
        struct ToolbarSpacing {
            int marginX;
            int toolW;
            int toolGap;
            int divGap;
            int styleW;
            int swatchW;
            int swatchGap;
            int sizeW;
            int sectionGap;
        };
        const ToolbarSpacing regular{
            Scaled(10), Scaled(30), Scaled(2), Scaled(6), Scaled(28), Scaled(20), Scaled(2), Scaled(24), Scaled(6)};
        // Used only when the regular row leaves no room for both save buttons (shape tools at the minimum width).
        const ToolbarSpacing compact{
            Scaled(8), Scaled(26), Scaled(2), Scaled(4), Scaled(24), Scaled(18), Scaled(2), Scaled(22), Scaled(4)};

        const bool isShapeTool = IsShapeTool();
        const bool isTextTool = currentTool == EditorTool::Text;

        // Places the tool row and returns the left edge of the redo button.
        const auto placeRow = [&](const ToolbarSpacing& sp) -> int {
            for (auto& item : toolbarItems) {
                item.rect = RECT{};
                item.visible = false;
                item.enabled = true;
            }
            const int toolH = Scaled(32);
            const int styleH = Scaled(28);
            const int swatchH = Scaled(22);
            const int segH = Scaled(28);

            int x = sp.marginX;
            placeItem(ToolbarItemId::ToolView, x, sp.toolW, toolH);
            x += sp.toolW + sp.toolGap;
            placeItem(ToolbarItemId::ToolCrop, x, sp.toolW, toolH);
            x += sp.toolW + sp.toolGap;
            placeItem(ToolbarItemId::ToolRectangle, x, sp.toolW, toolH);
            x += sp.toolW + sp.toolGap;
            placeItem(ToolbarItemId::ToolEllipse, x, sp.toolW, toolH);
            x += sp.toolW + sp.toolGap;
            placeItem(ToolbarItemId::ToolText, x, sp.toolW, toolH);
            x += sp.toolW + sp.divGap;

            dividerX[0] = x;
            x += 1 + sp.divGap;

            if (isShapeTool) {
                placeItem(ToolbarItemId::StyleFill, x, sp.styleW, styleH);
                x += sp.styleW;
                placeItem(ToolbarItemId::StyleOutline, x, sp.styleW, styleH);
                x += sp.styleW;
                placeItem(ToolbarItemId::StyleMosaic, x, sp.styleW, styleH);
                x += sp.styleW + sp.sectionGap;
            }

            if ((isShapeTool && !MosaicMode()) || isTextTool) {
                for (int i = 0; i < 6; ++i) {
                    const auto id = static_cast<ToolbarItemId>(static_cast<int>(ToolbarItemId::Swatch0) + i);
                    placeItem(id, x, sp.swatchW, swatchH);
                    x += sp.swatchW + (i < 5 ? sp.swatchGap : 0);
                }
                x += sp.sectionGap;
            }

            if (isShapeTool || isTextTool) {
                placeItem(ToolbarItemId::SizeS, x, sp.sizeW, segH);
                x += sp.sizeW;
                placeItem(ToolbarItemId::SizeM, x, sp.sizeW, segH);
                x += sp.sizeW;
                placeItem(ToolbarItemId::SizeL, x, sp.sizeW, segH);
                x += sp.sizeW + sp.divGap;

                dividerX[1] = x;
                x += 1 + sp.divGap;
            } else {
                dividerX[1] = -1;
            }

            placeItem(ToolbarItemId::Undo, x, sp.toolW, toolH, !undoStack.empty());
            x += sp.toolW + sp.toolGap;
            placeItem(ToolbarItemId::Redo, x, sp.toolW, toolH, !redoStack.empty());
            return x;
        };

        const int saveBtnW = Scaled(84);
        const int saveBtnH = Scaled(32);
        const int saveGap = Scaled(6);
        // The regular row is kept whenever both save buttons fit to its right, so only narrow windows change.
        int redoX = placeRow(regular);
        const bool regularFits =
            redoX + regular.toolW + Scaled(4) + 2 * saveBtnW + saveGap <= clientW - regular.marginX;
        const ToolbarSpacing& spacing = regularFits ? regular : compact;
        if (!regularFits) {
            redoX = placeRow(compact);
        }

        const int x = redoX;
        const int toolW = spacing.toolW;
        const int rightOverwriteX = (std::max)(x + toolW + Scaled(8), clientW - spacing.marginX - saveBtnW);
        const int rightCopyX = rightOverwriteX - saveGap - saveBtnW;
        if (rightCopyX >= x + toolW + Scaled(4)) {
            // Save as copy is the primary (rightmost, accent) action; overwrite cannot be undone.
            placeItem(ToolbarItemId::SaveOverwrite, rightCopyX, saveBtnW, saveBtnH);
            placeItem(ToolbarItemId::SaveCopy, rightOverwriteX, saveBtnW, saveBtnH);
        } else {
            placeItem(ToolbarItemId::SaveOverwrite, x + toolW + Scaled(4), saveBtnW, saveBtnH);
            placeItem(ToolbarItemId::SaveCopy, x + toolW + Scaled(4) + saveBtnW + saveGap, saveBtnW, saveBtnH);
        }

        SyncTooltips();
    }

    void UpdateCropFloatingButtonRects() noexcept {
        cropApplyRect = RECT{};
        cropCancelRect = RECT{};
        if (currentTool != EditorTool::Crop || !hasCropRect) {
            return;
        }

        const RECT canvas = CanvasRect();
        const RECT cropScreen = ImageToScreenRect(cropRect);
        const int applyW = Scaled(68);
        const int cancelW = Scaled(86);
        const int btnH = Scaled(28);
        const int gap = Scaled(6);
        const int totalW = applyW + gap + cancelW;
        const int margin = Scaled(8);

        int startX = (cropScreen.left + cropScreen.right - totalW) / 2;
        startX = std::clamp(
            startX,
            static_cast<int>(canvas.left) + margin,
            (std::max)(static_cast<int>(canvas.left) + margin, static_cast<int>(canvas.right) - margin - totalW));

        int btnY = static_cast<int>(cropScreen.bottom) + margin;
        if (btnY + btnH + margin > static_cast<int>(canvas.bottom)) {
            btnY = static_cast<int>(cropScreen.bottom) - margin - btnH;
            btnY = std::clamp(
                btnY,
                static_cast<int>(canvas.top) + margin,
                (std::max)(static_cast<int>(canvas.top) + margin, static_cast<int>(canvas.bottom) - margin - btnH));
        }

        cropApplyRect = RECT{startX, btnY, startX + applyW, btnY + btnH};
        cropCancelRect = RECT{startX + applyW + gap, btnY, startX + applyW + gap + cancelW, btnY + btnH};
    }

    void InitTooltips() {
        if (!hwnd || tooltipHwnd) {
            return;
        }
        INITCOMMONCONTROLSEX icc{sizeof(icc), ICC_WIN95_CLASSES};
        ::InitCommonControlsEx(&icc);

        tooltipHwnd = ::CreateWindowExW(
            WS_EX_TOPMOST,
            TOOLTIPS_CLASSW,
            nullptr,
            WS_POPUP | TTS_NOPREFIX | TTS_ALWAYSTIP,
            CW_USEDEFAULT,
            CW_USEDEFAULT,
            CW_USEDEFAULT,
            CW_USEDEFAULT,
            hwnd,
            nullptr,
            hInst,
            nullptr);
        if (!tooltipHwnd) {
            return;
        }

        ::SendMessageW(tooltipHwnd, TTM_SETDELAYTIME, TTDT_INITIAL, 400);
        ::SendMessageW(tooltipHwnd, TTM_SETDELAYTIME, TTDT_AUTOPOP, 4500);
        ::SendMessageW(tooltipHwnd, TTM_SETDELAYTIME, TTDT_RESHOW, 150);

        for (size_t i = 0; i < static_cast<size_t>(ToolbarItemId::Count); ++i) {
            TTTOOLINFOW ti{};
            ti.cbSize = sizeof(ti);
            ti.uFlags = TTF_SUBCLASS;
            ti.hwnd = hwnd;
            ti.uId = static_cast<UINT_PTR>(i);
            ti.lpszText = const_cast<LPWSTR>(TooltipTextForItem(static_cast<ToolbarItemId>(i)));
            ti.rect = RECT{0, 0, 0, 0};
            ::SendMessageW(tooltipHwnd, TTM_ADDTOOLW, 0, reinterpret_cast<LPARAM>(&ti));
        }
    }

    const wchar_t* TooltipTextForItem(ToolbarItemId id) const noexcept {
        switch (id) {
        case ToolbarItemId::ToolView:
            return UiText(UiTextId::EditorToolView);
        case ToolbarItemId::ToolCrop:
            return UiText(UiTextId::EditorToolCrop);
        case ToolbarItemId::ToolRectangle:
            return UiText(UiTextId::EditorToolRectangle);
        case ToolbarItemId::ToolEllipse:
            return UiText(UiTextId::EditorToolEllipse);
        case ToolbarItemId::ToolText:
            return UiText(UiTextId::EditorToolText);
        case ToolbarItemId::StyleFill:
            return UiText(UiTextId::EditorStyleFill);
        case ToolbarItemId::StyleOutline:
            return UiText(UiTextId::EditorStyleOutline);
        case ToolbarItemId::StyleMosaic:
            return UiText(UiTextId::EditorStyleMosaic);
        case ToolbarItemId::Swatch0:
        case ToolbarItemId::Swatch1:
        case ToolbarItemId::Swatch2:
        case ToolbarItemId::Swatch3:
        case ToolbarItemId::Swatch4:
        case ToolbarItemId::Swatch5:
            return UiText(kSwatchTooltipIds[static_cast<size_t>(id) - static_cast<size_t>(ToolbarItemId::Swatch0)]);
        case ToolbarItemId::SizeS:
            if (currentTool == EditorTool::Text) {
                return UiText(UiTextId::EditorTextSizeSmall);
            }
            return UiText(MosaicMode() ? UiTextId::EditorMosaicSmall : UiTextId::EditorStrokeThin);
        case ToolbarItemId::SizeM:
            if (currentTool == EditorTool::Text) {
                return UiText(UiTextId::EditorTextSizeMedium);
            }
            return UiText(MosaicMode() ? UiTextId::EditorMosaicMedium : UiTextId::EditorStrokeMedium);
        case ToolbarItemId::SizeL:
            if (currentTool == EditorTool::Text) {
                return UiText(UiTextId::EditorTextSizeLarge);
            }
            return UiText(MosaicMode() ? UiTextId::EditorMosaicLarge : UiTextId::EditorStrokeThick);
        case ToolbarItemId::Undo:
            return UiText(UiTextId::EditorUndo);
        case ToolbarItemId::Redo:
            return UiText(UiTextId::EditorRedo);
        case ToolbarItemId::SaveCopy:
            return UiText(UiTextId::EditorSaveCopyTip);
        case ToolbarItemId::SaveOverwrite:
            return UiText(UiTextId::EditorSaveOverwriteTip);
        default:
            return L"";
        }
    }

    void SyncTooltips() const {
        if (!tooltipHwnd || !::IsWindow(tooltipHwnd)) {
            return;
        }
        for (size_t i = 0; i < static_cast<size_t>(ToolbarItemId::Count); ++i) {
            const auto& item = toolbarItems[i];
            TTTOOLINFOW ti{};
            ti.cbSize = sizeof(ti);
            ti.hwnd = hwnd;
            ti.uId = static_cast<UINT_PTR>(i);
            ti.rect = item.visible ? item.rect : RECT{0, 0, 0, 0};
            ti.lpszText = const_cast<LPWSTR>(TooltipTextForItem(static_cast<ToolbarItemId>(i)));
            ::SendMessageW(tooltipHwnd, TTM_NEWTOOLRECTW, 0, reinterpret_cast<LPARAM>(&ti));
            ::SendMessageW(tooltipHwnd, TTM_UPDATETIPTEXTW, 0, reinterpret_cast<LPARAM>(&ti));
        }
    }

    // Fill / outline / mosaic for the Rectangle and Ellipse tools; the layout changes (no
    // color swatches for a mosaic), so the toolbar is laid out again.
    void SetShapeStyle(ShapeStyle style) {
        if (shapeStyle == style) {
            return;
        }
        shapeStyle = style;
        UpdateToolbarLayout();
        Invalidate();
    }

    void SetTool(EditorTool tool) {
        CommitTextEdit();
        if (currentTool == tool) {
            return;
        }
        if (dragMode == DragMode::EditAnnotation) {
            FinishAnnotationEdit();
            dragMode = DragMode::None;
            if (::GetCapture() == hwnd) {
                ::ReleaseCapture();
            }
        }
        if (tool == EditorTool::Crop) {
            selectedAnnotation = -1;
        }
        if (dragMode == DragMode::DrawShape || dragMode == DragMode::DrawMosaic ||
            dragMode == DragMode::CropCreate || dragMode == DragMode::CropAdjust) {
            dragMode = DragMode::None;
            hasDragPreviewRect = false;
            activeCropHandle = CropHandle::None;
            if (::GetCapture() == hwnd) {
                ::ReleaseCapture();
            }
        }
        if (currentTool == EditorTool::Crop && tool != EditorTool::Crop) {
            hasCropRect = false;
            cropRect = RECT{};
            hoverCropButton = CropButtonId::None;
            pressedCropButton = CropButtonId::None;
        }
        currentTool = tool;
        UpdateToolbarLayout();
        if (hwnd && ::IsWindow(hwnd)) {
            POINT pt{};
            ::GetCursorPos(&pt);
            ::ScreenToClient(hwnd, &pt);
            const RECT rc = ClientRect();
            if (::PtInRect(&rc, pt)) {
                ::SetCursor(DesiredCursorAt(pt));
            }
        }
        Invalidate();
    }

    void Undo() {
        CommitTextEdit();
        if (undoStack.empty()) {
            return;
        }
        UndoEntry prev = std::move(undoStack.back());
        undoStack.pop_back();

        UndoEntry redoEntry;
        redoEntry.annotations = std::move(annotations);
        redoEntry.dirty = dirty;
        if (prev.hasBaseImage) {
            redoEntry.hasBaseImage = true;
            redoEntry.baseImage = std::move(baseImage);
            baseImage = std::move(prev.baseImage);
            fitMode = true;
            hasCropRect = false;
            cropRect = RECT{};
            ApplyZoomOrFit();
        }
        annotations = std::move(prev.annotations);
        dirty = prev.dirty;
        selectedAnnotation = -1;

        redoStack.push_back(std::move(redoEntry));
        TrimHistoryMemory();
        RebuildPreview();
        UpdateToolbarLayout();
        UpdateWindowTitle();
        Invalidate();
    }

    void Redo() {
        CommitTextEdit();
        if (redoStack.empty()) {
            return;
        }
        UndoEntry next = std::move(redoStack.back());
        redoStack.pop_back();

        UndoEntry undoEntry;
        undoEntry.annotations = std::move(annotations);
        undoEntry.dirty = dirty;
        if (next.hasBaseImage) {
            undoEntry.hasBaseImage = true;
            undoEntry.baseImage = std::move(baseImage);
            baseImage = std::move(next.baseImage);
            fitMode = true;
            hasCropRect = false;
            cropRect = RECT{};
            ApplyZoomOrFit();
        }
        annotations = std::move(next.annotations);
        dirty = next.dirty;
        selectedAnnotation = -1;

        undoStack.push_back(std::move(undoEntry));
        TrimHistoryMemory();
        RebuildPreview();
        UpdateToolbarLayout();
        UpdateWindowTitle();
        Invalidate();
    }

    void CommitCrop() {
        CommitTextEdit();
        if (currentTool != EditorTool::Crop || !hasCropRect) {
            return;
        }
        const RECT clamped = ClampRectToImage(cropRect, baseImage.Width(), baseImage.Height());
        if (clamped.right <= clamped.left || clamped.bottom <= clamped.top) {
            return;
        }

        const RECT fullRect{0, 0, baseImage.Width(), baseImage.Height()};
        if (RectEquals(clamped, fullRect) && annotations.empty()) {
            hasCropRect = false;
            cropRect = RECT{};
            Invalidate();
            return;
        }

        ImageBuffer composited = EditorWindow::RenderComposited(baseImage, annotations);
        ImageBuffer cropped = composited.Crop(clamped);
        if (cropped.Empty()) {
            return;
        }

        PushUndoCropStep(std::move(baseImage));
        baseImage = std::move(cropped);
        annotations.clear();
        selectedAnnotation = -1;
        hasCropRect = false;
        cropRect = RECT{};
        hoverCropButton = CropButtonId::None;
        pressedCropButton = CropButtonId::None;
        dirty = true;
        fitMode = true;
        panX = 0.0f;
        panY = 0.0f;

        ApplyZoomOrFit();
        RebuildPreview();
        UpdateToolbarLayout();
        UpdateWindowTitle();
        Invalidate();
    }

    void CancelPendingCrop() {
        if (!hasCropRect) {
            return;
        }
        hasCropRect = false;
        cropRect = RECT{};
        hoverCropButton = CropButtonId::None;
        pressedCropButton = CropButtonId::None;
        Invalidate();
    }

    void SaveOverwrite() {
        CommitTextEdit();
        if (baseImage.Empty() || currentPath.empty()) {
            return;
        }
        ImageBuffer composited = EditorWindow::RenderComposited(baseImage, annotations);
        // Overwrite keeps the current file's own format (.png stays PNG, .jpg stays JPEG) and
        // marks the name as edited ("_edit" appended unless it already says so), so the
        // gallery can tell edited images apart; the unedited file is then removed.
        const std::wstring target = EditedOverwritePath(currentPath);
        if (composited.Empty() || target.empty() || !composited.SaveAs(target, ImageFormatForPath(currentPath))) {
            LogError(L"editor", L"overwrite save failed: " + LogFileNameOf(target));
            ShowToast(UiText(UiTextId::EditorSaveFailed), true);
            return;
        }
        if (::_wcsicmp(target.c_str(), currentPath.c_str()) != 0) {
            if (!::DeleteFileW(currentPath.c_str())) {
                LogWarning(L"editor", L"unedited file was not removed: " + LogFileNameOf(currentPath) + L", " +
                                          FormatErrorCode(::GetLastError()));
            }
            currentPath = target;
            fileName = ExtractFileName(target);
        }
        composited.CopyToClipboard(hwnd);
        dirty = false;
        UpdateWindowTitle();
        ShowToast(UiText(UiTextId::EditorSavedOverwrite), false);
        if (callbacks.onSaved) {
            callbacks.onSaved(currentPath, false);
        }
    }

    void SaveCopy() {
        CommitTextEdit();
        if (baseImage.Empty()) {
            return;
        }
        ImageBuffer composited = EditorWindow::RenderComposited(baseImage, annotations);
        const ImageFormat format =
            callbacks.imageFormatForNewSave ? callbacks.imageFormatForNewSave() : ImageFormat::Jpeg;
        const std::wstring newPath = GenerateNewCapturePath(L"_edit", format);
        if (composited.Empty() || newPath.empty() || !composited.SaveAs(newPath, format)) {
            LogError(L"editor", L"copy save failed: " + (newPath.empty() ? std::wstring(L"no file name") : LogFileNameOf(newPath)));
            ShowToast(UiText(UiTextId::EditorSaveFailed), true);
            return;
        }
        composited.CopyToClipboard(hwnd);
        ShowToast(UiText(UiTextId::EditorSavedCopy), false);
        if (callbacks.onSaved) {
            callbacks.onSaved(newPath, true);
        }
    }

    void CopyToClipboardAction() {
        CommitTextEdit();
        if (baseImage.Empty()) {
            return;
        }
        ImageBuffer composited = EditorWindow::RenderComposited(baseImage, annotations);
        if (!composited.Empty() && composited.CopyToClipboard(hwnd)) {
            ShowToast(UiText(UiTextId::Copied), false);
        }
    }

    void ResetFitZoom() {
        fitMode = true;
        ApplyZoomOrFit();
        Invalidate();
    }

    int HitTestToolbar(POINT pt) const noexcept {
        for (size_t i = 0; i < toolbarItems.size(); ++i) {
            const auto& item = toolbarItems[i];
            if (item.visible && ::PtInRect(&item.rect, pt)) {
                return static_cast<int>(i);
            }
        }
        return -1;
    }

    CropButtonId HitTestCropButton(POINT pt) const noexcept {
        if (currentTool != EditorTool::Crop || !hasCropRect || dragMode == DragMode::CropCreate ||
            dragMode == DragMode::CropAdjust) {
            return CropButtonId::None;
        }
        if (::PtInRect(&cropApplyRect, pt)) {
            return CropButtonId::Apply;
        }
        if (::PtInRect(&cropCancelRect, pt)) {
            return CropButtonId::Cancel;
        }
        return CropButtonId::None;
    }

    std::array<POINT, 8> CropHandleCenters(const RECT& cropScreen) const noexcept {
        const LONG mx = (cropScreen.left + cropScreen.right) / 2;
        const LONG my = (cropScreen.top + cropScreen.bottom) / 2;
        return {{
            {cropScreen.left, cropScreen.top},       // TopLeft
            {mx, cropScreen.top},                    // Top
            {cropScreen.right, cropScreen.top},      // TopRight
            {cropScreen.right, my},                  // Right
            {cropScreen.right, cropScreen.bottom},   // BottomRight
            {mx, cropScreen.bottom},                 // Bottom
            {cropScreen.left, cropScreen.bottom},    // BottomLeft
            {cropScreen.left, my}                    // Left
        }};
    }

    CropHandle HitTestCropHandle(POINT pt) const noexcept {
        if (currentTool != EditorTool::Crop || !hasCropRect) {
            return CropHandle::None;
        }
        const RECT cropScreen = ImageToScreenRect(cropRect);
        const int radius = Scaled(8);
        const auto centers = CropHandleCenters(cropScreen);
        constexpr std::array<CropHandle, 8> handles = {
            CropHandle::TopLeft,
            CropHandle::Top,
            CropHandle::TopRight,
            CropHandle::Right,
            CropHandle::BottomRight,
            CropHandle::Bottom,
            CropHandle::BottomLeft,
            CropHandle::Left};
        for (size_t i = 0; i < centers.size(); ++i) {
            if (std::abs(pt.x - centers[i].x) <= radius && std::abs(pt.y - centers[i].y) <= radius) {
                return handles[i];
            }
        }
        if (::PtInRect(&cropScreen, pt)) {
            return CropHandle::Move;
        }
        return CropHandle::None;
    }

    // With the Text tool, a color or size pick also restyles the selected text (one undo step).
    void ApplyToSelectedText(bool color) {
        if (currentTool != EditorTool::Text || !HasSelectedAnnotation()) {
            return;
        }
        auto& sel = annotations[static_cast<size_t>(selectedAnnotation)];
        if (sel.kind != EditorTool::Text) {
            return;
        }
        if (color ? sel.color == CurrentColor() : sel.fontSize == CurrentTextSize()) {
            return;
        }
        PushUndoAnnotationStep();
        auto& ann = annotations[static_cast<size_t>(selectedAnnotation)];
        if (color) {
            ann.color = CurrentColor();
        } else {
            ann.fontSize = CurrentTextSize();
            const SIZE size = MeasureTextAnnotation(ann.text, ann.fontSize);
            const RECT rc = NormalizeRect(ann.bounds);
            ann.bounds = RECT{rc.left, rc.top, rc.left + size.cx, rc.top + size.cy};
        }
        dirty = true;
        RebuildPreview();
        UpdateToolbarLayout();
        UpdateWindowTitle();
    }

    void ExecuteToolbarAction(ToolbarItemId id) {
        switch (id) {
        case ToolbarItemId::ToolView:
            SetTool(EditorTool::View);
            break;
        case ToolbarItemId::ToolCrop:
            SetTool(EditorTool::Crop);
            break;
        case ToolbarItemId::ToolRectangle:
            SetTool(EditorTool::Rectangle);
            break;
        case ToolbarItemId::ToolEllipse:
            SetTool(EditorTool::Ellipse);
            break;
        case ToolbarItemId::ToolText:
            SetTool(EditorTool::Text);
            break;
        case ToolbarItemId::StyleFill:
            SetShapeStyle(ShapeStyle::Fill);
            break;
        case ToolbarItemId::StyleOutline:
            SetShapeStyle(ShapeStyle::Outline);
            break;
        case ToolbarItemId::StyleMosaic:
            SetShapeStyle(ShapeStyle::Mosaic);
            break;
        case ToolbarItemId::Swatch0:
        case ToolbarItemId::Swatch1:
        case ToolbarItemId::Swatch2:
        case ToolbarItemId::Swatch3:
        case ToolbarItemId::Swatch4:
        case ToolbarItemId::Swatch5:
            selectedSwatch = static_cast<int>(id) - static_cast<int>(ToolbarItemId::Swatch0);
            ApplyToSelectedText(true);
            Invalidate();
            break;
        case ToolbarItemId::SizeS:
        case ToolbarItemId::SizeM:
        case ToolbarItemId::SizeL: {
            const int idx = static_cast<int>(id) - static_cast<int>(ToolbarItemId::SizeS);
            if (currentTool == EditorTool::Text) {
                textSizeIndex = idx;
                ApplyToSelectedText(false);
            } else if (MosaicMode()) {
                mosaicSizeIndex = idx;
            } else {
                strokeSizeIndex = idx;
            }
            Invalidate();
            break;
        }
        case ToolbarItemId::Undo:
            Undo();
            break;
        case ToolbarItemId::Redo:
            Redo();
            break;
        case ToolbarItemId::SaveCopy:
            SaveCopy();
            break;
        case ToolbarItemId::SaveOverwrite:
            SaveOverwrite();
            break;
        default:
            break;
        }
    }

    RECT ComputeDragRect(POINT currentClient, bool constrainSquare) const noexcept {
        const POINT endImg = ScreenToImageClamped(currentClient.x, currentClient.y);
        int x1 = dragStartImgX;
        int y1 = dragStartImgY;
        int x2 = endImg.x;
        int y2 = endImg.y;

        if (constrainSquare) {
            const int dx = x2 - x1;
            const int dy = y2 - y1;
            int side = (std::max)(std::abs(dx), std::abs(dy));
            const int signX = (dx >= 0) ? 1 : -1;
            const int signY = (dy >= 0) ? 1 : -1;
            const int maxX = (signX > 0) ? (baseImage.Width() - x1) : x1;
            const int maxY = (signY > 0) ? (baseImage.Height() - y1) : y1;
            side = (std::min)(side, (std::min)(maxX, maxY));
            x2 = x1 + signX * side;
            y2 = y1 + signY * side;
        }

        return ClampRectToImage(RECT{x1, y1, x2, y2}, baseImage.Width(), baseImage.Height());
    }

    void UpdateCropFromDrag(POINT currentClient) noexcept {
        double curFx = 0.0;
        double curFy = 0.0;
        ScreenToImageFloat(currentClient.x, currentClient.y, curFx, curFy);

        const int imgW = baseImage.Width();
        const int imgH = baseImage.Height();
        const int minSize = (std::min)(4, (std::min)(imgW, imgH));
        RECT rc = dragStartCropRect;

        if (activeCropHandle == CropHandle::Move) {
            const int w = static_cast<int>(rc.right - rc.left);
            const int h = static_cast<int>(rc.bottom - rc.top);
            int dx = static_cast<int>(std::lround(curFx - dragStartImgFloatX));
            int dy = static_cast<int>(std::lround(curFy - dragStartImgFloatY));
            dx = std::clamp(dx, -static_cast<int>(rc.left), imgW - static_cast<int>(rc.right));
            dy = std::clamp(dy, -static_cast<int>(rc.top), imgH - static_cast<int>(rc.bottom));
            rc.left += dx;
            rc.top += dy;
            rc.right = rc.left + w;
            rc.bottom = rc.top + h;
            cropRect = rc;
            return;
        }

        const int curIx = std::clamp(static_cast<int>(std::lround(curFx)), 0, imgW);
        const int curIy = std::clamp(static_cast<int>(std::lround(curFy)), 0, imgH);
        rc = ResizeRectByHandle(rc, activeCropHandle, curIx, curIy, minSize);
        cropRect = ClampRectToImage(rc, imgW, imgH);
    }

    bool HasSelectedAnnotation() const noexcept {
        return selectedAnnotation >= 0 && selectedAnnotation < static_cast<int>(annotations.size());
    }

    // Topmost annotation under the client point, or -1.
    int HitTestAnnotation(POINT pt) const noexcept {
        if (annotations.empty() || baseImage.Empty()) {
            return -1;
        }
        double fx = 0.0;
        double fy = 0.0;
        ScreenToImageFloat(pt.x, pt.y, fx, fy);
        const double z = (zoom > 0.0001f) ? static_cast<double>(zoom) : 1.0;
        const double tol = static_cast<double>(Scaled(4)) / z;
        for (int i = static_cast<int>(annotations.size()) - 1; i >= 0; --i) {
            const auto& ann = annotations[static_cast<size_t>(i)];
            if (ann.kind == EditorTool::View || ann.kind == EditorTool::Crop) {
                continue;
            }
            if (AnnotationContainsPoint(ann, fx, fy, tol)) {
                return i;
            }
        }
        return -1;
    }

    // Resize handle of the selected annotation under the client point.
    CropHandle HitTestAnnotationHandle(POINT pt) const noexcept {
        if (!HasSelectedAnnotation() || currentTool == EditorTool::Crop) {
            return CropHandle::None;
        }
        const RECT screen = ImageToScreenRect(NormalizeRect(annotations[static_cast<size_t>(selectedAnnotation)].bounds));
        const int radius = Scaled(7);
        const auto centers = CropHandleCenters(screen);
        constexpr std::array<CropHandle, 8> handles = {
            CropHandle::TopLeft,
            CropHandle::Top,
            CropHandle::TopRight,
            CropHandle::Right,
            CropHandle::BottomRight,
            CropHandle::Bottom,
            CropHandle::BottomLeft,
            CropHandle::Left};
        for (size_t i = 0; i < centers.size(); ++i) {
            if (std::abs(pt.x - centers[i].x) <= radius && std::abs(pt.y - centers[i].y) <= radius) {
                return handles[i];
            }
        }
        return CropHandle::None;
    }

    // Mouse down on the canvas (outside Crop): a handle of the selected annotation resizes
    // it, any annotation body selects and moves it. Clicking elsewhere clears the selection
    // and returns false so the tool's own action (draw / pan) runs.
    bool TryBeginAnnotationEdit(POINT pt) {
        if (currentTool == EditorTool::Crop || spaceDown) {
            return false;
        }
        CropHandle handle = HitTestAnnotationHandle(pt);
        if (handle == CropHandle::None) {
            const int hit = HitTestAnnotation(pt);
            if (hit < 0) {
                if (HasSelectedAnnotation()) {
                    selectedAnnotation = -1;
                    Invalidate();
                }
                return false;
            }
            selectedAnnotation = hit;
            handle = CropHandle::Move;
        }
        dragMode = DragMode::EditAnnotation;
        annotationHandle = handle;
        dragStartAnnotationBounds = NormalizeRect(annotations[static_cast<size_t>(selectedAnnotation)].bounds);
        dragStartFontSize = annotations[static_cast<size_t>(selectedAnnotation)].fontSize;
        ScreenToImageFloat(pt.x, pt.y, dragStartImgFloatX, dragStartImgFloatY);
        ::SetCapture(hwnd);
        Invalidate();
        return true;
    }

    void UpdateAnnotationFromDrag(POINT currentClient) {
        if (!HasSelectedAnnotation()) {
            return;
        }
        double curFx = 0.0;
        double curFy = 0.0;
        ScreenToImageFloat(currentClient.x, currentClient.y, curFx, curFy);
        const int imgW = baseImage.Width();
        const int imgH = baseImage.Height();
        RECT rc = dragStartAnnotationBounds;
        if (annotationHandle == CropHandle::Move) {
            const int w = static_cast<int>(rc.right - rc.left);
            const int h = static_cast<int>(rc.bottom - rc.top);
            int dx = static_cast<int>(std::lround(curFx - dragStartImgFloatX));
            int dy = static_cast<int>(std::lround(curFy - dragStartImgFloatY));
            dx = std::clamp(dx, -static_cast<int>(rc.left), (std::max)(0, imgW - static_cast<int>(rc.right)));
            dy = std::clamp(dy, -static_cast<int>(rc.top), (std::max)(0, imgH - static_cast<int>(rc.bottom)));
            rc.left += dx;
            rc.top += dy;
            rc.right = rc.left + w;
            rc.bottom = rc.top + h;
        } else if (annotations[static_cast<size_t>(selectedAnnotation)].kind == EditorTool::Text) {
            const int curIx = static_cast<int>(std::lround(curFx));
            const int curIy = static_cast<int>(std::lround(curFy));
            const RECT dragged = ResizeRectByHandle(rc, annotationHandle, curIx, curIy, 4);
            const CropHandle h = annotationHandle;
            const bool horizontalOnly = h == CropHandle::Left || h == CropHandle::Right;
            const bool anchorRight = h == CropHandle::Left || h == CropHandle::TopLeft || h == CropHandle::BottomLeft;
            const bool anchorBottom = h == CropHandle::Top || h == CropHandle::TopLeft || h == CropHandle::TopRight;
            auto& ann = annotations[static_cast<size_t>(selectedAnnotation)];
            int fontSize = ann.fontSize;
            rc = ScaledTextBounds(
                dragStartAnnotationBounds, dragged, dragStartFontSize, horizontalOnly, anchorRight, anchorBottom,
                ann.text, fontSize);
            if (fontSize != ann.fontSize || !RectEquals(ann.bounds, rc)) {
                ann.fontSize = fontSize;
                ann.bounds = rc;
                RebuildPreview();
            }
            return;
        } else {
            const int curIx = std::clamp(static_cast<int>(std::lround(curFx)), 0, imgW);
            const int curIy = std::clamp(static_cast<int>(std::lround(curFy)), 0, imgH);
            rc = ClampRectToImage(ResizeRectByHandle(rc, annotationHandle, curIx, curIy, 2), imgW, imgH);
        }
        auto& bounds = annotations[static_cast<size_t>(selectedAnnotation)].bounds;
        if (!RectEquals(bounds, rc)) {
            bounds = rc;
            RebuildPreview();
        }
    }

    // Mouse up after an annotation drag: one undo step for the whole move / resize.
    void FinishAnnotationEdit() {
        if (!HasSelectedAnnotation()) {
            return;
        }
        auto& ann = annotations[static_cast<size_t>(selectedAnnotation)];
        const RECT finalBounds = ann.bounds;
        const int finalFontSize = ann.fontSize;
        if (RectEquals(finalBounds, dragStartAnnotationBounds) && finalFontSize == dragStartFontSize) {
            return;
        }
        ann.bounds = dragStartAnnotationBounds;
        ann.fontSize = dragStartFontSize;
        PushUndoAnnotationStep();
        annotations[static_cast<size_t>(selectedAnnotation)].bounds = finalBounds;
        annotations[static_cast<size_t>(selectedAnnotation)].fontSize = finalFontSize;
        dirty = true;
        RebuildPreview();
        UpdateToolbarLayout();
        UpdateWindowTitle();
    }

    // Delete / Backspace: removes the selected annotation as one undo step.
    bool DeleteSelectedAnnotation() {
        if (!HasSelectedAnnotation() || dragMode != DragMode::None) {
            return false;
        }
        PushUndoAnnotationStep();
        annotations.erase(annotations.begin() + selectedAnnotation);
        selectedAnnotation = -1;
        dirty = true;
        RebuildPreview();
        UpdateToolbarLayout();
        UpdateWindowTitle();
        Invalidate();
        return true;
    }

    void PaintAnnotationSelection(Gdiplus::Graphics& g) const {
        if (textEdit && ::IsWindow(textEdit)) {
            RECT er{};
            ::GetWindowRect(textEdit, &er);
            ::MapWindowPoints(nullptr, hwnd, reinterpret_cast<POINT*>(&er), 2);
            const int pad = Scaled(3);
            ::InflateRect(&er, pad, pad);
            Gdiplus::Pen framePen(theme::ToGdiplusColor(theme::kAccent, 230), 1.2f * dpiScale);
            framePen.SetDashStyle(Gdiplus::DashStyleDash);
            g.DrawRectangle(&framePen, theme::ToGdiplusRectF(er));
        }
        if (!HasSelectedAnnotation() || currentTool == EditorTool::Crop) {
            return;
        }
        const RECT screen = ImageToScreenRect(NormalizeRect(annotations[static_cast<size_t>(selectedAnnotation)].bounds));
        Gdiplus::Pen framePen(theme::ToGdiplusColor(theme::kAccent, 230), 1.2f * dpiScale);
        framePen.SetDashStyle(Gdiplus::DashStyleDash);
        g.DrawRectangle(&framePen, theme::ToGdiplusRectF(screen));
        const float hSize = 7.0f * dpiScale;
        Gdiplus::SolidBrush hFill(Gdiplus::Color(255, 255, 255, 255));
        Gdiplus::Pen hBorder(theme::ToGdiplusColor(theme::kAccent), 1.4f * dpiScale);
        for (const POINT& c : CropHandleCenters(screen)) {
            const float hx = static_cast<float>(c.x) - hSize * 0.5f;
            const float hy = static_cast<float>(c.y) - hSize * 0.5f;
            g.FillRectangle(&hFill, hx, hy, hSize, hSize);
            g.DrawRectangle(&hBorder, hx, hy, hSize, hSize);
        }
    }

    bool TryBeginToolbarButtonPress(POINT pt) {
        if (pt.y >= ToolbarHeightPx()) {
            return false;
        }
        const int hit = HitTestToolbar(pt);
        if (hit >= 0 && toolbarItems[static_cast<size_t>(hit)].enabled) {
            dragMode = DragMode::ToolbarButton;
            pressedToolbarItem = hit;
            ::SetCapture(hwnd);
            Invalidate();
        }
        return true;
    }

    HCURSOR DesiredCursorAt(POINT pt) const noexcept {
        if (dragMode == DragMode::Pan || spaceDown) {
            return ::LoadCursorW(nullptr, IDC_SIZEALL);
        }
        if (pt.y < ToolbarHeightPx()) {
            const int hit = HitTestToolbar(pt);
            if (hit >= 0 && toolbarItems[static_cast<size_t>(hit)].enabled) {
                return ::LoadCursorW(nullptr, IDC_HAND);
            }
            return ::LoadCursorW(nullptr, IDC_ARROW);
        }
        if (dragMode == DragMode::EditAnnotation || (currentTool != EditorTool::Crop && dragMode == DragMode::None)) {
            const CropHandle handle =
                (dragMode == DragMode::EditAnnotation) ? annotationHandle : HitTestAnnotationHandle(pt);
            switch (handle) {
            case CropHandle::TopLeft:
            case CropHandle::BottomRight:
                return ::LoadCursorW(nullptr, IDC_SIZENWSE);
            case CropHandle::TopRight:
            case CropHandle::BottomLeft:
                return ::LoadCursorW(nullptr, IDC_SIZENESW);
            case CropHandle::Top:
            case CropHandle::Bottom:
                return ::LoadCursorW(nullptr, IDC_SIZENS);
            case CropHandle::Left:
            case CropHandle::Right:
                return ::LoadCursorW(nullptr, IDC_SIZEWE);
            case CropHandle::Move:
                return ::LoadCursorW(nullptr, IDC_SIZEALL);
            default:
                break;
            }
            if (HitTestAnnotation(pt) >= 0) {
                return ::LoadCursorW(nullptr, IDC_SIZEALL);
            }
        }
        if (currentTool == EditorTool::View) {
            return ::LoadCursorW(nullptr, IDC_HAND);
        }
        if (currentTool == EditorTool::Text) {
            const RECT imgScreen = ImageScreenRect();
            if (::PtInRect(&imgScreen, pt)) {
                return ::LoadCursorW(nullptr, IDC_IBEAM);
            }
        }
        if (currentTool == EditorTool::Crop && hasCropRect) {
            if (HitTestCropButton(pt) != CropButtonId::None) {
                return ::LoadCursorW(nullptr, IDC_HAND);
            }
            switch (HitTestCropHandle(pt)) {
            case CropHandle::TopLeft:
            case CropHandle::BottomRight:
                return ::LoadCursorW(nullptr, IDC_SIZENWSE);
            case CropHandle::TopRight:
            case CropHandle::BottomLeft:
                return ::LoadCursorW(nullptr, IDC_SIZENESW);
            case CropHandle::Top:
            case CropHandle::Bottom:
                return ::LoadCursorW(nullptr, IDC_SIZENS);
            case CropHandle::Left:
            case CropHandle::Right:
                return ::LoadCursorW(nullptr, IDC_SIZEWE);
            case CropHandle::Move:
                return ::LoadCursorW(nullptr, IDC_SIZEALL);
            default:
                break;
            }
        }
        const RECT imgScreen = ImageScreenRect();
        if (::PtInRect(&imgScreen, pt)) {
            return ::LoadCursorW(nullptr, IDC_CROSS);
        }
        return ::LoadCursorW(nullptr, IDC_ARROW);
    }

    void DrawToolbarIcon(Gdiplus::Graphics& g, ToolbarItemId id, const Gdiplus::RectF& rc, Gdiplus::Color fg) const {
        const float cx = rc.X + rc.Width * 0.5f;
        const float cy = rc.Y + rc.Height * 0.5f;
        const float s = dpiScale;
        Gdiplus::Pen pen(fg, 1.65f * s);
        pen.SetStartCap(Gdiplus::LineCapRound);
        pen.SetEndCap(Gdiplus::LineCapRound);
        pen.SetLineJoin(Gdiplus::LineJoinRound);

        switch (id) {
        case ToolbarItemId::ToolView: {
            const float r = 6.5f * s;
            const float ah = 2.4f * s;
            g.DrawLine(&pen, cx, cy - r, cx, cy + r);
            g.DrawLine(&pen, cx - r, cy, cx + r, cy);
            // Arrowheads: top, bottom, left, right
            g.DrawLine(&pen, cx - ah, cy - r + ah, cx, cy - r);
            g.DrawLine(&pen, cx + ah, cy - r + ah, cx, cy - r);
            g.DrawLine(&pen, cx - ah, cy + r - ah, cx, cy + r);
            g.DrawLine(&pen, cx + ah, cy + r - ah, cx, cy + r);
            g.DrawLine(&pen, cx - r + ah, cy - ah, cx - r, cy);
            g.DrawLine(&pen, cx - r + ah, cy + ah, cx - r, cy);
            g.DrawLine(&pen, cx + r - ah, cy - ah, cx + r, cy);
            g.DrawLine(&pen, cx + r - ah, cy + ah, cx + r, cy);
            break;
        }
        case ToolbarItemId::ToolCrop: {
            const float r = 5.5f * s;
            const float ext = 2.5f * s;
            // Top-left bracket extending bottom & right
            g.DrawLine(&pen, cx - r - ext, cy - r, cx + r, cy - r);
            g.DrawLine(&pen, cx + r, cy - r, cx + r, cy + r + ext);
            // Bottom-right bracket extending top & left
            g.DrawLine(&pen, cx - r, cy - r - ext, cx - r, cy + r);
            g.DrawLine(&pen, cx - r, cy + r, cx + r + ext, cy + r);
            break;
        }
        case ToolbarItemId::ToolRectangle: {
            const float w = 13.0f * s;
            const float h = 10.0f * s;
            Gdiplus::GraphicsPath path;
            theme::AddRoundedRect(path, cx - w * 0.5f, cy - h * 0.5f, w, h, 1.5f * s);
            g.DrawPath(&pen, &path);
            break;
        }
        case ToolbarItemId::ToolEllipse: {
            const float d = 12.5f * s;
            g.DrawEllipse(&pen, cx - d * 0.5f, cy - d * 0.5f, d, d);
            break;
        }
        case ToolbarItemId::ToolText: {
            const float half = 6.0f * s;
            g.DrawLine(&pen, cx - half, cy - half, cx + half, cy - half);
            g.DrawLine(&pen, cx, cy - half, cx, cy + half + 0.5f * s);
            break;
        }
        case ToolbarItemId::StyleMosaic: {
            const float cell = 3.8f * s;
            const float gap = 1.0f * s;
            const float total = cell * 3.0f + gap * 2.0f;
            const float x0 = cx - total * 0.5f;
            const float y0 = cy - total * 0.5f;
            constexpr std::array<BYTE, 9> alphas = {255, 110, 220, 120, 255, 100, 220, 120, 255};
            for (int r = 0; r < 3; ++r) {
                for (int c = 0; c < 3; ++c) {
                    const BYTE a = static_cast<BYTE>(
                        (static_cast<int>(fg.GetA()) * static_cast<int>(alphas[static_cast<size_t>(r * 3 + c)])) / 255);
                    Gdiplus::SolidBrush b(Gdiplus::Color(a, fg.GetR(), fg.GetG(), fg.GetB()));
                    g.FillRectangle(
                        &b,
                        x0 + static_cast<float>(c) * (cell + gap),
                        y0 + static_cast<float>(r) * (cell + gap),
                        cell,
                        cell);
                }
            }
            break;
        }
        case ToolbarItemId::Undo: {
            const float r = 5.0f * s;
            g.DrawArc(&pen, cx - r + 0.5f * s, cy - r + 1.0f * s, r * 2.0f, r * 2.0f, 185.0f, 200.0f);
            const float ax = cx - r + 0.5f * s;
            const float ay = cy + 0.5f * s;
            g.DrawLine(&pen, ax - 3.0f * s, ay - 2.5f * s, ax, ay + 1.0f * s);
            g.DrawLine(&pen, ax + 3.2f * s, ay - 2.0f * s, ax, ay + 1.0f * s);
            break;
        }
        case ToolbarItemId::Redo: {
            const float r = 5.0f * s;
            g.DrawArc(&pen, cx - r - 0.5f * s, cy - r + 1.0f * s, r * 2.0f, r * 2.0f, 155.0f, 200.0f);
            const float ax = cx + r - 0.5f * s;
            const float ay = cy + 0.5f * s;
            g.DrawLine(&pen, ax - 3.2f * s, ay - 2.0f * s, ax, ay + 1.0f * s);
            g.DrawLine(&pen, ax + 3.0f * s, ay - 2.5f * s, ax, ay + 1.0f * s);
            break;
        }
        default:
            break;
        }
    }

    void PaintToolbar(Gdiplus::Graphics& g, int clientW) {
        const float tbH = static_cast<float>(ToolbarHeightPx());
        Gdiplus::SolidBrush bgBrush(theme::ToGdiplusColor(theme::kBgSurface));
        g.FillRectangle(&bgBrush, 0.0f, 0.0f, static_cast<float>(clientW), tbH);

        Gdiplus::Pen borderPen(theme::ToGdiplusColor(theme::kBorderSubtle), 1.0f);
        g.DrawLine(&borderPen, 0.0f, tbH - 0.5f, static_cast<float>(clientW), tbH - 0.5f);

        // Dividers
        const float divTop = tbH * 0.5f - static_cast<float>(Scaled(11));
        const float divBot = tbH * 0.5f + static_cast<float>(Scaled(11));
        for (int dx : dividerX) {
            if (dx > 0) {
                g.DrawLine(&borderPen, static_cast<float>(dx) + 0.5f, divTop, static_cast<float>(dx) + 0.5f, divBot);
            }
        }

        const float radiusSm = static_cast<float>(Scaled(theme::kRadiusSmall));
        Gdiplus::FontFamily fontFamily(theme::ResolvePreferredUiFontName());
        Gdiplus::Font fontSmall(&fontFamily, 11.5f * dpiScale, Gdiplus::FontStyleRegular, Gdiplus::UnitPixel);
        Gdiplus::Font fontBold(&fontFamily, 11.5f * dpiScale, Gdiplus::FontStyleBold, Gdiplus::UnitPixel);
        Gdiplus::StringFormat sfCenter;
        sfCenter.SetAlignment(Gdiplus::StringAlignmentCenter);
        sfCenter.SetLineAlignment(Gdiplus::StringAlignmentCenter);

        // Tool buttons
        constexpr std::array<std::pair<ToolbarItemId, EditorTool>, 5> toolMap = {{
            {ToolbarItemId::ToolView, EditorTool::View},
            {ToolbarItemId::ToolCrop, EditorTool::Crop},
            {ToolbarItemId::ToolRectangle, EditorTool::Rectangle},
            {ToolbarItemId::ToolEllipse, EditorTool::Ellipse},
            {ToolbarItemId::ToolText, EditorTool::Text},
        }};
        for (const auto& [id, tool] : toolMap) {
            const size_t idx = static_cast<size_t>(id);
            const auto& item = toolbarItems[idx];
            if (!item.visible) {
                continue;
            }
            const Gdiplus::RectF rf = theme::ToGdiplusRectF(item.rect);
            const bool active = (currentTool == tool);
            const bool hovered = (hoverToolbarItem == static_cast<int>(idx));
            const bool pressed = (pressedToolbarItem == static_cast<int>(idx));

            Gdiplus::GraphicsPath path;
            theme::AddRoundedRect(path, rf, radiusSm);
            if (active) {
                Gdiplus::SolidBrush fill(Gdiplus::Color(48, 0x3B, 0x82, 0xF6));
                g.FillPath(&fill, &path);
                Gdiplus::Pen activePen(theme::ToGdiplusColor(theme::kAccent, 220), 1.2f * dpiScale);
                g.DrawPath(&activePen, &path);
            } else if (pressed) {
                Gdiplus::SolidBrush fill(theme::ToGdiplusColor(theme::kBgSurfaceActive));
                g.FillPath(&fill, &path);
            } else if (hovered) {
                Gdiplus::SolidBrush fill(theme::ToGdiplusColor(theme::kBgSurfaceHover));
                g.FillPath(&fill, &path);
            }

            const Gdiplus::Color fg = active
                ? theme::ToGdiplusColor(theme::kAccentHover)
                : (hovered ? theme::ToGdiplusColor(theme::kTextPrimary) : theme::ToGdiplusColor(theme::kTextSecondary));
            DrawToolbarIcon(g, id, rf, fg);
        }

        // Fill / Outline / Mosaic segmented control (Rectangle / Ellipse tools)
        if (toolbarItems[static_cast<size_t>(ToolbarItemId::StyleFill)].visible) {
            const RECT& fRc = toolbarItems[static_cast<size_t>(ToolbarItemId::StyleFill)].rect;
            const RECT& mRc = toolbarItems[static_cast<size_t>(ToolbarItemId::StyleMosaic)].rect;
            const Gdiplus::RectF groupRf(
                static_cast<float>(fRc.left),
                static_cast<float>(fRc.top),
                static_cast<float>(mRc.right - fRc.left),
                static_cast<float>(fRc.bottom - fRc.top));
            Gdiplus::GraphicsPath groupPath;
            theme::AddRoundedRect(groupPath, groupRf, radiusSm);
            Gdiplus::SolidBrush groupBg(theme::ToGdiplusColor(theme::kBgWindow));
            g.FillPath(&groupBg, &groupPath);
            Gdiplus::Pen groupBorder(theme::ToGdiplusColor(theme::kBorderSubtle), 1.0f);
            g.DrawPath(&groupBorder, &groupPath);

            const COLORREF previewRgb = (CurrentColor() == theme::kSwatchBlack) ? theme::kTextPrimary : CurrentColor();
            constexpr std::array<std::pair<ToolbarItemId, ShapeStyle>, 3> styleMap = {{
                {ToolbarItemId::StyleFill, ShapeStyle::Fill},
                {ToolbarItemId::StyleOutline, ShapeStyle::Outline},
                {ToolbarItemId::StyleMosaic, ShapeStyle::Mosaic},
            }};
            for (const auto& [id, style] : styleMap) {
                const size_t idx = static_cast<size_t>(id);
                const Gdiplus::RectF segRf = theme::ToGdiplusRectF(toolbarItems[idx].rect);
                const bool active = (shapeStyle == style);
                const bool hovered = (hoverToolbarItem == static_cast<int>(idx));
                if (active || hovered) {
                    Gdiplus::GraphicsPath segPath;
                    theme::AddRoundedRect(segPath, segRf.X + 1.5f, segRf.Y + 1.5f, segRf.Width - 3.0f, segRf.Height - 3.0f, radiusSm - 1.5f);
                    Gdiplus::SolidBrush segBrush(theme::ToGdiplusColor(active ? theme::kBgSurfaceActive : theme::kBgSurfaceHover));
                    g.FillPath(&segBrush, &segPath);
                }
                const Gdiplus::Color fg = active
                    ? theme::ToGdiplusColor(previewRgb)
                    : theme::ToGdiplusColor(hovered ? theme::kTextPrimary : theme::kTextSecondary);
                if (style == ShapeStyle::Mosaic) {
                    const Gdiplus::Color mosaicFg = active ? theme::ToGdiplusColor(theme::kTextPrimary) : fg;
                    DrawToolbarIcon(g, id, segRf, mosaicFg);
                    continue;
                }
                const float iconSize = 11.0f * dpiScale;
                const float ix = segRf.X + (segRf.Width - iconSize) * 0.5f;
                const float iy = segRf.Y + (segRf.Height - iconSize) * 0.5f;
                const bool ellipseIcon = (currentTool == EditorTool::Ellipse);
                if (style == ShapeStyle::Fill) {
                    Gdiplus::SolidBrush b(fg);
                    if (ellipseIcon) {
                        g.FillEllipse(&b, ix, iy, iconSize, iconSize);
                    } else {
                        g.FillRectangle(&b, ix, iy, iconSize, iconSize);
                    }
                } else {
                    Gdiplus::Pen pIcon(fg, 1.6f * dpiScale);
                    if (ellipseIcon) {
                        g.DrawEllipse(&pIcon, ix, iy, iconSize, iconSize);
                    } else {
                        g.DrawRectangle(&pIcon, ix, iy, iconSize, iconSize);
                    }
                }
            }
        }

        // Color swatches
        for (int i = 0; i < 6; ++i) {
            const size_t idx = static_cast<size_t>(ToolbarItemId::Swatch0) + static_cast<size_t>(i);
            const auto& item = toolbarItems[idx];
            if (!item.visible) {
                continue;
            }
            const Gdiplus::RectF rf = theme::ToGdiplusRectF(item.rect);
            const float cx = rf.X + rf.Width * 0.5f;
            const float cy = rf.Y + rf.Height * 0.5f;
            const bool active = (selectedSwatch == i);
            const bool hovered = (hoverToolbarItem == static_cast<int>(idx));

            const float d = (hovered && !active) ? (15.5f * dpiScale) : (14.0f * dpiScale);
            if (active) {
                const float ringD = 18.0f * dpiScale;
                Gdiplus::Pen ringPen(Gdiplus::Color(255, 255, 255, 255), 1.8f * dpiScale);
                g.DrawEllipse(&ringPen, cx - ringD * 0.5f, cy - ringD * 0.5f, ringD, ringD);
            }

            Gdiplus::SolidBrush swatchBrush(theme::ToGdiplusColor(kSwatchColors[static_cast<size_t>(i)]));
            g.FillEllipse(&swatchBrush, cx - d * 0.5f, cy - d * 0.5f, d, d);

            // Subtle outline for dark/light swatches
            Gdiplus::Pen innerRim(Gdiplus::Color(90, 255, 255, 255), 1.0f);
            if (kSwatchColors[static_cast<size_t>(i)] == theme::kSwatchWhite) {
                innerRim.SetColor(Gdiplus::Color(110, 15, 23, 42));
            }
            g.DrawEllipse(&innerRim, cx - d * 0.5f, cy - d * 0.5f, d, d);
        }

        // Size segmented control (S / M / L)
        if (toolbarItems[static_cast<size_t>(ToolbarItemId::SizeS)].visible) {
            const RECT& sRc = toolbarItems[static_cast<size_t>(ToolbarItemId::SizeS)].rect;
            const RECT& lRc = toolbarItems[static_cast<size_t>(ToolbarItemId::SizeL)].rect;
            const Gdiplus::RectF groupRf(
                static_cast<float>(sRc.left),
                static_cast<float>(sRc.top),
                static_cast<float>(lRc.right - sRc.left),
                static_cast<float>(sRc.bottom - sRc.top));
            Gdiplus::GraphicsPath groupPath;
            theme::AddRoundedRect(groupPath, groupRf, radiusSm);
            Gdiplus::SolidBrush groupBg(theme::ToGdiplusColor(theme::kBgWindow));
            g.FillPath(&groupBg, &groupPath);
            Gdiplus::Pen groupBorder(theme::ToGdiplusColor(theme::kBorderSubtle), 1.0f);
            g.DrawPath(&groupBorder, &groupPath);

            constexpr std::array<const wchar_t*, 3> labels = {L"S", L"M", L"L"};
            const int activeIdx = CurrentSizeIndex();
            for (int i = 0; i < 3; ++i) {
                const size_t idx = static_cast<size_t>(ToolbarItemId::SizeS) + static_cast<size_t>(i);
                const Gdiplus::RectF segRf = theme::ToGdiplusRectF(toolbarItems[idx].rect);
                const bool active = (activeIdx == i);
                const bool hovered = (hoverToolbarItem == static_cast<int>(idx));
                if (active || hovered) {
                    Gdiplus::GraphicsPath segPath;
                    theme::AddRoundedRect(segPath, segRf.X + 1.5f, segRf.Y + 1.5f, segRf.Width - 3.0f, segRf.Height - 3.0f, radiusSm - 1.5f);
                    Gdiplus::SolidBrush segBrush(theme::ToGdiplusColor(active ? theme::kBgSurfaceActive : theme::kBgSurfaceHover));
                    g.FillPath(&segBrush, &segPath);
                }
                Gdiplus::SolidBrush txtBrush(theme::ToGdiplusColor(active ? theme::kTextPrimary : theme::kTextSecondary));
                g.DrawString(labels[static_cast<size_t>(i)], -1, active ? &fontBold : &fontSmall, segRf, &sfCenter, &txtBrush);
            }
        }

        // Undo / Redo
        for (ToolbarItemId id : {ToolbarItemId::Undo, ToolbarItemId::Redo}) {
            const size_t idx = static_cast<size_t>(id);
            const auto& item = toolbarItems[idx];
            if (!item.visible) {
                continue;
            }
            const Gdiplus::RectF rf = theme::ToGdiplusRectF(item.rect);
            const bool hovered = item.enabled && (hoverToolbarItem == static_cast<int>(idx));
            const bool pressed = item.enabled && (pressedToolbarItem == static_cast<int>(idx));
            if (pressed || hovered) {
                Gdiplus::GraphicsPath path;
                theme::AddRoundedRect(path, rf, radiusSm);
                Gdiplus::SolidBrush fill(theme::ToGdiplusColor(pressed ? theme::kBgSurfaceActive : theme::kBgSurfaceHover));
                g.FillPath(&fill, &path);
            }
            Gdiplus::Color fg = item.enabled
                ? (hovered ? theme::ToGdiplusColor(theme::kTextPrimary) : theme::ToGdiplusColor(theme::kTextSecondary))
                : theme::ToGdiplusColor(theme::kTextSecondary, 85);
            DrawToolbarIcon(g, id, rf, fg);
        }

        // Save Overwrite (secondary: the original cannot be restored)
        {
            const size_t idx = static_cast<size_t>(ToolbarItemId::SaveOverwrite);
            const auto& item = toolbarItems[idx];
            if (item.visible) {
                const Gdiplus::RectF rf = theme::ToGdiplusRectF(item.rect);
                const bool hovered = (hoverToolbarItem == static_cast<int>(idx));
                const bool pressed = (pressedToolbarItem == static_cast<int>(idx));
                Gdiplus::GraphicsPath path;
                theme::AddRoundedRect(path, rf, radiusSm);
                Gdiplus::SolidBrush fill(theme::ToGdiplusColor(
                    pressed ? theme::kBgSurfaceActive : (hovered ? theme::kBgSurfaceActive : theme::kBgSurfaceHover)));
                g.FillPath(&fill, &path);
                Gdiplus::Pen btnBorder(theme::ToGdiplusColor(theme::RgbHex(0x33, 0x41, 0x55)), 1.0f);
                g.DrawPath(&btnBorder, &path);
                Gdiplus::SolidBrush txtBrush(theme::ToGdiplusColor(theme::kTextPrimary));
                g.DrawString(UiText(UiTextId::EditorSaveOverwrite), -1, &fontSmall, rf, &sfCenter, &txtBrush);
            }
        }

        // Save Copy (primary accent)
        {
            const size_t idx = static_cast<size_t>(ToolbarItemId::SaveCopy);
            const auto& item = toolbarItems[idx];
            if (item.visible) {
                const Gdiplus::RectF rf = theme::ToGdiplusRectF(item.rect);
                const bool hovered = (hoverToolbarItem == static_cast<int>(idx));
                const bool pressed = (pressedToolbarItem == static_cast<int>(idx));
                Gdiplus::GraphicsPath path;
                theme::AddRoundedRect(path, rf, radiusSm);
                const COLORREF bgCol = pressed ? theme::RgbHex(0x25, 0x63, 0xEB) : (hovered ? theme::kAccentHover : theme::kAccent);
                Gdiplus::SolidBrush fill(theme::ToGdiplusColor(bgCol));
                g.FillPath(&fill, &path);
                Gdiplus::SolidBrush txtBrush(Gdiplus::Color(255, 255, 255, 255));
                g.DrawString(UiText(UiTextId::EditorSaveCopy), -1, &fontBold, rf, &sfCenter, &txtBrush);
            }
        }
    }

    void PaintCropOverlay(Gdiplus::Graphics& g, const Gdiplus::RectF& imgScreen, const RECT& canvas) {
        RECT activeCrop{};
        bool showCrop = false;
        if (dragMode == DragMode::CropCreate && hasDragPreviewRect) {
            activeCrop = dragPreviewRect;
            showCrop = (activeCrop.right > activeCrop.left && activeCrop.bottom > activeCrop.top);
        } else if (hasCropRect) {
            activeCrop = cropRect;
            showCrop = (activeCrop.right > activeCrop.left && activeCrop.bottom > activeCrop.top);
        }
        if (!showCrop) {
            return;
        }

        const Gdiplus::RectF cropRf = ImageToScreenRectF(activeCrop);

        // Clip mask & thirds to image rect
        g.SetClip(imgScreen);
        Gdiplus::SolidBrush maskBrush(Gdiplus::Color(145, 0, 0, 0));
        const float imgRight = imgScreen.X + imgScreen.Width;
        const float imgBottom = imgScreen.Y + imgScreen.Height;
        const float cropRight = cropRf.X + cropRf.Width;
        const float cropBottom = cropRf.Y + cropRf.Height;

        if (cropRf.Y > imgScreen.Y) {
            g.FillRectangle(&maskBrush, imgScreen.X, imgScreen.Y, imgScreen.Width, cropRf.Y - imgScreen.Y);
        }
        if (cropBottom < imgBottom) {
            g.FillRectangle(&maskBrush, imgScreen.X, cropBottom, imgScreen.Width, imgBottom - cropBottom);
        }
        if (cropRf.X > imgScreen.X) {
            g.FillRectangle(&maskBrush, imgScreen.X, cropRf.Y, cropRf.X - imgScreen.X, cropRf.Height);
        }
        if (cropRight < imgRight) {
            g.FillRectangle(&maskBrush, cropRight, cropRf.Y, imgRight - cropRight, cropRf.Height);
        }

        // Rule-of-thirds grid
        Gdiplus::Pen gridPen(Gdiplus::Color(95, 255, 255, 255), 1.0f);
        for (int i = 1; i <= 2; ++i) {
            const float t = static_cast<float>(i) / 3.0f;
            const float gx = cropRf.X + cropRf.Width * t;
            const float gy = cropRf.Y + cropRf.Height * t;
            g.DrawLine(&gridPen, gx, cropRf.Y, gx, cropBottom);
            g.DrawLine(&gridPen, cropRf.X, gy, cropRight, gy);
        }

        const Gdiplus::RectF canvasRf = theme::ToGdiplusRectF(canvas);
        g.SetClip(canvasRf);

        // Accent border
        Gdiplus::Pen outerPen(theme::ToGdiplusColor(theme::kAccent, 240), 1.6f * dpiScale);
        g.DrawRectangle(&outerPen, cropRf);

        // Resize handles when settled
        if (hasCropRect && dragMode != DragMode::CropCreate) {
            const RECT cropScreen = ImageToScreenRect(activeCrop);
            const auto centers = CropHandleCenters(cropScreen);
            const float hSize = 8.0f * dpiScale;
            Gdiplus::SolidBrush hFill(Gdiplus::Color(255, 255, 255, 255));
            Gdiplus::Pen hBorder(theme::ToGdiplusColor(theme::kAccent), 1.5f * dpiScale);
            for (const POINT& c : centers) {
                const float hx = static_cast<float>(c.x) - hSize * 0.5f;
                const float hy = static_cast<float>(c.y) - hSize * 0.5f;
                g.FillRectangle(&hFill, hx, hy, hSize, hSize);
                g.DrawRectangle(&hBorder, hx, hy, hSize, hSize);
            }
        }

        // W x H pill
        {
            const int cropW = static_cast<int>(activeCrop.right - activeCrop.left);
            const int cropH = static_cast<int>(activeCrop.bottom - activeCrop.top);
            const std::wstring sizeText = std::to_wstring(cropW) + L" \u00D7 " + std::to_wstring(cropH);

            Gdiplus::FontFamily fontFamily(theme::ResolvePreferredUiFontName());
            Gdiplus::Font fontPill(&fontFamily, 11.5f * dpiScale, Gdiplus::FontStyleBold, Gdiplus::UnitPixel);
            Gdiplus::RectF measured{};
            g.MeasureString(sizeText.c_str(), -1, &fontPill, Gdiplus::PointF(0.0f, 0.0f), &measured);

            const float pillW = measured.Width + 14.0f * dpiScale;
            const float pillH = 22.0f * dpiScale;
            const float margin = 6.0f * dpiScale;
            float pillX = std::clamp(
                cropRf.X,
                canvasRf.X + margin,
                (std::max)(canvasRf.X + margin, canvasRf.GetRight() - margin - pillW));
            float pillY = cropRf.Y - pillH - margin;
            if (pillY < canvasRf.Y + margin) {
                pillY = std::clamp(
                    cropRf.Y + margin,
                    canvasRf.Y + margin,
                    (std::max)(canvasRf.Y + margin, canvasRf.GetBottom() - margin - pillH));
            }

            const Gdiplus::RectF pillRf(pillX, pillY, pillW, pillH);
            Gdiplus::GraphicsPath pillPath;
            theme::AddRoundedRect(pillPath, pillRf, pillH * 0.5f);
            Gdiplus::SolidBrush pillBg(Gdiplus::Color(225, 0x14, 0x16, 0x1A));
            g.FillPath(&pillBg, &pillPath);
            Gdiplus::Pen pillBorder(theme::ToGdiplusColor(theme::kBorderSubtle), 1.0f);
            g.DrawPath(&pillBorder, &pillPath);

            Gdiplus::StringFormat sf;
            sf.SetAlignment(Gdiplus::StringAlignmentCenter);
            sf.SetLineAlignment(Gdiplus::StringAlignmentCenter);
            Gdiplus::SolidBrush txtBrush(theme::ToGdiplusColor(theme::kTextPrimary));
            g.DrawString(sizeText.c_str(), -1, &fontPill, pillRf, &sf, &txtBrush);
        }

        // Inline floating Apply / Cancel buttons
        if (hasCropRect && dragMode != DragMode::CropCreate && dragMode != DragMode::CropAdjust) {
            UpdateCropFloatingButtonRects();
            Gdiplus::FontFamily fontFamily(theme::ResolvePreferredUiFontName());
            Gdiplus::Font fontBtn(&fontFamily, 11.5f * dpiScale, Gdiplus::FontStyleBold, Gdiplus::UnitPixel);
            Gdiplus::Font fontBtnReg(&fontFamily, 11.5f * dpiScale, Gdiplus::FontStyleRegular, Gdiplus::UnitPixel);
            Gdiplus::StringFormat sf;
            sf.SetAlignment(Gdiplus::StringAlignmentCenter);
            sf.SetLineAlignment(Gdiplus::StringAlignmentCenter);

            // Apply
            {
                const Gdiplus::RectF rf = theme::ToGdiplusRectF(cropApplyRect);
                Gdiplus::GraphicsPath path;
                theme::AddRoundedRect(path, rf, rf.Height * 0.5f);
                const bool hovered = (hoverCropButton == CropButtonId::Apply);
                const bool pressed = (pressedCropButton == CropButtonId::Apply);
                const COLORREF col = pressed ? theme::RgbHex(0x25, 0x63, 0xEB) : (hovered ? theme::kAccentHover : theme::kAccent);
                Gdiplus::SolidBrush bg(theme::ToGdiplusColor(col));
                g.FillPath(&bg, &path);
                Gdiplus::SolidBrush fg(Gdiplus::Color(255, 255, 255, 255));
                g.DrawString(UiText(UiTextId::EditorCropApply), -1, &fontBtn, rf, &sf, &fg);
            }

            // Cancel
            {
                const Gdiplus::RectF rf = theme::ToGdiplusRectF(cropCancelRect);
                Gdiplus::GraphicsPath path;
                theme::AddRoundedRect(path, rf, rf.Height * 0.5f);
                const bool hovered = (hoverCropButton == CropButtonId::Cancel);
                const bool pressed = (pressedCropButton == CropButtonId::Cancel);
                const COLORREF col = (pressed || hovered) ? theme::kBgSurfaceActive : theme::kBgSurfaceHover;
                Gdiplus::SolidBrush bg(theme::ToGdiplusColor(col));
                g.FillPath(&bg, &path);
                Gdiplus::Pen border(theme::ToGdiplusColor(theme::kBorderSubtle), 1.0f);
                g.DrawPath(&border, &path);
                Gdiplus::SolidBrush fg(theme::ToGdiplusColor(theme::kTextPrimary));
                g.DrawString(UiText(UiTextId::EditorCropCancel), -1, &fontBtnReg, rf, &sf, &fg);
            }
        }
    }

    void PaintToast(Gdiplus::Graphics& g, const RECT& canvas) {
        if (!toastVisible || toastText.empty()) {
            return;
        }
        const ULONGLONG elapsed = ::GetTickCount64() - toastStartTick;
        if (elapsed >= kToastDurationMs) {
            return;
        }

        float opacity = 1.0f;
        const ULONGLONG fadeStart = kToastDurationMs - kToastFadeMs;
        if (elapsed > fadeStart) {
            opacity = 1.0f - static_cast<float>(elapsed - fadeStart) / static_cast<float>(kToastFadeMs);
            opacity = std::clamp(opacity, 0.0f, 1.0f);
        }
        const BYTE alpha = static_cast<BYTE>(std::lround(opacity * 255.0f));
        if (alpha == 0) {
            return;
        }

        Gdiplus::FontFamily fontFamily(theme::ResolvePreferredUiFontName());
        Gdiplus::Font font(&fontFamily, 12.0f * dpiScale, Gdiplus::FontStyleRegular, Gdiplus::UnitPixel);
        Gdiplus::RectF measured{};
        g.MeasureString(toastText.c_str(), -1, &font, Gdiplus::PointF(0.0f, 0.0f), &measured);

        const float dotSize = 8.0f * dpiScale;
        const float padX = 14.0f * dpiScale;
        const float gap = 8.0f * dpiScale;
        const float pillW = padX * 2.0f + dotSize + gap + measured.Width;
        const float pillH = 32.0f * dpiScale;
        const float pillX = static_cast<float>(canvas.left + canvas.right) * 0.5f - pillW * 0.5f;
        const float pillY = static_cast<float>(canvas.bottom) - pillH - 20.0f * dpiScale;

        const Gdiplus::RectF pillRf(pillX, pillY, pillW, pillH);
        Gdiplus::GraphicsPath path;
        theme::AddRoundedRect(path, pillRf, pillH * 0.5f);

        Gdiplus::SolidBrush bg(theme::ToGdiplusColor(theme::kBgSurface, static_cast<BYTE>((235 * alpha) / 255)));
        g.FillPath(&bg, &path);
        Gdiplus::Pen border(theme::ToGdiplusColor(theme::kBorderSubtle, alpha), 1.0f);
        g.DrawPath(&border, &path);

        const COLORREF dotCol = toastIsError ? theme::kDanger : theme::kSuccess;
        Gdiplus::SolidBrush dotBrush(theme::ToGdiplusColor(dotCol, alpha));
        g.FillEllipse(&dotBrush, pillX + padX, pillY + (pillH - dotSize) * 0.5f, dotSize, dotSize);

        Gdiplus::StringFormat sf;
        sf.SetAlignment(Gdiplus::StringAlignmentNear);
        sf.SetLineAlignment(Gdiplus::StringAlignmentCenter);
        const Gdiplus::RectF txtRf(pillX + padX + dotSize + gap, pillY, measured.Width + 4.0f, pillH);
        Gdiplus::SolidBrush txtBrush(theme::ToGdiplusColor(theme::kTextPrimary, alpha));
        g.DrawString(toastText.c_str(), -1, &font, txtRf, &sf, &txtBrush);
    }

    void PaintWindow(HDC targetDC) {
        const RECT client = ClientRect();
        const int clientW = static_cast<int>(client.right - client.left);
        const int clientH = static_cast<int>(client.bottom - client.top);
        if (clientW <= 0 || clientH <= 0) {
            return;
        }

        if (backBuffer.Empty() || backBuffer.Width() != clientW || backBuffer.Height() != clientH) {
            backBuffer = ImageBuffer::Create(clientW, clientH);
            if (backBuffer.Empty()) {
                return;
            }
        }

        {
            Gdiplus::Bitmap backBmp(
                backBuffer.Width(),
                backBuffer.Height(),
                backBuffer.Stride(),
                PixelFormat32bppRGB,
                backBuffer.Pixels());
            Gdiplus::Graphics g(&backBmp);
            g.SetSmoothingMode(Gdiplus::SmoothingModeHighQuality);
            g.SetPixelOffsetMode(Gdiplus::PixelOffsetModeHighQuality);
            g.SetTextRenderingHint(Gdiplus::TextRenderingHintClearTypeGridFit);

            const RECT canvas = CanvasRect();
            const Gdiplus::RectF canvasRf = theme::ToGdiplusRectF(canvas);

            // Canvas background
            Gdiplus::SolidBrush canvasBg(theme::ToGdiplusColor(kCanvasBgColor));
            g.FillRectangle(&canvasBg, canvasRf);

            // Displayed image
            if (!cachedPreview.Empty()) {
                const Gdiplus::RectF imgScreen = ImageScreenRectF();
                g.SetClip(canvasRf);

                // Subtle 1px frame outside image
                Gdiplus::Pen framePen(theme::ToGdiplusColor(theme::kBorderSubtle), 1.0f);
                g.DrawRectangle(
                    &framePen,
                    imgScreen.X - 0.5f,
                    imgScreen.Y - 0.5f,
                    imgScreen.Width + 1.0f,
                    imgScreen.Height + 1.0f);

                const bool activeDrag = (dragMode != DragMode::None);
                const Gdiplus::InterpolationMode interp = (zoom >= 1.5f)
                    ? Gdiplus::InterpolationModeNearestNeighbor
                    : (activeDrag ? Gdiplus::InterpolationModeBilinear : Gdiplus::InterpolationModeHighQualityBicubic);
                g.SetInterpolationMode(interp);

                Gdiplus::Bitmap imgBmp(
                    cachedPreview.Width(),
                    cachedPreview.Height(),
                    cachedPreview.Stride(),
                    PixelFormat32bppRGB,
                    cachedPreview.Pixels());
                g.DrawImage(
                    &imgBmp,
                    imgScreen,
                    0.0f,
                    0.0f,
                    static_cast<float>(cachedPreview.Width()),
                    static_cast<float>(cachedPreview.Height()),
                    Gdiplus::UnitPixel);

                // Live drag preview for Rectangle / Ellipse / Mosaic
                if (hasDragPreviewRect &&
                    dragPreviewRect.right > dragPreviewRect.left &&
                    dragPreviewRect.bottom > dragPreviewRect.top) {
                    Gdiplus::RectF previewClip = imgScreen;
                    previewClip.Intersect(canvasRf);
                    g.SetClip(previewClip);

                    if (dragMode == DragMode::DrawShape) {
                        EditorAnnotation liveAnn;
                        liveAnn.kind = currentTool;
                        liveAnn.bounds = dragPreviewRect;
                        liveAnn.color = CurrentColor();
                        liveAnn.strokeWidth = CurrentStrokeWidth();
                        liveAnn.filled = (shapeStyle == ShapeStyle::Fill);
                        DrawShapeWithGraphics(
                            g,
                            liveAnn,
                            ImageToScreenRectF(dragPreviewRect),
                            static_cast<float>(liveAnn.strokeWidth) * zoom);
                    } else if (dragMode == DragMode::DrawMosaic) {
                        ImageBuffer patch = cachedPreview.Crop(dragPreviewRect);
                        if (!patch.Empty()) {
                            patch.ApplyMosaic(
                                RECT{0, 0, patch.Width(), patch.Height()},
                                CurrentMosaicBlockSize(),
                                currentTool == EditorTool::Ellipse);
                            Gdiplus::Bitmap patchBmp(
                                patch.Width(),
                                patch.Height(),
                                patch.Stride(),
                                PixelFormat32bppRGB,
                                patch.Pixels());
                            g.DrawImage(
                                &patchBmp,
                                ImageToScreenRectF(dragPreviewRect),
                                0.0f,
                                0.0f,
                                static_cast<float>(patch.Width()),
                                static_cast<float>(patch.Height()),
                                Gdiplus::UnitPixel);
                        }
                    }
                }

                if (currentTool == EditorTool::Crop) {
                    PaintCropOverlay(g, imgScreen, canvas);
                } else {
                    PaintAnnotationSelection(g);
                }

                g.ResetClip();
            }

            PaintToast(g, canvas);
            PaintToolbar(g, clientW);
        }

        UniqueHDC memDC(::CreateCompatibleDC(targetDC));
        if (memDC) {
            HGDIOBJ oldBmp = ::SelectObject(memDC.get(), backBuffer.Bitmap());
            ::BitBlt(targetDC, 0, 0, clientW, clientH, memDC.get(), 0, 0, SRCCOPY);
            ::SelectObject(memDC.get(), oldBmp);
        }
        RefreshTextEditBackground();
    }

    void ReleaseResources() noexcept {
        if (tooltipHwnd && ::IsWindow(tooltipHwnd)) {
            ::DestroyWindow(tooltipHwnd);
        }
        tooltipHwnd = nullptr;
        hwnd = nullptr;
        baseImage.Reset();
        cachedPreview.Reset();
        backBuffer.Reset();
        textEdit = nullptr;  // destroyed with the window
        textEditIndex = -1;
        if (textEditFont) {
            ::DeleteObject(textEditFont);
            textEditFont = nullptr;
        }
        ReleaseTextEditBackground();
        annotations.clear();
        selectedAnnotation = -1;
        undoStack.clear();
        redoStack.clear();
        gdipScope.reset();
    }
};

namespace {

bool EnsureWindowClassRegistered(HINSTANCE hInst, WNDPROC wndProc) {
    WNDCLASSEXW wc{};
    if (::GetClassInfoExW(hInst, kEditorWindowClass, &wc)) {
        return true;
    }
    wc.cbSize = sizeof(wc);
    wc.style = CS_DBLCLKS;
    wc.lpfnWndProc = wndProc;
    wc.hInstance = hInst;
    wc.hIcon = ::LoadIconW(nullptr, IDI_APPLICATION);
    wc.hCursor = ::LoadCursorW(nullptr, IDC_ARROW);
    wc.hbrBackground = nullptr;
    wc.lpszClassName = kEditorWindowClass;
    return ::RegisterClassExW(&wc) != 0;
}

}  // namespace

LRESULT CALLBACK EditorWindow::WndProc(HWND hwnd, UINT msg, WPARAM wParam, LPARAM lParam) {
    auto* window = reinterpret_cast<EditorWindow*>(::GetWindowLongPtrW(hwnd, GWLP_USERDATA));

    if (msg == WM_NCCREATE) {
        const auto* cs = reinterpret_cast<const CREATESTRUCTW*>(lParam);
        auto* self = static_cast<EditorWindow*>(cs->lpCreateParams);
        ::SetWindowLongPtrW(hwnd, GWLP_USERDATA, reinterpret_cast<LONG_PTR>(self));
        return ::DefWindowProcW(hwnd, msg, wParam, lParam);
    }

    Impl* impl = window ? window->impl_.get() : nullptr;
    if (!impl) {
        return ::DefWindowProcW(hwnd, msg, wParam, lParam);
    }

    switch (msg) {
    case WM_ERASEBKGND:
        return 1;

    case WM_GETMINMAXINFO: {
        auto* mmi = reinterpret_cast<MINMAXINFO*>(lParam);
        const float scale = (impl->hwnd) ? GetWindowDpiScale(impl->hwnd) : impl->dpiScale;
        mmi->ptMinTrackSize.x = ScaleDip(kMinWidthDip, scale);
        mmi->ptMinTrackSize.y = ScaleDip(kMinHeightDip, scale);
        return 0;
    }

    case WM_DPICHANGED: {
        impl->CommitTextEdit();
        const UINT newDpi = HIWORD(wParam);
        impl->dpiScale = (newDpi > 0) ? (static_cast<float>(newDpi) / 96.0f) : GetWindowDpiScale(hwnd);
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
        impl->UpdateToolbarLayout();
        impl->ApplyZoomOrFit();
        impl->Invalidate();
        return 0;
    }

    case WM_SIZE:
        impl->CommitTextEdit();
        impl->UpdateToolbarLayout();
        impl->ApplyZoomOrFit();
        impl->Invalidate();
        return 0;

    case WM_PAINT: {
        PAINTSTRUCT ps{};
        HDC hdc = ::BeginPaint(hwnd, &ps);
        if (hdc) {
            impl->PaintWindow(hdc);
        }
        ::EndPaint(hwnd, &ps);
        return 0;
    }

    case WM_TIMER:
        if (wParam == kToastTimerId) {
            const ULONGLONG elapsed = ::GetTickCount64() - impl->toastStartTick;
            if (!impl->toastVisible || elapsed >= kToastDurationMs) {
                impl->toastVisible = false;
                ::KillTimer(hwnd, kToastTimerId);
            }
            impl->Invalidate();
            return 0;
        }
        break;

    case WM_SETCURSOR:
        if (LOWORD(lParam) == HTCLIENT) {
            POINT pt{};
            ::GetCursorPos(&pt);
            ::ScreenToClient(hwnd, &pt);
            ::SetCursor(impl->DesiredCursorAt(pt));
            return TRUE;
        }
        break;

    case WM_MOUSEMOVE: {
        if (!impl->mouseTracked) {
            TRACKMOUSEEVENT tme{sizeof(tme), TME_LEAVE, hwnd, 0};
            if (::TrackMouseEvent(&tme)) {
                impl->mouseTracked = true;
            }
        }
        const POINT pt{GET_X_LPARAM(lParam), GET_Y_LPARAM(lParam)};
        impl->dragCurrentClient = pt;

        if (impl->dragMode == DragMode::Pan) {
            impl->panX = impl->panStartX + static_cast<float>(pt.x - impl->dragStartClient.x);
            impl->panY = impl->panStartY + static_cast<float>(pt.y - impl->dragStartClient.y);
            impl->ClampPan();
            impl->Invalidate();
            return 0;
        }
        if (impl->dragMode == DragMode::EditAnnotation) {
            impl->UpdateAnnotationFromDrag(pt);
            impl->Invalidate();
            return 0;
        }
        if (impl->dragMode == DragMode::DrawShape || impl->dragMode == DragMode::DrawMosaic) {
            const bool shift = (::GetKeyState(VK_SHIFT) & 0x8000) != 0;
            impl->dragPreviewRect = impl->ComputeDragRect(pt, shift);
            impl->hasDragPreviewRect = true;
            impl->Invalidate();
            return 0;
        }
        if (impl->dragMode == DragMode::CropCreate) {
            impl->dragPreviewRect = impl->ComputeDragRect(pt, false);
            impl->hasDragPreviewRect = true;
            impl->Invalidate();
            return 0;
        }
        if (impl->dragMode == DragMode::CropAdjust) {
            impl->UpdateCropFromDrag(pt);
            impl->Invalidate();
            return 0;
        }
        if (impl->dragMode == DragMode::ToolbarButton || impl->dragMode == DragMode::CropButton) {
            return 0;
        }

        const int oldHoverTb = impl->hoverToolbarItem;
        const CropButtonId oldHoverCrop = impl->hoverCropButton;
        impl->hoverToolbarItem = (pt.y < impl->ToolbarHeightPx()) ? impl->HitTestToolbar(pt) : -1;
        impl->hoverCropButton = (pt.y >= impl->ToolbarHeightPx()) ? impl->HitTestCropButton(pt) : CropButtonId::None;
        if (oldHoverTb != impl->hoverToolbarItem || oldHoverCrop != impl->hoverCropButton) {
            impl->Invalidate();
        }
        return 0;
    }

    case WM_MOUSELEAVE:
        impl->mouseTracked = false;
        if (impl->hoverToolbarItem != -1 || impl->hoverCropButton != CropButtonId::None) {
            impl->hoverToolbarItem = -1;
            impl->hoverCropButton = CropButtonId::None;
            impl->Invalidate();
        }
        return 0;

    case WM_MBUTTONDOWN: {
        impl->CommitTextEdit();
        ::SetFocus(hwnd);
        const POINT pt{GET_X_LPARAM(lParam), GET_Y_LPARAM(lParam)};
        if (pt.y >= impl->ToolbarHeightPx() && impl->dragMode == DragMode::None) {
            impl->dragMode = DragMode::Pan;
            impl->panByMiddleButton = true;
            impl->dragStartClient = pt;
            impl->panStartX = impl->panX;
            impl->panStartY = impl->panY;
            ::SetCapture(hwnd);
            ::SetCursor(impl->DesiredCursorAt(pt));
        }
        return 0;
    }

    case WM_MBUTTONUP:
        if (impl->dragMode == DragMode::Pan && impl->panByMiddleButton) {
            impl->dragMode = DragMode::None;
            impl->panByMiddleButton = false;
            if (::GetCapture() == hwnd) {
                ::ReleaseCapture();
            }
            const POINT pt{GET_X_LPARAM(lParam), GET_Y_LPARAM(lParam)};
            ::SetCursor(impl->DesiredCursorAt(pt));
        }
        return 0;

    case WM_LBUTTONDOWN: {
        const bool hadTextEdit = impl->textEdit != nullptr;
        impl->CommitTextEdit();
        ::SetFocus(hwnd);
        if (impl->dragMode != DragMode::None) {
            return 0;
        }
        const POINT pt{GET_X_LPARAM(lParam), GET_Y_LPARAM(lParam)};

        if (impl->TryBeginToolbarButtonPress(pt)) {
            return 0;
        }

        if (impl->TryBeginAnnotationEdit(pt)) {
            ::SetCursor(impl->DesiredCursorAt(pt));
            return 0;
        }

        if (impl->spaceDown || impl->currentTool == EditorTool::View) {
            impl->dragMode = DragMode::Pan;
            impl->panByMiddleButton = false;
            impl->dragStartClient = pt;
            impl->panStartX = impl->panX;
            impl->panStartY = impl->panY;
            ::SetCapture(hwnd);
            ::SetCursor(impl->DesiredCursorAt(pt));
            return 0;
        }

        if (impl->currentTool == EditorTool::Crop && impl->hasCropRect) {
            const CropButtonId cropBtn = impl->HitTestCropButton(pt);
            if (cropBtn != CropButtonId::None) {
                impl->dragMode = DragMode::CropButton;
                impl->pressedCropButton = cropBtn;
                ::SetCapture(hwnd);
                impl->Invalidate();
                return 0;
            }

            const CropHandle handle = impl->HitTestCropHandle(pt);
            if (handle != CropHandle::None) {
                impl->dragMode = DragMode::CropAdjust;
                impl->activeCropHandle = handle;
                impl->dragStartCropRect = impl->cropRect;
                impl->ScreenToImageFloat(pt.x, pt.y, impl->dragStartImgFloatX, impl->dragStartImgFloatY);
                ::SetCapture(hwnd);
                return 0;
            }
        }

        const RECT imgScreen = impl->ImageScreenRect();
        if (!::PtInRect(&imgScreen, pt)) {
            return 0;
        }

        const POINT startImg = impl->ScreenToImageClamped(pt.x, pt.y);
        impl->dragStartClient = pt;
        impl->dragCurrentClient = pt;
        impl->dragStartImgX = startImg.x;
        impl->dragStartImgY = startImg.y;
        impl->dragPreviewRect = RECT{startImg.x, startImg.y, startImg.x, startImg.y};
        impl->hasDragPreviewRect = true;

        if (impl->currentTool == EditorTool::Text) {
            // A click while typing only finishes that text; the next click places a new one.
            impl->hasDragPreviewRect = false;
            if (!hadTextEdit) {
                impl->BeginTextEdit(-1, startImg);
            }
            return 0;
        }
        if (impl->currentTool == EditorTool::Crop) {
            impl->dragMode = DragMode::CropCreate;
        } else if (impl->MosaicMode()) {
            impl->dragMode = DragMode::DrawMosaic;
        } else if (impl->IsShapeTool()) {
            impl->dragMode = DragMode::DrawShape;
        } else {
            return 0;
        }
        ::SetCapture(hwnd);
        impl->Invalidate();
        return 0;
    }

    case WM_RBUTTONDOWN:
        impl->CommitTextEdit();
        // Right click drops the annotation selection (and cancels a move / resize in progress).
        if (impl->dragMode == DragMode::EditAnnotation) {
            if (impl->HasSelectedAnnotation()) {
                impl->annotations[static_cast<size_t>(impl->selectedAnnotation)].bounds =
                    impl->dragStartAnnotationBounds;
                impl->annotations[static_cast<size_t>(impl->selectedAnnotation)].fontSize = impl->dragStartFontSize;
                impl->RebuildPreview();
            }
            impl->dragMode = DragMode::None;
            if (::GetCapture() == hwnd) {
                ::ReleaseCapture();
            }
        }
        if (impl->selectedAnnotation >= 0) {
            impl->selectedAnnotation = -1;
            impl->Invalidate();
        }
        return 0;

    case WM_LBUTTONUP: {
        const POINT pt{GET_X_LPARAM(lParam), GET_Y_LPARAM(lParam)};
        const DragMode finishedMode = impl->dragMode;
        if (finishedMode == DragMode::Pan && impl->panByMiddleButton) {
            return 0;
        }

        const int pressedIdx = impl->pressedToolbarItem;
        const CropButtonId pressedBtn = impl->pressedCropButton;

        impl->dragMode = DragMode::None;
        impl->panByMiddleButton = false;
        impl->pressedToolbarItem = -1;
        impl->pressedCropButton = CropButtonId::None;
        impl->activeCropHandle = CropHandle::None;
        impl->hasDragPreviewRect = false;

        if (::GetCapture() == hwnd) {
            ::ReleaseCapture();
        }

        if (finishedMode == DragMode::EditAnnotation) {
            impl->FinishAnnotationEdit();
            impl->Invalidate();
            return 0;
        }

        if (finishedMode == DragMode::ToolbarButton) {
            const int hit = (pt.y < impl->ToolbarHeightPx()) ? impl->HitTestToolbar(pt) : -1;
            if (pressedIdx >= 0 && hit == pressedIdx && impl->toolbarItems[static_cast<size_t>(hit)].enabled) {
                impl->ExecuteToolbarAction(static_cast<ToolbarItemId>(hit));
            } else {
                impl->Invalidate();
            }
            return 0;
        }

        if (finishedMode == DragMode::CropButton) {
            const CropButtonId hitBtn = impl->HitTestCropButton(pt);
            if (pressedBtn != CropButtonId::None && hitBtn == pressedBtn) {
                if (hitBtn == CropButtonId::Apply) {
                    impl->CommitCrop();
                } else {
                    impl->CancelPendingCrop();
                }
            } else {
                impl->Invalidate();
            }
            return 0;
        }

        if (finishedMode == DragMode::DrawShape) {
            const bool shift = (::GetKeyState(VK_SHIFT) & 0x8000) != 0;
            const RECT finalRect = impl->ComputeDragRect(pt, shift);
            if ((finalRect.right - finalRect.left) >= 2 && (finalRect.bottom - finalRect.top) >= 2) {
                EditorAnnotation ann;
                ann.kind = impl->currentTool;
                ann.bounds = finalRect;
                ann.color = impl->CurrentColor();
                ann.strokeWidth = impl->CurrentStrokeWidth();
                ann.filled = (impl->shapeStyle == ShapeStyle::Fill);
                impl->PushUndoAnnotationStep();
                impl->annotations.push_back(ann);
                impl->selectedAnnotation = static_cast<int>(impl->annotations.size()) - 1;
                impl->dirty = true;
                impl->RebuildPreview();
                impl->UpdateToolbarLayout();
                impl->UpdateWindowTitle();
            }
            impl->Invalidate();
            return 0;
        }

        if (finishedMode == DragMode::DrawMosaic) {
            const bool shift = (::GetKeyState(VK_SHIFT) & 0x8000) != 0;
            const RECT finalRect = impl->ComputeDragRect(pt, shift);
            if ((finalRect.right - finalRect.left) >= 2 && (finalRect.bottom - finalRect.top) >= 2) {
                EditorAnnotation ann;
                ann.kind = EditorTool::Mosaic;
                ann.bounds = finalRect;
                ann.mosaicBlockSize = impl->CurrentMosaicBlockSize();
                ann.ellipse = (impl->currentTool == EditorTool::Ellipse);
                impl->PushUndoAnnotationStep();
                impl->annotations.push_back(ann);
                impl->selectedAnnotation = static_cast<int>(impl->annotations.size()) - 1;
                impl->dirty = true;
                impl->RebuildPreview();
                impl->UpdateToolbarLayout();
                impl->UpdateWindowTitle();
            }
            impl->Invalidate();
            return 0;
        }

        if (finishedMode == DragMode::CropCreate) {
            const RECT finalRect = impl->ComputeDragRect(pt, false);
            if ((finalRect.right - finalRect.left) >= 2 && (finalRect.bottom - finalRect.top) >= 2) {
                impl->cropRect = finalRect;
                impl->hasCropRect = true;
            }
            impl->Invalidate();
            return 0;
        }

        if (finishedMode == DragMode::CropAdjust) {
            impl->Invalidate();
            return 0;
        }

        if (finishedMode == DragMode::Pan) {
            ::SetCursor(impl->DesiredCursorAt(pt));
            return 0;
        }
        return 0;
    }

    case WM_LBUTTONDBLCLK: {
        impl->CommitTextEdit();
        ::SetFocus(hwnd);
        if (impl->dragMode != DragMode::None) {
            return 0;
        }
        const POINT pt{GET_X_LPARAM(lParam), GET_Y_LPARAM(lParam)};
        if (impl->TryBeginToolbarButtonPress(pt)) {
            return 0;
        }
        if (impl->currentTool != EditorTool::Crop) {
            const int hit = impl->HitTestAnnotation(pt);
            if (hit >= 0 && impl->annotations[static_cast<size_t>(hit)].kind == EditorTool::Text) {
                impl->BeginTextEdit(hit, POINT{});
                return 0;
            }
        }
        const RECT imgScreen = impl->ImageScreenRect();
        if (!::PtInRect(&imgScreen, pt)) {
            impl->ResetFitZoom();
        }
        return 0;
    }

    case WM_CAPTURECHANGED:
        if (impl->dragMode == DragMode::EditAnnotation) {
            impl->FinishAnnotationEdit();
        }
        if (impl->dragMode != DragMode::None ||
            impl->hasDragPreviewRect ||
            impl->pressedToolbarItem != -1 ||
            impl->pressedCropButton != CropButtonId::None ||
            impl->activeCropHandle != CropHandle::None) {
            impl->dragMode = DragMode::None;
            impl->panByMiddleButton = false;
            impl->hasDragPreviewRect = false;
            impl->pressedToolbarItem = -1;
            impl->pressedCropButton = CropButtonId::None;
            impl->activeCropHandle = CropHandle::None;
            impl->Invalidate();
        }
        return 0;

    case WM_MOUSEWHEEL: {
        impl->CommitTextEdit();
        POINT pt{GET_X_LPARAM(lParam), GET_Y_LPARAM(lParam)};
        ::ScreenToClient(hwnd, &pt);
        const RECT canvas = impl->CanvasRect();
        if (!::PtInRect(&canvas, pt)) {
            pt.x = (canvas.left + canvas.right) / 2;
            pt.y = (canvas.top + canvas.bottom) / 2;
        }

        double imgX = 0.0;
        double imgY = 0.0;
        impl->ScreenToImageFloat(pt.x, pt.y, imgX, imgY);

        const int delta = GET_WHEEL_DELTA_WPARAM(wParam);
        const double factor = std::pow(1.12, static_cast<double>(delta) / static_cast<double>(WHEEL_DELTA));
        const float newZoom = std::clamp(static_cast<float>(static_cast<double>(impl->zoom) * factor), impl->MinZoom(), kMaxZoom);

        impl->fitMode = false;
        impl->zoom = newZoom;

        const float cx = static_cast<float>(canvas.left + canvas.right) * 0.5f;
        const float cy = static_cast<float>(canvas.top + canvas.bottom) * 0.5f;
        const float dispW = static_cast<float>(impl->baseImage.Width()) * newZoom;
        const float dispH = static_cast<float>(impl->baseImage.Height()) * newZoom;
        const float newImgLeft = static_cast<float>(pt.x) - static_cast<float>(imgX) * newZoom;
        const float newImgTop = static_cast<float>(pt.y) - static_cast<float>(imgY) * newZoom;
        impl->panX = newImgLeft + dispW * 0.5f - cx;
        impl->panY = newImgTop + dispH * 0.5f - cy;
        impl->ClampPan();
        impl->Invalidate();
        return 0;
    }

    case WM_KEYDOWN: {
        const bool ctrl = (::GetKeyState(VK_CONTROL) & 0x8000) != 0;
        const bool shift = (::GetKeyState(VK_SHIFT) & 0x8000) != 0;
        const bool alt = (::GetKeyState(VK_MENU) & 0x8000) != 0;

        if (wParam == VK_SHIFT && impl->dragMode == DragMode::DrawShape) {
            impl->dragPreviewRect = impl->ComputeDragRect(impl->dragCurrentClient, true);
            impl->Invalidate();
            return 0;
        }

        if (wParam == VK_SPACE && !ctrl && !alt) {
            if (!impl->spaceDown) {
                impl->spaceDown = true;
                POINT pt{};
                ::GetCursorPos(&pt);
                ::ScreenToClient(hwnd, &pt);
                ::SetCursor(impl->DesiredCursorAt(pt));
            }
            return 0;
        }

        if (ctrl && !alt) {
            if (wParam == 'Z') {
                if (shift) {
                    impl->Redo();
                } else {
                    impl->Undo();
                }
                return 0;
            }
            if (wParam == 'Y' && !shift) {
                impl->Redo();
                return 0;
            }
            if (wParam == 'S') {
                if (shift) {
                    impl->SaveCopy();
                } else {
                    impl->SaveOverwrite();
                }
                return 0;
            }
            if (wParam == 'C' && !shift) {
                impl->CopyToClipboardAction();
                return 0;
            }
            if (wParam == '0' || wParam == VK_NUMPAD0) {
                impl->ResetFitZoom();
                return 0;
            }
        }

        if (!ctrl && !alt) {
            switch (wParam) {
            case 'V':
            case 'H':
                impl->SetTool(EditorTool::View);
                return 0;
            case 'C':
                impl->SetTool(EditorTool::Crop);
                return 0;
            case 'R':
                impl->SetTool(EditorTool::Rectangle);
                return 0;
            case 'E':
                impl->SetTool(EditorTool::Ellipse);
                return 0;
            case 'T':
                impl->SetTool(EditorTool::Text);
                return 0;
            case 'M':
                // Mosaic is a style of the Rectangle / Ellipse tools now: keep the shape
                // tool in use (Rectangle from any other tool) and switch it to mosaic.
                if (!impl->IsShapeTool()) {
                    impl->SetTool(EditorTool::Rectangle);
                }
                impl->SetShapeStyle(ShapeStyle::Mosaic);
                return 0;
            case '0':
            case VK_NUMPAD0:
                impl->ResetFitZoom();
                return 0;
            case VK_DELETE:
            case VK_BACK:
                if (impl->DeleteSelectedAnnotation()) {
                    return 0;
                }
                break;
            case VK_RETURN:
                if (impl->currentTool == EditorTool::Crop && impl->hasCropRect) {
                    impl->CommitCrop();
                    return 0;
                }
                break;
            case VK_ESCAPE:
                if (impl->dragMode != DragMode::None) {
                    if (impl->dragMode == DragMode::CropAdjust) {
                        impl->cropRect = impl->dragStartCropRect;
                    }
                    if (impl->dragMode == DragMode::EditAnnotation && impl->HasSelectedAnnotation()) {
                        impl->annotations[static_cast<size_t>(impl->selectedAnnotation)].bounds =
                            impl->dragStartAnnotationBounds;
                        impl->annotations[static_cast<size_t>(impl->selectedAnnotation)].fontSize =
                            impl->dragStartFontSize;
                        impl->RebuildPreview();
                    }
                    impl->dragMode = DragMode::None;
                    impl->panByMiddleButton = false;
                    impl->hasDragPreviewRect = false;
                    impl->pressedToolbarItem = -1;
                    impl->pressedCropButton = CropButtonId::None;
                    impl->activeCropHandle = CropHandle::None;
                    if (::GetCapture() == hwnd) {
                        ::ReleaseCapture();
                    }
                    POINT curPt{};
                    ::GetCursorPos(&curPt);
                    ::ScreenToClient(hwnd, &curPt);
                    ::SetCursor(impl->DesiredCursorAt(curPt));
                    impl->Invalidate();
                    return 0;
                }
                if (impl->currentTool == EditorTool::Crop && impl->hasCropRect) {
                    impl->CancelPendingCrop();
                    return 0;
                }
                if (impl->HasSelectedAnnotation()) {
                    impl->selectedAnnotation = -1;
                    impl->Invalidate();
                    return 0;
                }
                if (impl->currentTool != EditorTool::View) {
                    impl->SetTool(EditorTool::View);
                    return 0;
                }
                break;
            default:
                break;
            }
        }
        break;
    }

    case WM_KEYUP:
        if (wParam == VK_SHIFT && impl->dragMode == DragMode::DrawShape) {
            impl->dragPreviewRect = impl->ComputeDragRect(impl->dragCurrentClient, false);
            impl->Invalidate();
            return 0;
        }
        if (wParam == VK_SPACE && impl->spaceDown) {
            impl->spaceDown = false;
            POINT pt{};
            ::GetCursorPos(&pt);
            ::ScreenToClient(hwnd, &pt);
            ::SetCursor(impl->DesiredCursorAt(pt));
            return 0;
        }
        break;

    case WM_KILLFOCUS:
        impl->spaceDown = false;
        break;

    case WM_COMMAND:
        if (impl->textEdit && reinterpret_cast<HWND>(lParam) == impl->textEdit) {
            if (HIWORD(wParam) == EN_CHANGE) {
                impl->ResizeTextEdit();
            } else if (HIWORD(wParam) == EN_KILLFOCUS) {
                ::PostMessageW(hwnd, kMsgTextEditCommit, 0, lParam);
            }
            return 0;
        }
        break;

    case kMsgTextEditCommit:
        if (impl->textEdit && reinterpret_cast<HWND>(lParam) == impl->textEdit) {
            impl->CommitTextEdit();
        }
        return 0;

    case kMsgTextEditCancel:
        if (impl->textEdit && reinterpret_cast<HWND>(lParam) == impl->textEdit) {
            impl->CancelTextEdit();
        }
        return 0;

    case WM_CTLCOLOREDIT:
        if (impl->textEdit && reinterpret_cast<HWND>(lParam) == impl->textEdit) {
            HDC dc = reinterpret_cast<HDC>(wParam);
            ::SetTextColor(dc, impl->textEditColor);
            ::SetBkMode(dc, TRANSPARENT);
            ::SetBrushOrgEx(dc, 0, 0, nullptr);
            return reinterpret_cast<LRESULT>(
                impl->textEditBrush ? impl->textEditBrush : static_cast<HBRUSH>(::GetStockObject(NULL_BRUSH)));
        }
        break;

    case WM_CLOSE:
        impl->CommitTextEdit();
        ::DestroyWindow(hwnd);
        return 0;

    case WM_NCDESTROY: {
        ::SetWindowLongPtrW(hwnd, GWLP_USERDATA, 0);
        ::KillTimer(hwnd, kToastTimerId);
        auto onClosed = std::move(impl->callbacks.onClosed);
        impl->callbacks = {};
        impl->ReleaseResources();
        window->impl_.reset();
        if (onClosed) {
            onClosed();
        }
        return 0;
    }

    default:
        break;
    }

    return ::DefWindowProcW(hwnd, msg, wParam, lParam);
}

EditorWindow::EditorWindow() = default;

EditorWindow::~EditorWindow() {
    CloseAndRelease();
}

bool EditorWindow::Open(
    HINSTANCE hInst,
    HWND ownerHwnd,
    const std::wstring& imagePath,
    const EditorCallbacks& callbacks) {
    CloseAndRelease();

    if (imagePath.empty()) {
        return false;
    }

    ImageBuffer loaded = ImageBuffer::LoadFromFile(imagePath);
    if (loaded.Empty()) {
        return false;
    }

    if (!hInst) {
        hInst = ::GetModuleHandleW(nullptr);
    }
    if (!EnsureWindowClassRegistered(hInst, &EditorWindow::WndProc)) {
        return false;
    }

    auto newImpl = std::make_unique<Impl>();
    newImpl->gdipScope.emplace();
    if (!newImpl->gdipScope->IsActive()) {
        return false;
    }

    newImpl->hInst = hInst;
    newImpl->currentPath = imagePath;
    newImpl->fileName = ExtractFileName(imagePath);
    newImpl->callbacks = callbacks;
    newImpl->baseImage = std::move(loaded);
    newImpl->cachedPreview = newImpl->baseImage.Clone();
    if (newImpl->cachedPreview.Empty()) {
        return false;
    }

    // Determine target monitor work area
    HMONITOR monitor = nullptr;
    if (ownerHwnd && ::IsWindow(ownerHwnd) && ::IsWindowVisible(ownerHwnd)) {
        monitor = ::MonitorFromWindow(ownerHwnd, MONITOR_DEFAULTTONEAREST);
    } else {
        POINT cursorPt{};
        ::GetCursorPos(&cursorPt);
        monitor = ::MonitorFromPoint(cursorPt, MONITOR_DEFAULTTONEAREST);
    }
    MONITORINFO mi{};
    mi.cbSize = sizeof(mi);
    RECT workArea{0, 0, 1280, 800};
    if (monitor && ::GetMonitorInfoW(monitor, &mi)) {
        workArea = mi.rcWork;
    }

    const float initialScale = GetWindowDpiScale(ownerHwnd);
    newImpl->dpiScale = initialScale;
    const int workW = (std::max)(320, static_cast<int>(workArea.right - workArea.left));
    const int workH = (std::max)(240, static_cast<int>(workArea.bottom - workArea.top));
    const int initW = (std::min)(ScaleDip(kDefaultWidthDip, initialScale), workW);
    const int initH = (std::min)(ScaleDip(kDefaultHeightDip, initialScale), workH);
    const int initX = static_cast<int>(workArea.left) + (workW - initW) / 2;
    const int initY = static_cast<int>(workArea.top) + (workH - initH) / 2;

    impl_ = std::move(newImpl);

    HWND hwnd = ::CreateWindowExW(
        0,
        kEditorWindowClass,
        impl_->fileName.empty() ? L"Pellic" : impl_->fileName.c_str(),
        WS_OVERLAPPEDWINDOW | WS_CLIPCHILDREN,
        initX,
        initY,
        initW,
        initH,
        nullptr,
        nullptr,
        hInst,
        this);

    if (!hwnd) {
        impl_->ReleaseResources();
        impl_.reset();
        return false;
    }

    impl_->hwnd = hwnd;
    EnableDarkRoundedWindow(hwnd, true);

    // Inherit application icon from owner if available
    if (ownerHwnd && ::IsWindow(ownerHwnd)) {
        if (auto bigIcon = reinterpret_cast<HICON>(::SendMessageW(ownerHwnd, WM_GETICON, ICON_BIG, 0))) {
            ::SendMessageW(hwnd, WM_SETICON, ICON_BIG, reinterpret_cast<LPARAM>(bigIcon));
        }
        if (auto smallIcon = reinterpret_cast<HICON>(::SendMessageW(ownerHwnd, WM_GETICON, ICON_SMALL, 0))) {
            ::SendMessageW(hwnd, WM_SETICON, ICON_SMALL, reinterpret_cast<LPARAM>(smallIcon));
        }
    }

    impl_->dpiScale = GetWindowDpiScale(hwnd);
    const int finalW = (std::min)(ScaleDip(kDefaultWidthDip, impl_->dpiScale), workW);
    const int finalH = (std::min)(ScaleDip(kDefaultHeightDip, impl_->dpiScale), workH);
    const int finalX = static_cast<int>(workArea.left) + (workW - finalW) / 2;
    const int finalY = static_cast<int>(workArea.top) + (workH - finalH) / 2;
    ::SetWindowPos(hwnd, nullptr, finalX, finalY, finalW, finalH, SWP_NOZORDER | SWP_NOACTIVATE);

    impl_->InitTooltips();
    impl_->UpdateToolbarLayout();
    impl_->UpdateWindowTitle();
    impl_->fitMode = true;
    impl_->ApplyZoomOrFit();

    ::ShowWindow(hwnd, SW_SHOWNORMAL);
    ::UpdateWindow(hwnd);
    ::SetForegroundWindow(hwnd);
    return true;
}

void EditorWindow::CloseAndRelease() {
    if (!impl_ || impl_->closing) {
        return;
    }
    impl_->closing = true;
    HWND hwnd = impl_->hwnd;
    if (hwnd && ::IsWindow(hwnd)) {
        ::DestroyWindow(hwnd);
        return;
    }
    auto onClosed = std::move(impl_->callbacks.onClosed);
    impl_->callbacks = {};
    impl_->ReleaseResources();
    impl_.reset();
    if (onClosed) {
        onClosed();
    }
}

void EditorWindow::RefreshLanguage() {
    if (!impl_ || !impl_->hwnd || !::IsWindow(impl_->hwnd)) {
        return;
    }
    impl_->ApplyLanguage();
}

bool EditorWindow::IsOpen() const noexcept {
    return impl_ != nullptr && impl_->hwnd != nullptr && ::IsWindow(impl_->hwnd) != FALSE;
}

HWND EditorWindow::Handle() const noexcept {
    return IsOpen() ? impl_->hwnd : nullptr;
}

ImageBuffer EditorWindow::RenderComposited(
    const ImageBuffer& baseImage,
    const std::vector<EditorAnnotation>& annotations) {
    if (baseImage.Empty()) {
        return {};
    }

    ImageBuffer result = baseImage.Clone();
    if (result.Empty() || annotations.empty()) {
        return result;
    }

    std::optional<GdiplusScope> gdipScope;
    size_t i = 0;
    while (i < annotations.size()) {
        if (annotations[i].kind == EditorTool::View || annotations[i].kind == EditorTool::Crop) {
            ++i;
            continue;
        }
        if (annotations[i].kind == EditorTool::Mosaic) {
            const RECT norm = NormalizeRect(annotations[i].bounds);
            result.ApplyMosaic(norm, (std::max)(2, annotations[i].mosaicBlockSize), annotations[i].ellipse);
            ++i;
            continue;
        }

        if (!gdipScope.has_value()) {
            gdipScope.emplace();
            if (!gdipScope->IsActive()) {
                return result;
            }
        }

        {
            Gdiplus::Bitmap bmp(
                result.Width(),
                result.Height(),
                result.Stride(),
                PixelFormat32bppARGB,
                result.Pixels());
            if (bmp.GetLastStatus() != Gdiplus::Ok) {
                return result;
            }

            Gdiplus::Graphics g(&bmp);
            g.SetSmoothingMode(Gdiplus::SmoothingModeHighQuality);
            g.SetPixelOffsetMode(Gdiplus::PixelOffsetModeHighQuality);
            g.SetCompositingMode(Gdiplus::CompositingModeSourceOver);

            while (i < annotations.size() && annotations[i].kind != EditorTool::Mosaic) {
                const auto& ann = annotations[i];
                if (ann.kind == EditorTool::Text) {
                    DrawTextAnnotation(g, ann);
                } else if (ann.kind == EditorTool::Rectangle || ann.kind == EditorTool::Ellipse) {
                    const RECT norm = NormalizeRect(ann.bounds);
                    const Gdiplus::RectF rectF(
                        static_cast<Gdiplus::REAL>(norm.left),
                        static_cast<Gdiplus::REAL>(norm.top),
                        static_cast<Gdiplus::REAL>(norm.right - norm.left),
                        static_cast<Gdiplus::REAL>(norm.bottom - norm.top));
                    DrawShapeWithGraphics(g, ann, rectF, static_cast<float>(ann.strokeWidth));
                }
                ++i;
            }
        }
    }

    return result;
}

}  // namespace pellic
