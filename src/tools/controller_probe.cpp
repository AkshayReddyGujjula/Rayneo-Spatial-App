// What the running controller costs: CPU time and memory with its window
// shown and hidden. Informational, not a test.
//
//   controller_probe "<path to RayNeo Spatial.exe>" [--seconds N] [--engine DIR]
//   controller_probe --pid N [--seconds N]     any running process, once
//
// Starts that controller (close a running one first), measures it, and ends
// it. --engine DIR stands in for a running engine without glasses: it owns
// the engine's window class, answers the controller's queries, and appends
// rows to DIR/telemetry.csv (the controller's logs folder; use a copy of the
// app, not the real one). Prints "@@bench {json}" lines. CPU time comes from
// the process's cycle counter: Windows' own CPU times advance in 15.6 ms ticks
// and miss a thread that sleeps between them. Wine has no such counter: there,
// read /proc/<pid>/stat instead.

#include "app/engine_protocol.h"

#include <windows.h>

#include <intrin.h>
#include <psapi.h>
#include <shellapi.h>

#include <algorithm>
#include <cstdio>
#include <cstdlib>
#include <cwchar>
#include <filesystem>
#include <fstream>
#include <string>

namespace {

constexpr wchar_t kControllerClass[] = L"RayNeoSpatialController";

struct Usage {
    double cpu_ms = 0.0;
    double private_mib = 0.0;
    double working_mib = 0.0;
};

// Cycles per millisecond of the counter QueryProcessCycleTime reports in.
double cycles_per_ms() {
    static const double rate = [] {
        LARGE_INTEGER frequency{}, start{}, end{};
        QueryPerformanceFrequency(&frequency);
        QueryPerformanceCounter(&start);
        const unsigned long long cycles = __rdtsc();
        Sleep(200);
        const unsigned long long cycles_end = __rdtsc();
        QueryPerformanceCounter(&end);
        return static_cast<double>(cycles_end - cycles) * static_cast<double>(frequency.QuadPart) /
               (static_cast<double>(end.QuadPart - start.QuadPart) * 1000.0);
    }();
    return rate;
}

Usage usage_of(HANDLE process) {
    Usage usage;
    ULONG64 cycles = 0;
    if (QueryProcessCycleTime(process, &cycles)) {
        usage.cpu_ms = static_cast<double>(cycles) / cycles_per_ms();
    }
    PROCESS_MEMORY_COUNTERS_EX memory{};
    memory.cb = sizeof(memory);
    if (GetProcessMemoryInfo(process, reinterpret_cast<PROCESS_MEMORY_COUNTERS*>(&memory), sizeof(memory))) {
        usage.private_mib = static_cast<double>(memory.PrivateUsage) / 1048576.0;
        usage.working_mib = static_cast<double>(memory.WorkingSetSize) / 1048576.0;
    }
    return usage;
}

struct FakeEngine {
    HWND window = nullptr;
    std::filesystem::path csv;
    int rows = 0;
};

LRESULT CALLBACK engine_proc(HWND hwnd, UINT message, WPARAM wparam, LPARAM lparam) {
    if (message == static_cast<UINT>(gt::kEngineMessageQuery)) {
        return static_cast<LRESULT>(gt::kEngineFlagYawTracking | gt::kEngineFlagPitchTracking);
    }
    return DefWindowProcW(hwnd, message, wparam, lparam);
}

void append_telemetry(FakeEngine& engine) {
    std::ofstream out(engine.csv, std::ios::binary | std::ios::app);
    if (engine.rows == 0) {
        out << "elapsed_s,tick_100us,gx_raw,gy_raw,gz_raw,bias_x,bias_y,bias_z,view_yaw_deg,view_pitch_deg,"
               "view_roll_deg,still,rest,adapt_state,corrected_rate_degs,stillness_degs,accel_dev_mps2,"
               "escape_rollbacks\n";
    }
    const int batch = engine.rows == 0 ? 2000 : 15;
    for (int i = 0; i < batch; ++i, ++engine.rows) {
        out << engine.rows / 60.0 << ',' << engine.rows * 166 << ",0.1234,-0.2345,0.3456,0.1000,-0.2000,0.3000,"
            << (engine.rows % 900) / 10.0 << ",3.1200,-0.4100,1,1,1,0.1200,0.7500,0.0400,0\n";
    }
}

// Pumps messages (the fake engine must answer) for a while.
void run_for(double seconds, FakeEngine& engine) {
    const ULONGLONG end = GetTickCount64() + static_cast<ULONGLONG>(seconds * 1000.0);
    ULONGLONG next_rows = 0;
    while (GetTickCount64() < end) {
        MSG message;
        while (PeekMessageW(&message, nullptr, 0, 0, PM_REMOVE)) {
            DispatchMessageW(&message);
        }
        if (engine.window != nullptr && GetTickCount64() >= next_rows) {
            append_telemetry(engine);
            next_rows = GetTickCount64() + 250;
        }
        MsgWaitForMultipleObjects(0, nullptr, FALSE, 50, QS_ALLINPUT);
    }
}

int measure_process(DWORD pid, double seconds) {
    const HANDLE process = OpenProcess(PROCESS_QUERY_LIMITED_INFORMATION | PROCESS_VM_READ, FALSE, pid);
    if (process == nullptr) {
        std::printf("controller_probe: could not open process %lu (error %lu)\n", pid, GetLastError());
        return 1;
    }
    const Usage before = usage_of(process);
    const ULONGLONG t0 = GetTickCount64();
    Sleep(static_cast<DWORD>(seconds * 1000.0));
    const Usage after = usage_of(process);
    std::printf("@@bench {\"bench\":\"process\",\"cpu_ms_per_s\":%.3f,\"private_mib\":%.1f,"
                "\"working_set_mib\":%.1f}\n",
                (after.cpu_ms - before.cpu_ms) * 1000.0 / static_cast<double>(GetTickCount64() - t0),
                after.private_mib, after.working_mib);
    CloseHandle(process);
    return 0;
}

}  // namespace

