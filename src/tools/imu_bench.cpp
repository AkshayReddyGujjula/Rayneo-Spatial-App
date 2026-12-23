// imu_bench - cost of the IMU worker per sample, without hardware.
//
// The real ImuSource worker runs against the fake hidapi of fake_hid.h
// (this executable never touches a USB device): it answers the stream-on
// handshake and then delivers synthetic 99 65 reports with no waiting, so the
// wall time divided by the sample count is the CPU the thread spends per
// report. What a paced stream adds on real hardware (the HID read's own kernel
// time and the wake-up) is not visible here.
//
//   imu_bench [--samples N] [--raw-log FILE] [--mag]
//
// Prints ns/sample for the whole worker loop and for its stages, plus a hash
// of the published pose and telemetry so two builds can be compared.

#include "imu/gt_protocol.h"
#include "imu/imu_source.h"
#include "imu/pose_estimator.h"
#include "tools/fake_hid.h"

#include <array>
#include <atomic>
#include <chrono>
#include <cmath>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <string>
#include <thread>
#include <vector>

namespace {

double seconds_since(std::chrono::steady_clock::time_point start) {
    return std::chrono::duration<double>(std::chrono::steady_clock::now() - start).count();
}

// One readable line and one machine-readable line for the CI artifact.
void print_stage(const char* name, double seconds, uint64_t count) {
    const double ns = seconds * 1e9 / static_cast<double>(count);
    const double percent = ns * kRateHz / 1e7;
    std::printf("  %-34s %8.1f ns/sample   %.4f %% of one core at %.0f Hz\n", name, ns, percent, kRateHz);
    std::printf("@@bench {\"bench\":\"imu\",\"job\":\"%s\",\"ns_per_sample\":%.1f,\"core_pct_at_476hz\":%.5f}\n", name,
                ns, percent);
}

uint64_t fnv(uint64_t hash, const void* data, size_t size) {
    const auto* bytes = static_cast<const uint8_t*>(data);
    for (size_t i = 0; i < size; ++i) {
        hash = (hash ^ bytes[i]) * 1099511628211ull;
    }
    return hash;
}

}  // namespace

int main(int argc, char** argv) {
    uint64_t samples = 2000000;
    std::string raw_log;
    bool mag = false;
    for (int i = 1; i < argc; ++i) {
        const std::string arg = argv[i];
        if (arg == "--samples" && i + 1 < argc) {
            samples = std::strtoull(argv[++i], nullptr, 10);
        } else if (arg == "--raw-log" && i + 1 < argc) {
            raw_log = argv[++i];
        } else if (arg == "--mag") {
            mag = true;
        } else {
            std::printf("usage: imu_bench [--samples N] [--raw-log FILE] [--mag]\n");
            return 2;
        }
    }
    make_reports();
    gt::MagCalibration calibration;
    if (mag) {
        calibration.valid = true;
        calibration.field_ut = 51.0f;
    }
    std::printf("imu_bench: %llu samples, raw log %s, heading lock %s\n", static_cast<unsigned long long>(samples),
                raw_log.empty() ? "off" : raw_log.c_str(), mag ? "on" : "off");

    // Stages, single-threaded.
    {
        const auto t0 = std::chrono::steady_clock::now();
        unsigned decoded = 0;
        for (uint64_t i = 0; i < samples; ++i) {
            decoded += gt::decode_report(report_at(i).data(), 64).kind == gt::ReportKind::Imu ? 1u : 0u;
        }
        print_stage("decode_report", seconds_since(t0), samples);
        if (decoded != samples) {
            std::printf("  [FAIL] only %u reports decoded\n", decoded);
            return 1;
        }
    }
    {
        std::vector<gt::ImuSample> decoded(kReportCount);
        gt::PoseEstimator estimator;
        gt::PoseEstimator::Config config;
        config.mag_calibration = calibration;
        estimator.configure(config);
        double seconds = 0.0;
        uint64_t hash = 14695981039346656037ull;
        for (uint64_t done = 0; done < samples;) {
            const size_t count = static_cast<size_t>(samples - done < kReportCount ? samples - done : kReportCount);
            for (size_t i = 0; i < count; ++i) {
                decoded[i] = gt::decode_report(report_at(done + i).data(), 64).imu;
            }
            const auto t0 = std::chrono::steady_clock::now();
            for (size_t i = 0; i < count; ++i) {
                estimator.add_sample(decoded[i]);
            }
            seconds += seconds_since(t0);
            const gt::Quat q = estimator.quat();
            hash = fnv(hash, &q, sizeof(q));
            done += count;
        }
        print_stage("PoseEstimator::add_sample", seconds, samples);
        std::printf("  estimator pose hash %016llx\n", static_cast<unsigned long long>(hash));
    }

    // The whole worker loop, twice: without and with the raw sample log.
    for (int pass = 0; pass < (raw_log.empty() ? 1 : 2); ++pass) {
        g_delivered = 0;
        g_target = samples;
        gt::ImuSource source;
        source.set_mag_calibration(calibration);
        source.set_sensor_to_head({1.0f, 0.0f, 0.0f, 0.0f, 1.0f, 0.0f, 0.0f, 0.0f, 1.0f});
        if (pass == 1) {
            source.set_raw_log_path(raw_log);
        }
        const auto t0 = std::chrono::steady_clock::now();
        source.start();
        while (g_delivered.load(std::memory_order_acquire) < samples) {
            std::this_thread::sleep_for(std::chrono::milliseconds(1));
        }
        const double seconds = seconds_since(t0);
        // The last sample is still being published for a moment.
        std::this_thread::sleep_for(std::chrono::milliseconds(20));
        uint64_t hash = 14695981039346656037ull;
        const gt::Quat q = source.orientation();
        const gt::Vec3 bias = source.gyro_bias_degs();
        const float extra[] = {source.stillness_degs(), source.accel_dev_mps2(), source.corrected_rate_degs(),
                               source.mag_error_deg(), source.mag_field_ut(), source.temperature_c()};
        hash = fnv(hash, &q, sizeof(q));
        hash = fnv(hash, &bias, sizeof(bias));
        hash = fnv(hash, extra, sizeof(extra));
        print_stage(pass == 0 ? "worker loop, no raw log" : "worker loop, raw log on", seconds, samples);
        std::printf("  published pose + telemetry hash %016llx  (pose %d, status \"%s\")\n",
                    static_cast<unsigned long long>(hash), source.has_pose() ? 1 : 0, source.status().c_str());
        source.stop();
    }
    return 0;
}
