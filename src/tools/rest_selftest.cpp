// rest_selftest - when the engine rests while the glasses lie on a table.
//
//   rest_selftest                      synthetic checks (the ctest suite)
//   rest_selftest --replay FILE...     the real detector over recorded
//                                      imu_raw.csv files: when the glasses
//                                      count as put down, and the spread of
//                                      every 2 s window
//   rest_selftest --replay --skip A-B FILE...
//                                      leaves out the windows between second A
//                                      and B (glasses known to be on a table)

#include "app/rest_mode.h"
#include "imu/table_detector.h"

#include <algorithm>
#include <cmath>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <random>
#include <string>
#include <utility>
#include <vector>

namespace {

int g_failures = 0;

void check(bool ok, const std::string& what) {
    std::printf("  [%s] %s\n", ok ? "PASS" : "FAIL", what.c_str());
    if (!ok) ++g_failures;
}

constexpr double kRate = 476.0;
constexpr double kPi = 3.14159265358979323846;

// Table: the sensor's own noise. It gives the recorded spread (0.02 deg/s and 0.002 m/s2 over
// the three axes). Head: pulse, breathing and sway on top, scaled so that
// strength 1 is the stillest 2 s ever recorded on a head.
struct Sim {
    std::mt19937 rng{7};
    std::normal_distribution<float> noise{0.0f, 1.0f};
    double t = 0.0;
    uint32_t tick = 4294900000u;  // wraps after 6.7 s
    double tick_rest = 0.0;
    gt::TableDetector detector;
    gt::Vec3 gravity{0.0f, -8.7f, -4.3f};
    gt::Vec3 bias{-0.4f, 0.7f, 1.1f};

