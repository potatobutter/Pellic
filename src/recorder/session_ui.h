#pragma once

#include <windows.h>

#include <string_view>

#include "core/record_args.h"

namespace pellic {

// Exit codes of the recorder process.
inline constexpr int kRecordExitSaved = 0;
inline constexpr int kRecordExitFailed = 1;
inline constexpr int kRecordExitCancelled = 2;
inline constexpr int kRecordExitTimedOut = 3;

// Runs one recording session in this (short-lived) process: the dashed selection frame, the
// control bar, the capture engine. Returns when the session ends; the value is the process exit
// code. The saved file's path is sent to args.ownerHwnd with WM_COPYDATA before returning.
int RunRecordSession(HINSTANCE hInst, const RecordSessionArgs& args);

// `--video-thumb=<token>`: writes a poster frame of a video as a JPEG and returns 0 on success.
int RunVideoThumbHelper(std::wstring_view token);

}  // namespace pellic
