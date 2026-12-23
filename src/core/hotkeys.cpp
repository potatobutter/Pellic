#include "core/hotkeys.h"

#include <windows.h>

#include <charconv>
#include <cstddef>
#include <iterator>
#include <vector>

namespace pellic {

namespace {

struct KeyName {
    uint32_t vk;
    const char* name;
};

constexpr KeyName kNamedKeys[] = {
    {VK_SNAPSHOT, "PrtScr"},
    {VK_SCROLL, "ScrollLock"},
    {VK_PAUSE, "Pause"},
    {VK_INSERT, "Insert"},
    {VK_DELETE, "Delete"},
    {VK_HOME, "Home"},
    {VK_END, "End"},
    {VK_PRIOR, "PageUp"},
    {VK_NEXT, "PageDown"},
    {VK_LEFT, "Left"},
    {VK_RIGHT, "Right"},
    {VK_UP, "Up"},
    {VK_DOWN, "Down"},
    {VK_RETURN, "Enter"},
    {VK_SPACE, "Space"},
    {VK_TAB, "Tab"},
    {VK_BACK, "Backspace"},
    {VK_MULTIPLY, "NumMultiply"},
    {VK_ADD, "NumAdd"},
    {VK_SUBTRACT, "NumSubtract"},
    {VK_DECIMAL, "NumDecimal"},
    {VK_DIVIDE, "NumDivide"},
    {VK_OEM_1, "Semicolon"},
    {VK_OEM_PLUS, "Plus"},
    {VK_OEM_COMMA, "Comma"},
    {VK_OEM_MINUS, "Minus"},
    {VK_OEM_PERIOD, "Period"},
    {VK_OEM_2, "Slash"},
    {VK_OEM_3, "Backquote"},
    {VK_OEM_4, "LBracket"},
    {VK_OEM_5, "Backslash"},
    {VK_OEM_6, "RBracket"},
    {VK_OEM_7, "Quote"},
};

char ToLowerAscii(char c) noexcept {
    return (c >= 'A' && c <= 'Z') ? static_cast<char>(c - 'A' + 'a') : c;
}

bool EqualsIgnoreCase(std::string_view a, std::string_view b) noexcept {
    if (a.size() != b.size()) {
        return false;
    }
    for (size_t i = 0; i < a.size(); ++i) {
        if (ToLowerAscii(a[i]) != ToLowerAscii(b[i])) {
            return false;
        }
    }
    return true;
}

std::string_view Trim(std::string_view sv) noexcept {
    while (!sv.empty() && (sv.front() == ' ' || sv.front() == '\t')) {
        sv.remove_prefix(1);
    }
    while (!sv.empty() && (sv.back() == ' ' || sv.back() == '\t')) {
        sv.remove_suffix(1);
    }
    return sv;
}

bool IsModifierKey(uint32_t vk) noexcept {
    switch (vk) {
    case VK_SHIFT:
    case VK_CONTROL:
    case VK_MENU:
    case VK_LSHIFT:
    case VK_RSHIFT:
    case VK_LCONTROL:
    case VK_RCONTROL:
    case VK_LMENU:
    case VK_RMENU:
    case VK_LWIN:
    case VK_RWIN:
        return true;
    default:
        return false;
    }
}

// Keys that do not produce text or edit text: safe to bind with no modifier at all.
bool IsStandaloneKey(uint32_t vk) noexcept {
    return vk == VK_SNAPSHOT || vk == VK_PAUSE || vk == VK_SCROLL ||
           (vk >= VK_F1 && vk <= VK_F24);
}

const char* LookupName(uint32_t vk) noexcept {
    for (const KeyName& entry : kNamedKeys) {
        if (entry.vk == vk) {
            return entry.name;
        }
    }
    return nullptr;
}

bool AppendKeyName(uint32_t vk, std::string& out) {
    if (const char* named = LookupName(vk)) {
        out += named;
        return true;
    }
    if ((vk >= '0' && vk <= '9') || (vk >= 'A' && vk <= 'Z')) {
        out += static_cast<char>(vk);
        return true;
    }
    if (vk >= VK_F1 && vk <= VK_F24) {
        out += 'F';
        out += std::to_string(vk - VK_F1 + 1);
        return true;
    }
    if (vk >= VK_NUMPAD0 && vk <= VK_NUMPAD9) {
        out += "Num";
        out += static_cast<char>('0' + (vk - VK_NUMPAD0));
        return true;
    }
    return false;
}

std::optional<uint32_t> ParseKeyName(std::string_view token) noexcept {
    token = Trim(token);
    if (token.empty()) {
        return std::nullopt;
    }
    for (const KeyName& entry : kNamedKeys) {
        if (EqualsIgnoreCase(token, entry.name)) {
            return entry.vk;
        }
    }
    if (token.size() == 1) {
        const char c = static_cast<char>(ToLowerAscii(token[0]) - 'a' + 'A');
        if (token[0] >= '0' && token[0] <= '9') {
            return static_cast<uint32_t>(token[0]);
        }
        if (ToLowerAscii(token[0]) >= 'a' && ToLowerAscii(token[0]) <= 'z') {
            return static_cast<uint32_t>(c);
        }
    }
    if ((token[0] == 'F' || token[0] == 'f') && token.size() >= 2 && token.size() <= 3) {
        unsigned n = 0;
        const auto [ptr, ec] = std::from_chars(token.data() + 1, token.data() + token.size(), n, 10);
        if (ec == std::errc{} && ptr == token.data() + token.size() && n >= 1 && n <= 24) {
            return static_cast<uint32_t>(VK_F1 + n - 1);
        }
    }
    if (token.size() == 4 && ToLowerAscii(token[0]) == 'n' && ToLowerAscii(token[1]) == 'u' &&
        ToLowerAscii(token[2]) == 'm' && token[3] >= '0' && token[3] <= '9') {
        return static_cast<uint32_t>(VK_NUMPAD0 + (token[3] - '0'));
    }
    if (token.size() > 2 && token[0] == '0' && (token[1] == 'x' || token[1] == 'X')) {
        unsigned n = 0;
        const auto [ptr, ec] = std::from_chars(token.data() + 2, token.data() + token.size(), n, 16);
        if (ec == std::errc{} && ptr == token.data() + token.size() && n >= 1 && n <= 254) {
            return static_cast<uint32_t>(n);
        }
    }
    return std::nullopt;
}

}  // namespace

bool IsRecordAction(HotkeyAction action) noexcept {
    return action == HotkeyAction::RecordRegion ||
           action == HotkeyAction::RecordActiveDisplay ||
           action == HotkeyAction::RecordAllDisplays;
}

const char* HotkeyIniKey(HotkeyAction action) noexcept {
    switch (action) {
    case HotkeyAction::CaptureRegion: return "hotkey_capture_region";
    case HotkeyAction::CaptureActiveDisplay: return "hotkey_capture_active_display";
    case HotkeyAction::CaptureAllDisplays: return "hotkey_capture_all_displays";
    case HotkeyAction::RecordRegion: return "hotkey_record_region";
    case HotkeyAction::RecordActiveDisplay: return "hotkey_record_active_display";
    case HotkeyAction::RecordAllDisplays: return "hotkey_record_all_displays";
    }
    return "";
}

Hotkey DefaultHotkey(HotkeyAction action) noexcept {
    switch (action) {
    case HotkeyAction::CaptureRegion: return {VK_SNAPSHOT, 0};
    case HotkeyAction::CaptureActiveDisplay: return {VK_SNAPSHOT, kModCtrl};
    case HotkeyAction::CaptureAllDisplays: return {VK_SNAPSHOT, kModCtrl | kModShift};
    case HotkeyAction::RecordRegion: return {VK_SNAPSHOT, kModAlt};
    case HotkeyAction::RecordActiveDisplay: return {VK_SNAPSHOT, kModCtrl | kModAlt};
    case HotkeyAction::RecordAllDisplays: return {VK_SNAPSHOT, kModCtrl | kModAlt | kModShift};
    }
    return {};
}

bool IsValidHotkey(const Hotkey& hotkey) noexcept {
    if (hotkey.vk == 0 || hotkey.vk > 254 || (hotkey.mods & ~kModMask) != 0) {
        return false;
    }
    if (hotkey.vk <= VK_XBUTTON2 || IsModifierKey(hotkey.vk)) {
        return false;  // mouse buttons and modifiers
    }
    switch (hotkey.vk) {
    case VK_ESCAPE:
    case VK_CAPITAL:
    case VK_NUMLOCK:
    case VK_PROCESSKEY:
    case VK_PACKET:
    case VK_APPS:
        return false;
    default:
        break;
    }
    if (IsStandaloneKey(hotkey.vk)) {
        return true;
    }
    return (hotkey.mods & (kModCtrl | kModAlt | kModWin)) != 0;
}

std::string FormatHotkey(const Hotkey& hotkey) {
    std::string text;
    if (hotkey.mods & kModCtrl) {
        text += "Ctrl+";
    }
    if (hotkey.mods & kModAlt) {
        text += "Alt+";
    }
    if (hotkey.mods & kModShift) {
        text += "Shift+";
    }
    if (hotkey.mods & kModWin) {
        text += "Win+";
    }
    if (!AppendKeyName(hotkey.vk, text)) {
        char hex[16]{};
        std::to_chars(hex, hex + sizeof(hex) - 1, hotkey.vk, 16);
        text += "0x";
        text += hex;
    }
    return text;
}

std::wstring FormatHotkeyWide(const Hotkey& hotkey) {
    const std::string narrow = FormatHotkey(hotkey);
    return std::wstring(narrow.begin(), narrow.end());
}

std::optional<Hotkey> ParseHotkey(std::string_view text) noexcept {
    text = Trim(text);
    if (text.empty()) {
        return std::nullopt;
    }

    Hotkey result{};
    bool haveKey = false;
    while (!text.empty()) {
        const size_t plus = text.find('+');
        const std::string_view token = Trim(plus == std::string_view::npos ? text : text.substr(0, plus));
        if (plus == std::string_view::npos) {
            text = {};
        } else {
            text.remove_prefix(plus + 1);
        }
        if (token.empty() || haveKey) {
            return std::nullopt;
        }
        if (EqualsIgnoreCase(token, "ctrl") || EqualsIgnoreCase(token, "control")) {
            result.mods |= kModCtrl;
        } else if (EqualsIgnoreCase(token, "alt")) {
            result.mods |= kModAlt;
        } else if (EqualsIgnoreCase(token, "shift")) {
            result.mods |= kModShift;
        } else if (EqualsIgnoreCase(token, "win") || EqualsIgnoreCase(token, "windows")) {
            result.mods |= kModWin;
        } else if (const auto vk = ParseKeyName(token)) {
            result.vk = *vk;
            haveKey = true;
        } else {
            return std::nullopt;
        }
    }
    if (!haveKey) {
        return std::nullopt;
    }
    return result;
}

HotkeySet HotkeySet::Defaults() noexcept {
    HotkeySet set;
    for (int i = 0; i < kHotkeyActionCount; ++i) {
        set.keys[static_cast<size_t>(i)] = DefaultHotkey(HotkeyActionAt(i));
    }
    return set;
}

std::optional<HotkeyAction> HotkeySet::Find(const Hotkey& hotkey) const noexcept {
    if (!hotkey.IsSet()) {
        return std::nullopt;
    }
    for (int i = 0; i < kHotkeyActionCount; ++i) {
        if (keys[static_cast<size_t>(i)] == hotkey) {
            return HotkeyActionAt(i);
        }
    }
    return std::nullopt;
}

std::optional<HotkeyAction> HotkeySet::FindConflict(HotkeyAction except, const Hotkey& hotkey) const noexcept {
    if (!hotkey.IsSet()) {
        return std::nullopt;
    }
    for (int i = 0; i < kHotkeyActionCount; ++i) {
        if (HotkeyActionAt(i) != except && keys[static_cast<size_t>(i)] == hotkey) {
            return HotkeyActionAt(i);
        }
    }
    return std::nullopt;
}

bool HotkeySet::HasDuplicates() const noexcept {
    for (int i = 0; i < kHotkeyActionCount; ++i) {
        if (FindConflict(HotkeyActionAt(i), keys[static_cast<size_t>(i)]).has_value()) {
            return true;
        }
    }
    return false;
}

HotkeyAssignResult TryAssignHotkey(
    HotkeySet& set,
    HotkeyAction action,
    const Hotkey& hotkey,
    HotkeyAction* conflict) noexcept {
    if (!IsValidHotkey(hotkey)) {
        return HotkeyAssignResult::Invalid;
    }
    if (const auto other = set.FindConflict(action, hotkey)) {
        if (conflict) {
            *conflict = *other;
        }
        return HotkeyAssignResult::Duplicate;
    }
    set[action] = hotkey;
    return HotkeyAssignResult::Ok;
}

HotkeySet SanitizeHotkeySet(HotkeySet set) noexcept {
    for (int i = 0; i < kHotkeyActionCount; ++i) {
        const HotkeyAction action = HotkeyActionAt(i);
        if (!IsValidHotkey(set[action])) {
            set[action] = DefaultHotkey(action);
        }
    }
    for (int i = 0; i < kHotkeyActionCount; ++i) {
        const HotkeyAction action = HotkeyActionAt(i);
        for (int j = 0; j < i; ++j) {
            if (set[HotkeyActionAt(j)] == set[action]) {
                set[action] = DefaultHotkey(action);
                break;
            }
        }
    }
    return set.HasDuplicates() ? HotkeySet::Defaults() : set;
}

std::vector<SystemHotkey> SystemHotkeysToRegister(const HotkeySet& set) {
    std::vector<SystemHotkey> result;
    for (int i = 0; i < kHotkeyActionCount; ++i) {
        const HotkeyAction action = HotkeyActionAt(i);
        const Hotkey& hotkey = set[action];
        if (!hotkey.IsSet() || (hotkey.mods & kModMask) == 0) {
            continue;
        }
        uint32_t modifiers = MOD_NOREPEAT;
        if (hotkey.mods & kModCtrl) modifiers |= MOD_CONTROL;
        if (hotkey.mods & kModAlt) modifiers |= MOD_ALT;
        if (hotkey.mods & kModShift) modifiers |= MOD_SHIFT;
        if (hotkey.mods & kModWin) modifiers |= MOD_WIN;
        result.push_back(SystemHotkey{action, modifiers, hotkey.vk});
    }
    return result;
}

bool HotkeyDeduper::Accept(HotkeyAction action, HotkeySource source, uint32_t timeMs) noexcept {
    // Unsigned distance in either direction, so a tick wrap or reordered messages still compare.
    const uint32_t forward = timeMs - timeMs_;
    const uint32_t backward = timeMs_ - timeMs;
    if (seen_ && action == action_ && source != source_ && (forward < kWindowMs || backward < kWindowMs)) {
        return false;
    }
    seen_ = true;
    action_ = action;
    source_ = source;
    timeMs_ = timeMs;
    return true;
}

}  // namespace pellic
