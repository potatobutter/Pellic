#include "core/ui_text.h"

#include <cstddef>
#include <cwchar>

namespace pellic {

namespace {

struct UiTextEntry {
    UiTextId id;
    const wchar_t* ja;
    const wchar_t* en;
};

// The whole interface in both languages. Keep this in UiTextId order: the asserts below reject a
// missing, reordered or empty entry at build time. Japanese wording is fixed; English follows
// Windows conventions (sentence case, short labels) and repeats a shortcut in (Ctrl+...).
constexpr UiTextEntry kUiTextTable[] = {
    {UiTextId::TrayCapture, L"画面をキャプチャ", L"Capture screen"},
    {UiTextId::TrayRecord, L"画面を録画", L"Record screen"},
    {UiTextId::TrayOpenGallery, L"ギャラリーを開く", L"Open gallery"},
    {UiTextId::TrayOpenCapturesFolder, L"保存フォルダを開く", L"Open captures folder"},
    {UiTextId::TrayOpenLogsFolder, L"ログフォルダを開く", L"Open logs folder"},
    {UiTextId::TraySettings, L"設定...", L"Settings..."},
    {UiTextId::TrayAbout, L"Pellic について", L"About Pellic"},
    {UiTextId::TrayExit, L"終了", L"Exit"},

    {UiTextId::RecorderSourceResolution, L"ソース", L"Source"},
    {UiTextId::RecorderDefaultDevice, L"既定のデバイス", L"Default device"},
    {UiTextId::RecorderMicSensitivity, L"感度", L"Sensitivity"},
    {UiTextId::RecorderNoEncoder, L"エンコーダーがありません", L"No encoder available"},
    {UiTextId::RecorderCannotStart, L"録画を開始できません", L"Could not start recording"},
    {UiTextId::RecorderUnfinishedFile, L"未完成の録画は再生できない場合があります。保存場所を開きますか？",
        L"The unfinished recording may not play. Show it in File Explorer?"},
    {UiTextId::RecorderTimedOut, L"録画がタイムアウトしました。未完成のファイルは「ビデオ」の Pellic\\.pending で確認できます。",
        L"Recording timed out. Check Pellic\\.pending in your Videos folder for unfinished files."},
    {UiTextId::EncoderSoftware, L"ソフトウェア", L"Software"},

    {UiTextId::EditorColorRed, L"赤", L"Red"},
    {UiTextId::EditorColorAmber, L"アンバー", L"Amber"},
    {UiTextId::EditorColorGreen, L"緑", L"Green"},
    {UiTextId::EditorColorBlue, L"青", L"Blue"},
    {UiTextId::EditorColorWhite, L"白", L"White"},
    {UiTextId::EditorColorBlack, L"黒", L"Black"},
    {UiTextId::EditorToolView, L"プレビュー / 移動 (V)", L"Preview / Move (V)"},
    {UiTextId::EditorToolCrop, L"トリミング (C)", L"Crop (C)"},
    {UiTextId::EditorToolRectangle, L"四角 (R)", L"Rectangle (R)"},
    {UiTextId::EditorToolEllipse, L"丸 (E)", L"Ellipse (E)"},
    {UiTextId::EditorToolText, L"テキスト (T)", L"Text (T)"},
    {UiTextId::EditorStyleFill, L"塗り", L"Fill"},
    {UiTextId::EditorStyleOutline, L"枠", L"Outline"},
    {UiTextId::EditorStyleMosaic, L"モザイク (M)", L"Mosaic (M)"},
    {UiTextId::EditorTextSizeSmall, L"文字サイズ: 小", L"Text size: Small"},
    {UiTextId::EditorTextSizeMedium, L"文字サイズ: 中", L"Text size: Medium"},
    {UiTextId::EditorTextSizeLarge, L"文字サイズ: 大", L"Text size: Large"},
    {UiTextId::EditorMosaicSmall, L"モザイク粒度: 小 (8px)", L"Mosaic block: Small (8px)"},
    {UiTextId::EditorMosaicMedium, L"モザイク粒度: 中 (14px)", L"Mosaic block: Medium (14px)"},
    {UiTextId::EditorMosaicLarge, L"モザイク粒度: 大 (22px)", L"Mosaic block: Large (22px)"},
    {UiTextId::EditorStrokeThin, L"線の太さ: 細 (2px)", L"Stroke width: Thin (2px)"},
    {UiTextId::EditorStrokeMedium, L"線の太さ: 中 (4px)", L"Stroke width: Medium (4px)"},
    {UiTextId::EditorStrokeThick, L"線の太さ: 太 (8px)", L"Stroke width: Thick (8px)"},
    {UiTextId::EditorUndo, L"元に戻す (Ctrl+Z)", L"Undo (Ctrl+Z)"},
    {UiTextId::EditorRedo, L"やり直し (Ctrl+Y)", L"Redo (Ctrl+Y)"},
    {UiTextId::EditorSaveCopyTip, L"コピー保存 (Ctrl+Shift+S)", L"Save copy (Ctrl+Shift+S)"},
    {UiTextId::EditorSaveOverwriteTip, L"上書き保存: 元の画像には戻せません (Ctrl+S)",
     L"Overwrite: the original can't be restored (Ctrl+S)"},
    {UiTextId::EditorSaveOverwrite, L"上書き保存", L"Overwrite"},
    {UiTextId::EditorSaveCopy, L"コピー保存", L"Save copy"},
    {UiTextId::EditorSaveFailed, L"保存に失敗しました", L"Could not save"},
    {UiTextId::EditorSavedOverwrite, L"上書き保存しました", L"Overwritten"},
    {UiTextId::EditorSavedCopy, L"コピーを保存しました", L"Copy saved"},
    {UiTextId::EditorCropApply, L"適用", L"Apply"},
    {UiTextId::EditorCropCancel, L"キャンセル", L"Cancel"},

    {UiTextId::GalleryNewCapture, L"新規キャプチャ", L"New capture"},
    {UiTextId::GalleryOpenFolder, L"フォルダを開く", L"Open folder"},
    {UiTextId::GallerySettings, L"設定", L"Settings"},
    {UiTextId::GalleryPin, L"ピン留め", L"Pin"},
    {UiTextId::GalleryUnpin, L"ピン留め解除", L"Unpin"},
    {UiTextId::GalleryClose, L"閉じる", L"Close"},
    {UiTextId::GalleryMenuEdit, L"編集", L"Edit"},
    {UiTextId::GalleryMenuPlay, L"再生", L"Play"},
    {UiTextId::GalleryMenuCopyImage, L"画像をコピー", L"Copy image"},
    {UiTextId::GalleryMenuCopyFile, L"ファイルをコピー", L"Copy file"},
    {UiTextId::GalleryMenuShowInExplorer, L"エクスプローラーで表示", L"Show in Explorer"},
    {UiTextId::GalleryMenuDelete, L"削除", L"Delete"},

    {UiTextId::SettingsTitle, L"Pellic 設定", L"Pellic Settings"},
    {UiTextId::SettingsHotkeyCaptureRegion, L"領域を撮影", L"Capture region"},
    {UiTextId::SettingsHotkeyCaptureActiveDisplay, L"アクティブなディスプレイを撮影",
     L"Capture active display"},
    {UiTextId::SettingsHotkeyCaptureAllDisplays, L"すべてのディスプレイを撮影", L"Capture all displays"},
    {UiTextId::SettingsHotkeyRecordRegion, L"領域を録画", L"Record region"},
    {UiTextId::SettingsHotkeyRecordActiveDisplay, L"アクティブなディスプレイを録画",
     L"Record active display"},
    {UiTextId::SettingsHotkeyRecordAllDisplays, L"すべてのディスプレイを録画", L"Record all displays"},
    {UiTextId::SettingsAutoHide5s, L"5秒", L"5s"},
    {UiTextId::SettingsAutoHide7s, L"7秒", L"7s"},
    {UiTextId::SettingsAutoHide10s, L"10秒", L"10s"},
    {UiTextId::SettingsAutoHideOff, L"オフ", L"Off"},
    {UiTextId::SettingsHotkeyDuplicate, L"重複しています", L"Already in use"},
    {UiTextId::SettingsHotkeyUnavailable, L"使用できません", L"Not available"},
    {UiTextId::SettingsHotkeyPressKey, L"キーを押してください", L"Press a key"},
    {UiTextId::SettingsCaptureElevated, L"管理者権限アプリ上でも撮影", L"Capture over elevated apps"},
    {UiTextId::SettingsStatusElevated, L"管理者", L"Admin"},
    {UiTextId::SettingsStatusStandard, L"通常", L"Standard"},
    {UiTextId::SettingsGalleryAutoShow, L"撮影後にギャラリーを表示", L"Show gallery after capture"},
    {UiTextId::SettingsGalleryAutoHide, L"ギャラリー自動非表示", L"Auto-hide gallery"},
    {UiTextId::SettingsLaunchAtStartup, L"Windows 起動時に自動起動", L"Start with Windows"},
    {UiTextId::SettingsLosslessPng, L"ロスレス (PNG) で保存", L"Save as lossless PNG"},
    {UiTextId::SettingsSnapping, L"吸着", L"Snapping"},
    {UiTextId::SettingsSnapRegions, L"領域単位で吸着", L"Snap to regions"},
    {UiTextId::SettingsSnapSmallElements, L"部品単位で吸着", L"Snap to small elements"},
    {UiTextId::SettingsGuideColor, L"ガイド線の色", L"Guide line color"},
    {UiTextId::SettingsLanguage, L"言語", L"Language"},
    {UiTextId::SettingsLanguageAuto, L"自動", L"Auto"},

    {UiTextId::Copied, L"コピーしました", L"Copied"},
};

constexpr size_t kUiTextCount = sizeof(kUiTextTable) / sizeof(kUiTextTable[0]);

constexpr bool UiTextTableIsComplete() {
    size_t index = 0;
    for (const UiTextEntry& entry : kUiTextTable) {
        if (entry.id != static_cast<UiTextId>(index)) {
            return false;
        }
        if (entry.ja == nullptr || entry.ja[0] == L'\0') {
            return false;
        }
        if (entry.en == nullptr || entry.en[0] == L'\0') {
            return false;
        }
        ++index;
    }
    return index == static_cast<size_t>(UiTextId::Count);
}

static_assert(
    UiTextTableIsComplete(),
    "kUiTextTable must list every UiTextId once, in order, with both languages filled in");

// "ja", "ja-JP", "JA-jp": the primary language subtag decides.
bool IsJapaneseLanguageTag(const std::wstring& tag) {
    const size_t separator = tag.find(L'-');
    const std::wstring primary = separator == std::wstring::npos ? tag : tag.substr(0, separator);
    return primary.size() == 2 && (primary[0] == L'j' || primary[0] == L'J') &&
           (primary[1] == L'a' || primary[1] == L'A');
}

// `text` equals `lowerCase` ignoring ASCII case.
bool MatchesIgnoreCase(std::string_view text, std::string_view lowerCase) noexcept {
    if (text.size() != lowerCase.size()) {
        return false;
    }
    for (size_t i = 0; i < text.size(); ++i) {
        char c = text[i];
        if (c >= 'A' && c <= 'Z') {
            c = static_cast<char>(c - 'A' + 'a');
        }
        if (c != lowerCase[i]) {
            return false;
        }
    }
    return true;
}

UiLanguage FromLanguageId(LANGID languageId) {
    return PRIMARYLANGID(languageId) == LANG_JAPANESE ? UiLanguage::Japanese : UiLanguage::English;
}

UiLanguage DetectLanguage() {
    std::vector<std::wstring> preferred;
    ULONG languageCount = 0;
    ULONG bufferChars = 0;
    if (::GetUserPreferredUILanguages(MUI_LANGUAGE_NAME, &languageCount, nullptr, &bufferChars) &&
        bufferChars > 0) {
        std::wstring buffer(bufferChars, L'\0');
        if (::GetUserPreferredUILanguages(
                MUI_LANGUAGE_NAME, &languageCount, buffer.data(), &bufferChars)) {
            // One double-null-terminated language name per entry, best match first.
            for (const wchar_t* entry = buffer.c_str(); *entry != L'\0'; entry += ::wcslen(entry) + 1) {
                preferred.emplace_back(entry);
            }
        }
    }
    return ChooseUiLanguage(preferred, ::GetUserDefaultUILanguage());
}

std::optional<UiLanguage> g_languageOverride;
// The language the setting asked for; empty means `auto`, i.e. follow Windows.
std::optional<UiLanguage> g_appliedLanguage;
// The first lookup after a change resolves `auto` once and keeps that answer.
std::optional<UiLanguage> g_resolvedLanguage;

}  // namespace

UiLanguage ChooseUiLanguage(
    const std::vector<std::wstring>& preferredLanguages,
    LANGID defaultUiLanguage) {
    if (!preferredLanguages.empty() && !preferredLanguages.front().empty()) {
        return IsJapaneseLanguageTag(preferredLanguages.front()) ? UiLanguage::Japanese
                                                                : UiLanguage::English;
    }
    return FromLanguageId(defaultUiLanguage);
}

UiLanguage CurrentUiLanguage() {
    if (g_languageOverride.has_value()) {
        return *g_languageOverride;
    }
    if (!g_resolvedLanguage.has_value()) {
        g_resolvedLanguage = g_appliedLanguage.has_value() ? *g_appliedLanguage : DetectLanguage();
    }
    return *g_resolvedLanguage;
}

void ApplyUiLanguagePreference(UiLanguagePreference preference) noexcept {
    switch (preference) {
    case UiLanguagePreference::Japanese:
        g_appliedLanguage = UiLanguage::Japanese;
        break;
    case UiLanguagePreference::English:
        g_appliedLanguage = UiLanguage::English;
        break;
    case UiLanguagePreference::Auto:
        g_appliedLanguage.reset();
        break;
    }
    g_resolvedLanguage.reset();
}

const char* UiLanguagePreferenceIniValue(UiLanguagePreference preference) noexcept {
    switch (preference) {
    case UiLanguagePreference::Japanese: return "ja";
    case UiLanguagePreference::English: return "en";
    case UiLanguagePreference::Auto: break;
    }
    return "auto";
}

bool ParseUiLanguagePreference(std::string_view text, UiLanguagePreference& out) noexcept {
    if (MatchesIgnoreCase(text, "ja")) {
        out = UiLanguagePreference::Japanese;
        return true;
    }
    if (MatchesIgnoreCase(text, "en")) {
        out = UiLanguagePreference::English;
        return true;
    }
    if (MatchesIgnoreCase(text, "auto")) {
        out = UiLanguagePreference::Auto;
        return true;
    }
    return false;
}

void SetUiLanguageOverrideForTest(std::optional<UiLanguage> language) {
    g_languageOverride = language;
}

const wchar_t* UiLanguageCode(UiLanguage language) noexcept {
    return language == UiLanguage::English ? L"en" : L"ja";
}

const wchar_t* UiText(UiTextId id) {
    const size_t index = static_cast<size_t>(id);
    if (index >= kUiTextCount) {
        return L"";
    }
    const UiTextEntry& entry = kUiTextTable[index];
    return CurrentUiLanguage() == UiLanguage::English ? entry.en : entry.ja;
}

}  // namespace pellic
