// stutter_selftest - the late-frame counter, the choice of the program that
// kept the graphics chip busy, and the status keys. Opens no window and changes
// nothing; the last part reads the real GPU counters once (informational).

#include "app/gpu_usage.h"
#include "app/late_frames.h"
#include "app/smoothness_status.h"
#include "app/stutter_watch.h"
#include "tools/worn_1223_gaps.h"

#include <chrono>
#include <cstdio>
#include <map>
#include <string>
#include <thread>
#include <vector>

namespace {

int failures = 0;

void check(bool condition, const std::string& label) {
    std::printf("  [%s] %s\n", condition ? "PASS" : "FAIL", label.c_str());
    if (!condition) ++failures;
}

// A render loop on a display with this rate, already past start-up.
struct Loop {
    explicit Loop(int hz) : period(1.0 / hz) {
        counter.set_refresh_hz(hz);
        counter.frame(now, true);
        run(1.5);
    }
    void gap(double seconds) {
        now += seconds;
        counter.frame(now, true);
    }
    // Turns on time, up to 1.5 ms early or late like the recorded ones.
    void run(double seconds) {
        const double from = now;
        for (int i = 1; i * period <= seconds; ++i) {
            counter.frame(from + i * period + ((i * 7) % 5 - 2) * 0.00075, true);
        }
        now = from + seconds;
    }
    gt::LateFrameCounter counter;
    double period;
    double now = 0.0;
};

bool stats(const gt::LateFrameStats& s, uint64_t missed, uint64_t freezes) {
    return s.missed == missed && s.freezes == freezes;
}

void test_counter() {
    std::printf("stutter_selftest: late frames\n");
    for (const int hz : {60, 120, 144}) {
        Loop loop(hz);
        loop.run(60.0);
        check(stats(loop.counter.session(), 0, 0) && loop.counter.session().longest_ms == 0.0,
              "a minute of jittery but punctual frames counts nothing at " + std::to_string(hz) + " Hz");
    }
    {
        Loop loop(120);
        loop.gap(2.0 / 120.0);
        check(stats(loop.counter.session(), 1, 0), "120 Hz: one missed refresh is late, not a freeze");
        loop.gap(3.0 / 120.0);
        check(stats(loop.counter.session(), 3, 1), "120 Hz: 25 ms is a freeze");
        loop.gap(0.0249);
        check(stats(loop.counter.session(), 5, 2), "and stays one when the clock reads 24.9 ms");
        loop.gap(6.0 / 120.0);
        check(stats(loop.counter.session(), 10, 3) && loop.counter.session().longest_ms > 49.9 &&
                  loop.counter.session().longest_ms < 50.1,
              "50 ms is five missed refreshes and the longest gap");
        check(stats(loop.counter.take_second(), 10, 3) && stats(loop.counter.take_second(), 0, 0) &&
                  stats(loop.counter.session(), 10, 3),
              "a second is handed out once, the session keeps counting");
    }
    {
        Loop loop(60);
        loop.gap(2.0 / 60.0);
        check(stats(loop.counter.session(), 1, 1), "60 Hz: one missed refresh is a 33 ms freeze");
        Loop same_gap(120);
        same_gap.gap(1.0 / 60.0);
        Loop slow(60);
        slow.gap(1.0 / 60.0);
        check(stats(same_gap.counter.session(), 1, 0) && stats(slow.counter.session(), 0, 0),
              "the same 16.7 ms is late at 120 Hz and on time at 60 Hz");
    }

    // Deliberate pauses.
    {
        gt::LateFrameCounter counter;
        counter.set_refresh_hz(120);
        for (double t = 0.0; t < 6.0; t += 0.05) counter.frame(t, false);
        check(stats(counter.session(), 0, 0) && !counter.started(), "start-up is not counted");
        for (double t = 6.0; t < 6.9; t += 0.05) counter.frame(t, true);
        check(stats(counter.session(), 0, 0) && counter.started(), "nor is the first second after it");
        for (double t = 7.05; t < 7.5; t += 0.05) counter.frame(t, false);
        check(counter.session().freezes >= 8, "after that it counts, also when the sensor drops out");
    }
    {
        Loop loop(120);
        loop.counter.skip();
        loop.gap(3.2);
        loop.gap(0.06);
        loop.run(0.9);
        check(stats(loop.counter.session(), 0, 0), "a layout reload and the second after it are not counted");
        loop.run(0.2);
        loop.gap(0.05);
        check(stats(loop.counter.session(), 5, 1), "a freeze later is");
        loop.counter.skip();
        loop.gap(0.03);
        loop.gap(0.05);
        check(stats(loop.counter.session(), 10, 2), "a short display check hides only its own gap");
        loop.gap(3600.0);
        check(stats(loop.counter.session(), 10, 2), "a sleeping PC is not a freeze");
        loop.counter.set_refresh_hz(60);
        loop.gap(1.0 / 30.0);
        check(stats(loop.counter.session(), 10, 2), "a change of the display's rate is not a freeze");
        for (int i = 0; i < 300; ++i) {
            loop.counter.skip();
            loop.gap(0.2);
        }
        check(stats(loop.counter.session(), 10, 2), "a loop that rests on purpose counts nothing");
    }
    {
        Loop loop(120);
        loop.counter.set_refresh_hz(0);
        loop.run(1.5);
        loop.gap(0.1);
        check(stats(loop.counter.session(), 0, 0) && !loop.counter.started(),
              "an unknown display rate counts nothing");
    }

    // "Right now".
    {
        Loop loop(120);
        loop.gap(0.05);
        loop.gap(0.05);
        loop.counter.take_second();
        check(loop.counter.smooth(), "two freezes in five seconds still pass as smooth");
        loop.gap(0.05);
        loop.counter.take_second();
        check(!loop.counter.smooth(), "three do not");
        for (int i = 0; i < 4; ++i) loop.counter.take_second();
        check(loop.counter.smooth(), "smooth again once the first of them is five seconds old");
        for (int i = 0; i < 61; ++i) loop.gap(2.0 / 120.0);
        loop.counter.take_second();
        check(!loop.counter.smooth(), "many single missed refreshes are not smooth either");
    }
}

// 11 s of the worn session of 2026-12-23: smooth, then freezes from second 78.
void test_worn_session() {
    std::printf("stutter_selftest: 11 s of the worn session of 2026-12-23\n");
    gt::LateFrameCounter replay;
    replay.set_refresh_hz(120);
    double t = gt::kWorn1223StartS - 1.5;
    while (t < gt::kWorn1223StartS - 0.004) {
        replay.frame(t, true);
        t += 1.0 / 120.0;
    }
    t = gt::kWorn1223StartS;
    replay.frame(t, true);
    int second = static_cast<int>(t);
    std::map<int, gt::LateFrameStats> seconds;
    std::map<int, bool> smooth;
    const auto close = [&] {
        seconds[second] = replay.take_second();
        smooth[second] = replay.smooth();
        std::printf("    %d s: %2llu missed, %llu freezes, longest %2.0f ms, %s\n", second,
                    static_cast<unsigned long long>(seconds[second].missed),
                    static_cast<unsigned long long>(seconds[second].freezes), seconds[second].longest_ms,
                    smooth[second] ? "smooth" : "not smooth");
    };
    for (const unsigned char gap : gt::kWorn1223GapsMs) {
        t += gap / 1000.0;
        if (static_cast<int>(t) != second) {
            close();
            second = static_cast<int>(t);
        }
        replay.frame(t, true);
    }
    close();
    // Counted from the file with a separate script: 156 refreshes, 31 gaps of
    // 25 ms or more, the longest 75 ms.
    check(stats(replay.session(), 156, 31) && replay.session().longest_ms > 74.5 &&
              replay.session().longest_ms < 75.5,
          "the replay finds the 156 missed refreshes, 31 freezes and the 75 ms gap");
    check(seconds[74].missed == 0 && seconds[75].missed == 0 && seconds[76].missed == 0 && smooth[76] && smooth[77],
          "nothing is reported before the other program starts");
    check(!smooth[78] && !smooth[83] && seconds[80].freezes == 5, "it is not smooth from second 78 on");
}

gt::GpuEngineUse use(uint32_t pid, uint64_t adapter, const wchar_t* engine, double percent) {
    return gt::GpuEngineUse{pid, adapter, engine, percent};
}

void test_gpu_user() {
    std::printf("stutter_selftest: who used the graphics chip\n");
    gt::GpuEngineUse parsed;
    check(gt::parse_gpu_engine_instance(L"pid_34884_luid_0x00000001_0x000111AF_phys_0_eng_5_engtype_Compute", parsed) &&
              parsed.pid == 34884 && parsed.adapter == 0x1000111AFull && parsed.engine == L"Compute",
          "a counter name gives the process, the chip and the part of it");
    check(gt::parse_gpu_engine_instance(L"pid_4_luid_0x00000000_0x000111AF_phys_0_eng_10_engtype_", parsed) &&
              parsed.engine.empty() && !gt::parse_gpu_engine_instance(L"_Total", parsed),
          "a part without a name is kept, other names are refused");

    const std::map<uint32_t, gt::ProcessName> names = {
        {1, {L"dwm.exe", L"Desktop Window Manager"}}, {2, {L"spatial_desk.exe", L""}},
        {3, {L"Murmur.exe", L"Murmur"}},              {4, {L"chrome.exe", L"Google Chrome"}},
        {5, {L"CSRSS.EXE", L""}},                     {6, {L"tool.v2.exe", L""}},
        {7, {L"RayNeo Spatial.exe", L"RayNeo Spatial"}}};
    const auto name_of = [&](uint32_t pid) {
        const auto found = names.find(pid);
        return found == names.end() ? gt::ProcessName{} : found->second;
    };
    std::vector<gt::GpuEngineUse> uses = {
        use(1, 9, L"3D", 60.0),  use(2, 9, L"3D", 80.0),          use(3, 9, L"Compute", 37.2), use(3, 9, L"3D", 1.0),
        use(4, 9, L"3D", 12.0),  use(4, 9, L"VideoDecode", 55.0), use(5, 9, L"3D", 70.0),      use(7, 9, L"3D", 65.0),
        use(99, 9, L"3D", 90.0), use(6, 5, L"3D", 95.0)};
    gt::GpuUser user = gt::pick_gpu_user(uses, 9, name_of);
    check(user.name == "Murmur" && user.exe == "Murmur.exe" && user.percent == 37,
          "the busiest other program is named; ours, dwm, csrss, a finished process, video decoding and "
          "another graphics chip are not");
    user = gt::pick_gpu_user(uses, 5, name_of);
    check(user.name == "tool.v2" && user.percent == 95, "without a description the file name is used");
    uses = {use(1, 9, L"3D", 60.0), use(3, 9, L"Compute", 9.0)};
    check(gt::pick_gpu_user(uses, 9, name_of).name.empty(), "nobody is named for a few percent");

    gt::GpuLookSchedule schedule;
    using Step = gt::GpuLookSchedule::Step;
    int begun = 0;
    for (double t = 0.0; t < 100.0; t += 0.5) begun += schedule.step(t, true) != Step::Nothing;
    check(begun == 0, "no look at all while it is smooth");
    int finished = 0;
    for (double t = 100.0; t < 160.0; t += 0.5) {
        const Step step = schedule.step(t, false);
        begun += step == Step::Begin;
        finished += step == Step::Finish;
    }
    check(begun == 4 && finished == 4, "one look every 15 s while it is not");
    check(schedule.step(160.0, false) == Step::Begin && schedule.step(160.5, true) == Step::Nothing &&
              schedule.step(161.0, true) == Step::Finish,
          "a look that has begun is finished after a second");
}

void test_status_keys() {
    std::printf("stutter_selftest: status keys\n");
    check(gt::smoothness_status_lines({}).empty(), "nothing is written before counting starts");
    gt::SmoothnessStatus status;
    status.reported = true;
    status.smooth = false;
    status.late_frames = 812;
    status.freezes = 190;
    status.longest_freeze_ms = 108.3;
    check(gt::smoothness_status_lines(status) ==
              "smooth=0\nlate_frames=812\nfreezes=190\nlongest_freeze_ms=108.3\n",
          "no program is mentioned before a look");
    status.gpu_looked = true;
    status.gpu_user = "a=b\nstate=failed";
    status.gpu_user_pct = 37;
    const std::string text = gt::smoothness_status_lines(status);
    check(text.find("gpu_user=a b state failed\ngpu_user_pct=37\n") != std::string::npos,
          "a program's name cannot add keys of its own");
}

void test_held_up() {
    std::printf("stutter_selftest: what held up a freeze\n");
    gt::StutterWatch watch(nullptr, 120);
    double t = 0.0;
    // One turn: other work, copying, drawing, waiting (seconds each).
    const auto turn = [&](double other, double capture, double draw, double wait) {
        watch.done(gt::LoopStep::Other, t += other);
        watch.done(gt::LoopStep::Capture, t += capture);
        watch.done(gt::LoopStep::Draw, t += draw);
        watch.done(gt::LoopStep::Wait, t += wait);
        watch.frame(t, true);
    };
    while (t < 3.0) turn(0.0001, 0.0003, 0.0004, 1.0 / 120.0 - 0.0008);
    watch.second();
    turn(0.0001, 0.0003, 0.0004, 0.0492);  // the display
    turn(0.0001, 0.0003, 0.0004, 0.0492);
    turn(0.0001, 0.0003, 0.0450, 0.0046);  // drawing
    turn(0.0400, 0.0003, 0.0004, 0.0093);  // other work
    turn(0.0001, 0.0003, 0.0004, 0.0159);  // late, but no freeze
    const std::string line = watch.second();
    std::printf("  %s", line.c_str());
    check(line.find("held up by: waiting for the display 2, drawing 1, other work 1\n") != std::string::npos,
          "each freeze is put down to the longest part of its turn");
    turn(0.0001, 0.0003, 0.0004, 0.0159);
    check(watch.second().find("held up") == std::string::npos &&
              watch.session_line().find("waiting for the display 2, drawing 1, other work 1") != std::string::npos,
          "the next second starts from nothing, the session adds up");
}

void test_watch() {
    std::printf("stutter_selftest: the whole watch, with this PC's own counters\n");
    gt::StutterWatch watch(nullptr, 120);
    double t = 0.0;
    while (t < 3.0) watch.frame(t += 1.0 / 120.0, true);
    check(watch.second().empty() && watch.look(t).empty() && watch.session_line().empty() && watch.status().reported &&
              watch.status().smooth && !watch.status().gpu_looked,
          "smooth: no log line, no look");
    for (int i = 0; i < 4; ++i) watch.frame(t += 0.05, true);
    const std::string line = watch.second();
    std::printf("  %s", line.c_str());
    check(line.find("20 refreshes missed, 4 freezes, longest gap 50 ms") != std::string::npos &&
              !watch.status().smooth && !watch.session_line().empty(),
          "four 50 ms gaps make a log line");
    using Clock = std::chrono::steady_clock;
    const auto since = [](Clock::time_point from) {
        return std::chrono::duration<double, std::milli>(Clock::now() - from).count();
    };
    auto from = Clock::now();
    watch.look(t);
    const double begin_ms = since(from);
    std::this_thread::sleep_for(std::chrono::milliseconds(1000));
    from = Clock::now();
    const std::string found = watch.look(t + 1.0);
    std::printf("  look: begin %.1f ms, finish %.1f ms\n%s", begin_ms, since(from), found.c_str());
    check(!found.empty(), "a look ends with a log line, on a PC without GPU counters too");
}

}  // namespace

int main() {
    test_counter();
    test_held_up();
    test_worn_session();
    test_gpu_user();
    test_status_keys();
    test_watch();
    std::printf("stutter_selftest: %s (%d failures)\n", failures == 0 ? "PASS" : "FAIL", failures);
    return failures == 0 ? 0 : 1;
}
