#pragma once

#include "vdd/custom_mode.h"

#include <windows.h>

namespace gt {

// Fixed switches of the one-shot elevated helper (this executable, started
// through the "runas" verb). It takes no other input.
inline constexpr const wchar_t* kRegisterVdd120Switch = L"--register-vdd-120";
inline constexpr const wchar_t* kUnregisterVdd120Switch = L"--unregister-vdd-120";

// Entry point of that helper: true when the command line is one of the two
// switches; exit_code then holds the CustomModeResult.
bool run_refresh_helper_mode(int& exit_code);

// Starts the helper; Windows shows its permission prompt and this returns once
// it is answered. The caller owns `process` and waits for its exit code.
enum class HelperLaunch { Started, Declined, Failed };
HelperLaunch launch_refresh_helper(HWND owner, bool enable, HANDLE& process);

}  // namespace gt
