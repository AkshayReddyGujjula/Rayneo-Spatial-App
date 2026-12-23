// imu_bench - cost of the IMU worker per sample, without hardware.
//
// The real ImuSource worker runs against a fake hidapi defined in this file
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

#include <hidapi.h>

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

constexpr double kRateHz = 476.0;
constexpr size_t kReportCount = 1u << 16;  // the synthetic session repeats

std::vector<std::array<uint8_t, 64>> g_reports;
std::atomic<uint64_t> g_delivered{0};
uint64_t g_target = 0;
int g_pending_ack = 0;
bool g_streaming = false;

void put_float(std::array<uint8_t, 64>& report, size_t offset, float value) {
    std::memcpy(report.data() + offset, &value, sizeof(value));
}

// Deterministic noise (an LCG, so every compiler makes the same session).
float noise(uint32_t& state, float amplitude) {
    state = state * 1664525u + 1013904223u;
    return amplitude * (static_cast<float>(state >> 8) / 8388608.0f - 1.0f);
}

// Rest long enough to calibrate, then alternating pans and holds.
void make_reports() {
    g_reports.resize(kReportCount);
    uint32_t seed = 12345u;
    for (size_t i = 0; i < kReportCount; ++i) {
        std::array<uint8_t, 64>& r = g_reports[i];
        r.fill(0);
        r[0] = 0x99;
        r[1] = 0x65;
        r[2] = gt::kBoardGt;
        const double t = static_cast<double>(i) / kRateHz;
        float pan = 0.0f;
        if (t > 12.0) {
            const double phase = std::fmod(t - 12.0, 8.0);
            if (phase < 1.0) {
                pan = 30.0f;
            } else if (phase >= 4.0 && phase < 5.0) {
                pan = -30.0f;
            }
        }
        put_float(r, 4, noise(seed, 0.03f));
        put_float(r, 8, noise(seed, 0.03f));
        put_float(r, 12, 9.81f + noise(seed, 0.03f));
        put_float(r, 16, 0.2f + noise(seed, 0.5f));
        put_float(r, 20, -0.3f + noise(seed, 0.5f));
        put_float(r, 24, 0.1f + pan + noise(seed, 0.5f));
        put_float(r, 28, 39.5f + noise(seed, 0.1f));
        put_float(r, 32, 11.0f + noise(seed, 0.4f));
        put_float(r, 36, 22.0f + noise(seed, 0.4f));
        put_float(r, 52, -41.0f + noise(seed, 0.4f));
    }
}

const std::array<uint8_t, 64>& report_at(uint64_t index) {
    // The device tick is monotonic across repeats of the synthetic session.
    std::array<uint8_t, 64>& r = g_reports[index % kReportCount];
    const uint32_t tick = static_cast<uint32_t>(static_cast<double>(index) * 10000.0 / kRateHz);
    std::memcpy(r.data() + 40, &tick, sizeof(tick));
    return r;
}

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

// ---- fake hidapi: the calls gt_hid.cpp and imu_source.cpp make -------------
extern "C" {

int HID_API_EXPORT HID_API_CALL hid_init(void) {
    return 0;
}
int HID_API_EXPORT HID_API_CALL hid_exit(void) {
    return 0;
}
hid_device_info HID_API_EXPORT* HID_API_CALL hid_enumerate(unsigned short, unsigned short) {
    static char path[] = "fake";
    static hid_device_info info;
    info.path = path;
    info.usage_page = 0xFF00;
    info.usage = 1;
    return &info;
}
void HID_API_EXPORT HID_API_CALL hid_free_enumeration(hid_device_info*) {}
HID_API_EXPORT hid_device* HID_API_CALL hid_open_path(const char*) {
    static int device = 0;
    return reinterpret_cast<hid_device*>(&device);
}
void HID_API_EXPORT HID_API_CALL hid_close(hid_device*) {}
int HID_API_EXPORT HID_API_CALL hid_write(hid_device*, const unsigned char* data, size_t length) {
    g_pending_ack = data[2];
    return static_cast<int>(length);
}
int HID_API_EXPORT HID_API_CALL hid_read_timeout(hid_device*, unsigned char* data, size_t length, int) {
    if (g_pending_ack != 0) {
        std::memset(data, 0, length);
        data[0] = 0x99;
        data[1] = 0xc8;
        data[8] = static_cast<unsigned char>(g_pending_ack);
        g_streaming = g_pending_ack == gt::kCmdStreamOn;
        g_pending_ack = 0;
        return 64;
    }
    const uint64_t index = g_delivered.load(std::memory_order_relaxed);
    if (!g_streaming || index >= g_target) {
        std::this_thread::sleep_for(std::chrono::milliseconds(1));
        return 0;
    }
    std::memcpy(data, report_at(index).data(), 64);
    g_delivered.store(index + 1, std::memory_order_release);
    return 64;
}

}  // extern "C"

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
