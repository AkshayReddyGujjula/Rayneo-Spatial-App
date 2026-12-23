#include "app_shell/refresh_setup.h"

#include <shellapi.h>

#include <cwchar>

namespace gt {

bool run_refresh_helper_mode(int& exit_code) {
    int argc = 0;
    LPWSTR* argv = CommandLineToArgvW(GetCommandLineW(), &argc);
    if (argv == nullptr) {
        return false;
    }
    const bool enable = argc == 2 && std::wcscmp(argv[1], kRegisterVdd120Switch) == 0;
    const bool disable = argc == 2 && std::wcscmp(argv[1], kUnregisterVdd120Switch) == 0;
    LocalFree(argv);
    if (!enable && !disable) {
        return false;
    }
    const CustomModeOps ops = win32_custom_mode_ops();
    exit_code = static_cast<int>(enable ? register_custom_mode(ops, kExact120Mode)
                                        : unregister_custom_mode(ops, kExact120Mode));
    return true;
}

HelperLaunch launch_refresh_helper(HWND owner, bool enable, HANDLE& process) {
    process = nullptr;
    wchar_t self[MAX_PATH]{};
    const DWORD length = GetModuleFileNameW(nullptr, self, MAX_PATH);
    if (length == 0 || length >= MAX_PATH) {
        return HelperLaunch::Failed;
    }
    SHELLEXECUTEINFOW info{};
    info.cbSize = sizeof(info);
    info.fMask = SEE_MASK_NOCLOSEPROCESS;
    info.hwnd = owner;
    info.lpVerb = L"runas";
    info.lpFile = self;
    info.lpParameters = enable ? kRegisterVdd120Switch : kUnregisterVdd120Switch;
    info.nShow = SW_HIDE;
    if (!ShellExecuteExW(&info)) {
        return GetLastError() == ERROR_CANCELLED ? HelperLaunch::Declined : HelperLaunch::Failed;
    }
    process = info.hProcess;
    return process != nullptr ? HelperLaunch::Started : HelperLaunch::Failed;
}

}  // namespace gt