    void step(gt::Vec3 rate, gt::Vec3 push, double skip_s = 0.0) {
        const double dt = 1.0 / kRate + skip_s;
        t += dt;
        tick_rest += dt * 1e4;
        const auto whole = static_cast<uint32_t>(tick_rest);
        tick += whole;
        tick_rest -= whole;
        const gt::Vec3 g{bias.x + rate.x + 0.058f * noise(rng), bias.y + rate.y + 0.058f * noise(rng),
                         bias.z + rate.z + 0.058f * noise(rng)};
        const gt::Vec3 a{gravity.x + push.x + 0.0062f * noise(rng),
                         gravity.y + push.y + 0.0062f * noise(rng),
                         gravity.z + push.z + 0.0062f * noise(rng)};
        detector.add_sample(a, g, tick);
    }
    void table(double seconds) {
        for (int i = 0; i < static_cast<int>(seconds * kRate); ++i) step({}, {});
    }
    // Returns true when the detector ever took this head for a table.
    bool head(double seconds, float strength) {
        bool taken = false;
        for (int i = 0; i < static_cast<int>(seconds * kRate); ++i) {
            const auto wave = [&](double hz, double phase) {
                return static_cast<float>(std::sin(2.0 * kPi * hz * t + phase));
            };
            const float pulse = wave(1.1, 0.0) + 0.7f * wave(4.4, 1.0) + 0.5f * wave(7.7, 2.0);
            step({strength * 0.34f * pulse, strength * 0.22f * wave(0.25, 0.4), strength * 0.18f * pulse},
                 {strength * 0.02f * pulse, 0.0f, strength * 0.025f * wave(0.25, 0.1)});
            taken = taken || detector.on_table();
        }
        return taken;
    }
};

void test_detector() {
    std::printf("rest_selftest: table or head\n");
    {
        Sim s;
        s.table(48.0);
        const bool early = s.detector.on_table();
        s.table(5.0);
        std::printf("  table spread: gyro %.4f deg/s, accelerometer %.4f m/s2\n",
                    s.detector.gyro_spread_degs(), s.detector.accel_spread_mps2());
        check(!early && s.detector.on_table(), "still glasses count as put down after 50 s, not before");
        s.table(120.0);
        check(s.detector.on_table(), "and stay put down");
    }
    {
        Sim s;
        const bool taken = s.head(600.0, 1.0f);
        std::printf("  head spread: gyro %.3f deg/s, accelerometer %.4f m/s2\n",
                    s.detector.gyro_spread_degs(), s.detector.accel_spread_mps2());
        check(!taken && s.detector.quiet_s() == 0.0,
              "ten minutes as still as the stillest recorded moment: never a table");
        Sim stiller;
        check(!stiller.head(600.0, 0.2f), "nor a head five times stiller than that");
    }
    {
        Sim s;
        s.table(40.0);
        s.head(2.5, 1.0f);
        s.table(40.0);
        const bool early = s.detector.on_table();
        s.table(13.0);
        check(!early && s.detector.on_table(), "one movement starts the 50 s again");
    }
    {
        Sim s;
        s.table(30.0);
        s.step({}, {}, 0.2);
        s.table(30.0);
        const bool bridged = s.detector.on_table();
        s.table(25.0);
        check(!bridged && s.detector.on_table(), "missing samples start the 50 s again");
        s.step({}, {}, 0.2);
        check(!s.detector.on_table(), "a gap ends the rest: nobody knows what happened in it");
    }
    {
        gt::TableDetector d;
        for (uint32_t i = 0; i < 100000; ++i) d.add_sample({0.0f, -8.7f, -4.3f}, {0.5f, 0.1f, 0.0f}, i * 21);
        check(!d.on_table(), "a sensor that repeats one value is a fault, not a table");
        Sim s;
        for (int i = 0; i < static_cast<int>(120 * kRate); ++i) s.step({0.0f, 5.0f, 0.0f}, {});
        check(!s.detector.on_table(), "a smooth steady turn is not a table");
    }
}

void test_pick_up() {
    std::printf("rest_selftest: picking up and knocks\n");
    // Speeds up by 150 deg/s every second, about half as fast as the recorded pick-ups.
    Sim s;
    s.table(60.0);
    const double start = s.t;
    while (s.detector.on_table() && s.t < start + 2.0) {
        const auto speed = static_cast<float>(150.0 * (s.t - start));
        s.step({speed, 0.0f, 0.0f}, {});
    }
    std::printf("  a gentle pick-up is seen after %.0f ms\n", (s.t - start) * 1000.0);
    check(s.t - start < 0.06, "picking the glasses up ends the rest within 60 ms");
    s.table(45.0);
    check(!s.detector.on_table(), "after a pick-up the full 50 s are needed again");

    Sim slow;
    slow.table(60.0);
    // Tilted by 1 deg/s: too slow for the gyro limit, gravity shows it.
    const double tilt_start = slow.t;
    while (slow.detector.on_table() && slow.t < tilt_start + 20.0) {
        const auto angle = static_cast<float>((slow.t - tilt_start) * kPi / 180.0);
        slow.step({1.0f, 0.0f, 0.0f}, {0.0f, 4.3f * angle, -8.7f * angle});
    }
    std::printf("  a tilt of 1 deg/s is seen after %.1f s\n", slow.t - tilt_start);
    check(slow.t - tilt_start < 4.0, "a very slow lift is seen from the direction of gravity");

    Sim worn;
    worn.table(60.0);
    const double worn_start = worn.t;
    while (worn.detector.on_table() && worn.t < worn_start + 30.0) worn.head(0.1, 1.0f);
    std::printf("  a head that never moves clearly is seen after %.1f s\n", worn.t - worn_start);
    check(worn.t - worn_start < 9.0, "a pulse alone ends the rest");

    Sim knock;
    knock.table(60.0);
    // Typing on the same table, as recorded: 1 to 1.5 deg/s and 0.1 m/s2.
    for (int i = 0; i < static_cast<int>(1.0 * kRate); ++i) {
        const auto wave = static_cast<float>(std::sin(2.0 * kPi * 12.0 * knock.t));
        knock.step({1.5f * wave, 0.0f, 0.0f}, {0.0f, 0.1f * wave, 0.0f});
    }
    knock.table(10.0);
    check(knock.detector.on_table(), "a knock on the table does not end the rest");

    Sim warm;
    warm.table(60.0);
    for (int i = 0; i < static_cast<int>(600 * kRate); ++i) {
        warm.bias.x += static_cast<float>(1.0 / (600 * kRate));
        warm.step({}, {});
    }
    check(warm.detector.on_table(), "a gyro offset that moves with temperature does not end the rest");
}

void test_policy() {
    std::printf("rest_selftest: resting and waking\n");
    using Event = gt::RestMode::Event;
    const double frame = 1.0 / 120.0;
    {
        gt::RestMode rest;
        double now = 0.0;
        bool rested = false;
        for (; now < 200.0; now += frame) rested = rested || rest.update(now, true, 60.0) != Event::None;
        check(!rested && rest.level() == 1.0f, "somebody used the keyboard a minute ago: no rest");
        check(rest.update(now, true, 121.0) == Event::Resting && rest.resting() && !rest.dark() &&
                  rest.level() > 0.9f,
              "no input for two minutes: rest begins with a fade, not a cut");
        const double start = now;
        while (!rest.dark() && now < start + 5.0) rest.update(now += frame, true, 121.0);
        std::printf("  dark after %.2f s\n", now - start);
        check(rest.dark() && now - start > 1.4 && now - start < 1.6, "dark after the 1.5 s fade");
        check(rest.update(now += 0.25, true, 0.0) == Event::None && rest.dark(),
              "keyboard or mouse alone does not wake it");
        now += 0.25;
        check(rest.update(now, false, 0.0) == Event::Awake && !rest.resting() && !rest.dark() &&
                  rest.level() == 0.0f,
              "picked up: awake and capturing, but no old desktop image is shown");
        const double woke = now;
        rest.update(now += frame, false, 0.0);
        check(rest.level() > 0.05f, "the picture is back from the next frame on");
        while (rest.level() < 1.0f && now < woke + 1.0) rest.update(now += frame, false, 0.0);
        std::printf("  full brightness %.0f ms after waking\n", (now - woke) * 1000.0);
        check(now - woke < 0.12, "full brightness within 120 ms");
        check(std::strcmp(rest.wake_reason(), "the glasses moved") == 0 && rest.rested_s() > 1.9,
              "the log knows why and how long");
    }
    {
        gt::RestMode rest;
        rest.update(0.0, false, 500.0);
        rest.update(1.0, true, 500.0);
        rest.wake(2.0, "hotkey");
        check(rest.update(2.0, true, 500.0) == Event::Awake && !rest.resting(), "a hotkey wakes it on the table");
        bool rested = false;
        for (double t = 2.0; t < 51.0; t += frame) rested = rested || rest.update(t, true, 500.0) == Event::Resting;
        check(!rested, "and keeps it awake for 50 s");
        check(rest.update(53.0, true, 500.0) == Event::Resting, "then it may rest again");
        rest.set_enabled(false);
        check(rest.update(53.1, true, 500.0) == Event::Awake && !rest.resting(), "switching it off wakes it");
        rested = false;
        for (double t = 53.1; t < 300.0; t += 0.1) rested = rested || rest.update(t, true, 900.0) != Event::None;
        check(!rested && rest.level() == 1.0f, "switched off: never rests");
    }
    {
        gt::OldPictures old;
        check(!old.hidden(0, 1.0), "nothing is hidden before a rest");
        old.darken(100.0);
        check(old.hidden(0, 100.0) && old.hidden(1, 100.0) && old.hidden(2, 100.0),
              "after a rest no screen shows its old picture");
        old.updated(0);
        old.unchanged(1);
        old.capture_restarted(2);
        old.unchanged(2);
        check(!old.hidden(0, 100.01) && !old.hidden(1, 100.01),
              "a new picture, or none because nothing changed, shows the screen");
        check(old.hidden(2, 100.01), "a capture that started again has to deliver a picture first");
        old.updated(2);
        check(!old.hidden(2, 100.02), "then its screen is back");
        old.capture_restarted(2);
        check(!old.hidden(2, 100.03), "a restart in normal use hides nothing");
        old.darken(200.0);
        old.capture_restarted(0);
        old.awake(230.0);
        check(old.hidden(0, 231.9) && !old.hidden(0, 232.0),
              "a long layout change in between does not use up the two seconds, or forget the restart");
        old.awake(200.0);
        check(old.hidden(0, 201.9) && !old.hidden(0, 202.0), "a capture that never delivers hides it for 2 s at most");
    }
    {
        // Picked up in the middle of the fade: back up from where it was.
        gt::RestMode rest;
        rest.update(0.0, true, 500.0);
        double now = 60.0;
        rest.update(now, true, 500.0);
        for (int i = 0; i < 60; ++i) rest.update(now += frame, true, 500.0);
        const float half = rest.level();
        rest.update(now += frame, false, 500.0);
        rest.update(now += frame, false, 500.0);
        check(half > 0.5f && half < 0.8f && rest.level() > half, "a pick-up during the fade turns it around");
    }
}

// --- Replay of recordings --------------------------------------------------

int replay(const char* path, double skip_from, double skip_to) {
    std::FILE* file = nullptr;
    if (fopen_s(&file, path, "rb") != 0 || file == nullptr) {
        std::printf("%s: cannot open\n", path);
        return 1;
    }
    gt::TableDetector detector;
    char line[512];
    double first_s = -1.0;
    double now_s = 0.0;
    double since = 0.0;
    double resting_total = 0.0;
    uint32_t seen = 0;
    bool was = false;
    std::vector<float> gyro, accel;
    // How far above the limits each window is, and the smallest such factor
    // over any 50 s in a row: that much stiller the wearer would have to be.
    const gt::TableDetector::Config limits;
    constexpr size_t kHoldWindows = 25;
    std::vector<std::pair<float, float>> run;
    float margin_gyro = 1e9f;
    float margin_accel = 1e9f;
    std::printf("%s\n", path);
    while (std::fgets(line, sizeof(line), file) != nullptr) {
        double v[8];
        char* p = line;
        bool ok = true;
        for (double& value : v) {
            char* end = nullptr;
            value = std::strtod(p, &end);
            ok = ok && end != p;
            p = *end == ',' ? end + 1 : end;
        }
        if (!ok) continue;
        if (first_s < 0.0) first_s = v[0] * 1e-6;
        now_s = v[0] * 1e-6 - first_s;
        detector.add_sample({static_cast<float>(v[2]), static_cast<float>(v[3]), static_cast<float>(v[4])},
                            {static_cast<float>(v[5]), static_cast<float>(v[6]), static_cast<float>(v[7])},
                            static_cast<uint32_t>(v[1]));
        if (detector.windows() != seen) {
            seen = detector.windows();
            if (now_s >= skip_from && now_s < skip_to) {
                run.clear();
            } else {
                gyro.push_back(detector.gyro_spread_degs());
                accel.push_back(detector.accel_spread_mps2());
                run.push_back({gyro.back() / limits.quiet_gyro_degs,
                               accel.back() / limits.quiet_accel_mps2});
            }
            // The loudest window decides whether 50 s in a row count.
            if (run.size() >= kHoldWindows) {
                float g = 0.0f;
                float a = 0.0f;
                for (size_t i = run.size() - kHoldWindows; i < run.size(); ++i) {
                    g = std::max(g, run[i].first);
                    a = std::max(a, run[i].second);
                }
                margin_gyro = std::min(margin_gyro, g);
                margin_accel = std::min(margin_accel, a);
            }
        }
        if (detector.on_table() != was) {
            was = detector.on_table();
            if (was) since = now_s;
            else resting_total += now_s - since;
            std::printf("  %9.3f s: %s\n", now_s, was ? "put down (still for 50 s)" : "picked up");
        }
    }
    std::fclose(file);
    if (was) resting_total += now_s - since;
    std::sort(gyro.begin(), gyro.end());
    std::sort(accel.begin(), accel.end());
    const auto at = [](const std::vector<float>& list, double share) {
        return list.empty() ? 0.0f : list[static_cast<size_t>(share * static_cast<double>(list.size() - 1))];
    };
    std::printf("  %.0f s, %zu windows, counted as put down %.0f s\n", now_s, gyro.size(), resting_total);
    for (const double share : {0.0, 0.01, 0.5, 0.95}) {
        std::printf("    p%-3.0f gyro %.4f deg/s   accelerometer %.4f m/s2\n", share * 100.0,
                    at(gyro, share), at(accel, share));
    }
    if (margin_gyro < 1e9f) {
        std::printf("    stillest 50 s: %.1f times above the gyro limit, %.1f times above the "
                    "accelerometer limit\n",
                    margin_gyro, margin_accel);
    }
    return 0;
}

}  // namespace

int main(int argc, char** argv) {
    if (argc > 1 && std::strcmp(argv[1], "--replay") == 0) {
        double skip_from = 0.0;
        double skip_to = 0.0;
        int first = 2;
        if (argc > 3 && std::strcmp(argv[2], "--skip") == 0) {
            char* end = nullptr;
            skip_from = std::strtod(argv[3], &end);
            skip_to = *end == '-' ? std::strtod(end + 1, nullptr) : skip_from;
            first = 4;
        }
        if (first >= argc) {
            std::printf("usage: rest_selftest --replay [--skip A-B] FILE...\n");
            return 2;
        }
        int failures = 0;
        for (int i = first; i < argc; ++i) failures += replay(argv[i], skip_from, skip_to);
        return failures;
    }
    test_detector();
    test_pick_up();
    test_policy();
    std::printf("rest_selftest: %s\n", g_failures == 0 ? "all passed" : "FAILED");
    return g_failures == 0 ? 0 : 1;
}
