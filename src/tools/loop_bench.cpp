// Measures the engine's periodic background work: what each job costs when the
// render thread does it inline (as it used to), and what the render thread
// pays now that the housekeeping thread does it. Prints one line per job and a
// machine-readable `@@bench {...}` line. Informational: no pass/fail.
#include "app/housekeeping.h"
#include "vdd/display_config.h"

#include <windows.h>

#include <algorithm>
#include <chrono>
#include <cstdio>
#include <cstdlib>
#include <filesystem>
#include <fstream>
#include <functional>
#include <string>
#include <vector>

namespace {

using Clock = std::chrono::steady_clock;

void report(const char* name, std::vector<double> us) {
    std::sort(us.begin(), us.end());
    double sum = 0.0;
    for (const double value : us) sum += value;
    const double mean = sum / static_cast<double>(us.size());
    const double p50 = us[us.size() / 2];
    const double p99 = us[(us.size() * 99) / 100];
    std::printf("  %-34s mean %9.2f us  p50 %9.2f  p99 %9.2f  max %9.2f\n", name, mean, p50, p99,
                us.back());
    std::printf("@@bench {\"bench\":\"loop\",\"job\":\"%s\",\"mean_us\":%.3f,\"p50_us\":%.3f,"
                "\"p99_us\":%.3f,\"max_us\":%.3f,\"samples\":%zu}\n",
                name, mean, p50, p99, us.back(), us.size());
}

void measure(const char* name, int samples, const std::function<void()>& job) {
    job();  // warm caches: the first call loads DLLs and creates files
    std::vector<double> us;
    us.reserve(static_cast<size_t>(samples));
    for (int i = 0; i < samples; ++i) {
        const auto begin = Clock::now();
        job();
        us.push_back(std::chrono::duration<double, std::micro>(Clock::now() - begin).count());
        // Spaced out like the real thing, so the CPU is not kept boosted.
        Sleep(5);
    }
    report(name, std::move(us));
}

}  // namespace

int main(int argc, char** argv) {
    const int samples = argc > 1 ? std::max(10, std::atoi(argv[1])) : 300;
    const std::filesystem::path dir =
        std::filesystem::temp_directory_path() /
        ("rayneo_loop_bench_" + std::to_string(GetCurrentProcessId()));
    std::filesystem::create_directories(dir);
    const std::filesystem::path status = dir / "engine-status.txt";
    const std::filesystem::path layout = dir / "layout.json";
    { std::ofstream(layout) << "{}"; }
    const std::string text(420, 'x');  // the size of a real status report
    const std::string row(180, '1');   // the size of a real diagnostics row

    const auto write_status = [&] {
        std::filesystem::path temporary = status;
        temporary += ".tmp";
        std::ofstream output(temporary, std::ios::out | std::ios::trunc);
        output << text;
        output.close();
        MoveFileExW(temporary.c_str(), status.c_str(), MOVEFILE_REPLACE_EXISTING);
    };
    const auto check_layout = [&] {
        std::error_code error;
        (void)std::filesystem::last_write_time(layout, error);
    };
    const auto check_window = [] {
        (void)gt::live_device_identities();
        EnumDisplayMonitors(
            nullptr, nullptr, [](HMONITOR, HDC, LPRECT, LPARAM) -> BOOL { return TRUE; }, 0);
    };
    const auto sweep = [] { (void)gt::dismiss_taskbar_autohide_notices(); };

    std::printf("loop_bench: %d samples per job\n inline on the render thread (before)\n", samples);
    measure("status file write (1/s)", samples, write_status);
    measure("window-on-display check (2/s)", samples, check_window);
    measure("display signature (up to 2/s)", samples, [] { (void)gt::active_display_signature(); });
    measure("taskbar notice sweep (2/s)", samples, sweep);
    measure("layout file check (2/s)", samples, check_layout);
    std::ofstream diagnostics(dir / "before.csv", std::ios::app);
    measure("diagnostics flush (1/s)", samples, [&] {
        for (int i = 0; i < 120; ++i) diagnostics << row;
        diagnostics.flush();
    });
    diagnostics.close();

    std::printf(" on the render thread now (after)\n");
    {
        gt::Housekeeper housekeeper;
        housekeeper.open_log(dir / "after.csv", "header\n");
        housekeeper.start(
            [&] {
                check_window();
                sweep();
                check_layout();
            },
            0.5);
        measure("queue a status write (1/s)", samples, [&] { housekeeper.post(write_status); });
        measure("queue a diagnostics row (1/frame)", samples, [&] { housekeeper.append_log(row); });
    }
    std::error_code error;
    std::filesystem::remove_all(dir, error);
    return 0;
}
