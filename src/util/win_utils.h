#pragma once

#include <windows.h>
#include <dwmapi.h>

#include <cmath>
#include <string>
#include <string_view>
#include <utility>

namespace pellic {

template <typename HandleT, auto DeleterFn>
class UniqueHandle {
public:
    UniqueHandle() noexcept = default;
    explicit UniqueHandle(HandleT handle) noexcept : handle_(handle) {}

    ~UniqueHandle() {
        reset();
    }

    UniqueHandle(const UniqueHandle&) = delete;
    UniqueHandle& operator=(const UniqueHandle&) = delete;

    UniqueHandle(UniqueHandle&& other) noexcept : handle_(other.release()) {}

    UniqueHandle& operator=(UniqueHandle&& other) noexcept {
        if (this != &other) {
            reset(other.release());
        }
        return *this;
    }

    HandleT get() const noexcept {
        return handle_;
    }

    explicit operator bool() const noexcept {
        return handle_ != nullptr;
    }

    HandleT release() noexcept {
        HandleT tmp = handle_;
        handle_ = nullptr;
        return tmp;
    }

    void reset(HandleT newHandle = nullptr) noexcept {
        if (handle_ != nullptr && handle_ != newHandle) {
            DeleterFn(handle_);
        }
        handle_ = newHandle;
    }

    HandleT* put() noexcept {
        reset();
        return &handle_;
    }

private:
    HandleT handle_ = nullptr;
};

namespace detail {
inline void CloseBitmap(HBITMAP h) noexcept { ::DeleteObject(h); }
inline void CloseDC(HDC h) noexcept { ::DeleteDC(h); }
inline void CloseRgn(HRGN h) noexcept { ::DeleteObject(h); }
inline void CloseIcon(HICON h) noexcept { ::DestroyIcon(h); }
inline void CloseBrush(HBRUSH h) noexcept { ::DeleteObject(h); }
inline void CloseFont(HFONT h) noexcept { ::DeleteObject(h); }
inline void CloseMenu(HMENU h) noexcept { ::DestroyMenu(h); }
}  // namespace detail

using UniqueHBitmap = UniqueHandle<HBITMAP, detail::CloseBitmap>;
using UniqueHGlobal = UniqueHandle<HGLOBAL, ::GlobalFree>;
using UniqueHDC = UniqueHandle<HDC, detail::CloseDC>;
using UniqueHRgn = UniqueHandle<HRGN, detail::CloseRgn>;
using UniqueHIcon = UniqueHandle<HICON, detail::CloseIcon>;
using UniqueHBrush = UniqueHandle<HBRUSH, detail::CloseBrush>;
using UniqueHFont = UniqueHandle<HFONT, detail::CloseFont>;
using UniqueHMenu = UniqueHandle<HMENU, detail::CloseMenu>;

inline std::wstring Utf8ToWide(std::string_view utf8) {
    if (utf8.empty()) {
        return {};
    }
    const int needed = ::MultiByteToWideChar(
        CP_UTF8, 0, utf8.data(), static_cast<int>(utf8.size()), nullptr, 0);
    if (needed <= 0) {
        return {};
    }
    std::wstring wide(static_cast<size_t>(needed), L'\0');
    const int converted = ::MultiByteToWideChar(
        CP_UTF8, 0, utf8.data(), static_cast<int>(utf8.size()), wide.data(), needed);
    if (converted <= 0) {
        return {};
    }
    return wide;
}

inline std::string WideToUtf8(std::wstring_view wide) {
    if (wide.empty()) {
        return {};
    }
    const int needed = ::WideCharToMultiByte(
        CP_UTF8, 0, wide.data(), static_cast<int>(wide.size()), nullptr, 0, nullptr, nullptr);
    if (needed <= 0) {
        return {};
    }
    std::string utf8(static_cast<size_t>(needed), '\0');
    const int converted = ::WideCharToMultiByte(
        CP_UTF8, 0, wide.data(), static_cast<int>(wide.size()), utf8.data(), needed, nullptr, nullptr);
    if (converted <= 0) {
        return {};
    }
    return utf8;
}

inline void EnableDarkRoundedWindow(HWND hwnd, bool rounded = true) noexcept {
    if (!hwnd) {
        return;
    }

    constexpr auto kDwmwaUseImmersiveDarkMode = static_cast<DWMWINDOWATTRIBUTE>(20);
    constexpr auto kDwmwaWindowCornerPreference = static_cast<DWMWINDOWATTRIBUTE>(33);
    constexpr auto kDwmwaBorderColor = static_cast<DWMWINDOWATTRIBUTE>(34);

    const BOOL darkMode = TRUE;
    ::DwmSetWindowAttribute(hwnd, kDwmwaUseImmersiveDarkMode, &darkMode, sizeof(darkMode));

    const DWORD cornerPref = rounded ? 2u /* DWMWCP_ROUND */ : 1u /* DWMWCP_DONOTROUND */;
    ::DwmSetWindowAttribute(hwnd, kDwmwaWindowCornerPreference, &cornerPref, sizeof(cornerPref));

    const COLORREF borderColor = RGB(0x2D, 0x33, 0x40);
    ::DwmSetWindowAttribute(hwnd, kDwmwaBorderColor, &borderColor, sizeof(borderColor));
}

inline float GetWindowDpiScale(HWND hwnd) noexcept {
    UINT dpi = 0;
    if (hwnd) {
        dpi = ::GetDpiForWindow(hwnd);
    }
    if (dpi == 0) {
        dpi = ::GetDpiForSystem();
    }
    if (dpi == 0) {
        dpi = 96;
    }
    return static_cast<float>(dpi) / 96.0f;
}

inline int ScaleDip(int dip, float scale) noexcept {
    return static_cast<int>(std::lround(static_cast<float>(dip) * scale));
}

}  // namespace pellic
