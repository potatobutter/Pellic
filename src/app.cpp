#include "app.h"

#include <shellapi.h>

#include <algorithm>
#include <cwchar>
#include <utility>

#include "core/capture_keys.h"
#include "core/log.h"
#include "core/portable.h"
#include "core/memory_trim.h"
#include "core/migration.h"
#include "core/package_identity.h"
#include "core/startup_task.h"
#include "core/monitor_select.h"
#include "core/storage.h"
#include "core/ui_text.h"
#include "core/window_snap.h"
#include "resource.h"

namespace pellic {

namespace {

constexpr wchar_t kSingleInstanceMutexName[] = L"Local\\Pellic_SingleInstance_Mutex";
constexpr wchar_t kCoordinatorClassName[] = L"Pellic_Coordinator_Wnd";

constexpr UINT_PTR kTimerCaptureAfterGalleryHide = 1;
constexpr UINT_PTR kTimerIdleTrimFollowup = 2;

constexpr UINT kCaptureAfterGalleryHideDelayMs = 30;
constexpr UINT kIdleTrimFollowupDelayMs = 1500;

constexpr UINT kTrayIconId = 1;

constexpr UINT kCmdCapture = 1001;
constexpr UINT kCmdOpenGallery = 1002;
constexpr UINT kCmdOpenFolder = 1003;
constexpr UINT kCmdSettings = 1004;
constexpr UINT kCmdExit = 1005;
constexpr UINT kCmdRecord = 1006;
constexpr UINT kCmdOpenLogs = 1007;
constexpr UINT kCmdAbout = 1008;

// Native OK dialog with the build's four-part version (FileVersion, CI build number included). It is
// created only when chosen and gone when closed, so it costs nothing while the tray idles.
void ShowAboutDialog(HWND owner) {
    ::MessageBoxW(owner, L"Pellic " L"" PELLIC_FILE_VERSION_STRING, UiText(UiTextId::TrayAbout),
                  MB_OK | MB_ICONINFORMATION | MB_SETFOREGROUND);
}

// "10.0.26100" from ntdll (GetVersionEx lies without a manifest entry for every release).
std::wstring WindowsVersionText() {
    using RtlGetVersionFn = LONG(WINAPI*)(OSVERSIONINFOW*);
    OSVERSIONINFOW info{};
    info.dwOSVersionInfoSize = sizeof(info);
    if (HMODULE ntdll = ::GetModuleHandleW(L"ntdll.dll")) {
        if (const auto fn = reinterpret_cast<RtlGetVersionFn>(::GetProcAddress(ntdll, "RtlGetVersion"))) {
            if (fn(&info) == 0) {
                return std::to_wstring(info.dwMajorVersion) + L"." + std::to_wstring(info.dwMinorVersion) + L"." +
                       std::to_wstring(info.dwBuildNumber);
            }
        }
    }
    return L"unknown";
}

constexpr int kDefaultTestCaptureWidth = 320;
constexpr int kDefaultTestCaptureHeight = 240;

constexpr ULONGLONG kTrayOpenCloseGuardMinMs = 400;
constexpr ULONGLONG kTrayOpenCloseGuardMaxMs = 600;

struct TrayClickState {
    bool ignoreNextLButtonUp = false;
    ULONGLONG dblClickTickMs = 0;
    ULONGLONG lastOpenedTickMs = 0;
};

TrayClickState& GetTrayClickState() noexcept {
    static TrayClickState state;
    return state;
}

}  // namespace

PellicApp* PellicApp::s_instance_ = nullptr;

std::size_t PellicAppObjectSize() noexcept {
    return sizeof(PellicApp);
}

PellicApp::~PellicApp() {
    ShutdownResources();
}

int PellicApp::Run(HINSTANCE hInstance, const AppOptions& options) {
    // Objects built against different header versions disagree about where members live and corrupt
    // each other's memory; stop before any of it runs.
    if (sizeof(CaptureOverlay) != CaptureOverlayObjectSize()) {
        ::MessageBoxW(nullptr, L"Pellic was linked from object files of different versions. Rebuild from a clean build directory.",
                      L"Pellic", MB_OK | MB_ICONERROR);
        return 3;
    }
    hInst_ = hInstance ? hInstance : ::GetModuleHandleW(nullptr);
    options_ = options;
    shuttingDown_ = false;

    if (options_.enableTestIpc) {
        wchar_t blank[4]{};
        if (::GetEnvironmentVariableW(L"PELLIC_TEST_BLANK_SCREEN", blank, 4) == 1 && blank[0] == L'1') {
            ImageBuffer::SetBlankScreenFallbackForTest(true);
        }
    }

    if (!options_.storageDir.empty()) {
        SetStorageDirOverrideForTest(options_.storageDir);
    }
    if (!options_.settingsPath.empty()) {
        SetSettingsPathOverrideForTest(options_.settingsPath);
    }

    // Move data written under the previous product name before anything resolves a path.
    MigrateLegacyProfileAtStartup();

    LogInfo(
        L"app",
        L"start " L"" PELLIC_FILE_VERSION_STRING L" on Windows " + WindowsVersionText() +
            (IsPackagedApp() ? L", packaged" : (IsPortableMode() ? L", portable" : L", installed")) +
            (IsProcessElevated() ? L", elevated" : L""));

    settings_ = LoadSettings();
    ApplyUiLanguagePreference(settings_.language);
    ApplySnapSettingsToOverlay();
    ApplyHotkeySettings();
    if (options_.autoHideMs.has_value()) {
        gallery_.SetAutoHideDurationMs(*options_.autoHideMs);
    } else {
        gallery_.SetAutoHideDurationMs(settings_.galleryAutoHideMs);
    }

    if (!options_.allowMultiInstance) {
        constexpr int kMaxReplaceWaitMs = 3000;
        constexpr int kRetryStepMs = 50;
        int waitedMs = 0;
        for (;;) {
            HANDLE mutex = ::CreateMutexW(nullptr, FALSE, kSingleInstanceMutexName);
            if (mutex == nullptr) {
                break;
            }
            if (::GetLastError() != ERROR_ALREADY_EXISTS) {
                singleInstanceMutex_ = mutex;
                break;
            }
            ::CloseHandle(mutex);
            if (options_.replaceExisting && waitedMs < kMaxReplaceWaitMs) {
                ::Sleep(kRetryStepMs);
                waitedMs += kRetryStepMs;
                continue;
            }
            HWND existing = ::FindWindowW(kCoordinatorClassName, nullptr);
            if (existing && ::IsWindow(existing)) {
                DWORD existingPid = 0;
                ::GetWindowThreadProcessId(existing, &existingPid);
                if (existingPid != 0) {
                    ::AllowSetForegroundWindow(existingPid);
                }
                ::PostMessageW(existing, kMsgShowGallery, 0, 0);
            }
            return 0;
        }
    }

    if (!IsPackagedApp() &&  // the Store build declares no allowElevation
        settings_.captureElevatedApps &&
        !IsProcessElevated() &&
        !options_.enableTestIpc &&
        !options_.noAutoElevate) {
        if (RelaunchElevated(nullptr, L"--replace-existing")) {
            if (singleInstanceMutex_) {
                ::CloseHandle(singleInstanceMutex_);
                singleInstanceMutex_ = nullptr;
            }
            return 0;
        }
    }

    taskbarCreatedMsg_ = ::RegisterWindowMessageW(L"TaskbarCreated");

    if (!RegisterCoordinatorClass() || !CreateCoordinatorWindow()) {
        LogError(L"app", L"tray window could not be created: " + FormatErrorCode(::GetLastError()));
        ShutdownResources();
        return 1;
    }

    AddOrUpdateTrayIcon();
    InstallKeyboardHook();

    // Trim startup overhead immediately and schedule a follow-up trim once initialization settles.
    TrimIdleMemory();
    ::SetTimer(hwnd_, kTimerIdleTrimFollowup, kIdleTrimFollowupDelayMs, nullptr);

    MSG msg{};
    BOOL gmRet = 0;
    while ((gmRet = ::GetMessageW(&msg, nullptr, 0, 0)) > 0) {
        ::TranslateMessage(&msg);
        ::DispatchMessageW(&msg);
    }

    ShutdownResources();
    return (gmRet == -1) ? 1 : static_cast<int>(msg.wParam);
}

LRESULT CALLBACK PellicApp::WndProc(HWND hwnd, UINT msg, WPARAM wParam, LPARAM lParam) {
    PellicApp* self = nullptr;
    if (msg == WM_NCCREATE) {
        const auto* cs = reinterpret_cast<const CREATESTRUCTW*>(lParam);
        self = static_cast<PellicApp*>(cs->lpCreateParams);
        ::SetWindowLongPtrW(hwnd, GWLP_USERDATA, reinterpret_cast<LONG_PTR>(self));
        if (self) {
            self->hwnd_ = hwnd;
        }
    } else {
        self = reinterpret_cast<PellicApp*>(::GetWindowLongPtrW(hwnd, GWLP_USERDATA));
    }

    if (self) {
        return self->HandleMessage(hwnd, msg, wParam, lParam);
    }
    return ::DefWindowProcW(hwnd, msg, wParam, lParam);
}

namespace {

bool IsModifierVk(DWORD vk) noexcept {
    switch (vk) {
    case VK_SHIFT: case VK_LSHIFT: case VK_RSHIFT:
    case VK_CONTROL: case VK_LCONTROL: case VK_RCONTROL:
    case VK_MENU: case VK_LMENU: case VK_RMENU:
    case VK_LWIN: case VK_RWIN:
        return true;
    default:
        return false;
    }
}

uint32_t CurrentModifiers() noexcept {
    uint32_t mods = 0;
    if (::GetAsyncKeyState(VK_CONTROL) & 0x8000) mods |= kModCtrl;
    if (::GetAsyncKeyState(VK_MENU) & 0x8000) mods |= kModAlt;
    if (::GetAsyncKeyState(VK_SHIFT) & 0x8000) mods |= kModShift;
    if ((::GetAsyncKeyState(VK_LWIN) & 0x8000) || (::GetAsyncKeyState(VK_RWIN) & 0x8000)) mods |= kModWin;
    return mods;
}

// Alt or Win released without any other key reaching the system would open the menu bar or the
// Start menu. A swallowed shortcut hides its key from the system, so a harmless unassigned key
// stroke stands in for it.
void MaskMenuActivation(uint32_t mods) noexcept {
    if ((mods & (kModAlt | kModWin)) == 0) {
        return;
    }
    INPUT inputs[2]{};
    inputs[0].type = INPUT_KEYBOARD;
    inputs[0].ki.wVk = 0xE8;
    inputs[1].type = INPUT_KEYBOARD;
    inputs[1].ki.wVk = 0xE8;
    inputs[1].ki.dwFlags = KEYEVENTF_KEYUP;
    ::SendInput(2, inputs, sizeof(INPUT));
}

}  // namespace

LRESULT CALLBACK PellicApp::LowLevelKeyboardProc(int nCode, WPARAM wParam, LPARAM lParam) {
    PellicApp* self = s_instance_;
    if (nCode == HC_ACTION && self != nullptr && lParam != 0 && self->hwnd_ != nullptr && !self->shuttingDown_) {
        const auto* kbd = reinterpret_cast<const KBDLLHOOKSTRUCT*>(lParam);
        const bool isDown = (wParam == WM_KEYDOWN || wParam == WM_SYSKEYDOWN);
        const bool isUp = (wParam == WM_KEYUP || wParam == WM_SYSKEYUP);
        const DWORD vk = kbd->vkCode;

        if (self->systemPressVk_ != 0 && self->systemPressVk_ == vk) {
            // The system reported this press as WM_HOTKEY, so the hook never swallowed its
            // key-down. While the key is still held, later downs are auto-repeat: drop them.
            // (The async state does not include the current event yet.)
            if (isDown && (::GetAsyncKeyState(static_cast<int>(vk)) & 0x8000) != 0) {
                return 1;
            }
            self->systemPressVk_ = 0;
        }

        if (isDown && !IsModifierVk(vk)) {
            const uint32_t mods = CurrentModifiers();
            if (self->keyCaptureHwnd_ != nullptr) {
                // The settings window is recording a new shortcut: it gets every non-modifier key.
                const bool repeat = self->swallowedVk_ == vk && kbd->time - self->swallowedTime_ < 1500;
                self->swallowedTime_ = kbd->time;
                if (!repeat) {
                    self->swallowedVk_ = vk;
                    ::PostMessageW(self->keyCaptureHwnd_, kMsgSettingsKeyCapture, vk, mods);
                }
                return 1;
            }
            if (ShouldSwallowCaptureEscapeKey(vk, isDown, false, self->captureOverlay_.IsActive())) {
                // The overlay is not always the foreground window (foreground lock), so Escape
                // may never reach it as WM_KEYDOWN. Swallow it here (the key-up is swallowed by
                // the swallowedVk_ branch below) and post the cancel to the overlay instead.
                const bool repeat = self->swallowedVk_ == vk && kbd->time - self->swallowedTime_ < 1500;
                self->swallowedTime_ = kbd->time;
                if (!repeat) {
                    self->swallowedVk_ = vk;
                    if (HWND overlay = self->captureOverlay_.Handle()) {
                        ::PostMessageW(overlay, WM_KEYDOWN, VK_ESCAPE, 0);
                    } else {
                        self->captureOverlay_.Cancel();
                    }
                }
                return 1;
            }
            const Hotkey pressed{vk, mods};
            if (const auto action = self->hotkeys_.Find(pressed)) {
                // Auto-repeat of a held shortcut is swallowed silently. The time window keeps a lost
                // key-up (another hook ate it) from blocking the shortcut for good.
                const bool repeat = self->swallowedVk_ == vk && kbd->time - self->swallowedTime_ < 1500;
                self->swallowedTime_ = kbd->time;
                if (!repeat) {
                    self->swallowedVk_ = vk;
                    MaskMenuActivation(mods);
                    ::PostMessageW(self->hwnd_, kMsgHotkey, static_cast<WPARAM>(*action), 0);
                }
                return 1;
            }
        } else if (isUp && self->swallowedVk_ != 0 && self->swallowedVk_ == vk) {
            self->swallowedVk_ = 0;
            return 1;
        }
    }
    return ::CallNextHookEx(nullptr, nCode, wParam, lParam);
}

LRESULT PellicApp::HandleMessage(HWND hwnd, UINT msg, WPARAM wParam, LPARAM lParam) {
    if (taskbarCreatedMsg_ != 0 && msg == taskbarCreatedMsg_) {
        trayIconAdded_ = false;
        AddOrUpdateTrayIcon();
        return 0;
    }

    switch (msg) {
    case kMsgTrayCallback: {
        const UINT trayEvent = LOWORD(lParam);
        auto& trayState = GetTrayClickState();
        auto openAndFocusGallery = [this, &trayState]() {
            ::SetForegroundWindow(hwnd_);
            gallery_.Show(hInst_, hwnd_, MakeGalleryCallbacks(), false);
            if (HWND galleryHwnd = gallery_.Handle()) {
                ::SetForegroundWindow(galleryHwnd);
            }
            trayState.lastOpenedTickMs = ::GetTickCount64();
        };

        if (trayEvent == WM_LBUTTONDBLCLK) {
            trayState.ignoreNextLButtonUp = true;
            trayState.dblClickTickMs = ::GetTickCount64();
            if (!captureOverlay_.IsActive() && !pendingCapture_) {
                openAndFocusGallery();
            }
            return 0;
        }
        if (trayEvent == WM_LBUTTONUP) {
            const ULONGLONG nowMs = ::GetTickCount64();
            const ULONGLONG dblClickWindowMs = (std::max)(
                static_cast<ULONGLONG>(::GetDoubleClickTime()),
                kTrayOpenCloseGuardMinMs);
            if (trayState.ignoreNextLButtonUp) {
                trayState.ignoreNextLButtonUp = false;
                if ((nowMs - trayState.dblClickTickMs) <= dblClickWindowMs * 2ull) {
                    return 0;
                }
            }
            if (!captureOverlay_.IsActive() && !pendingCapture_) {
                if (gallery_.IsVisible()) {
                    const ULONGLONG guardMs = std::clamp(
                        static_cast<ULONGLONG>(::GetDoubleClickTime()),
                        kTrayOpenCloseGuardMinMs,
                        kTrayOpenCloseGuardMaxMs);
                    if ((nowMs - trayState.lastOpenedTickMs) < guardMs) {
                        openAndFocusGallery();
                    } else {
                        gallery_.HideAndRelease();
                    }
                } else {
                    openAndFocusGallery();
                }
            }
            return 0;
        }
        if (trayEvent == WM_RBUTTONUP || trayEvent == WM_CONTEXTMENU) {
            ShowTrayContextMenu();
            return 0;
        }
        break;
    }

    case kMsgStartCapture:
        StartCapture();
        return 0;

    case kMsgHotkey:
        if (!shuttingDown_ && wParam < static_cast<WPARAM>(kHotkeyActionCount)) {
            const HotkeyAction action = HotkeyActionAt(static_cast<int>(wParam));
            if (hotkeyDeduper_.Accept(action, HotkeySource::Hook, static_cast<uint32_t>(::GetMessageTime()))) {
                OnHotkey(action);
            }
        }
        return 0;

    case WM_HOTKEY: {
        const int index = static_cast<int>(wParam) - kSystemHotkeyIdBase;
        if (shuttingDown_ || index < 0 || index >= kHotkeyActionCount ||
            (systemHotkeyMask_ & (1u << index)) == 0) {
            break;
        }
        const HotkeyAction action = HotkeyActionAt(index);
        systemPressVk_ = HIWORD(lParam);
        if (hotkeyDeduper_.Accept(action, HotkeySource::System, static_cast<uint32_t>(::GetMessageTime()))) {
            // The capture overlay takes the foreground (WM_HOTKEY grants that right), after which
            // the hook hears Esc again.
            OnHotkey(action);
        }
        return 0;
    }

    case kMsgRecordExited:
        OnRecordSessionExited(static_cast<DWORD>(wParam), static_cast<DWORD>(lParam));
        return 0;

    case WM_COPYDATA: {
        // The recorder child reports the saved file (UTF-16 path) just before it exits.
        const auto* cds = reinterpret_cast<const COPYDATASTRUCT*>(lParam);
        if (cds != nullptr && cds->dwData == 0x50454C31 /* 'PEL1' */ && cds->lpData != nullptr &&
            cds->cbData >= sizeof(wchar_t) && cds->cbData <= 32768 * sizeof(wchar_t)) {
            const auto* chars = static_cast<const wchar_t*>(cds->lpData);
            recordResultPath_.assign(chars, cds->cbData / sizeof(wchar_t));
            while (!recordResultPath_.empty() && recordResultPath_.back() == L'\0') {
                recordResultPath_.pop_back();
            }
            return TRUE;
        }
        return FALSE;
    }

    case kMsgTestStartRecording: {
        if (!options_.enableTestIpc || IsBusyCapturing() || HasRecordSession()) {
            return 0;
        }
        RECT virtualRect{};
        virtualRect.left = ::GetSystemMetrics(SM_XVIRTUALSCREEN);
        virtualRect.top = ::GetSystemMetrics(SM_YVIRTUALSCREEN);
        const int w = (std::min)(static_cast<int>(lParam & 0xFFFF) == 0 ? 320 : static_cast<int>(lParam & 0xFFFF), ::GetSystemMetrics(SM_CXVIRTUALSCREEN));
        const int h = (std::min)(static_cast<int>((lParam >> 16) & 0xFFFF) == 0 ? 240 : static_cast<int>((lParam >> 16) & 0xFFFF), ::GetSystemMetrics(SM_CYVIRTUALSCREEN));
        virtualRect.right = virtualRect.left + w;
        virtualRect.bottom = virtualRect.top + h;
        return LaunchRecordSession(virtualRect, RecordPreset::Region, true, static_cast<uint32_t>(wParam)) ? 1 : 0;
    }

    case kMsgEditorSaved: {
        const std::wstring savedPath = std::move(editorSavedPath_);
        editorSavedPath_.clear();
        if (shuttingDown_) {
            return 0;
        }
        editor_.CloseAndRelease();
        if (!captureOverlay_.IsActive() && !pendingCapture_) {
            const bool wasVisible = gallery_.IsVisible();
            gallery_.Show(hInst_, hwnd_, MakeGalleryCallbacks(), !wasVisible, savedPath);
        }
        return 0;
    }

    case kMsgShowGallery:
        if (!captureOverlay_.IsActive() && !pendingCapture_) {
            const bool startAutoHideTimer = (wParam != 0);
            gallery_.Show(hInst_, hwnd_, MakeGalleryCallbacks(), startAutoHideTimer);
        }
        return 0;

    case kMsgHideGallery:
        if (!options_.enableTestIpc) {
            return 0;
        }
        gallery_.HideAndRelease();
        return 0;

    case kMsgTestCapture:
        if (!options_.enableTestIpc) {
            return 0;
        }
        return HandleTestCapture(wParam, lParam);

    case kMsgExit:
        if (!options_.enableTestIpc) {
            return 0;
        }
        ::DestroyWindow(hwnd);
        return 1;

    case kMsgTestOpenEditor: {
        if (!options_.enableTestIpc) {
            return 0;
        }
        const auto items = ListCaptures();
        if (items.empty()) {
            return 0;
        }
        return editor_.Open(hInst_, hwnd_, items[0].path, MakeEditorCallbacks()) ? 1 : 0;
    }

    case kMsgTestCloseEditor:
        if (!options_.enableTestIpc) {
            return 0;
        }
        editor_.CloseAndRelease();
        return 1;

    case kMsgTestCancelCapture:
        if (!options_.enableTestIpc) {
            return 0;
        }
        if (pendingCapture_) {
            ::KillTimer(hwnd_, kTimerCaptureAfterGalleryHide);
            pendingCapture_ = false;
        }
        captureOverlay_.Cancel();
        return 1;

    case kMsgTestOpenSettings:
        if (!options_.enableTestIpc) {
            return 0;
        }
        OpenSettings();
        return settingsWindow_.IsOpen() ? 1 : 0;

    case kMsgTestCloseSettings:
        if (!options_.enableTestIpc) {
            return 0;
        }
        settingsWindow_.CloseAndRelease();
        return 1;

    case WM_TIMER:
        if (wParam == kTimerCaptureAfterGalleryHide) {
            ::KillTimer(hwnd_, kTimerCaptureAfterGalleryHide);
            pendingCapture_ = false;
            if (!shuttingDown_ && !captureOverlay_.IsActive()) {
                RunPendingCapture();
            }
            return 0;
        }
        if (wParam == kTimerIdleTrimFollowup) {
            ::KillTimer(hwnd_, kTimerIdleTrimFollowup);
            if (!shuttingDown_ && IsIdle()) {
                TrimIdleMemory();
            }
            return 0;
        }
        break;

    case WM_DESTROY:
        if (!shuttingDown_) {
            LogInfo(L"app", L"exit");
        }
        shuttingDown_ = true;
        ::KillTimer(hwnd, kTimerCaptureAfterGalleryHide);
        ::KillTimer(hwnd, kTimerIdleTrimFollowup);
        pendingCapture_ = false;
        UninstallKeyboardHook();
        RemoveTrayIcon();
        ClearRecordWait();
        captureOverlay_.Cancel();
        gallery_.HideAndRelease();
        editor_.CloseAndRelease();
        settingsWindow_.CloseAndRelease();
        frozenScreen_.Reset();
        frozenMonitorRects_.clear();
        GetTrayClickState() = TrayClickState{};
        ::SetWindowLongPtrW(hwnd, GWLP_USERDATA, 0);
        hwnd_ = nullptr;
        ::PostQuitMessage(0);
        return 0;

    default:
        break;
    }

    return ::DefWindowProcW(hwnd, msg, wParam, lParam);
}

bool PellicApp::RegisterCoordinatorClass() {
    if (!appIconBig_) {
        appIconBig_.reset(static_cast<HICON>(::LoadImageW(
            hInst_,
            MAKEINTRESOURCEW(IDI_APP_ICON),
            IMAGE_ICON,
            ::GetSystemMetrics(SM_CXICON),
            ::GetSystemMetrics(SM_CYICON),
            LR_DEFAULTCOLOR)));
    }
    if (!trayIcon_) {
        trayIcon_.reset(static_cast<HICON>(::LoadImageW(
            hInst_,
            MAKEINTRESOURCEW(IDI_APP_ICON),
            IMAGE_ICON,
            ::GetSystemMetrics(SM_CXSMICON),
            ::GetSystemMetrics(SM_CYSMICON),
            LR_DEFAULTCOLOR)));
    }

    WNDCLASSEXW wc{};
    if (::GetClassInfoExW(hInst_, kCoordinatorClassName, &wc)) {
        return true;
    }

    wc.cbSize = sizeof(wc);
    wc.lpfnWndProc = &PellicApp::WndProc;
    wc.hInstance = hInst_;
    wc.hIcon = appIconBig_.get();
    wc.hIconSm = trayIcon_.get();
    wc.lpszClassName = kCoordinatorClassName;
    return ::RegisterClassExW(&wc) != 0;
}

bool PellicApp::CreateCoordinatorWindow() {
    // Hidden top-level popup (not HWND_MESSAGE) so TaskbarCreated broadcasts are received.
    HWND created = ::CreateWindowExW(
        WS_EX_TOOLWINDOW,
        kCoordinatorClassName,
        L"Pellic",
        WS_POPUP,
        0,
        0,
        0,
        0,
        nullptr,
        nullptr,
        hInst_,
        this);
    if (!created) {
        return false;
    }

    if (appIconBig_) {
        ::SendMessageW(created, WM_SETICON, ICON_BIG, reinterpret_cast<LPARAM>(appIconBig_.get()));
    }
    if (trayIcon_) {
        ::SendMessageW(created, WM_SETICON, ICON_SMALL, reinterpret_cast<LPARAM>(trayIcon_.get()));
    }
    return true;
}

void PellicApp::AddOrUpdateTrayIcon() {
    if (!hwnd_ || shuttingDown_) {
        return;
    }

    NOTIFYICONDATAW nid{};
    nid.cbSize = sizeof(nid);
    nid.hWnd = hwnd_;
    nid.uID = kTrayIconId;
    nid.uFlags = NIF_ICON | NIF_MESSAGE | NIF_TIP;
    nid.uCallbackMessage = kMsgTrayCallback;
    nid.hIcon = trayIcon_.get();
    ::wcscpy_s(nid.szTip, L"Pellic");

    if (trayIconAdded_) {
        if (::Shell_NotifyIconW(NIM_MODIFY, &nid)) {
            return;
        }
    }

    if (::Shell_NotifyIconW(NIM_ADD, &nid)) {
        trayIconAdded_ = true;
    } else if (::Shell_NotifyIconW(NIM_MODIFY, &nid)) {
        trayIconAdded_ = true;
    }
}

void PellicApp::RemoveTrayIcon() noexcept {
    if (!trayIconAdded_ || !hwnd_) {
        trayIconAdded_ = false;
        return;
    }

    NOTIFYICONDATAW nid{};
    nid.cbSize = sizeof(nid);
    nid.hWnd = hwnd_;
    nid.uID = kTrayIconId;
    ::Shell_NotifyIconW(NIM_DELETE, &nid);
    trayIconAdded_ = false;
}

void PellicApp::ShowTrayContextMenu() {
    if (trayMenuOpen_ || !hwnd_ || shuttingDown_) {
        return;
    }

    UniqueHMenu menu(::CreatePopupMenu());
    if (!menu) {
        return;
    }

    const bool busyCapturing = captureOverlay_.IsActive() || pendingCapture_;
    const UINT actionFlags = MF_STRING | (busyCapturing ? MF_GRAYED : 0u);

    const std::wstring captureLabel =
        std::wstring(UiText(UiTextId::TrayCapture)) + L" (" +
        FormatHotkeyWide(hotkeys_[HotkeyAction::CaptureRegion]) + L")";
    const std::wstring recordLabel =
        std::wstring(UiText(UiTextId::TrayRecord)) + L" (" +
        FormatHotkeyWide(hotkeys_[HotkeyAction::RecordRegion]) + L")";
    ::AppendMenuW(menu.get(), actionFlags, kCmdCapture, captureLabel.c_str());
    ::AppendMenuW(menu.get(), MF_STRING | ((busyCapturing && !HasRecordSession()) ? MF_GRAYED : 0u), kCmdRecord, recordLabel.c_str());
    ::AppendMenuW(menu.get(), actionFlags, kCmdOpenGallery, UiText(UiTextId::TrayOpenGallery));
    ::AppendMenuW(menu.get(), MF_STRING, kCmdOpenFolder, UiText(UiTextId::TrayOpenCapturesFolder));
    ::AppendMenuW(menu.get(), MF_STRING, kCmdOpenLogs, UiText(UiTextId::TrayOpenLogsFolder));
    ::AppendMenuW(menu.get(), MF_STRING, kCmdSettings, UiText(UiTextId::TraySettings));
    ::AppendMenuW(menu.get(), MF_SEPARATOR, 0, nullptr);
    ::AppendMenuW(menu.get(), MF_STRING, kCmdAbout, UiText(UiTextId::TrayAbout));
    ::AppendMenuW(menu.get(), MF_STRING, kCmdExit, UiText(UiTextId::TrayExit));

    POINT pt{};
    ::GetCursorPos(&pt);

    trayMenuOpen_ = true;
    ::SetForegroundWindow(hwnd_);
    const UINT cmd = static_cast<UINT>(::TrackPopupMenu(
        menu.get(),
        TPM_RIGHTBUTTON | TPM_RETURNCMD | TPM_NONOTIFY,
        pt.x,
        pt.y,
        0,
        hwnd_,
        nullptr));
    ::PostMessageW(hwnd_, WM_NULL, 0, 0);
    trayMenuOpen_ = false;

    switch (cmd) {
    case kCmdCapture:
        ::PostMessageW(hwnd_, kMsgStartCapture, 0, 0);
        break;
    case kCmdRecord:
        StartRecordingFlow(HotkeyAction::RecordRegion);
        break;
    case kCmdOpenGallery:
        if (!captureOverlay_.IsActive() && !pendingCapture_) {
            gallery_.Show(hInst_, hwnd_, MakeGalleryCallbacks(), false);
            if (HWND galleryHwnd = gallery_.Handle()) {
                ::SetForegroundWindow(galleryHwnd);
            }
            GetTrayClickState().lastOpenedTickMs = ::GetTickCount64();
        }
        break;
    case kCmdOpenFolder:
        OpenFolderInExplorer(GetPicturesPellicDir());
        break;
    case kCmdOpenLogs:
        OpenFolderInExplorer(GetLogDir());
        break;
    case kCmdSettings:
        OpenSettings();
        break;
    case kCmdAbout:
        ShowAboutDialog(hwnd_);
        break;
    case kCmdExit:
        ::DestroyWindow(hwnd_);
        break;
    default:
        break;
    }
}

void PellicApp::InstallKeyboardHook() {
    if (keyboardHook_) {
        return;
    }
    s_instance_ = this;
    swallowedVk_ = 0;
    keyboardHook_ = ::SetWindowsHookExW(WH_KEYBOARD_LL, &PellicApp::LowLevelKeyboardProc, hInst_, 0);
    if (!keyboardHook_) {
        LogError(L"hotkey", L"keyboard hook could not be installed: " + FormatErrorCode(::GetLastError()));
    }
    RefreshSystemHotkeys();
}

void PellicApp::UnregisterSystemHotkeys() noexcept {
    for (int i = 0; i < kHotkeyActionCount; ++i) {
        if ((systemHotkeyMask_ & (1u << i)) != 0 && hwnd_) {
            ::UnregisterHotKey(hwnd_, kSystemHotkeyIdBase + i);
        }
    }
    systemHotkeyMask_ = 0;
}

void PellicApp::RefreshSystemHotkeys() noexcept {
    UnregisterSystemHotkeys();
    if (!IsPackagedApp() || shuttingDown_ || !hwnd_ || keyCaptureHwnd_ != nullptr) {
        return;
    }
    for (const SystemHotkey& entry : SystemHotkeysToRegister(hotkeys_)) {
        const int index = HotkeyActionIndex(entry.action);
        if (::RegisterHotKey(hwnd_, kSystemHotkeyIdBase + index, entry.modifiers, entry.vk)) {
            systemHotkeyMask_ |= 1u << index;
        } else {
            // Another app owns the combination; the keyboard hook still serves it.
            LogError(L"hotkey", L"RegisterHotKey " + FormatHotkeyWide(hotkeys_[entry.action]) +
                                    L" failed: " + FormatErrorCode(::GetLastError()));
        }
    }
}

void PellicApp::UninstallKeyboardHook() noexcept {
    UnregisterSystemHotkeys();
    systemPressVk_ = 0;
    if (keyboardHook_) {
        ::UnhookWindowsHookEx(keyboardHook_);
        keyboardHook_ = nullptr;
    }
    swallowedVk_ = 0;
    if (s_instance_ == this) {
        s_instance_ = nullptr;
    }
}

namespace {

bool IsShellDesktopWindow(HWND hwnd) noexcept {
    wchar_t cls[64]{};
    ::GetClassNameW(hwnd, cls, static_cast<int>(std::size(cls)));
    return ::wcscmp(cls, L"Progman") == 0 || ::wcscmp(cls, L"WorkerW") == 0 ||
           ::wcscmp(cls, L"Shell_TrayWnd") == 0 || ::wcscmp(cls, L"Shell_SecondaryTrayWnd") == 0;
}

// Rectangle of the monitor holding the foreground window (never one of our own windows or the
// desktop shell), else the monitor under the cursor.
RECT ComputeActiveMonitorRect() {
    const std::vector<RECT> monitors = EnumerateMonitorRects();

    RECT fgRect{};
    const RECT* fgPtr = nullptr;
    HWND fg = ::GetForegroundWindow();
    if (fg != nullptr && ::IsWindowVisible(fg) && !::IsIconic(fg) && !IsShellDesktopWindow(fg)) {
        DWORD pid = 0;
        ::GetWindowThreadProcessId(fg, &pid);
        if (pid != ::GetCurrentProcessId()) {
            if (SUCCEEDED(::DwmGetWindowAttribute(fg, DWMWA_EXTENDED_FRAME_BOUNDS, &fgRect, sizeof(fgRect))) ||
                ::GetWindowRect(fg, &fgRect)) {
                fgPtr = &fgRect;
            }
        }
    }

    POINT cursor{};
    ::GetCursorPos(&cursor);
    const int idx = SelectActiveMonitorIndex(monitors, fgPtr, cursor);
    if (idx >= 0) {
        return monitors[static_cast<size_t>(idx)];
    }
    return RECT{
        ::GetSystemMetrics(SM_XVIRTUALSCREEN),
        ::GetSystemMetrics(SM_YVIRTUALSCREEN),
        ::GetSystemMetrics(SM_XVIRTUALSCREEN) + ::GetSystemMetrics(SM_CXVIRTUALSCREEN),
        ::GetSystemMetrics(SM_YVIRTUALSCREEN) + ::GetSystemMetrics(SM_CYVIRTUALSCREEN)};
}

RECT VirtualDesktopRect() noexcept {
    return RECT{
        ::GetSystemMetrics(SM_XVIRTUALSCREEN),
        ::GetSystemMetrics(SM_YVIRTUALSCREEN),
        ::GetSystemMetrics(SM_XVIRTUALSCREEN) + ::GetSystemMetrics(SM_CXVIRTUALSCREEN),
        ::GetSystemMetrics(SM_YVIRTUALSCREEN) + ::GetSystemMetrics(SM_CYVIRTUALSCREEN)};
}

}  // namespace

bool PellicApp::IsBusyCapturing() const noexcept {
    return captureOverlay_.IsActive() || pendingCapture_;
}

void PellicApp::OnHotkey(HotkeyAction action) {
    if (shuttingDown_ || !hwnd_ || keyCaptureHwnd_ != nullptr) {
        return;
    }
    // A second region-capture hotkey while a selection is pending cancels it cleanly.
    // This covers the deferred-reveal wait too: the overlay window is still hidden and
    // active, so Esc (routed by the keyboard hook) and this toggle are the ways out
    // besides the reveal itself. Display hotkeys keep their ignore-while-busy meaning.
    if (IsBusyCapturing() && !HasRecordSession() &&
        (action == HotkeyAction::CaptureRegion || action == HotkeyAction::RecordRegion)) {
        if (pendingCapture_) {
            ::KillTimer(hwnd_, kTimerCaptureAfterGalleryHide);
            pendingCapture_ = false;
        }
        captureOverlay_.Cancel();
        return;
    }
    if (IsRecordAction(action)) {
        StartRecordingFlow(action);
        return;
    }
    if (HasRecordSession()) {
        return;  // a screenshot taken now would end up in the video
    }
    switch (action) {
    case HotkeyAction::CaptureRegion:
        StartCapture(CaptureKind::RegionScreenshot);
        break;
    case HotkeyAction::CaptureActiveDisplay:
        StartCapture(CaptureKind::ActiveDisplay);
        break;
    case HotkeyAction::CaptureAllDisplays:
        StartCapture(CaptureKind::AllDisplays);
        break;
    default:
        break;
    }
}

void PellicApp::StartCapture(CaptureKind kind) {
    if (shuttingDown_ || !hwnd_ || IsBusyCapturing()) {
        return;
    }

    ::KillTimer(hwnd_, kTimerIdleTrimFollowup);

    pendingKind_ = kind;
    pendingHotkeyTickMs_ = ::GetTickCount64();
    if (kind == CaptureKind::ActiveDisplay) {
        // Decided now, while the foreground window is still the one the user was working in.
        pendingTargetRect_ = ComputeActiveMonitorRect();
    }

    if (gallery_.IsVisible()) {
        gallery_.HideAndRelease();
        ::GdiFlush();
        pendingCapture_ = true;
        ::SetTimer(hwnd_, kTimerCaptureAfterGalleryHide, kCaptureAfterGalleryHideDelayMs, nullptr);
        return;
    }

    RunPendingCapture();
}

void PellicApp::RunPendingCapture() {
    switch (pendingKind_) {
    case CaptureKind::ActiveDisplay:
    case CaptureKind::AllDisplays:
        ExecuteInstantCapture(pendingKind_);
        break;
    case CaptureKind::RegionScreenshot:
    case CaptureKind::RegionRecording:
        overlayKind_ = pendingKind_;
        ExecuteCaptureSnapshot();
        break;
    }
}

void PellicApp::ExecuteInstantCapture(CaptureKind kind) {
    if (shuttingDown_ || !hwnd_) {
        return;
    }

    RECT virtualRect{};
    ImageBuffer screen = ImageBuffer::CaptureVirtualScreen(virtualRect);
    if (screen.Empty()) {
        LogError(L"capture", L"screen grab failed (instant capture)");
        MaybeTrimIdleMemory();
        return;
    }

    ImageBuffer shot;
    if (kind == CaptureKind::ActiveDisplay) {
        RECT local = pendingTargetRect_;
        ::OffsetRect(&local, -virtualRect.left, -virtualRect.top);
        shot = screen.Crop(local);
    } else {
        // Every monitor, stitched so mixed resolutions leave no black bands.
        shot = screen.CropAndStitchMonitors(virtualRect, virtualRect, EnumerateMonitorRects());
    }
    screen.Reset();

    if (shot.Empty()) {
        LogError(L"capture", L"display crop was empty");
        MaybeTrimIdleMemory();
        return;
    }
    FinishScreenshot(shot);
}

void PellicApp::ExecuteCaptureSnapshot() {
    if (shuttingDown_ || !hwnd_ || captureOverlay_.IsActive()) {
        return;
    }

    // Settings changes (the small-elements toggle) apply from the next capture.
    ApplySnapSettingsToOverlay();
    // Spawn the element-probe helper before the screen grab, so its process
    // start and COM/UI Automation init overlap the grab and the overlay's
    // buffer build instead of following them. Torn down below when the grab
    // fails, and by the overlay cleanup on every other exit path.
    captureOverlay_.PrewarmProbe();

    RECT virtualRect{};
    frozenScreen_ = ImageBuffer::CaptureVirtualScreen(virtualRect);
    if (frozenScreen_.Empty()) {
        captureOverlay_.StopProbePrewarm();
        LogError(L"capture", L"screen grab failed (selection)");
        MaybeTrimIdleMemory();
        return;
    }
    captureOverlay_.SetCaptureStartTicks(pendingHotkeyTickMs_, ::GetTickCount64());
    frozenVirtualRect_ = virtualRect;
    frozenMonitorRects_ = EnumerateMonitorRects();

    std::vector<WindowSnapRect> windows = CaptureVisibleWindowRects(hwnd_);
    const bool started = captureOverlay_.Start(
        hInst_,
        hwnd_,
        frozenScreen_,
        frozenVirtualRect_,
        std::move(windows),
        [this](CaptureResult result) {
            OnCaptureFinished(result);
        });

    if (!started) {
        LogError(L"capture", L"selection overlay could not start");
        frozenScreen_.Reset();
        frozenMonitorRects_.clear();
        MaybeTrimIdleMemory();
    }
}

void PellicApp::ApplySnapSettingsToOverlay() {
    captureOverlay_.SetSnapEnabled(settings_.snapEnabled);
    captureOverlay_.SetSnapRegionsEnabled(settings_.snapRegions);
    captureOverlay_.SetSnapSmallElementsEnabled(settings_.snapSmallElements);
    captureOverlay_.SetGuideColorMode(settings_.guideColor);
    captureOverlay_.SetStickySnapTarget(settings_.stickySnapTarget);
}

void PellicApp::PersistStickySnapTargetIfChanged() {
    const StickySizeTarget current = SanitizeStickySizeTarget(captureOverlay_.StickySnapTarget());
    const StickySizeTarget saved = SanitizeStickySizeTarget(settings_.stickySnapTarget);
    if (current.active == saved.active && current.width == saved.width && current.height == saved.height &&
        current.kind == saved.kind) {
        return;
    }
    settings_.stickySnapTarget = current;
    SaveSettings(settings_);
}

void PellicApp::OnCaptureFinished(CaptureResult result) {
    // The capture is over (accepted, cancelled or a recording region): persist a changed
    // sticky wheel target (size or window) once here, never per wheel tick or mouse move.
    PersistStickySnapTargetIfChanged();

    ImageBuffer localFrozen = std::move(frozenScreen_);
    frozenScreen_.Reset();
    std::vector<RECT> localMonitors = std::move(frozenMonitorRects_);
    frozenMonitorRects_.clear();

    const CaptureKind kind = overlayKind_;
    overlayKind_ = CaptureKind::RegionScreenshot;

    if (shuttingDown_) {
        localFrozen.Reset();
        return;
    }

    if (!result.accepted) {
        localFrozen.Reset();
        MaybeTrimIdleMemory();
        return;
    }

    if (kind == CaptureKind::RegionRecording) {
        // The selection becomes the recorder's region; no image is saved.
        localFrozen.Reset();
        localMonitors.clear();
        if (!LaunchRecordSession(result.screenRect, RecordPreset::Region)) {
            MaybeTrimIdleMemory();
        }
        return;
    }

    ImageBuffer cropped = localFrozen.CropAndStitchMonitors(
        frozenVirtualRect_,
        result.screenRect,
        localMonitors);
    localFrozen.Reset();
    localMonitors.clear();

    if (cropped.Empty()) {
        LogError(L"capture", L"selected area was empty after cropping");
        MaybeTrimIdleMemory();
        return;
    }
    FinishScreenshot(cropped);
}

// After a capture/recording finishes: open the gallery when auto-show is on. When it is off,
// an already-open gallery is still refreshed in place (Show on a visible window only refreshes
// it and restarts its auto-hide timer; it does not steal focus), but a closed gallery stays
// closed until the user opens it manually — the saved file is then listed from disk.
bool PellicApp::ShouldShowGalleryAfterCapture() const noexcept {
    return settings_.galleryAutoShow || gallery_.IsVisible();
}

bool PellicApp::FinishScreenshot(ImageBuffer& image, bool startAutoHideTimer) {
    std::wstring savedPath = GenerateNewCapturePath(L"", settings_.imageFormat);
    const bool saved = !savedPath.empty() && image.SaveAs(savedPath, settings_.imageFormat);
    if (!saved) {
        LogError(L"capture", L"save failed: " + (savedPath.empty() ? std::wstring(L"no file name") : LogFileNameOf(savedPath)));
        savedPath.clear();
    }
    if (!image.CopyToClipboard(hwnd_, savedPath)) {
        LogWarning(L"capture", L"clipboard copy failed for one or more formats");
    }
    image.Reset();

    if (saved && ShouldShowGalleryAfterCapture()) {
        gallery_.Show(hInst_, hwnd_, MakeGalleryCallbacks(), startAutoHideTimer, savedPath);
    } else {
        MaybeTrimIdleMemory();
    }
    return saved;
}

// ---- Recording: the tray only selects the region and launches/observes the recorder child ----

void PellicApp::StartRecordingFlow(HotkeyAction action) {
    if (HasRecordSession()) {
        NotifyRecordSessionToggle();
        return;
    }
    if (IsBusyCapturing()) {
        return;
    }
    ::KillTimer(hwnd_, kTimerIdleTrimFollowup);

    switch (action) {
    case HotkeyAction::RecordRegion:
        StartCapture(CaptureKind::RegionRecording);
        break;
    case HotkeyAction::RecordActiveDisplay: {
        const RECT target = ComputeActiveMonitorRect();
        if (gallery_.IsVisible()) {
            gallery_.HideAndRelease();
        }
        if (!LaunchRecordSession(target, RecordPreset::ActiveDisplay)) {
            MaybeTrimIdleMemory();
        }
        break;
    }
    case HotkeyAction::RecordAllDisplays:
        if (gallery_.IsVisible()) {
            gallery_.HideAndRelease();
        }
        if (!LaunchRecordSession(VirtualDesktopRect(), RecordPreset::AllDisplays)) {
            MaybeTrimIdleMemory();
        }
        break;
    default:
        break;
    }
}

namespace {

void CALLBACK RecordProcessExitedCallback(PVOID context, BOOLEAN /*timedOut*/) {
    auto* ctx = static_cast<RecordWaitContext*>(context);
    DWORD code = 1;
    ::GetExitCodeProcess(ctx->process, &code);
    ::PostMessageW(ctx->hwnd, ctx->message, static_cast<WPARAM>(ctx->pid), static_cast<LPARAM>(code));
}

}  // namespace

bool PellicApp::LaunchRecordSession(const RECT& rect, RecordPreset preset, bool autoStart, uint32_t autoStopMs) {
    if (shuttingDown_ || !hwnd_ || HasRecordSession()) {
        return false;
    }
    const std::wstring exePath = GetCurrentExecutablePath();
    if (exePath.empty()) {
        return false;
    }

    RecordSessionArgs args;
    args.rect = rect;
    args.preset = preset;
    args.ownerHwnd = static_cast<uint64_t>(reinterpret_cast<uintptr_t>(hwnd_));
    args.storageDir = options_.storageDir;
    args.settingsPath = options_.settingsPath;
    args.autoStart = autoStart;
    args.autoStopMs = autoStopMs;

    std::wstring cmdLine = L"\"" + exePath + L"\" \"" + kRecordSessionSwitch + SerializeRecordArgs(args) + L"\"";

    STARTUPINFOW si{};
    si.cb = sizeof(si);
    PROCESS_INFORMATION pi{};
    if (!::CreateProcessW(exePath.c_str(), cmdLine.data(), nullptr, nullptr, FALSE, 0, nullptr, nullptr, &si, &pi)) {
        LogError(L"record", L"recorder process could not start: " + FormatErrorCode(::GetLastError()));
        return false;
    }
    ::CloseHandle(pi.hThread);

    recordProcess_ = pi.hProcess;
    recordPid_ = pi.dwProcessId;
    recordResultPath_.clear();
    recordWaitCtx_ = std::make_unique<RecordWaitContext>();
    recordWaitCtx_->hwnd = hwnd_;
    recordWaitCtx_->pid = pi.dwProcessId;
    recordWaitCtx_->process = pi.hProcess;
    recordWaitCtx_->message = kMsgRecordExited;
    if (!::RegisterWaitForSingleObject(
            &recordWait_,
            recordProcess_,
            &RecordProcessExitedCallback,
            recordWaitCtx_.get(),
            INFINITE,
            WT_EXECUTEONLYONCE)) {
        LogError(L"record", L"waiting for the recorder process failed: " + FormatErrorCode(::GetLastError()));
        recordWait_ = nullptr;
        ::CloseHandle(recordProcess_);
        recordProcess_ = nullptr;
        recordPid_ = 0;
        recordWaitCtx_.reset();
        return false;
    }
    return true;
}

void PellicApp::NotifyRecordSessionToggle() {
    if (recordToggleMsg_ == 0) {
        recordToggleMsg_ = ::RegisterWindowMessageW(kRecordToggleMessageName);
    }
    struct Find {
        DWORD pid;
        HWND hwnd;
    } find{recordPid_, nullptr};
    ::EnumWindows(
        [](HWND wnd, LPARAM lp) -> BOOL {
            auto* f = reinterpret_cast<Find*>(lp);
            DWORD pid = 0;
            ::GetWindowThreadProcessId(wnd, &pid);
            if (pid != f->pid) {
                return TRUE;
            }
            wchar_t cls[64]{};
            ::GetClassNameW(wnd, cls, static_cast<int>(std::size(cls)));
            if (::wcscmp(cls, kRecordBarClassName) == 0) {
                f->hwnd = wnd;
                return FALSE;
            }
            return TRUE;
        },
        reinterpret_cast<LPARAM>(&find));
    if (find.hwnd != nullptr) {
        ::PostMessageW(find.hwnd, recordToggleMsg_, 0, 0);
    }
}

void PellicApp::ClearRecordWait() noexcept {
    if (recordWait_ != nullptr) {
        // Blocks until a running callback has returned, so the context can be freed safely.
        ::UnregisterWaitEx(recordWait_, INVALID_HANDLE_VALUE);
        recordWait_ = nullptr;
    }
    recordWaitCtx_.reset();
}

void PellicApp::OnRecordSessionExited(DWORD pid, DWORD exitCode) {
    if (pid != recordPid_ || recordProcess_ == nullptr) {
        return;
    }
    ClearRecordWait();
    ::CloseHandle(recordProcess_);
    recordProcess_ = nullptr;
    recordPid_ = 0;

    const std::wstring savedPath = std::move(recordResultPath_);
    recordResultPath_.clear();
    if (exitCode != kRecordExitSaved && exitCode != kRecordExitCancelled) {
        LogError(L"record", L"recorder process ended with exit code " + FormatErrorCode(exitCode));
    }
    if (shuttingDown_) {
        return;
    }
    // A timed-out helper cannot show its own error dialog. Keep the tray responsive
    // even when the recording drive is unavailable.
    if (exitCode == kRecordExitTimedOut && trayIconAdded_) {
        NOTIFYICONDATAW nid{};
        nid.cbSize = sizeof(nid);
        nid.hWnd = hwnd_;
        nid.uID = kTrayIconId;
        nid.uFlags = NIF_INFO;
        nid.dwInfoFlags = NIIF_WARNING;
        ::wcscpy_s(nid.szInfoTitle, L"Pellic");
        ::wcscpy_s(nid.szInfo, UiText(UiTextId::RecorderTimedOut));
        ::Shell_NotifyIconW(NIM_MODIFY, &nid);
    }
    if (exitCode == kRecordExitSaved && ShouldShowGalleryAfterCapture()) {
        gallery_.Show(hInst_, hwnd_, MakeGalleryCallbacks(), true, savedPath);
    } else {
        MaybeTrimIdleMemory();
    }
}

void PellicApp::ApplyHotkeySettings() {
    hotkeys_ = SanitizeHotkeySet(settings_.hotkeys);
    RefreshSystemHotkeys();
}

LRESULT PellicApp::HandleTestCapture(WPARAM wParam, LPARAM lParam) {
    if (shuttingDown_ || !hwnd_ || captureOverlay_.IsActive() || pendingCapture_) {
        return 0;
    }

    ::KillTimer(hwnd_, kTimerIdleTrimFollowup);
    if (gallery_.IsVisible()) {
        gallery_.HideAndRelease();
        ::GdiFlush();
    }

    int reqW = kDefaultTestCaptureWidth;
    int reqH = kDefaultTestCaptureHeight;
    if (lParam != 0) {
        const int customW = static_cast<int>(LOWORD(lParam));
        const int customH = static_cast<int>(HIWORD(lParam));
        if (customW > 0) {
            reqW = customW;
        }
        if (customH > 0) {
            reqH = customH;
        }
    }

    RECT virtualRect{};
    ImageBuffer screen = ImageBuffer::CaptureVirtualScreen(virtualRect);
    if (screen.Empty()) {
        MaybeTrimIdleMemory();
        return 0;
    }

    const int cropW = (std::min)(reqW, screen.Width());
    const int cropH = (std::min)(reqH, screen.Height());
    ImageBuffer cropped = screen.Crop(RECT{0, 0, cropW, cropH});
    screen.Reset();

    if (cropped.Empty()) {
        MaybeTrimIdleMemory();
        return 0;
    }

    return FinishScreenshot(cropped, wParam != 0) ? 1 : 0;
}

void PellicApp::OpenSettings() {
    if (shuttingDown_ || !hwnd_) {
        return;
    }
    ::KillTimer(hwnd_, kTimerIdleTrimFollowup);
    settings_ = LoadSettings();
    ApplyUiLanguagePreference(settings_.language);
    if (IsPackagedApp()) {
        // The StartupTask is the source of truth (the user can switch it off in Windows Settings).
        settings_.launchAtStartup = IsStartupTaskEnabled(QueryStartupTask());
    }
    settingsWindow_.Open(hInst_, hwnd_, settings_, IsProcessElevated(), MakeSettingsCallbacks());
}

GalleryCallbacks PellicApp::MakeGalleryCallbacks() {
    GalleryCallbacks cb;
    cb.onRequestCapture = [this]() {
        StartCapture();
    };
    cb.onOpenEditor = [this](const std::wstring& path) {
        if (!shuttingDown_ && hwnd_) {
            ::KillTimer(hwnd_, kTimerIdleTrimFollowup);
            editor_.Open(hInst_, hwnd_, path, MakeEditorCallbacks());
        }
    };
    cb.onOpenSettings = [this]() {
        OpenSettings();
    };
    cb.onHidden = [this]() {
        MaybeTrimIdleMemory();
    };
    return cb;
}

EditorCallbacks PellicApp::MakeEditorCallbacks() {
    EditorCallbacks cb;
    cb.onSaved = [this](const std::wstring& savedPath, bool /*isCopy*/) {
        // A save ends the edit: the editor closes (posted, it is still inside its own save)
        // and the gallery shows the saved image.
        if (!shuttingDown_ && hwnd_) {
            editorSavedPath_ = savedPath;
            ::PostMessageW(hwnd_, kMsgEditorSaved, 0, 0);
        }
    };
    cb.onClosed = [this]() {
        MaybeTrimIdleMemory();
    };
    cb.imageFormatForNewSave = [this]() {
        return settings_.imageFormat;
    };
    return cb;
}

SettingsCallbacks PellicApp::MakeSettingsCallbacks() {
    SettingsCallbacks cb;
    cb.onKeyCaptureChanged = [this](HWND captureHwnd) {
        keyCaptureHwnd_ = captureHwnd;
        swallowedVk_ = 0;
        RefreshSystemHotkeys();
    };
    cb.onSettingsChanged = [this](const AppSettings& updated) {
        // The recorder child saves its own bar choices; keep whatever is on disk for those.
        const AppSettings onDisk = LoadSettings();
        const bool startupChanged = updated.launchAtStartup != settings_.launchAtStartup;
        const bool languageChanged = updated.language != settings_.language;
        const StickySizeTarget sticky = settings_.stickySnapTarget;
        settings_ = updated;
        settings_.record = onDisk.record;
        settings_.stickySnapTarget = sticky;  // the window's copy may predate later captures
        if (IsPackagedApp()) {
            // Only touch the StartupTask when the toggle moved. A refusal (turned off by the user
            // or by policy) is not fought: the toggle goes back to what Windows says.
            if (startupChanged) {
                const bool actual = IsStartupTaskEnabled(SetStartupTask(updated.launchAtStartup));
                settings_.launchAtStartup = actual;
                if (actual != updated.launchAtStartup) {
                    settingsWindow_.SetLaunchAtStartup(actual);
                }
            }
        }
        SaveSettings(settings_);
        ApplyHotkeySettings();
        if (languageChanged) {
            // The tray menu and every later toast read the table fresh; the windows that already
            // cached a label, a tooltip or a measured width redraw here.
            ApplyUiLanguagePreference(settings_.language);
            gallery_.RefreshLanguage();
            editor_.RefreshLanguage();
        }
        gallery_.SetAutoHideDurationMs(updated.galleryAutoHideMs);
        if (!IsPackagedApp()) {
            SyncStartupRegistration(updated.launchAtStartup, IsProcessElevated());
        }
    };
    cb.onRequestElevationChange = [this](bool targetElevated) -> bool {
        if (IsPackagedApp()) {
            return false;  // the settings window has no such row when packaged
        }
        settings_.captureElevatedApps = targetElevated;
        SaveSettings(settings_);
        if (targetElevated != IsProcessElevated()) {
            const bool launched = targetElevated
                ? RelaunchElevated(settingsWindow_.Handle(), L"--replace-existing")
                : RelaunchUnelevated(L"--replace-existing");
            if (launched) {
                if (settings_.launchAtStartup) {
                    SyncStartupRegistration(true, targetElevated);
                }
                if (hwnd_ && ::IsWindow(hwnd_)) {
                    ::DestroyWindow(hwnd_);
                }
                return true;
            }
            settings_.captureElevatedApps = IsProcessElevated();
            SaveSettings(settings_);
            return false;
        }
        return true;
    };
    cb.onClosed = [this]() {
        MaybeTrimIdleMemory();
    };
    return cb;
}

bool PellicApp::IsIdle() const noexcept {
    return !captureOverlay_.IsActive() &&
           !pendingCapture_ &&
           !gallery_.IsVisible() &&
           !editor_.IsOpen() &&
           !settingsWindow_.IsOpen();
}

void PellicApp::MaybeTrimIdleMemory() {
    if (shuttingDown_ || !IsIdle()) {
        return;
    }

    TrimIdleMemory();
    if (hwnd_) {
        ::SetTimer(hwnd_, kTimerIdleTrimFollowup, kIdleTrimFollowupDelayMs, nullptr);
    }
}

void PellicApp::ShutdownResources() noexcept {
    shuttingDown_ = true;
    if (hwnd_) {
        ::KillTimer(hwnd_, kTimerCaptureAfterGalleryHide);
        ::KillTimer(hwnd_, kTimerIdleTrimFollowup);
    }
    pendingCapture_ = false;
    UninstallKeyboardHook();
    RemoveTrayIcon();
    captureOverlay_.Cancel();
    gallery_.HideAndRelease();
    editor_.CloseAndRelease();
    settingsWindow_.CloseAndRelease();
    frozenScreen_.Reset();
    frozenMonitorRects_.clear();

    if (hwnd_ && ::IsWindow(hwnd_)) {
        ::DestroyWindow(hwnd_);
        hwnd_ = nullptr;
    }
    trayIcon_.reset();
    appIconBig_.reset();

    if (singleInstanceMutex_) {
        ::CloseHandle(singleInstanceMutex_);
        singleInstanceMutex_ = nullptr;
    }
}

}  // namespace pellic
