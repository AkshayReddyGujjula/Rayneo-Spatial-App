// What the controller's periodic work costs: each status collector timed on
// its own, against a synthetic session folder. Informational, not a test.
//
//   shell_bench [--calls N]
//
// Prints microseconds, heap allocations and bytes per call, and one
// "@@bench {json}" line per row.

#include "app_shell/app_state.h"
#include "app_shell/diagnostics.h"
#include "app_shell/paths.h"

#include <windows.h>

#include <chrono>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <filesystem>
#include <fstream>
#include <functional>
#include <new>
#include <string>

namespace {
unsigned long long g_allocations = 0;
unsigned long long g_allocated_bytes = 0;
}  // namespace

// Single-threaded tool: plain counters are enough.
void* operator new(size_t size) {
    ++g_allocations;
    g_allocated_bytes += size;
    if (void* block = std::malloc(size != 0 ? size : 1)) {
        return block;
    }
    throw std::bad_alloc();
}
void operator delete(void* block) noexcept { std::free(block); }
void operator delete(void* block, size_t) noexcept { std::free(block); }

namespace {

void measure(const char* job, int calls, const std::function<void()>& work) {
    work();  // first call: lazy loading, file cache
    const unsigned long long allocations = g_allocations;
    const unsigned long long bytes = g_allocated_bytes;
    const auto t0 = std::chrono::steady_clock::now();
    for (int i = 0; i < calls; ++i) {
        work();
    }
    const double us =
        std::chrono::duration<double, std::micro>(std::chrono::steady_clock::now() - t0).count() / calls;
    const double allocs = static_cast<double>(g_allocations - allocations) / calls;
    const double kib = static_cast<double>(g_allocated_bytes - bytes) / calls / 1024.0;
    std::printf("  %-34s %10.1f us  %8.0f allocations  %9.1f KiB\n", job, us, allocs, kib);
    std::printf("@@bench {\"bench\":\"controller_poll\",\"job\":\"%s\",\"us\":%.2f,\"allocations\":%.0f,"
                "\"kib\":%.1f}\n",
                job, us, allocs, kib);
}

}  // namespace

int main(int argc, char** argv) {
    int calls = 200;
    for (int i = 1; i + 1 < argc; ++i) {
        if (std::strcmp(argv[i], "--calls") == 0) {
            calls = std::max(1, std::atoi(argv[i + 1]));
        }
    }
    const std::filesystem::path dir =
        std::filesystem::temp_directory_path() / ("rayneo_shell_bench_" + std::to_string(GetCurrentProcessId()));
    std::filesystem::create_directories(dir);
    gt::AppState state;
    gt::Paths& paths = state.paths;
    paths.root = dir;
    paths.telemetry_log = dir / "telemetry.csv";
    paths.engine_log = dir / "engine.log";
    paths.engine_status = dir / "engine-status.txt";
    paths.layout_path = dir / "layout.json";
    paths.calibration_path = dir / "orientation.json";
    {
        std::ofstream csv(paths.telemetry_log, std::ios::binary);
        csv << "elapsed_s,tick_100us,gx_raw,gy_raw,gz_raw,bias_x,bias_y,bias_z,view_yaw_deg,view_pitch_deg,"
               "view_roll_deg,still,rest,adapt_state,corrected_rate_degs,stillness_degs,accel_dev_mps2,"
               "escape_rollbacks\n";
        for (int row = 0; row < 40000; ++row) {
            csv << row / 60.0 << ',' << row * 166 << ",0.1234,-0.2345,0.3456,0.1000,-0.2000,0.3000,"
                << (row % 900) / 10.0 << ",3.1200,-0.4100,1,1,1,0.1200,0.7500,0.0400,0\n";
        }
        std::ofstream log(paths.engine_log, std::ios::binary);
        for (int row = 0; row < 2000; ++row) {
            log << "[engine] 119.9 fps, 3 screens, capture DXGI, line " << row << "\r\n";
        }
        std::ofstream calibration(paths.calibration_path, std::ios::binary);
        calibration << "{\"version\":1,\"sensor_to_head\":[1,0,0,0,1,0,0,0,1]}";
        std::string error;
        gt::save_layout(paths.layout_path.string(), gt::preset_layout(gt::LayoutPreset::TripleArc), error);
    }
    std::printf("shell_bench: controller status collectors, %d calls each\n", calls);
    gt::DiagnosticsReport& report = state.diagnostics;
    measure("poll_engine_idle", calls, [&] { gt::poll_engine(state); });
    measure("display_and_vdd", calls, [&] { gt::collect_display_and_vdd(report); });
    measure("hid_enumerate", calls, [&] { gt::collect_hid(report); });
    measure("calibration_file", calls, [&] { gt::collect_calibration(paths, report); });
    measure("layout_file", calls, [&] { gt::collect_layout_file(paths, report); });
    measure("telemetry_tail", calls, [&] { gt::collect_telemetry(paths, report); });
    measure("engine_log_tail", calls, [&] { gt::collect_engine_log(paths, report); });
    std::printf("  telemetry %s, log tail %zu chars, layout %s, calibration %s\n",
                report.telemetry_present ? "read" : "MISSING", report.engine_log_tail.size(),
                report.layout_ok ? "ok" : "BAD", report.calibration_valid ? "ok" : "BAD");
    gt::shutdown_hid();
    std::error_code ignored;
    std::filesystem::remove_all(dir, ignored);
    return report.telemetry_present && report.layout_ok && report.calibration_valid ? 0 : 1;
}
