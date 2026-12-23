#include "app_shell/process_power.h"

#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <windows.h>

namespace gt {
namespace {

// SetProcessInformation / GetProcessInformation exist since Windows 8 and the
// power-throttling class since Windows 10 1709; older systems just fail the
// call. Looked up at run time so the controller still starts there.
template <typename Function>
Function kernel32_function(const char* name) {
    const HMODULE module = GetModuleHandleW(L"kernel32.dll");
    return module == nullptr ? nullptr
                             : reinterpret_cast<Function>(reinterpret_cast<void*>(GetProcAddress(module, name)));
}

}  // namespace

bool set_process_eco(bool on) {
    using Set = BOOL(WINAPI*)(HANDLE, PROCESS_INFORMATION_CLASS, LPVOID, DWORD);
    static const Set set = kernel32_function<Set>("SetProcessInformation");
    if (set == nullptr) {
        return false;
    }
    PROCESS_POWER_THROTTLING_STATE state{};
    state.Version = PROCESS_POWER_THROTTLING_CURRENT_VERSION;
    state.ControlMask = on ? PROCESS_POWER_THROTTLING_EXECUTION_SPEED : 0;
    state.StateMask = state.ControlMask;
    return set(GetCurrentProcess(), ProcessPowerThrottling, &state, sizeof(state)) != FALSE;
}

bool process_is_eco() {
    using Get = BOOL(WINAPI*)(HANDLE, PROCESS_INFORMATION_CLASS, LPVOID, DWORD);
    static const Get get = kernel32_function<Get>("GetProcessInformation");
    PROCESS_POWER_THROTTLING_STATE state{};
    state.Version = PROCESS_POWER_THROTTLING_CURRENT_VERSION;
    return get != nullptr && get(GetCurrentProcess(), ProcessPowerThrottling, &state, sizeof(state)) != FALSE &&
           (state.ControlMask & state.StateMask & PROCESS_POWER_THROTTLING_EXECUTION_SPEED) != 0;
}

}  // namespace gt
