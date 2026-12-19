#include "core/file_drop.h"

#include <shlobj.h>

#include <cstring>

namespace pellic {

UniqueHGlobal CreateFileDrop(std::span<const std::wstring> paths) {
    size_t chars = 1;  // Extra null after the last null-terminated path.
    for (const auto& path : paths) {
        if (!path.empty()) {
            chars += path.size() + 1;
        }
    }
    if (chars == 1) {
        return {};
    }

    UniqueHGlobal mem(::GlobalAlloc(GHND, sizeof(DROPFILES) + chars * sizeof(wchar_t)));
    if (!mem) {
        return {};
    }
    auto* drop = static_cast<DROPFILES*>(::GlobalLock(mem.get()));
    if (!drop) {
        return {};
    }
    drop->pFiles = sizeof(DROPFILES);
    drop->fWide = TRUE;
    auto* dst = reinterpret_cast<wchar_t*>(drop + 1);
    for (const auto& path : paths) {
        if (!path.empty()) {
            std::memcpy(dst, path.c_str(), (path.size() + 1) * sizeof(wchar_t));
            dst += path.size() + 1;
        }
    }
    *dst = L'\0';
    ::GlobalUnlock(mem.get());
    return mem;
}

}  // namespace pellic
