#pragma once

#include <windows.h>

#include <cstddef>
#include <memory>
#include <optional>
#include <string>
#include <vector>

#include "core/hotkeys.h"
#include "core/image_buffer.h"
#include "core/record_args.h"
#include "core/settings.h"
#include "ui/capture_overlay.h"
#include "ui/editor_window.h"
#include "ui/gallery_window.h"
#include "ui/settings_window.h"
#include "util/win_utils.h"

namespace pellic {

struct AppOptions {
    std::wstring storageDir;
    std::wstring settingsPath;
    bool allowMultiInstance = false;
    bool enableTestIpc = false;
    bool replaceExisting = false;
    bool noAutoElevate = false;
    std::optional<UINT> autoHideMs;
};

// Handed to the thread-pool wait that reports the recorder child's exit back to the tray.
struct RecordWaitContext {
    HWND hwnd = nullptr;
    DWORD pid = 0;
    HANDLE process = nullptr;
    UINT message = 0;
};

class PellicApp {
public:
    PellicApp() = default;
    ~PellicApp();

    PellicApp(const PellicApp&) = delete;
    PellicApp& operator=(const PellicApp&) = delete;

    int Run(HINSTANCE hInstance, const AppOptions& options);

private:
    static constexpr UINT kMsgStartCapture = WM_APP + 1;
    static constexpr UINT kMsgShowGallery = WM_APP + 2;
    static constexpr UINT kMsgHideGallery = WM_APP + 3;
    static constexpr UINT kMsgTestCapture = WM_APP + 4;
    static constexpr UINT kMsgExit = WM_APP + 5;
    static constexpr UINT kMsgTestOpenEditor = WM_APP + 6;
    static constexpr UINT kMsgTestCloseEditor = WM_APP + 7;
    static constexpr UINT kMsgTestCancelCapture = WM_APP + 8;
    static constexpr UINT kMsgTestOpenSettings = WM_APP + 9;
    static constexpr UINT kMsgTestCloseSettings = WM_APP + 10;
    static constexpr UINT kMsgTestStartRecording = WM_APP + 11;
    static constexpr UINT kMsgEditorSaved = WM_APP + 12;  // close the editor, show the gallery
    static constexpr UINT kMsgTrayCallback = WM_APP + 20;
    static constexpr UINT kMsgHotkey = WM_APP + 30;
    static constexpr int kSystemHotkeyIdBase = 1;  // WM_HOTKEY id = base + action index
    static constexpr UINT kMsgRecordExited = WM_APP + 32;

    // What a pending (gallery-hide delayed) or running capture does once it can start.
    enum class CaptureKind { RegionScreenshot, ActiveDisplay, AllDisplays, RegionRecording };

    static LRESULT CALLBACK WndProc(HWND hwnd, UINT msg, WPARAM wParam, LPARAM lParam);
    static LRESULT CALLBACK LowLevelKeyboardProc(int nCode, WPARAM wParam, LPARAM lParam);

    LRESULT HandleMessage(HWND hwnd, UINT msg, WPARAM wParam, LPARAM lParam);
    bool RegisterCoordinatorClass();
    bool CreateCoordinatorWindow();
    void AddOrUpdateTrayIcon();
    void RemoveTrayIcon() noexcept;
    void ShowTrayContextMenu();
    void InstallKeyboardHook();
    void UninstallKeyboardHook() noexcept;

    void OnHotkey(HotkeyAction action);
    void StartCapture(CaptureKind kind = CaptureKind::RegionScreenshot);
    void RunPendingCapture();
    void ExecuteCaptureSnapshot();
    void ExecuteInstantCapture(CaptureKind kind);
    void OnCaptureFinished(CaptureResult result);
    void ApplySnapSettingsToOverlay();
    void PersistStickySnapTargetIfChanged();
    bool ShouldShowGalleryAfterCapture() const noexcept;
    bool FinishScreenshot(ImageBuffer& image, bool startAutoHideTimer = true);
    bool IsBusyCapturing() const noexcept;

    void StartRecordingFlow(HotkeyAction action);
    bool LaunchRecordSession(const RECT& rect, RecordPreset preset, bool autoStart = false, uint32_t autoStopMs = 0);
    void NotifyRecordSessionToggle();
    void OnRecordSessionExited(DWORD pid, DWORD exitCode);
    void ClearRecordWait() noexcept;
    bool HasRecordSession() const noexcept { return recordProcess_ != nullptr; }
    void ApplyHotkeySettings();
    // Packaged only: (re)registers the modifier shortcuts with RegisterHotKey, or none while the
    // settings window records a key and during shutdown.
    void RefreshSystemHotkeys() noexcept;
    void UnregisterSystemHotkeys() noexcept;
    LRESULT HandleTestCapture(WPARAM wParam, LPARAM lParam);
    void OpenSettings();

    GalleryCallbacks MakeGalleryCallbacks();
    EditorCallbacks MakeEditorCallbacks();
    SettingsCallbacks MakeSettingsCallbacks();

    bool IsIdle() const noexcept;
    void MaybeTrimIdleMemory();
    void ShutdownResources() noexcept;

    static PellicApp* s_instance_;

    HINSTANCE hInst_ = nullptr;
    AppOptions options_{};
    HANDLE singleInstanceMutex_ = nullptr;
    HWND hwnd_ = nullptr;
    HHOOK keyboardHook_ = nullptr;
    UINT taskbarCreatedMsg_ = 0;

    UniqueHIcon appIconBig_;
    UniqueHIcon trayIcon_;

    bool trayIconAdded_ = false;
    bool trayMenuOpen_ = false;
    uint32_t swallowedVk_ = 0;
    DWORD swallowedTime_ = 0;  // KBDLLHOOKSTRUCT::time of the last swallowed key-down
    bool pendingCapture_ = false;
    CaptureKind pendingKind_ = CaptureKind::RegionScreenshot;
    CaptureKind overlayKind_ = CaptureKind::RegionScreenshot;
    RECT pendingTargetRect_{};          // active-display rect chosen when the shortcut was pressed
    ULONGLONG pendingHotkeyTickMs_ = 0;  // hotkey tick of the pending capture (timing log anchor)
    HotkeySet hotkeys_ = HotkeySet::Defaults();
    HWND keyCaptureHwnd_ = nullptr;     // settings window while it records a new shortcut
    uint32_t systemHotkeyMask_ = 0;     // bit per action registered with RegisterHotKey
    uint32_t systemPressVk_ = 0;        // key of the last WM_HOTKEY, to drop its auto-repeats
    HotkeyDeduper hotkeyDeduper_;

    HANDLE recordProcess_ = nullptr;    // the running recorder child (one session at a time)
    HANDLE recordWait_ = nullptr;       // thread-pool wait on recordProcess_
    DWORD recordPid_ = 0;
    UINT recordToggleMsg_ = 0;
    std::unique_ptr<RecordWaitContext> recordWaitCtx_;
    std::wstring recordResultPath_;     // path reported by the child via WM_COPYDATA
    std::wstring editorSavedPath_;      // last editor save, shown in the gallery once it closes
    bool shuttingDown_ = false;

    ImageBuffer frozenScreen_;
    RECT frozenVirtualRect_{};
    std::vector<RECT> frozenMonitorRects_;

    AppSettings settings_{};
    CaptureOverlay captureOverlay_;
    GalleryWindow gallery_;
    EditorWindow editor_;
    SettingsWindow settingsWindow_;
};

// sizeof(PellicApp) as app.cpp sees it; main.cpp compares it with its own view.
std::size_t PellicAppObjectSize() noexcept;

}  // namespace pellic
