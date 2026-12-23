#include "core/settings.h"

#include "core/log.h"
#include "core/package_identity.h"
#include "core/portable.h"
#include "core/startup_task.h"
#include "util/win_utils.h"

#include <knownfolders.h>
#include <shellapi.h>
#include <shlobj.h>

#include <algorithm>
#include <charconv>
#include <cstring>
#include <iterator>
#include <mutex>
#include <optional>
#include <string_view>
#include <utility>
#include <vector>

namespace pellic {

namespace {

constexpr wchar_t kRunSubKey[] = L"Software\\Microsoft\\Windows\\CurrentVersion\\Run";
constexpr wchar_t kRunValueName[] = L"Pellic";
constexpr wchar_t kStartupTaskName[] = L"Pellic_AutoStart";

std::mutex g_settingsPathMutex;
std::wstring g_settingsPathOverride;

class UniqueKernelHandle {
public:
    UniqueKernelHandle() noexcept = default;
    explicit UniqueKernelHandle(HANDLE handle) noexcept : handle_(Normalize(handle)) {}

    ~UniqueKernelHandle() {
        reset();
    }

    UniqueKernelHandle(const UniqueKernelHandle&) = delete;
    UniqueKernelHandle& operator=(const UniqueKernelHandle&) = delete;

    UniqueKernelHandle(UniqueKernelHandle&& other) noexcept : handle_(other.release()) {}

    UniqueKernelHandle& operator=(UniqueKernelHandle&& other) noexcept {
        if (this != &other) {
            reset(other.release());
        }
        return *this;
    }

    HANDLE get() const noexcept {
        return handle_;
    }

    explicit operator bool() const noexcept {
        return handle_ != nullptr;
    }

    HANDLE release() noexcept {
        HANDLE tmp = handle_;
        handle_ = nullptr;
        return tmp;
    }

    void reset(HANDLE newHandle = nullptr) noexcept {
        HANDLE normalized = Normalize(newHandle);
        if (handle_ != nullptr && handle_ != normalized) {
            ::CloseHandle(handle_);
        }
        handle_ = normalized;
    }

    HANDLE* put() noexcept {
        reset();
        return &handle_;
    }

private:
    static HANDLE Normalize(HANDLE h) noexcept {
        return (h == INVALID_HANDLE_VALUE) ? nullptr : h;
    }

    HANDLE handle_ = nullptr;
};

class UniqueRegKey {
public:
    UniqueRegKey() noexcept = default;
    ~UniqueRegKey() {
        reset();
    }

    UniqueRegKey(const UniqueRegKey&) = delete;
    UniqueRegKey& operator=(const UniqueRegKey&) = delete;

    HKEY get() const noexcept {
        return key_;
    }

    HKEY* put() noexcept {
        reset();
        return &key_;
    }

