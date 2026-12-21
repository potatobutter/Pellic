#pragma once

#include <windows.h>

#include <optional>
#include <string>
#include <string_view>
#include <vector>

namespace pellic {

// Every user-visible string of the interface. Japanese and English live side by side in one table
// in ui_text.cpp, ordered by this enum, so a missing or misordered entry fails the build instead of
// leaving a row blank at run time.
enum class UiTextId : int {
    TrayCapture = 0,
    TrayRecord,
    TrayOpenGallery,
    TrayOpenCapturesFolder,
    TrayOpenLogsFolder,
    TraySettings,
    TrayAbout,
    TrayExit,

    RecorderSourceResolution,
    RecorderDefaultDevice,
    RecorderMicSensitivity,
    RecorderNoEncoder,
    RecorderCannotStart,
    RecorderUnfinishedFile,
    RecorderTimedOut,
    EncoderSoftware,

    EditorColorRed,
    EditorColorAmber,
    EditorColorGreen,
    EditorColorBlue,
    EditorColorWhite,
    EditorColorBlack,
    EditorToolView,
    EditorToolCrop,
    EditorToolRectangle,
    EditorToolEllipse,
    EditorToolText,
    EditorStyleFill,
    EditorStyleOutline,
    EditorStyleMosaic,
    EditorTextSizeSmall,
    EditorTextSizeMedium,
    EditorTextSizeLarge,
    EditorMosaicSmall,
    EditorMosaicMedium,
    EditorMosaicLarge,
    EditorStrokeThin,
    EditorStrokeMedium,
    EditorStrokeThick,
    EditorUndo,
    EditorRedo,
    EditorSaveCopyTip,
    EditorSaveOverwriteTip,
    EditorSaveOverwrite,
    EditorSaveCopy,
    EditorSaveFailed,
    EditorSavedOverwrite,
    EditorSavedCopy,
    EditorCropApply,
    EditorCropCancel,

    GalleryNewCapture,
    GalleryOpenFolder,
    GallerySettings,
    GalleryPin,
    GalleryUnpin,
    GalleryClose,
    GalleryMenuEdit,
    GalleryMenuPlay,
    GalleryMenuCopyImage,
    GalleryMenuCopyFile,
    GalleryMenuShowInExplorer,
    GalleryMenuDelete,

    SettingsTitle,
    SettingsHotkeyCaptureRegion,
    SettingsHotkeyCaptureActiveDisplay,
    SettingsHotkeyCaptureAllDisplays,
    SettingsHotkeyRecordRegion,
    SettingsHotkeyRecordActiveDisplay,
    SettingsHotkeyRecordAllDisplays,
    SettingsAutoHide5s,
    SettingsAutoHide7s,
    SettingsAutoHide10s,
    SettingsAutoHideOff,
    SettingsHotkeyDuplicate,
    SettingsHotkeyUnavailable,
    SettingsHotkeyPressKey,
    SettingsCaptureElevated,
    SettingsStatusElevated,
    SettingsStatusStandard,
    SettingsGalleryAutoShow,
    SettingsGalleryAutoHide,
    SettingsLaunchAtStartup,
    SettingsLosslessPng,
    SettingsSnapping,
    SettingsSnapRegions,
    SettingsSnapSmallElements,
    SettingsGuideColor,
    SettingsLanguage,
    SettingsLanguageAuto,

    Copied,

    Count,
};

enum class UiLanguage { Japanese, English };

// The user's choice in settings.ini (`language`): `auto` follows the Windows display language,
// `ja` and `en` override it.
enum class UiLanguagePreference { Auto, Japanese, English };

// settings.ini value of `preference`: "auto", "ja" or "en".
const char* UiLanguagePreferenceIniValue(UiLanguagePreference preference) noexcept;
// Reads a settings.ini `language` value ("auto" / "ja" / "en", any case). An unknown or missing
// value leaves `out` untouched, which keeps `auto` the default of a fresh or hand-edited file.
bool ParseUiLanguagePreference(std::string_view text, UiLanguagePreference& out) noexcept;

// Decides the interface language from the user's preferred UI language list: the first entry wins,
// a Japanese primary language tag ("ja", "ja-JP") selects Japanese and everything else English. An
// empty or unusable list falls back to the Windows default UI language id.
UiLanguage ChooseUiLanguage(
    const std::vector<std::wstring>& preferredLanguages,
    LANGID defaultUiLanguage);

// The interface language of this process. The setting comes first, then the Windows display
// language (GetUserPreferredUILanguages, falling back to GetUserDefaultUILanguage); the test
// override sits above both. The result is cached until the next ApplyUiLanguagePreference.
UiLanguage CurrentUiLanguage();

// Applies the settings choice to this process at once: every later UiText lookup, and every window
// that repaints afterwards, uses the new language. Called at startup before the first UI text, on
// every change of the setting, and by child processes after they read the setting. `Auto` goes back
// to the detected Windows display language.
void ApplyUiLanguagePreference(UiLanguagePreference preference) noexcept;

// Test hook: forces a language above the setting; std::nullopt returns to it.
void SetUiLanguageOverrideForTest(std::optional<UiLanguage> language);

// "ja" / "en": the resolved language, for diagnostics.
const wchar_t* UiLanguageCode(UiLanguage language) noexcept;

// The string `id` in the current language. Never null and never empty.
const wchar_t* UiText(UiTextId id);

}  // namespace pellic
