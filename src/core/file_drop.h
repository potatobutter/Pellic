#pragma once

#include <span>
#include <string>

#include "util/win_utils.h"

namespace pellic {

// A movable CF_HDROP block for the clipboard or an OLE data object.
UniqueHGlobal CreateFileDrop(std::span<const std::wstring> paths);

}  // namespace pellic