int main() {
    int argc = 0;
    LPWSTR* argv = CommandLineToArgvW(GetCommandLineW(), &argc);
    if (argv == nullptr || argc < 2) {
        std::printf("usage: controller_probe \"RayNeo Spatial.exe\" [--seconds N] [--engine DIR]\n");
        return 2;
    }
    double seconds = 20.0;
    DWORD pid = 0;
    FakeEngine engine;
    for (int i = 1; i + 1 < argc; ++i) {
        if (std::wcscmp(argv[i], L"--seconds") == 0) {
            seconds = std::max(1.0, _wtof(argv[i + 1]));
        } else if (std::wcscmp(argv[i], L"--pid") == 0) {
            pid = static_cast<DWORD>(_wtoi(argv[i + 1]));
        } else if (std::wcscmp(argv[i], L"--engine") == 0) {
            engine.csv = std::filesystem::path(argv[i + 1]) / "telemetry.csv";
        }
    }
    if (pid != 0) {
        LocalFree(argv);
        return measure_process(pid, seconds);
    }
    if (FindWindowW(kControllerClass, nullptr) != nullptr ||
        FindWindowW(gt::kEngineWindowClass, nullptr) != nullptr) {
        std::printf("controller_probe: a controller or engine is already running; close it first\n");
        return 2;
    }
    if (!engine.csv.empty()) {
        std::filesystem::create_directories(engine.csv.parent_path());
        std::filesystem::remove(engine.csv);
        WNDCLASSW window_class{};
        window_class.lpfnWndProc = engine_proc;
        window_class.hInstance = GetModuleHandleW(nullptr);
        window_class.lpszClassName = gt::kEngineWindowClass;
        RegisterClassW(&window_class);
        engine.window = CreateWindowExW(0, gt::kEngineWindowClass, L"probe", WS_POPUP, 0, 0, 1, 1, nullptr, nullptr,
                                        window_class.hInstance, nullptr);
    }
    std::wstring command = L"\"" + std::wstring(argv[1]) + L"\"";
    STARTUPINFOW startup{};
    startup.cb = sizeof(startup);
    PROCESS_INFORMATION process{};
    if (!CreateProcessW(nullptr, command.data(), nullptr, nullptr, FALSE, 0, nullptr, nullptr, &startup, &process)) {
        std::printf("controller_probe: could not start the controller (error %lu)\n", GetLastError());
        return 1;
    }
    HWND window = nullptr;
    for (int i = 0; i < 100 && window == nullptr; ++i) {
        run_for(0.1, engine);
        window = FindWindowW(kControllerClass, nullptr);
    }
    int result = 1;
    if (window != nullptr) {
        result = 0;
        run_for(4.0, engine);  // start-up work and entrance animations
        RECT client{};
        GetClientRect(window, &client);
        std::printf("controller_probe: client %ldx%ld, %s, %.0f s per state\n", client.right, client.bottom,
                    engine.window != nullptr ? "stand-in engine running" : "no engine", seconds);
        const auto measure = [&](const char* job) {
            std::printf("  measuring %s\n", job);
            std::fflush(stdout);
            const Usage before = usage_of(process.hProcess);
            const ULONGLONG t0 = GetTickCount64();
            run_for(seconds, engine);
            const Usage after = usage_of(process.hProcess);
            const double per_minute = (after.cpu_ms - before.cpu_ms) * 60000.0 / static_cast<double>(GetTickCount64() - t0);
            std::printf("  %-16s %8.1f ms CPU per minute, private %6.1f MiB, working set %6.1f MiB\n", job, per_minute,
                        after.private_mib, after.working_mib);
            std::printf("@@bench {\"bench\":\"controller_process\",\"job\":\"%s\",\"engine\":%s,"
                        "\"cpu_ms_per_min\":%.1f,\"private_mib\":%.1f,\"working_set_mib\":%.1f}\n",
                        job, engine.window != nullptr ? "true" : "false", per_minute, after.private_mib,
                        after.working_mib);
            std::fflush(stdout);
            run_for(1.0, engine);
        };
        measure("shown");
        ShowWindow(window, SW_HIDE);
        run_for(2.0, engine);
        measure("hidden");
        ShowWindow(window, SW_SHOW);
        run_for(2.0, engine);
        measure("shown_again");
    } else {
        std::printf("controller_probe: the controller window did not appear\n");
    }
    TerminateProcess(process.hProcess, 0);
    CloseHandle(process.hThread);
    CloseHandle(process.hProcess);
    LocalFree(argv);
    return result;
}
