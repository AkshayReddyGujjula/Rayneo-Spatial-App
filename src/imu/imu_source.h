#pragma once

#include "imu/fusion.h"
#include "imu/pose_estimator.h"
#include "imu/table_detector.h"

#include <atomic>
#include <array>
#include <cstdint>
#include <functional>
#include <mutex>
#include <string>
#include <thread>

namespace gt {

// Head-tracking startup as the engine reports it (status key "phase").
// `connecting` covers everything before the sensor streams (no device, the
// stream-on handshake, a reconnect after a disconnect or stream timeout); the
// rest mirror PoseEstimator::startup_phase() of the current connection.
enum class ImuStartPhase : int {
    connecting = 0,
    warmup = 1,
    hold_still = 2,
    tracking = 3,
};
// ImuSource maps an estimator phase p to ImuStartPhase(warmup + p).
static_assert(static_cast<int>(ImuStartPhase::warmup) + static_cast<int>(StartupPhase::hold_still) ==
                  static_cast<int>(ImuStartPhase::hold_still) &&
              static_cast<int>(ImuStartPhase::warmup) + static_cast<int>(StartupPhase::tracking) ==
                  static_cast<int>(ImuStartPhase::tracking),
              "ImuStartPhase must extend StartupPhase in order");

class ImuSource {
public:
    ImuSource() = default;
    ~ImuSource();

    ImuSource(const ImuSource&) = delete;
    ImuSource& operator=(const ImuSource&) = delete;

    void start();
    void stop();

    // Lets the sensor warm up while the wearer cannot follow the startup yet
    // (the displays are being switched). While held, samples are counted but
    // not used or logged. After the release the estimator starts as always, on
    // consecutive samples, with the warm-up shortened by the time already
    // served; kWarmupAfterHoldS of it always remains, so that "hold still" never
    // comes without notice. No effect once a connection's estimator has started.
    void hold_startup(bool held) { startup_held_.store(held, std::memory_order_relaxed); }
    static constexpr float kWarmupAfterHoldS = 1.0f;

    bool has_pose() const { return has_pose_.load(std::memory_order_relaxed); }
    Quat orientation() const;
    // The same pose plus its session epoch, read together: the epoch changes
    // when the reference does - a new connection's estimator publishes its
    // first pose, or the first pose after an applied recenter - so the view
    // steps straight ahead. 0 before any pose.
    Quat orientation(uint32_t& epoch) const;
    double sample_rate_hz() const { return sample_rate_hz_.load(std::memory_order_relaxed); }
    Vec3 gyro_bias_degs() const;
    Vec3 last_gyro_degs() const;
    uint32_t last_tick() const { return last_tick_.load(std::memory_order_relaxed); }
    // Dwell-qualified rest (the estimator's stillness); `rest()` is the
    // instantaneous rest condition.
    bool still() const { return still_.load(std::memory_order_relaxed); }
    bool rest() const { return rest_.load(std::memory_order_relaxed); }
    // 0 = idle, 1 = routine, 2 = escape, 3 = calibrating (see BiasAdaptState).
    int adapt_state() const { return adapt_state_.load(std::memory_order_relaxed); }
    float corrected_rate_degs() const {
        return corrected_rate_degs_.load(std::memory_order_relaxed);
    }
    float stillness_degs() const { return stillness_degs_.load(std::memory_order_relaxed); }
    float accel_dev_mps2() const { return accel_dev_mps2_.load(std::memory_order_relaxed); }
    uint32_t escape_rollbacks() const {
        return escape_rollbacks_.load(std::memory_order_relaxed);
    }
    // Startup confirmation outcomes (PoseEstimator::Config::startup_confirm_s).
    uint32_t startup_reseeds() const { return startup_reseeds_.load(std::memory_order_relaxed); }
    uint32_t startup_reverts() const { return startup_reverts_.load(std::memory_order_relaxed); }
    // How many of startup_reseeds() came from one gravity-verified rest episode.
    uint32_t startup_episode_reseeds() const { return startup_episode_reseeds_.load(std::memory_order_relaxed); }
    // True once the startup bias came from a contiguous rest window. Diagnostic
    // timeouts never open the pose with an unqualified estimate.
    bool calibrated() const { return calibrated_.load(std::memory_order_relaxed); }
    // The glasses lie still on a table (TableDetector). False whenever the
    // sensor is not streaming.
    bool on_table() const { return on_table_.load(std::memory_order_relaxed); }
    // Called on the sensor thread the moment on_table() turns false. Call
    // before start(); it must return at once.
    void set_picked_up_callback(std::function<void()> callback) { picked_up_ = std::move(callback); }
    // Startup phase and its progress (0..1, see PoseEstimator::startup_progress).
    ImuStartPhase start_phase() const {
        return static_cast<ImuStartPhase>(start_phase_.load(std::memory_order_relaxed));
    }
    float start_progress() const { return start_progress_.load(std::memory_order_relaxed); }
    float drift_correction_degs() const;
    std::string status() const;

