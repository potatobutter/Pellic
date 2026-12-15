#pragma once

#include <windows.h>

#include <optional>
#include <string>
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
    TrayExit,

    RecorderSourceResolution,
    RecorderDefaultDevice,
    RecorderNoEncoder,
    RecorderCannotStart,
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

    Copied,

    Count,
};

enum class UiLanguage { Japanese, English };

// Decides the interface language from the user's preferred UI language list: the first entry wins,
// a Japanese primary language tag ("ja", "ja-JP") selects Japanese and everything else English. An
// empty or unusable list falls back to the Windows default UI language id.
UiLanguage ChooseUiLanguage(
    const std::vector<std::wstring>& preferredLanguages,
    LANGID defaultUiLanguage);

// The interface language of this process, resolved once from GetUserPreferredUILanguages (first
// entry) and falling back to GetUserDefaultUILanguage. Child processes resolve it the same way.
UiLanguage CurrentUiLanguage();

// Test hook: forces a language instead of the detected one; std::nullopt restores the detection.
void SetUiLanguageOverrideForTest(std::optional<UiLanguage> language);

// The string `id` in the current language. Never null and never empty.
const wchar_t* UiText(UiTextId id);

}  // namespace pellic
