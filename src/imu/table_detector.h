#pragma once

#include "imu/fusion.h"

#include <cstdint>

namespace gt {

// Tells glasses that lie on a table from glasses on a head, from the gyro and
// the accelerometer alone. It only reads samples: the pose estimator never
// sees it and it never touches the pose.
//
// A worn head is never quiet. Pulse, breathing and balance keep it turning by
// a fraction of a degree per second. The measure is the spread (standard
// deviation over the three axes) of 50 ms averages inside a 2 s window; the
// averages remove most of the sensor's own noise and none of the pulse:
//
//   gyro, deg/s         table, undisturbed ~0.022    stillest worn window 0.375
//   accelerometer m/s2  table, undisturbed ~0.0022   stillest worn window 0.027
//
// (8.4 hours worn in five sessions, docs/performance/rest.md.) Glasses count
// as put down only after every window for hold_s in a row was quiet on BOTH
// sensors. One window that is not quiet starts the count again.
class TableDetector {
public:
    struct Config {
        double block_s = 0.05;
        int window_blocks = 40;  // 2 s
        double hold_s = 50.0;
        float quiet_gyro_degs = 0.05f;
        float quiet_accel_mps2 = 0.008f;
        // A real sensor always has noise. A stream that repeats one value is a
        // fault, not a table (undisturbed table: 0.019 or more).
        float stuck_gyro_degs = 0.003f;
        // A smooth steady turn has no spread but is no table either. Above any
        // gyro bias the estimator accepts.
        float max_rate_degs = 3.0f;

        // Being picked up. Checked on 10 ms averages, against the resting
        // values, so it reacts within a frame or two. Someone typing or
        // setting down a cup beside the glasses stays below this.
        double wake_block_s = 0.01;
        float wake_gyro_degs = 4.0f;
        float wake_accel_mps2 = 0.5f;
        // Safety net: movement as strong as the stillest worn head for this
        // many windows in a row is a head, however gently it was put on.
        float worn_gyro_degs = 0.2f;
        int worn_windows = 3;
        // Missing samples prove nothing about what happened meanwhile.
        double max_gap_s = 0.1;
    };

    TableDetector() : TableDetector(Config{}) {}
    explicit TableDetector(const Config& config) : config_(config) {}

    // A new connection: nothing is known about the glasses.
    void reset();
    void add_sample(const Vec3& accel_mps2, const Vec3& gyro_degs, uint32_t tick_100us);

    // The glasses were put down and have not been picked up since.
    bool on_table() const { return on_table_; }
    // How long every window has been quiet, in seconds.
    double quiet_s() const { return quiet_s_; }
    // Spread of the last complete window (diagnostics and replay).
    float gyro_spread_degs() const { return gyro_spread_; }
    float accel_spread_mps2() const { return accel_spread_; }
    uint32_t windows() const { return windows_; }

private:
    struct Sum {
        double x = 0.0, y = 0.0, z = 0.0;
        void add(const Vec3& v) {
            x += v.x;
            y += v.y;
            z += v.z;
        }
        Vec3 mean(int n) const {
            return {static_cast<float>(x / n), static_cast<float>(y / n), static_cast<float>(z / n)};
        }
    };
    // Mean and squared deviation of the block averages (Welford).
    struct Spread {
        double mean[3] = {};
        double squares = 0.0;
        int count = 0;
        void add(const Vec3& v);
        float value() const;
        Vec3 centre() const {
            return {static_cast<float>(mean[0]), static_cast<float>(mean[1]),
                    static_cast<float>(mean[2])};
        }
    };

    void finish_window();
    void leave_table();

    Config config_;
    bool have_tick_ = false;
    uint32_t last_tick_ = 0;
    // The current 10 ms and 50 ms averages.
    Sum wake_gyro_, wake_accel_, block_gyro_, block_accel_;
    int wake_count_ = 0;
    int block_count_ = 0;
    double wake_s_ = 0.0;
    double block_s_ = 0.0;
    double window_s_ = 0.0;
    Spread gyro_window_, accel_window_;
    double quiet_s_ = 0.0;
    float gyro_spread_ = 0.0f;
    float accel_spread_ = 0.0f;
    uint32_t windows_ = 0;
    bool on_table_ = false;
    int loud_windows_ = 0;
    Vec3 rest_gyro_{};
    Vec3 rest_accel_{};
};

}  // namespace gt