    void reset() noexcept {
        if (key_ != nullptr) {
            ::RegCloseKey(key_);
            key_ = nullptr;
        }
    }

private:
    HKEY key_ = nullptr;
};

std::wstring JoinPath(const std::wstring& dir, const std::wstring& name) {
    if (dir.empty()) {
        return name;
    }
    if (dir.back() == L'\\' || dir.back() == L'/') {
        return dir + name;
    }
    return dir + L'\\' + name;
}

std::wstring ParentDirectory(const std::wstring& path) {
    const size_t pos = path.find_last_of(L"\\/");
    if (pos == std::wstring::npos) {
        return {};
    }
    return path.substr(0, pos);
}

bool EnsureDirectoryRecursive(const std::wstring& dir) {
    if (dir.empty()) {
        return false;
    }
    wchar_t fullPath[MAX_PATH * 4]{};
    const DWORD len = ::GetFullPathNameW(
        dir.c_str(),
        static_cast<DWORD>(std::size(fullPath)),
        fullPath,
        nullptr);
    const wchar_t* target = (len > 0 && len < std::size(fullPath)) ? fullPath : dir.c_str();
    const int res = ::SHCreateDirectoryExW(nullptr, target, nullptr);
    return res == ERROR_SUCCESS || res == ERROR_ALREADY_EXISTS || res == ERROR_FILE_EXISTS;
}

std::string_view TrimAscii(std::string_view sv) noexcept {
    while (!sv.empty() && (sv.front() == ' ' || sv.front() == '\t' || sv.front() == '\r')) {
        sv.remove_prefix(1);
    }
    while (!sv.empty() && (sv.back() == ' ' || sv.back() == '\t' || sv.back() == '\r')) {
        sv.remove_suffix(1);
    }
    return sv;
}

bool EqualsIgnoreCaseAscii(std::string_view a, std::string_view b) noexcept {
    if (a.size() != b.size()) {
        return false;
    }
    for (size_t i = 0; i < a.size(); ++i) {
        char ca = a[i];
        char cb = b[i];
        if (ca >= 'A' && ca <= 'Z') {
            ca = static_cast<char>(ca - 'A' + 'a');
        }
        if (cb >= 'A' && cb <= 'Z') {
            cb = static_cast<char>(cb - 'A' + 'a');
        }
        if (ca != cb) {
            return false;
        }
    }
    return true;
}

std::optional<bool> ParseBoolValue(std::string_view value) noexcept {
    if (value == "1" || EqualsIgnoreCaseAscii(value, "true") || EqualsIgnoreCaseAscii(value, "yes")) {
        return true;
    }
    if (value == "0" || EqualsIgnoreCaseAscii(value, "false") || EqualsIgnoreCaseAscii(value, "no")) {
        return false;
    }
    return std::nullopt;
}

std::optional<uint32_t> ParseUint32Value(std::string_view value) noexcept {
    if (value.empty()) {
        return std::nullopt;
    }
    uint32_t parsed = 0;
    const char* begin = value.data();
    const char* end = begin + value.size();
    const auto [ptr, ec] = std::from_chars(begin, end, parsed, 10);
    if (ec != std::errc{} || ptr != end) {
        return std::nullopt;
    }
    return parsed;
}

std::optional<int> ParseIntValue(std::string_view value) noexcept {
    if (value.empty()) {
        return std::nullopt;
    }
    int parsed = 0;
    const char* begin = value.data();
    const char* end = begin + value.size();
    const auto [ptr, ec] = std::from_chars(begin, end, parsed, 10);
    if (ec != std::errc{} || ptr != end) {
        return std::nullopt;
    }
    return parsed;
}

bool WriteAllBytes(HANDLE file, const void* data, size_t size) noexcept {
    const auto* bytes = static_cast<const unsigned char*>(data);
    size_t offset = 0;
    while (offset < size) {
        const size_t remaining = size - offset;
        const DWORD chunk = static_cast<DWORD>(remaining > 0x10000000u ? 0x10000000u : remaining);
        DWORD written = 0;
        if (!::WriteFile(file, bytes + offset, chunk, &written, nullptr) || written == 0) {
            return false;
        }
        offset += written;
    }
    return true;
}

void EnablePrivilegeBestEffort(const wchar_t* privilegeName) noexcept {
    UniqueKernelHandle token;
    if (!::OpenProcessToken(::GetCurrentProcess(), TOKEN_ADJUST_PRIVILEGES | TOKEN_QUERY, token.put())) {
        return;
    }
    LUID luid{};
    if (!::LookupPrivilegeValueW(nullptr, privilegeName, &luid)) {
        return;
    }
    TOKEN_PRIVILEGES tp{};
    tp.PrivilegeCount = 1;
    tp.Privileges[0].Luid = luid;
    tp.Privileges[0].Attributes = SE_PRIVILEGE_ENABLED;
    ::AdjustTokenPrivileges(token.get(), FALSE, &tp, sizeof(tp), nullptr, nullptr);
}

std::wstring GetSchtasksExecutablePath() {
    wchar_t sysDir[MAX_PATH]{};
    const UINT len = ::GetSystemDirectoryW(sysDir, static_cast<UINT>(std::size(sysDir)));
    if (len > 0 && len < std::size(sysDir)) {
        return JoinPath(sysDir, L"schtasks.exe");
    }
    return L"schtasks.exe";
}

bool RunSchtasks(const std::wstring& arguments, DWORD* outExitCode = nullptr) {
    const std::wstring schtasksPath = GetSchtasksExecutablePath();
    std::wstring cmdLine = L"\"" + schtasksPath + L"\" " + arguments;

    STARTUPINFOW si{};
    si.cb = sizeof(si);
    si.dwFlags = STARTF_USESHOWWINDOW;
    si.wShowWindow = SW_HIDE;

    PROCESS_INFORMATION pi{};
    const BOOL ok = ::CreateProcessW(
        schtasksPath.c_str(),
        cmdLine.data(),
        nullptr,
        nullptr,
        FALSE,
        CREATE_NO_WINDOW,
        nullptr,
        nullptr,
        &si,
        &pi);
    if (!ok) {
        LogError(L"settings", L"schtasks could not start: " + FormatErrorCode(::GetLastError()));
        return false;
    }

    UniqueKernelHandle process(pi.hProcess);
    UniqueKernelHandle thread(pi.hThread);

    if (::WaitForSingleObject(process.get(), 15000) != WAIT_OBJECT_0) {
        return false;
    }

    DWORD exitCode = 1;
    if (!::GetExitCodeProcess(process.get(), &exitCode)) {
        return false;
    }
    if (outExitCode) {
        *outExitCode = exitCode;
    }
    return true;
}

bool SetRunKeyValue(const std::wstring& commandValue) {
    UniqueRegKey key;
    const LONG openRes = ::RegCreateKeyExW(
        HKEY_CURRENT_USER,
        kRunSubKey,
        0,
        nullptr,
        REG_OPTION_NON_VOLATILE,
        KEY_SET_VALUE,
        nullptr,
        key.put(),
        nullptr);
    if (openRes != ERROR_SUCCESS) {
        return false;
    }

    const DWORD byteSize = static_cast<DWORD>((commandValue.size() + 1) * sizeof(wchar_t));
    const LONG setRes = ::RegSetValueExW(
        key.get(),
        kRunValueName,
        0,
        REG_SZ,
        reinterpret_cast<const BYTE*>(commandValue.c_str()),
        byteSize);
    return setRes == ERROR_SUCCESS;
}

bool DeleteRunKeyValue() {
    UniqueRegKey key;
    const LONG openRes = ::RegOpenKeyExW(
        HKEY_CURRENT_USER,
        kRunSubKey,
        0,
        KEY_SET_VALUE,
        key.put());
    if (openRes == ERROR_FILE_NOT_FOUND) {
        return true;
    }
    if (openRes != ERROR_SUCCESS) {
        return false;
    }

    const LONG delRes = ::RegDeleteValueW(key.get(), kRunValueName);
    return delRes == ERROR_SUCCESS || delRes == ERROR_FILE_NOT_FOUND;
}

bool CreateElevatedStartupTask(const std::wstring& exePath) {
    const std::wstring args =
        L"/Create /TN \"" + std::wstring(kStartupTaskName) +
        L"\" /TR \"\\\"" + exePath + L"\\\"\" /SC ONLOGON /RL HIGHEST /F";
    DWORD exitCode = 1;
    return RunSchtasks(args, &exitCode) && exitCode == 0;
}

bool RemoveScheduledTask(const std::wstring& taskName) {
    if (taskName.empty()) {
        return false;
    }

    DWORD queryExit = 1;
    const std::wstring queryArgs = L"/Query /TN \"" + taskName + L"\"";
    if (!RunSchtasks(queryArgs, &queryExit)) {
        return false;
    }
    if (queryExit != 0) {
        return true;
    }

    DWORD deleteExit = 1;
    const std::wstring deleteArgs = L"/Delete /TN \"" + taskName + L"\" /F";
    return RunSchtasks(deleteArgs, &deleteExit) && deleteExit == 0;
}

}  // namespace

void SetSettingsPathOverrideForTest(const std::wstring& filePath) {
    std::lock_guard<std::mutex> lock(g_settingsPathMutex);
    g_settingsPathOverride = filePath;
}

bool IsSettingsPathOverridden() {
    std::lock_guard<std::mutex> lock(g_settingsPathMutex);
    return !g_settingsPathOverride.empty();
}

const wchar_t* ProfileFolderName() {
    return L"Pellic";
}

std::wstring GetSettingsFilePath() {
    {
        std::lock_guard<std::mutex> lock(g_settingsPathMutex);
        if (!g_settingsPathOverride.empty()) {
            return g_settingsPathOverride;
        }
    }

    const std::wstring portableDir = GetPortableDataDir();
    if (!portableDir.empty()) {
        return JoinPath(portableDir, L"settings.ini");
    }

    PWSTR localAppData = nullptr;
    const HRESULT hr = ::SHGetKnownFolderPath(FOLDERID_LocalAppData, 0, nullptr, &localAppData);
    std::wstring baseDir;
    if (SUCCEEDED(hr) && localAppData != nullptr) {
        baseDir = localAppData;
    }
    if (localAppData != nullptr) {
        ::CoTaskMemFree(localAppData);
    }

    if (baseDir.empty()) {
        wchar_t envBuf[MAX_PATH * 2]{};
        const DWORD len = ::GetEnvironmentVariableW(
            L"LOCALAPPDATA",
            envBuf,
            static_cast<DWORD>(std::size(envBuf)));
        if (len > 0 && len < std::size(envBuf)) {
            baseDir = envBuf;
        }
    }

    if (baseDir.empty()) {
        return L"settings.ini";
    }
    return JoinPath(JoinPath(baseDir, ProfileFolderName()), L"settings.ini");
}

AppSettings LoadSettings() {
    AppSettings settings{};
    const std::wstring path = GetSettingsFilePath();
    if (path.empty()) {
        return settings;
    }

    UniqueKernelHandle file(::CreateFileW(
        path.c_str(),
        GENERIC_READ,
        FILE_SHARE_READ | FILE_SHARE_WRITE,
        nullptr,
        OPEN_EXISTING,
        FILE_ATTRIBUTE_NORMAL,
        nullptr));
    if (!file) {
        return settings;
    }

    LARGE_INTEGER fileSize{};
    if (!::GetFileSizeEx(file.get(), &fileSize) || fileSize.QuadPart <= 0 || fileSize.QuadPart > 1024 * 1024) {
        return settings;
    }

    std::string content(static_cast<size_t>(fileSize.QuadPart), '\0');
    size_t totalRead = 0;
    while (totalRead < content.size()) {
        DWORD chunkRead = 0;
        const DWORD toRead = static_cast<DWORD>(content.size() - totalRead);
        if (!::ReadFile(file.get(), content.data() + totalRead, toRead, &chunkRead, nullptr)) {
            return settings;
        }
        if (chunkRead == 0) {
            break;
        }
        totalRead += chunkRead;
    }
    content.resize(totalRead);

    std::string_view view(content);
    if (view.size() >= 3 &&
        static_cast<unsigned char>(view[0]) == 0xEF &&
        static_cast<unsigned char>(view[1]) == 0xBB &&
        static_cast<unsigned char>(view[2]) == 0xBF) {
        view.remove_prefix(3);
    }

    HotkeySet loadedHotkeys = HotkeySet::Defaults();
    bool stickyActive = false;
    int stickyWidth = 0;
    int stickyHeight = 0;
    bool stickyWindow = false;
    while (!view.empty()) {
        const size_t nl = view.find('\n');
        std::string_view line = (nl == std::string_view::npos) ? view : view.substr(0, nl);
        if (nl == std::string_view::npos) {
            view = {};
        } else {
            view.remove_prefix(nl + 1);
        }

        line = TrimAscii(line);
        if (line.empty() || line.front() == '#' || line.front() == ';' || line.front() == '[') {
            continue;
        }

        const size_t eq = line.find('=');
        if (eq == std::string_view::npos) {
            continue;
        }

        const std::string_view key = TrimAscii(line.substr(0, eq));
        const std::string_view val = TrimAscii(line.substr(eq + 1));

        if (key == "capture_elevated_apps") {
            if (const auto parsed = ParseBoolValue(val)) {
                settings.captureElevatedApps = *parsed;
            }
        } else if (key == "gallery_auto_hide_ms") {
            if (const auto parsed = ParseUint32Value(val)) {
                settings.galleryAutoHideMs = *parsed;
            }
        } else if (key == "gallery_auto_show") {
            if (const auto parsed = ParseBoolValue(val)) {
                settings.galleryAutoShow = *parsed;
            }
        } else if (key == "launch_at_startup") {
            if (const auto parsed = ParseBoolValue(val)) {
                settings.launchAtStartup = *parsed;
            }
        } else if (key == "language") {
            // Unknown or missing values keep following the Windows display language.
            ParseUiLanguagePreference(val, settings.language);
        } else if (key == "image_format") {
            // Unknown or missing values keep the JPEG default.
            ParseImageFormat(val, settings.imageFormat);
        } else if (key == "snap_enabled") {
            if (const auto parsed = ParseBoolValue(val)) {
                settings.snapEnabled = *parsed;
            }
        } else if (key == "snap_regions") {
            if (const auto parsed = ParseBoolValue(val)) {
                settings.snapRegions = *parsed;
            }
        } else if (key == "snap_small_elements") {
            if (const auto parsed = ParseBoolValue(val)) {
                settings.snapSmallElements = *parsed;
            }
        } else if (key == "guide_color") {
            // Unknown or missing values keep the default blue.
            ParseGuideColorMode(val, settings.guideColor);
        } else if (key == "snap_sticky_active") {
            if (const auto parsed = ParseBoolValue(val)) {
                stickyActive = *parsed;
            }
        } else if (key == "snap_sticky_width") {
            if (const auto parsed = ParseIntValue(val)) {
                stickyWidth = *parsed;
            }
        } else if (key == "snap_sticky_height") {
            if (const auto parsed = ParseIntValue(val)) {
                stickyHeight = *parsed;
            }
        } else if (key == "snap_sticky_window") {
            if (const auto parsed = ParseBoolValue(val)) {
                stickyWindow = *parsed;
            }
        } else if (key == "rec_resolution") {
            ParseResolutionPreset(val, settings.record.resolution);
        } else if (key == "rec_fps") {
            if (const auto parsed = ParseUint32Value(val)) {
                settings.record.fps = NormalizeRecordFps(static_cast<int>((std::min)(*parsed, 1000u)));
            }
        } else if (key == "rec_encoder") {
            settings.record.encoder = Utf8ToWide(val);
        } else if (key == "rec_format") {
            ParseRecordFormat(val, settings.record.format);
        } else if (key == "rec_system_audio") {
            if (const auto parsed = ParseBoolValue(val)) {
                settings.record.systemAudio = *parsed;
            }
        } else if (key == "rec_microphone") {
            if (const auto parsed = ParseBoolValue(val)) {
                settings.record.microphone = *parsed;
            }
        } else if (key == "rec_mic_device") {
            settings.record.micDeviceId = Utf8ToWide(val);
        } else if (key == "rec_mic_gain") {
            if (const auto parsed = ParseIntValue(val)) {
                settings.record.micGainPercent = ClampMicGainPercent(*parsed);
            }
        } else {
            for (int i = 0; i < kHotkeyActionCount; ++i) {
                const HotkeyAction action = HotkeyActionAt(i);
                if (key == HotkeyIniKey(action)) {
                    if (const auto parsed = ParseHotkey(val)) {
                        loadedHotkeys[action] = *parsed;
                    }
                    break;
                }
            }
        }
    }

    // Missing or garbage sticky values keep no target; a window target (snap_sticky_window=1)
    // needs no size, and legacy files without the key stay size targets.
    settings.stickySnapTarget = SanitizeStickySizeTarget(StickySizeTarget{
        stickyActive, stickyWidth, stickyHeight,
        stickyWindow ? StickyTargetKind::Window : StickyTargetKind::Size});
    settings.hotkeys = SanitizeHotkeySet(loadedHotkeys);
    if (IsPackagedApp()) {
        // A value left by an unpackaged install is ignored: the Store build never elevates.
        settings.captureElevatedApps = false;
    }
    return settings;
}

bool SaveSettings(const AppSettings& settings) {
    const std::wstring path = GetSettingsFilePath();
    if (path.empty()) {
        return false;
    }

    const std::wstring parentDir = ParentDirectory(path);
    if (!parentDir.empty() && !EnsureDirectoryRecursive(parentDir)) {
        return false;
    }

    std::string payload;
    payload.reserve(128);
    payload += "capture_elevated_apps=";
    payload += settings.captureElevatedApps ? "1\r\n" : "0\r\n";
    payload += "gallery_auto_hide_ms=";
    payload += std::to_string(settings.galleryAutoHideMs);
    payload += "\r\n";
    payload += "gallery_auto_show=";
    payload += settings.galleryAutoShow ? "1\r\n" : "0\r\n";
    payload += "launch_at_startup=";
    payload += settings.launchAtStartup ? "1\r\n" : "0\r\n";
    payload += "language=";
    payload += UiLanguagePreferenceIniValue(settings.language);
    payload += "\r\n";
    payload += "image_format=";
    payload += ImageFormatIniValue(settings.imageFormat);
    payload += "\r\nsnap_enabled=";
    payload += settings.snapEnabled ? "1\r\n" : "0\r\n";
    payload += "snap_regions=";
    payload += settings.snapRegions ? "1\r\n" : "0\r\n";
    payload += "snap_small_elements=";
    payload += settings.snapSmallElements ? "1\r\n" : "0\r\n";
    payload += "guide_color=";
    payload += GuideColorModeIniValue(settings.guideColor);
    payload += "\r\n";
    const StickySizeTarget sticky = SanitizeStickySizeTarget(settings.stickySnapTarget);
    payload += "snap_sticky_active=";
    payload += sticky.active ? "1\r\n" : "0\r\n";
    payload += "snap_sticky_width=";
    payload += std::to_string(sticky.width);
    payload += "\r\nsnap_sticky_height=";
    payload += std::to_string(sticky.height);
    payload += "\r\nsnap_sticky_window=";
    payload += (sticky.active && sticky.kind == StickyTargetKind::Window) ? "1\r\n" : "0\r\n";
    const HotkeySet hotkeys = SanitizeHotkeySet(settings.hotkeys);
    for (int i = 0; i < kHotkeyActionCount; ++i) {
        const HotkeyAction action = HotkeyActionAt(i);
        payload += HotkeyIniKey(action);
        payload += "=";
        payload += FormatHotkey(hotkeys[action]);
        payload += "\r\n";
    }
    payload += "rec_resolution=";
    payload += ResolutionPresetIniValue(settings.record.resolution);
    payload += "\r\nrec_fps=";
    payload += std::to_string(NormalizeRecordFps(settings.record.fps));
    payload += "\r\nrec_encoder=";
    payload += WideToUtf8(settings.record.encoder);
    payload += "\r\nrec_format=";
    payload += RecordFormatIniValue(settings.record.format);
    payload += "\r\nrec_system_audio=";
    payload += settings.record.systemAudio ? "1" : "0";
    payload += "\r\nrec_microphone=";
    payload += settings.record.microphone ? "1" : "0";
    payload += "\r\nrec_mic_device=";
    payload += WideToUtf8(settings.record.micDeviceId);
    payload += "\r\nrec_mic_gain=";
    payload += std::to_string(ClampMicGainPercent(settings.record.micGainPercent));
    payload += "\r\n";

    const std::wstring tmpPath = path + L".tmp";
    {
        UniqueKernelHandle tmpFile(::CreateFileW(
            tmpPath.c_str(),
            GENERIC_WRITE,
            0,
            nullptr,
            CREATE_ALWAYS,
            FILE_ATTRIBUTE_NORMAL,
            nullptr));
        if (!tmpFile) {
            return false;
        }
        if (!WriteAllBytes(tmpFile.get(), payload.data(), payload.size())) {
            tmpFile.reset();
            ::DeleteFileW(tmpPath.c_str());
            return false;
        }
        ::FlushFileBuffers(tmpFile.get());
    }

    if (!::MoveFileExW(
            tmpPath.c_str(),
            path.c_str(),
            MOVEFILE_REPLACE_EXISTING | MOVEFILE_WRITE_THROUGH)) {
        ::DeleteFileW(tmpPath.c_str());
        return false;
    }
    return true;
}

bool IsProcessElevated() noexcept {
    UniqueKernelHandle token;
    if (!::OpenProcessToken(::GetCurrentProcess(), TOKEN_QUERY, token.put())) {
        return false;
    }

    TOKEN_ELEVATION elevation{};
    DWORD returnedSize = 0;
    if (!::GetTokenInformation(
            token.get(),
            TokenElevation,
            &elevation,
            sizeof(elevation),
            &returnedSize)) {
        return false;
    }
    return elevation.TokenIsElevated != 0;
}

std::wstring GetCurrentExecutablePath() {
    std::wstring buf(MAX_PATH, L'\0');
    for (int attempt = 0; attempt < 8; ++attempt) {
        const DWORD len = ::GetModuleFileNameW(
            nullptr,
            buf.data(),
            static_cast<DWORD>(buf.size()));
        if (len == 0) {
            return {};
        }
        if (len < buf.size() && ::GetLastError() != ERROR_INSUFFICIENT_BUFFER) {
            buf.resize(len);
            return buf;
        }
        if (buf.size() >= 32768) {
            break;
        }
        buf.resize(buf.size() * 2, L'\0');
    }
    return {};
}

bool RelaunchElevated(HWND parentHwnd, const std::wstring& arguments) {
    if (IsPackagedApp()) {
        return false;  // the Store build never elevates
    }
    const std::wstring exePath = GetCurrentExecutablePath();
    if (exePath.empty()) {
        return false;
    }

    SHELLEXECUTEINFOW sei{};
    sei.cbSize = sizeof(sei);
    sei.fMask = SEE_MASK_FLAG_NO_UI;
    sei.hwnd = parentHwnd;
    sei.lpVerb = L"runas";
    sei.lpFile = exePath.c_str();
    sei.lpParameters = arguments.empty() ? nullptr : arguments.c_str();
    sei.nShow = SW_SHOWNORMAL;

    if (!::ShellExecuteExW(&sei)) {
        return false;
    }
    return reinterpret_cast<INT_PTR>(sei.hInstApp) > 32;
}

bool RelaunchUnelevated(const std::wstring& arguments) {
    const std::wstring exePath = GetCurrentExecutablePath();
    if (exePath.empty()) {
        return false;
    }

    EnablePrivilegeBestEffort(SE_INCREASE_QUOTA_NAME);

    HWND shellWnd = ::GetShellWindow();
    if (!shellWnd) {
        return false;
    }

    DWORD shellPid = 0;
    ::GetWindowThreadProcessId(shellWnd, &shellPid);
    if (shellPid == 0) {
        return false;
    }

    UniqueKernelHandle shellProcess(::OpenProcess(
        PROCESS_QUERY_LIMITED_INFORMATION,
        FALSE,
        shellPid));
    if (!shellProcess) {
        shellProcess.reset(::OpenProcess(PROCESS_QUERY_INFORMATION, FALSE, shellPid));
    }
    if (!shellProcess) {
        return false;
    }

    UniqueKernelHandle shellToken;
    if (!::OpenProcessToken(shellProcess.get(), TOKEN_DUPLICATE, shellToken.put())) {
        return false;
    }

    UniqueKernelHandle primaryToken;
    constexpr DWORD kTokenAccess =
        TOKEN_QUERY | TOKEN_DUPLICATE | TOKEN_ASSIGN_PRIMARY |
        TOKEN_ADJUST_DEFAULT | TOKEN_ADJUST_SESSIONID;
    if (!::DuplicateTokenEx(
            shellToken.get(),
            kTokenAccess,
            nullptr,
            SecurityImpersonation,
            TokenPrimary,
            primaryToken.put())) {
        return false;
    }

    std::wstring cmdLine = L"\"" + exePath + L"\"";
    if (!arguments.empty()) {
        cmdLine += L" " + arguments;
    }

    STARTUPINFOW si{};
    si.cb = sizeof(si);
    PROCESS_INFORMATION pi{};

    if (!::CreateProcessWithTokenW(
            primaryToken.get(),
            LOGON_WITH_PROFILE,
            exePath.c_str(),
            cmdLine.data(),
            0,
            nullptr,
            nullptr,
            &si,
            &pi)) {
        LogError(L"settings", L"unelevated relaunch failed: " + FormatErrorCode(::GetLastError()));
        return false;
    }

    UniqueKernelHandle childProcess(pi.hProcess);
    UniqueKernelHandle childThread(pi.hThread);
    return true;
}

bool SyncStartupRegistration(bool enabled, bool elevated) {
    if (ChooseAutostartBackend(IsPackagedApp()) == AutostartBackend::StartupTask) {
        // Packaged: the manifest's StartupTask is the only registration; there is no elevated
        // variant (Task Scheduler / HKCU Run are not used). Succeeds when the real state matches.
        const StartupTaskState state = SetStartupTask(enabled);
        return state != StartupTaskState::Unavailable && IsStartupTaskEnabled(state) == enabled;
    }
    if (!enabled) {
        bool ok = DeleteRunKeyValue();
        if (elevated || IsProcessElevated()) {
            ok = RemoveScheduledTask(kStartupTaskName) && ok;
        }
        return ok;
    }

    const std::wstring exePath = GetCurrentExecutablePath();
    if (exePath.empty()) {
        return false;
    }

    if (elevated) {
        if (!CreateElevatedStartupTask(exePath)) {
            return false;
        }
        return DeleteRunKeyValue();
    }

    const std::wstring runValue = L"\"" + exePath + L"\"";
    if (!SetRunKeyValue(runValue)) {
        return false;
    }
    if (IsProcessElevated()) {
        return RemoveScheduledTask(kStartupTaskName);
    }
    return true;
}

const wchar_t* AutostartRunSubKey() {
    return kRunSubKey;
}

const wchar_t* AutostartRunValueName() {
    return kRunValueName;
}

bool RemoveScheduledStartupTask(const std::wstring& taskName) {
    return RemoveScheduledTask(taskName);
}

bool EnsureElevatedStartupTask(const std::wstring& exePath) {
    return CreateElevatedStartupTask(exePath);
}

}  // namespace pellic
