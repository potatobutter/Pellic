#pragma once

#include <windows.h>

#include <cstdint>
#include <string>

#include "core/element_snap.h"
#include "core/guide_color.h"
#include "core/hotkeys.h"
#include "core/image_format.h"
#include "core/record_options.h"
#include "core/ui_text.h"

namespace pellic {

struct AppSettings {
    bool captureElevatedApps = false;  // Run elevated so PrintScreen WH_KEYBOARD_LL works over admin windows (UIPI)
    uint32_t galleryAutoHideMs = 7000; // 0 = disabled (stay open until closed), otherwise e.g. 5000 / 7000 / 10000
    bool galleryAutoShow = true;  // open the gallery automatically after a capture/recording (default on)
    bool launchAtStartup = false;
    ImageFormat imageFormat = ImageFormat::Jpeg;  // new captures: JPEG 92, or lossless PNG
    bool snapEnabled = true;  // master snap toggle: off = no window/element highlight at all, drag-select only
    bool snapRegions = true;  // element-region snapping via the probe helper (needs snapEnabled)
    bool snapSmallElements = true;  // wheel reaches small regions/controls below the default (needs snapRegions)
    GuideColorMode guideColor = GuideColorMode::Default;  // capture overlay guide lines: app blue or Windows accent
    StickySizeTarget stickySnapTarget{};  // last wheel-chosen snap target (size or window), kept across restarts
    HotkeySet hotkeys = HotkeySet::Defaults();  // global shortcuts (settings window)
    RecordOptions record;                       // last choices made in the recording bar
    // Interface language; `auto` (also for a missing or unreadable value) follows the Windows
    // display language.
    UiLanguagePreference language = UiLanguagePreference::Auto;
};

void SetSettingsPathOverrideForTest(const std::wstring& filePath);
// True while a settings-path override is active (tests and benchmarks use a scratch profile).
bool IsSettingsPathOverridden();
std::wstring GetSettingsFilePath();  // %LOCALAPPDATA%\Pellic\settings.ini, or <exe dir>\data\settings.ini in portable mode (auto-creates parent dir on save)
// Name of the per-profile folder inside %LOCALAPPDATA% (also used by the legacy-name migration).
const wchar_t* ProfileFolderName();
AppSettings LoadSettings();
bool SaveSettings(const AppSettings& settings);

bool IsProcessElevated() noexcept;
std::wstring GetCurrentExecutablePath();

// Relaunch Pellic with UAC elevation ("runas"). Returns true if ShellExecuteW succeeded (> 32).
bool RelaunchElevated(HWND parentHwnd, const std::wstring& arguments);

// Relaunch Pellic with standard (medium IL) privileges using the desktop shell process token
// (GetShellWindow -> OpenProcessToken -> DuplicateTokenEx -> CreateProcessWithTokenW).
bool RelaunchUnelevated(const std::wstring& arguments);

// Sync auto-startup registration (HKCU Run key for standard mode; if elevated & enabled, also clean/update cleanly).
bool SyncStartupRegistration(bool enabled, bool elevated);

// Locations of the autostart registration currently in use; the legacy-name migration reads them
// so it rewrites the same places the app registers.
const wchar_t* AutostartRunSubKey();
const wchar_t* AutostartRunValueName();

// Removes a Task Scheduler autostart entry by name (true when it is gone afterwards) and creates
// the elevated autostart entry for the given executable under the current name.
bool RemoveScheduledStartupTask(const std::wstring& taskName);
bool EnsureElevatedStartupTask(const std::wstring& exePath);

}  // namespace pellic
