#pragma once

#include <windows.h>

#include <cstdint>
#include <optional>
#include <string>
#include <string_view>
#include <vector>

namespace pellic {

// Recorder process results shared by the helper and its tray process wait.
inline constexpr int kRecordExitSaved = 0;
inline constexpr int kRecordExitFailed = 1;
inline constexpr int kRecordExitCancelled = 2;
inline constexpr int kRecordExitTimedOut = 3;

// Which selection the session starts from. Region comes from the capture overlay; the display
// presets pre-set the rectangle (the user can still resize it before recording).
enum class RecordPreset : int {
    Region = 0,
    ActiveDisplay = 1,
    AllDisplays = 2,
};

// Everything the tray process hands to the short-lived recorder process
// (`Pellic.exe --record-session=<token>`).
struct RecordSessionArgs {
    RECT rect{};                    // virtual-screen pixels
    RecordPreset preset = RecordPreset::Region;
    uint64_t ownerHwnd = 0;         // tray coordinator window that receives WM_COPYDATA (0 = none)
    std::wstring storageDir;        // test override of the capture folders (empty = real folders)
    std::wstring settingsPath;      // test override of settings.ini (empty = real location)
    bool autoStart = false;         // test hook: start recording without waiting for the button
    uint32_t autoStopMs = 0;        // test hook: stop automatically after this many ms (0 = off)
};

inline constexpr wchar_t kRecordSessionSwitch[] = L"--record-session=";
inline constexpr wchar_t kVideoThumbSwitch[] = L"--video-thumb=";
// Top-level window class of the recorder's control bar, and the registered message the tray
// posts to it when a record shortcut is pressed while a session already exists.
inline constexpr wchar_t kRecordBarClassName[] = L"Pellic_RecordBar_Wnd";
inline constexpr wchar_t kRecordToggleMessageName[] = L"Pellic_RecordToggle";

// Token: `key=value` pairs separated by `|`; every value is percent-encoded UTF-8, so the token
// never contains spaces, quotes or other characters a command line would reinterpret.
std::wstring SerializeRecordArgs(const RecordSessionArgs& args);
std::optional<RecordSessionArgs> ParseRecordArgs(std::wstring_view token);

// "Pellic.exe --video-thumb=<in>|<out>": extracts a poster frame (done in a child so the tray
// process never loads Media Foundation).
std::wstring SerializeVideoThumbArgs(const std::wstring& videoPath, const std::wstring& outPngPath, int maxWidth, int maxHeight);
bool ParseVideoThumbArgs(std::wstring_view token, std::wstring& videoPath, std::wstring& outPngPath, int& maxWidth, int& maxHeight);

// Batch form: one helper process makes several posters (`w=..|h=..|v=..|o=..|v=..|o=..`, every
// `v` is followed by its `o`; w/h are shared). A single-job token above parses as a batch of one.
struct VideoThumbJob {
    std::wstring videoPath;
    std::wstring outPath;
};
std::wstring SerializeVideoThumbBatch(const std::vector<VideoThumbJob>& jobs, int maxWidth, int maxHeight);
bool ParseVideoThumbBatch(std::wstring_view token, std::vector<VideoThumbJob>& jobs, int& maxWidth, int& maxHeight);

}  // namespace pellic
