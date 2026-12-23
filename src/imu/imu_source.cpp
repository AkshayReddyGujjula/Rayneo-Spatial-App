#include "imu/imu_source.h"

#include <cmath>

#include "imu/gt_hid.h"
#include "imu/gt_protocol.h"
#include "imu/raw_log.h"
#include "util/deadline_thread.h"
#include "util/utf8_path.h"

#include <hidapi.h>

#include <algorithm>
#include <chrono>
#include <filesystem>
#include <cstdio>

namespace gt {
namespace {

using SteadyClock = std::chrono::steady_clock;

void sleep_checked(const std::atomic<bool>& running, int milliseconds) {
    const int steps = milliseconds / 50;
    for (int i = 0; i < steps && running.load(); ++i) {
        std::this_thread::sleep_for(std::chrono::milliseconds(50));
    }
}

// stdio's default 4 KB buffer meant about 11 file writes per second. 32 KB is
// 0.7 s of samples, so a crash still loses less than a second of the log.
constexpr size_t kRawLogBufferBytes = 32u << 10;

}  // namespace

ImuSource::~ImuSource() {
    stop();
}

void ImuSource::start() {
    if (running_.exchange(true)) {
        return;
    }
    thread_ = std::thread(&ImuSource::run, this);
}

void ImuSource::stop() {
    if (!running_.exchange(false)) {
        return;
    }
    if (thread_.joinable()) {
        thread_.join();
    }
}

Quat ImuSource::orientation() const {
    uint32_t epoch = 0;
    return orientation(epoch);
}

Quat ImuSource::orientation(uint32_t& epoch) const {
    for (;;) {
        const uint64_t before = pose_sequence_.load(std::memory_order_acquire);
        if ((before & 1u) != 0u) {
            std::this_thread::yield();
            continue;
        }
        const Quat pose{qw_.load(std::memory_order_relaxed), qx_.load(std::memory_order_relaxed),
                        qy_.load(std::memory_order_relaxed), qz_.load(std::memory_order_relaxed)};
        const uint32_t pose_epoch = pose_epoch_.load(std::memory_order_relaxed);
        const uint64_t after = pose_sequence_.load(std::memory_order_acquire);
        if (before == after) {
            epoch = pose_epoch;
            return pose;
        }
    }
}

Vec3 ImuSource::gyro_bias_degs() const {
    return Vec3{bx_.load(std::memory_order_relaxed), by_.load(std::memory_order_relaxed),
                bz_.load(std::memory_order_relaxed)};
}

Vec3 ImuSource::last_gyro_degs() const {
    return Vec3{gx_.load(std::memory_order_relaxed), gy_.load(std::memory_order_relaxed),
                gz_.load(std::memory_order_relaxed)};
}

float ImuSource::drift_correction_degs() const {
    return drift_degs_.load(std::memory_order_relaxed);
}

std::string ImuSource::status() const {
    std::lock_guard<std::mutex> lock(status_mutex_);
    return status_;
}

void ImuSource::set_status(const std::string& text) {
    std::lock_guard<std::mutex> lock(status_mutex_);
    status_ = text;
}

void ImuSource::publish_table(bool on_table) {
    const bool before = on_table_.exchange(on_table, std::memory_order_relaxed);
    if (before && !on_table && picked_up_) {
        picked_up_();
    }
}

void ImuSource::run() {
    if (hid_init() != 0) {
        set_status("hidapi initialization failed");
        return;
    }
    set_deadline_thread(true);
    bool raw_log_opened = false;
    // Session epoch of the published pose (see orientation(epoch)): each
    // connection's estimator starts from a fresh reference, and so does each
    // applied recenter.
    uint32_t session_epoch = 0;
    while (running_.load()) {
        // Until this connection delivers its first sample the wearer is
        // waiting on the glasses, not on the estimator.
        start_phase_.store(static_cast<int>(ImuStartPhase::connecting), std::memory_order_relaxed);
        start_progress_.store(0.0f, std::memory_order_relaxed);
        publish_table(false);
        GtHidDevice device;
        if (!device.open_first()) {
            set_status("waiting for RayNeo device");
            has_pose_.store(false);
            sleep_checked(running_, 2000);
            continue;
        }

        device.send_command_verified(kCmdStreamOff, 300, nullptr);
        uint8_t drain[64];
        // Bounded: a broken sensor may go on sending after "stop".
        const auto drain_until = SteadyClock::now() + std::chrono::milliseconds(500);
        while (running_.load() && SteadyClock::now() < drain_until &&
               device.read_report(drain, sizeof(drain), 10) > 0) {
        }
        std::string ack_error;
        if (!device.send_command_verified(kCmdStreamOn, 500, &ack_error)) {
            set_status("failed to start IMU stream (" + ack_error + "), retrying");
            has_pose_.store(false, std::memory_order_release);
            sleep_checked(running_, 500);
            continue;
        }

        set_status("streaming, calibrating");
        TableDetector table;  // reads the samples only; never touches the pose
        PoseEstimator estimator;
        PoseEstimator::Config estimator_config;
        estimator_config.sensor_to_head = sensor_to_head_;
        estimator_config.mag_calibration = mag_calibration_;
        estimator_config.mag_lock.hard_iron.enabled = mag_track_hard_iron_;
        estimator.configure(estimator_config);
        ++session_epoch;
        has_pose_.store(false);
        sample_rate_hz_.store(0.0, std::memory_order_relaxed);

        std::FILE* raw_log = nullptr;
        // Opened with the first sample that is used: a start that fails before
        // must not empty the recording of an earlier session.
        const auto open_raw_log = [&] {
            if (!raw_log_path_.empty()) {
#ifdef _WIN32
                if (_wfopen_s(&raw_log, path_from_utf8(raw_log_path_).c_str(),
                              raw_log_opened ? L"ab" : L"wb") != 0) {
                    raw_log = nullptr;
                }
#else
                raw_log = std::fopen(raw_log_path_.c_str(), raw_log_opened ? "ab" : "wb");
#endif
                if (raw_log) {
                    std::setvbuf(raw_log, nullptr, _IOFBF, kRawLogBufferBytes);
                }
                if (raw_log && !raw_log_opened) {
                    raw_log_opened = true;
                    std::fputs(kRawLogHeader, raw_log);
                }
            }
        };
        const auto raw_log_epoch = SteadyClock::now();

        auto rate_window_start = SteadyClock::now();
        int rate_window_samples = 0;
        const char* last_phase = nullptr;
        auto last_imu_time = SteadyClock::now();
        // When the sensor last measured something new: a valid report with a
        // later time stamp. Measured on the PC's clock, because everything that
        // counts sensor time stands still with a sensor that has stopped.
        auto last_new_sample = last_imu_time;
        bool have_sample_tick = false;
        uint32_t sample_tick = 0;

        // hold_startup(): warm-up served before the estimator got its first sample.
        const float full_warmup_s = estimator_config.warmup_s;
        float served_s = 0.0f;
        uint32_t held_tick = 0;
        bool was_held = false;
        bool started = false;
        const auto warmup_progress = [&](float estimator_progress) {
            return (std::min(served_s, full_warmup_s - estimator_config.warmup_s) +
                    estimator_progress * estimator_config.warmup_s) / full_warmup_s;
        };

        while (running_.load()) {
            if (recenter_request_.exchange(false)) {
                estimator.recenter();
                // The next published pose is the recentered one: a view step,
                // not a turn. The engine resets its smoother when it requests
                // the recenter, but its frame may still sample the pose from
                // before this point; the new epoch arrives with the step itself.
                ++session_epoch;
            }
            uint8_t buffer[64] = {};
            const int n = device.read_report(buffer, sizeof(buffer), 100);
            if (n < 0) {
                set_status("RayNeo disconnected, reconnecting");
                has_pose_.store(false, std::memory_order_release);
                break;
            }
            const Report r = n > 0 ? decode_report(buffer, static_cast<size_t>(n)) : Report{};
            // The same time stamp again is no new measurement: fusing it would
            // go on turning the view. (No repeat in 14 million recorded samples.)
            const bool measured = n > 0 && r.kind == ReportKind::Imu &&
                                  (!have_sample_tick || r.imu.tick_100us != sample_tick);
            const auto now = SteadyClock::now();
            if (measured) {
                last_new_sample = now;
                have_sample_tick = true;
                sample_tick = r.imu.tick_100us;
            }
            if (now - last_new_sample > std::chrono::seconds(2)) {
                set_status("IMU stream timed out, reconnecting");
                has_pose_.store(false, std::memory_order_release);
                break;
            }
            if (on_table() && now - last_new_sample > std::chrono::milliseconds(500)) {
                // Nobody knows whether the glasses still lie there, and a
                // stopped sensor would never notice them being picked up.
                table.reset();
                publish_table(false);
            }
            if (!measured) {
                continue;
            }
            last_imu_time = now;

            // Stream-rate telemetry describes the device stream, including the
            // startup calibration phase. Counting only fused samples made a
            // healthy 476 Hz stream misleadingly print as 0 Hz until tracking
            // opened, which hid calibration-gate failures in live tests.
            ++rate_window_samples;
            const double rate_elapsed =
                std::chrono::duration<double>(last_imu_time - rate_window_start).count();
            if (rate_elapsed >= 1.0) {
                sample_rate_hz_.store(rate_window_samples / rate_elapsed,
                                      std::memory_order_relaxed);
                rate_window_start = last_imu_time;
                rate_window_samples = 0;
            }

            if (!started) {
                if (startup_held_.load(std::memory_order_relaxed)) {
                    // Only the time between consecutive samples counts.
                    const float dt = static_cast<float>(r.imu.tick_100us - held_tick) * 1e-4f;
                    if (was_held && dt < 0.05f) served_s += dt;
                    was_held = true;
                    held_tick = r.imu.tick_100us;
                    estimator_config.warmup_s =
                        std::max(std::min(kWarmupAfterHoldS, full_warmup_s), full_warmup_s - served_s);
                    start_phase_.store(static_cast<int>(ImuStartPhase::warmup), std::memory_order_relaxed);
                    start_progress_.store(warmup_progress(0.0f), std::memory_order_relaxed);
                    continue;
                }
                started = true;
                open_raw_log();
                if (was_held) estimator.configure(estimator_config);
            }

            if (raw_log) {
                const auto host_us =
                    std::chrono::duration_cast<std::chrono::microseconds>(last_imu_time - raw_log_epoch).count();
                char row[kRawLogRowMax];
                std::fwrite(row, 1, format_raw_log_row(row, static_cast<long long>(host_us), r.imu), raw_log);
            }
            const bool ready = estimator.add_sample(r.imu);
            table.add_sample(r.imu.accel_mps2, r.imu.gyro_degs, r.imu.tick_100us);
            if (table.on_table() != on_table()) {
                publish_table(table.on_table());
            }
            temp_c_.store(r.imu.temp_c, std::memory_order_relaxed);
            {
                const MagHeadingLock& lock = estimator.mag_lock();
                mag_active_.store(estimator.mag_lock_active(), std::memory_order_relaxed);
                mag_state_.store(static_cast<int>(lock.state()), std::memory_order_relaxed);
                mag_error_deg_.store(lock.error_deg(), std::memory_order_relaxed);
                mag_field_ut_.store(lock.field_ut(), std::memory_order_relaxed);
                mag_dip_deg_.store(lock.dip_deg(), std::memory_order_relaxed);
                mag_ref_field_ut_.store(lock.reference_field_ut(), std::memory_order_relaxed);
                mag_ref_dip_deg_.store(lock.reference_dip_deg(), std::memory_order_relaxed);
                mag_integral_degs_.store(lock.integral_degs(), std::memory_order_relaxed);
                mag_total_deg_.store(lock.total_correction_deg(), std::memory_order_relaxed);
                mag_reacq_.store(lock.reacquisitions(), std::memory_order_relaxed);
                mag_home_returns_.store(lock.home_returns(), std::memory_order_relaxed);
                const Vec3 off = lock.hard_iron_tracker().offset_from_calibration_ut();
                mag_hi_offset_ut_.store(std::sqrt(off.x * off.x + off.y * off.y + off.z * off.z),
                                        std::memory_order_relaxed);
            }
            gx_.store(r.imu.gyro_degs.x, std::memory_order_relaxed);
            gy_.store(r.imu.gyro_degs.y, std::memory_order_relaxed);
            gz_.store(r.imu.gyro_degs.z, std::memory_order_relaxed);
            last_tick_.store(r.imu.tick_100us, std::memory_order_relaxed);
            const Vec3 bias = estimator.gyro_bias_degs();
            bx_.store(bias.x, std::memory_order_relaxed);
            by_.store(bias.y, std::memory_order_relaxed);
            bz_.store(bias.z, std::memory_order_relaxed);
            still_.store(estimator.still(), std::memory_order_relaxed);
            rest_.store(estimator.rest(), std::memory_order_relaxed);
            adapt_state_.store(estimator.adapt_state(), std::memory_order_relaxed);
            corrected_rate_degs_.store(estimator.corrected_rate_degs(),
                                       std::memory_order_relaxed);
            stillness_degs_.store(estimator.stillness_degs(), std::memory_order_relaxed);
            accel_dev_mps2_.store(estimator.accel_dev_mps2(), std::memory_order_relaxed);
            escape_rollbacks_.store(estimator.escape_rollbacks(), std::memory_order_relaxed);
            startup_reseeds_.store(estimator.startup_reseeds(), std::memory_order_relaxed);
            startup_reverts_.store(estimator.startup_reverts(), std::memory_order_relaxed);
            startup_episode_reseeds_.store(estimator.startup_episode_reseeds(), std::memory_order_relaxed);
            calibrated_.store(estimator.calibrated(), std::memory_order_relaxed);
            start_phase_.store(static_cast<int>(ImuStartPhase::warmup) + static_cast<int>(estimator.startup_phase()),
                               std::memory_order_relaxed);
            start_progress_.store(was_held && estimator.startup_phase() == StartupPhase::warmup
                                      ? warmup_progress(estimator.startup_progress())
                                      : estimator.startup_progress(),
                                  std::memory_order_relaxed);
            drift_degs_.store(estimator.drift_correction_degs(), std::memory_order_relaxed);

            const char* phase = nullptr;
            if (!estimator.bias_done()) {
                phase = "hold still - calibrating";
            } else if (estimator.adapt_state() == static_cast<int>(BiasAdaptState::escape)) {
                phase = "streaming (bias escape)";
            } else if (estimator.still()) {
                phase = "streaming (still)";
            } else {
                phase = "streaming";
            }
            if (phase != last_phase) {
                last_phase = phase;
                set_status(phase);
            }

            if (ready) {
                const Quat q = estimator.quat();
                pose_sequence_.fetch_add(1, std::memory_order_acq_rel);
                qw_.store(q.w, std::memory_order_relaxed);
                qx_.store(q.x, std::memory_order_relaxed);
                qy_.store(q.y, std::memory_order_relaxed);
                qz_.store(q.z, std::memory_order_relaxed);
                pose_epoch_.store(session_epoch, std::memory_order_relaxed);
                pose_sequence_.fetch_add(1, std::memory_order_release);
                has_pose_.store(true, std::memory_order_release);
            }
        }

        if (raw_log) {
            std::fclose(raw_log);
        }
        device.send_command_verified(kCmdStreamOff, 300, nullptr);
    }
    hid_exit();
}

}  // namespace gt
