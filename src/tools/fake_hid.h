#pragma once

// A RayNeo sensor for programs without one: a fake hidapi that answers the
// stream-on handshake and delivers a synthetic, deterministic session of 99 65
// reports, up to report number g_target. Include it in exactly one source file
// of a program that does not link hidapi (imu_bench, imu_start_selftest).

#include "imu/gt_protocol.h"

#include <hidapi.h>

#include <array>
#include <atomic>
#include <chrono>
#include <cmath>
#include <cstdint>
#include <cstring>
#include <thread>
#include <vector>

namespace {

constexpr double kRateHz = 476.0;
constexpr size_t kReportCount = 1u << 16;  // the synthetic session repeats

std::vector<std::array<uint8_t, 64>> g_reports;
std::atomic<uint64_t> g_delivered{0};
std::atomic<uint64_t> g_target{0};
// What the sensor sends once g_target is reached: nothing (it has not measured
// yet), its last report again and again (a stalled clock), or garbage.
enum class Stall { silent, repeats, garbage };
std::atomic<Stall> g_stall{Stall::silent};
std::atomic<int> g_opened{0};
std::atomic<bool> g_ignores_stop{false};  // goes on sending after stream-off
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

// Rest long enough to calibrate, then alternating pans and holds; or, on_table,
// glasses that nobody touches.
void make_reports(bool on_table = false) {
    const float gyro_noise = on_table ? 0.1f : 0.5f;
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
        if (t > 12.0 && !on_table) {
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
        put_float(r, 16, 0.2f + noise(seed, gyro_noise));
        put_float(r, 20, -0.3f + noise(seed, gyro_noise));
        put_float(r, 24, 0.1f + pan + noise(seed, gyro_noise));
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
    g_opened.fetch_add(1);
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
        g_streaming = g_pending_ack == gt::kCmdStreamOn || g_ignores_stop.load();
        g_pending_ack = 0;
        return 64;
    }
    const uint64_t index = g_delivered.load(std::memory_order_relaxed);
    if (!g_streaming || index >= g_target.load(std::memory_order_acquire)) {
        std::this_thread::sleep_for(std::chrono::milliseconds(1));
        const Stall stall = g_stall.load();
        if (!g_streaming || stall == Stall::silent || index == 0) return 0;
        std::memcpy(data, report_at(index - 1).data(), 64);
        if (stall == Stall::garbage) std::memset(data, 0x55, 64);
        return 64;
    }
    std::memcpy(data, report_at(index).data(), 64);
    g_delivered.store(index + 1, std::memory_order_release);
    return 64;
}

}  // extern "C"
