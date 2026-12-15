#pragma once

#include <windows.h>

#include <functional>
#include <memory>
#include <string>
#include <vector>

namespace pellic {

struct GalleryCallbacks {
    std::function<void()> onRequestCapture;
    std::function<void(const std::wstring&)> onOpenEditor;
    std::function<void()> onOpenSettings;
    std::function<void()> onHidden;
};

class GalleryWindow {
public:
    GalleryWindow();
    ~GalleryWindow();

    GalleryWindow(const GalleryWindow&) = delete;
    GalleryWindow& operator=(const GalleryWindow&) = delete;

    bool Show(
        HINSTANCE hInst,
        HWND ownerHwnd,
        const GalleryCallbacks& callbacks,
        bool startAutoHideTimer,
        const std::wstring& highlightPath = L"");

    void Refresh(const std::wstring& highlightPath = L"");
    // The interface language changed: re-send the tooltip texts and repaint, keeping the window,
    // its cards and the selection as they are.
    void RefreshLanguage() noexcept;
    void HideAndRelease();
    bool IsVisible() const noexcept;
    HWND Handle() const noexcept;

    void SetAutoHideDurationMs(UINT ms) noexcept;
    void SetPinned(bool pinned) noexcept;
    bool IsPinned() const noexcept;
    std::vector<std::wstring> SelectedPaths() const;

    // Thumbnails still queued or loading in the background worker; 0 means every visible card
    // has its image. Painting never blocks on this.
    size_t PendingThumbnailCount() const noexcept;

private:
    struct Impl;
    std::unique_ptr<Impl> impl_;
    UINT autoHideMs_ = 7000;
    bool pinned_ = false;
};

}  // namespace pellic