    void recenter() { recenter_request_.store(true, std::memory_order_relaxed); }
    void set_sensor_to_head(const std::array<float, 9>& matrix) { sensor_to_head_ = matrix; }
    // Call before start(). An invalid calibration leaves the heading lock off.
    void set_mag_calibration(const MagCalibration& calibration) { mag_calibration_ = calibration; }
    // Call before start(). Opt-in online hard-iron tracking (earbuds); see
    // MagHardIronTracker.
    void set_mag_hard_iron_tracking(bool enabled) { mag_track_hard_iron_ = enabled; }
    // Optional full-rate raw sample log in the gt_imu_probe CSV format, so a
    // real session can be replayed offline with imu_replay. Truncated at start.
    void set_raw_log_path(const std::string& path) { raw_log_path_ = path; }

    // Magnetometer heading lock diagnostics (see MagHeadingLock).
    bool mag_lock_active() const { return mag_active_.load(std::memory_order_relaxed); }
    int mag_state() const { return mag_state_.load(std::memory_order_relaxed); }
    float mag_error_deg() const { return mag_error_deg_.load(std::memory_order_relaxed); }
    float mag_field_ut() const { return mag_field_ut_.load(std::memory_order_relaxed); }
    float mag_dip_deg() const { return mag_dip_deg_.load(std::memory_order_relaxed); }
    float mag_reference_field_ut() const { return mag_ref_field_ut_.load(std::memory_order_relaxed); }
    float mag_reference_dip_deg() const { return mag_ref_dip_deg_.load(std::memory_order_relaxed); }
    float mag_integral_degs() const { return mag_integral_degs_.load(std::memory_order_relaxed); }
    float mag_total_correction_deg() const { return mag_total_deg_.load(std::memory_order_relaxed); }
    uint32_t mag_reacquisitions() const { return mag_reacq_.load(std::memory_order_relaxed); }
    uint32_t mag_home_returns() const { return mag_home_returns_.load(std::memory_order_relaxed); }
    // |tracked hard-iron offset - stored calibration| (uT); 0 when tracking is off.
    float mag_hard_iron_offset_ut() const { return mag_hi_offset_ut_.load(std::memory_order_relaxed); }
    float temperature_c() const { return temp_c_.load(std::memory_order_relaxed); }

private:
    void run();
    void publish_table(bool on_table);
    void set_status(const std::string& text);

    std::thread thread_;
    std::atomic<bool> running_{false};
    std::atomic<bool> recenter_request_{false};
    std::atomic<bool> startup_held_{false};
    std::atomic<bool> has_pose_{false};
    std::atomic<float> qw_{1.0f};
    std::atomic<float> qx_{0.0f};
    std::atomic<float> qy_{0.0f};
    std::atomic<float> qz_{0.0f};
    std::atomic<uint32_t> pose_epoch_{0};
    std::atomic<uint64_t> pose_sequence_{0};
    std::atomic<double> sample_rate_hz_{0.0};
    std::atomic<float> bx_{0.0f};
    std::atomic<float> by_{0.0f};
    std::atomic<float> bz_{0.0f};
    std::atomic<float> gx_{0.0f};
    std::atomic<float> gy_{0.0f};
    std::atomic<float> gz_{0.0f};
    std::atomic<uint32_t> last_tick_{0};
    std::atomic<bool> still_{false};
    std::atomic<bool> rest_{false};
    std::atomic<int> adapt_state_{static_cast<int>(BiasAdaptState::calibrating)};
    std::atomic<float> corrected_rate_degs_{0.0f};
    std::atomic<float> stillness_degs_{0.0f};
    std::atomic<float> accel_dev_mps2_{0.0f};
    std::atomic<uint32_t> escape_rollbacks_{0};
    std::atomic<uint32_t> startup_reseeds_{0};
    std::atomic<uint32_t> startup_reverts_{0};
    std::atomic<uint32_t> startup_episode_reseeds_{0};
    std::atomic<bool> calibrated_{false};
    std::atomic<bool> on_table_{false};
    std::function<void()> picked_up_;
    std::atomic<int> start_phase_{static_cast<int>(ImuStartPhase::connecting)};
    std::atomic<float> start_progress_{0.0f};
    std::atomic<float> drift_degs_{0.0f};
    std::atomic<bool> mag_active_{false};
    std::atomic<int> mag_state_{0};
    std::atomic<float> mag_error_deg_{0.0f};
    std::atomic<float> mag_field_ut_{0.0f};
    std::atomic<float> mag_dip_deg_{0.0f};
    std::atomic<float> mag_ref_field_ut_{0.0f};
    std::atomic<float> mag_ref_dip_deg_{0.0f};
    std::atomic<float> mag_integral_degs_{0.0f};
    std::atomic<float> mag_total_deg_{0.0f};
    std::atomic<uint32_t> mag_reacq_{0};
    std::atomic<uint32_t> mag_home_returns_{0};
    std::atomic<float> mag_hi_offset_ut_{0.0f};
    bool mag_track_hard_iron_ = false;
    std::atomic<float> temp_c_{0.0f};
    MagCalibration mag_calibration_;
    std::string raw_log_path_;
    mutable std::mutex status_mutex_;
    std::string status_;
    std::array<float, 9> sensor_to_head_{
        1.0f, 0.0f, 0.0f,
        0.0f, 0.0f, -1.0f,
        0.0f, 1.0f, 0.0f,
    };
};

}  // namespace gt
