// Head-tracking startup of the real ImuSource worker against a fake sensor:
// warming up while the engine switches the displays (hold_startup) must give
// exactly the pose the estimator gives on the samples after the release, with
// the warm-up shortened by what was already served, and change nothing when it
// is not used.

#include "imu/gt_protocol.h"
#include "imu/imu_source.h"
#include "imu/pose_estimator.h"
#include "tools/fake_hid.h"

#include <chrono>
#include <cmath>
#include <cstdio>
#include <filesystem>
#include <fstream>
#include <string>
#include <thread>

namespace {

int g_failures = 0;

void check(bool ok, const std::string& name) {
    std::printf("[%s] %s\n", ok ? "PASS" : "FAIL", name.c_str());
    if (!ok) ++g_failures;
}

// Lets the sensor deliver up to report number `target` and waits for it.
bool deliver_until(uint64_t target) {
    g_target.store(target, std::memory_order_release);
    for (int i = 0; i < 5000; ++i) {
        if (g_delivered.load(std::memory_order_acquire) >= target) {
            std::this_thread::sleep_for(std::chrono::milliseconds(30));  // the last one is published
            return true;
        }
        std::this_thread::sleep_for(std::chrono::milliseconds(1));
    }
    return false;
}

struct Expected {
    gt::PoseEstimator estimator;
    uint64_t first_pose = 0;  // report after which the pose opened, 0 = never
};

void feed(Expected& e, float warmup_s, uint64_t from, uint64_t to) {
    gt::PoseEstimator::Config config;
    config.sensor_to_head = {1.0f, 0.0f, 0.0f, 0.0f, 1.0f, 0.0f, 0.0f, 0.0f, 1.0f};
    config.warmup_s = warmup_s;
    e.estimator.configure(config);
    for (uint64_t i = from; i < to; ++i) {
        const bool ready = e.estimator.add_sample(gt::decode_report(report_at(i).data(), 64).imu);
        if (ready && e.first_pose == 0) e.first_pose = i + 1;
    }
}

bool same_pose(const gt::ImuSource& source, const gt::PoseEstimator& estimator) {
    const gt::Quat a = source.orientation();
    const gt::Quat b = estimator.quat();
    const gt::Vec3 p = source.gyro_bias_degs();
    const gt::Vec3 q = estimator.gyro_bias_degs();
    return a.w == b.w && a.x == b.x && a.y == b.y && a.z == b.z && p.x == q.x && p.y == q.y && p.z == q.z;
}

void run_case(const char* label, double held_s, float expected_warmup_s, double opens_within_s) {
    std::printf("\n== %s ==\n", label);
    const uint64_t release = static_cast<uint64_t>(held_s * kRateHz);
    const uint64_t end = release + static_cast<uint64_t>(20.0 * kRateHz);
    const std::filesystem::path log = std::filesystem::temp_directory_path() /
        ("rayneo_imu_start_" + std::to_string(
            std::chrono::steady_clock::now().time_since_epoch().count()) + ".csv");
    g_delivered = 0;
    g_target = 0;
    Expected expected;
    {
        gt::ImuSource source;
        source.set_sensor_to_head({1.0f, 0.0f, 0.0f, 0.0f, 1.0f, 0.0f, 0.0f, 0.0f, 1.0f});
        source.set_raw_log_path(log.string());
        source.hold_startup(release > 0);
        source.start();
        if (release > 0) {
            check(deliver_until(release), "the sensor streams while held");
            const double shown = std::min(held_s, 2.0) / 4.0;
            check(!source.has_pose() && !source.calibrated() &&
                      source.start_phase() == gt::ImuStartPhase::warmup &&
                      std::fabs(source.start_progress() - shown) < 0.01,
                  "held: warming up, no pose, progress " + std::to_string(source.start_progress()));
            source.hold_startup(false);
        }
        feed(expected, expected_warmup_s, release, end);
        const double pose_after_s = static_cast<double>(expected.first_pose - release) / kRateHz;
        std::printf("  tracking opens %.2f s after the release\n", pose_after_s);
        check(pose_after_s < opens_within_s, "tracking opens in time");
        check(expected.first_pose > release && deliver_until(expected.first_pose - 1) && !source.has_pose(),
              "no pose before the hold-still window is complete");
        check(deliver_until(expected.first_pose) && source.has_pose(), "the pose opens with that very sample");
        source.hold_startup(true);  // too late to matter: tracking goes on
        check(deliver_until(end) && same_pose(source, expected.estimator),
              "pose and bias are bit-identical to the estimator alone");
        source.stop();
    }
    std::ifstream file(log);
    uint64_t rows = 0;
    for (std::string line; std::getline(file, line);) ++rows;
    file.close();
    check(rows == 1 + end - release, "the raw log has exactly the samples the estimator used");
    std::error_code ignored;
    std::filesystem::remove(log, ignored);
}

// Waits up to `seconds` for `done`; returns how long it took, or -1.
template <typename Done>
double wait_for(double seconds, Done&& done) {
    const auto from = std::chrono::steady_clock::now();
    for (;;) {
        const double took = std::chrono::duration<double>(std::chrono::steady_clock::now() - from).count();
        if (done()) return took;
        if (took > seconds) return -1.0;
        std::this_thread::sleep_for(std::chrono::milliseconds(5));
    }
}

// Glasses at rest on a table keep the picture dark. A sensor that stops
// measuring must not: nobody could wake them by picking them up.
void run_stall(const char* label, Stall stall) {
    std::printf("\n== on the table, then %s ==\n", label);
    g_delivered = 0;
    g_target = 0;
    g_stall = Stall::silent;
    std::atomic<int> picked_up{0};
    gt::ImuSource source;
    source.set_sensor_to_head({1.0f, 0.0f, 0.0f, 0.0f, 1.0f, 0.0f, 0.0f, 0.0f, 1.0f});
    source.set_picked_up_callback([&] { ++picked_up; });
    source.start();
    check(deliver_until(static_cast<uint64_t>(70.0 * kRateHz)) && source.on_table() && source.has_pose(),
          "70 s untouched: on the table");
    const int opened = g_opened.load();
    g_stall = stall;
    const double woke = wait_for(4.0, [&] { return !source.on_table() && picked_up.load() == 1; });
    const double again = wait_for(4.0, [&] { return g_opened.load() > opened; });
    std::printf("  awake after %.2f s, reconnected %.2f s later\n", woke, again);
    check(woke >= 0.0 && woke < 1.0, "the engine is woken within a second");
    check(again >= 0.0 && woke + again < 3.5, "and the sensor is connected again");
    source.stop();
    g_stall = Stall::silent;
}

// The same report again is not more of the same turn.
void run_stall_in_a_turn() {
    std::printf("\n== the sensor stalls in the middle of a turn ==\n");
    g_delivered = 0;
    g_target = 0;
    gt::ImuSource source;
    source.set_sensor_to_head({1.0f, 0.0f, 0.0f, 0.0f, 1.0f, 0.0f, 0.0f, 0.0f, 1.0f});
    source.start();
    check(deliver_until(static_cast<uint64_t>(12.5 * kRateHz)) && source.has_pose(), "turning at 30 deg/s");
    const gt::Quat before = source.orientation();
    g_stall = Stall::repeats;
    std::this_thread::sleep_for(std::chrono::seconds(1));
    const gt::Quat turn = gt::quat_multiply(gt::quat_conjugate(before), source.orientation());
    const float moved =
        2.0f * std::asin(std::min(1.0f, std::hypot(turn.x, turn.y, turn.z))) * 180.0f / 3.14159265f;
    std::printf("  the view moved %.3f deg in the second after it\n", moved);
    check(source.has_pose() && moved < 0.01f, "the view stays where the sensor last saw it");
    source.stop();
    g_stall = Stall::silent;
}

// A broken sensor may not even obey "stop sending".
void run_ignores_stop() {
    std::printf("\n== the sensor goes on sending whatever it is told ==\n");
    g_delivered = 0;
    g_target = 0;
    gt::ImuSource source;
    source.set_sensor_to_head({1.0f, 0.0f, 0.0f, 0.0f, 1.0f, 0.0f, 0.0f, 0.0f, 1.0f});
    source.start();
    check(deliver_until(1000), "streaming");
    g_ignores_stop = true;
    g_stall = Stall::garbage;
    const int opened = g_opened.load();
    check(wait_for(8.0, [&] { return g_opened.load() >= opened + 2; }) >= 0.0, "it is connected again and again");
    std::atomic<bool> stopped{false};
    std::thread stopper([&] {
        source.stop();
        stopped = true;
    });
    if (wait_for(5.0, [&] { return stopped.load(); }) < 0.0) {
        check(false, "the engine can still stop");
        std::fflush(stdout);
        std::_Exit(1);  // the worker never ends
    }
    check(true, "the engine can still stop");
    stopper.join();
    g_ignores_stop = false;
    g_stall = Stall::silent;
}

}  // namespace

int main() {
    make_reports();
    run_case("not held", 0.0, 4.0f, 6.0);
    run_case("held for 8 s, like a takeover", 8.0, 2.0f, 4.0);
    run_case("released after 1.5 s", 1.5, 4.0f - 713.0f / 476.0f, 4.5);
    run_stall_in_a_turn();
    make_reports(true);
    run_stall("silence", Stall::silent);
    run_stall("the same report again and again", Stall::repeats);
    run_stall("garbage", Stall::garbage);
    run_ignores_stop();
    std::printf("imu_start_selftest: %s (%d failures)\n", g_failures == 0 ? "PASS" : "FAIL", g_failures);
    return g_failures == 0 ? 0 : 1;
}
