#include "imu/table_detector.h"

#include <cmath>

namespace gt {
namespace {

float distance(const Vec3& a, const Vec3& b) {
    const float x = a.x - b.x;
    const float y = a.y - b.y;
    const float z = a.z - b.z;
    return std::sqrt(x * x + y * y + z * z);
}

}  // namespace

void TableDetector::Spread::add(const Vec3& v) {
    const double values[3] = {v.x, v.y, v.z};
    ++count;
    for (int i = 0; i < 3; ++i) {
        const double before = values[i] - mean[i];
        mean[i] += before / count;
        squares += before * (values[i] - mean[i]);
    }
}

float TableDetector::Spread::value() const {
    return count > 0 ? static_cast<float>(std::sqrt(squares / count)) : 0.0f;
}

void TableDetector::reset() {
    *this = TableDetector(config_);
}

void TableDetector::leave_table() {
    on_table_ = false;
    quiet_s_ = 0.0;
    loud_windows_ = 0;
    // The window in progress holds the movement; the next one starts clean.
    gyro_window_ = Spread{};
    accel_window_ = Spread{};
    window_s_ = 0.0;
}

void TableDetector::add_sample(const Vec3& accel, const Vec3& gyro, uint32_t tick) {
    // Unsigned, so the counter may wrap; a step backwards reads as a huge gap.
    const double dt = have_tick_ ? static_cast<double>(tick - last_tick_) * 1e-4 : 0.0;
    // Written so that a NaN counts as invalid too.
    const bool valid = std::isfinite(accel.x + accel.y + accel.z + gyro.x + gyro.y + gyro.z);
    if (!valid || dt > config_.max_gap_s) {
        reset();
        if (!valid) return;
    }
    have_tick_ = true;
    last_tick_ = tick;
    const double step = dt > config_.max_gap_s ? 0.0 : dt;

    if (on_table_) {
        wake_gyro_.add(gyro);
        wake_accel_.add(accel);
        ++wake_count_;
        wake_s_ += step;
        if (wake_s_ >= config_.wake_block_s) {
            const bool moved =
                distance(wake_gyro_.mean(wake_count_), rest_gyro_) > config_.wake_gyro_degs ||
                distance(wake_accel_.mean(wake_count_), rest_accel_) > config_.wake_accel_mps2;
            wake_gyro_ = Sum{};
            wake_accel_ = Sum{};
            wake_count_ = 0;
            wake_s_ = 0.0;
            if (moved) leave_table();
        }
    }

    block_gyro_.add(gyro);
    block_accel_.add(accel);
    ++block_count_;
    block_s_ += step;
    if (block_s_ < config_.block_s) return;
    gyro_window_.add(block_gyro_.mean(block_count_));
    accel_window_.add(block_accel_.mean(block_count_));
    window_s_ += block_s_;
    block_gyro_ = Sum{};
    block_accel_ = Sum{};
    block_count_ = 0;
    block_s_ = 0.0;
    if (gyro_window_.count >= config_.window_blocks) finish_window();
}

void TableDetector::finish_window() {
    gyro_spread_ = gyro_window_.value();
    accel_spread_ = accel_window_.value();
    ++windows_;
    const bool quiet = gyro_spread_ < config_.quiet_gyro_degs &&
                       accel_spread_ < config_.quiet_accel_mps2 &&
                       gyro_spread_ > config_.stuck_gyro_degs &&
                       distance(gyro_window_.centre(), Vec3{}) < config_.max_rate_degs;
    if (on_table_) {
        loud_windows_ = gyro_spread_ > config_.worn_gyro_degs ? loud_windows_ + 1 : 0;
        // The gyro's offset moves with temperature: follow it. The direction
        // of gravity stays the one from when the glasses were put down.
        if (quiet) rest_gyro_ = gyro_window_.centre();
    }
    quiet_s_ = quiet ? quiet_s_ + window_s_ : 0.0;
    if (on_table_ && loud_windows_ >= config_.worn_windows) {
        leave_table();
        return;
    }
    if (!on_table_ && quiet_s_ >= config_.hold_s) {
        on_table_ = true;
        loud_windows_ = 0;
        rest_gyro_ = gyro_window_.centre();
        rest_accel_ = accel_window_.centre();
        wake_gyro_ = Sum{};
        wake_accel_ = Sum{};
        wake_count_ = 0;
        wake_s_ = 0.0;
    }
    gyro_window_ = Spread{};
    accel_window_ = Spread{};
    window_s_ = 0.0;
}

}  // namespace gt
