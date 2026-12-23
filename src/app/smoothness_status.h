#pragma once

// The stutter report's part of engine-status.txt, used by both sides. All keys
// are optional: an older engine writes none of them, and an older controller
// ignores them.
//
//   smooth             1 or 0, right now (LateFrameCounter::smooth)
//   late_frames        refreshes missed this session
//   freezes            gaps of 25 ms or more this session
//   longest_freeze_ms  the longest late gap this session
//   gpu_user           after a look at the graphics chip during freezes: the
//                      other program that used it most, empty = none stood out
//   gpu_user_pct       its share of the busiest part of the chip

#include "app/engine_protocol.h"

#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <string>

namespace gt {

struct SmoothnessStatus {
    bool reported = false;
    bool smooth = true;
    uint64_t late_frames = 0;
    uint64_t freezes = 0;
    double longest_freeze_ms = 0.0;
    bool gpu_looked = false;
    std::string gpu_user;
    int gpu_user_pct = 0;
};

inline std::string smoothness_status_lines(const SmoothnessStatus& s) {
    if (!s.reported) return {};
    char numbers[192];
    std::snprintf(numbers, sizeof(numbers),
                  "smooth=%d\nlate_frames=%llu\nfreezes=%llu\nlongest_freeze_ms=%.1f\n", s.smooth ? 1 : 0,
                  static_cast<unsigned long long>(s.late_frames), static_cast<unsigned long long>(s.freezes),
                  s.longest_freeze_ms);
    std::string text = numbers;
    if (s.gpu_looked) {
        text += "gpu_user=" + engine_status_sanitize(s.gpu_user) + "\n";
        text += "gpu_user_pct=" + std::to_string(s.gpu_user_pct) + "\n";
    }
    return text;
}

// Takes one key of the status file; false when it is not one of these.
inline bool parse_smoothness_key(const std::string& key, const std::string& value, SmoothnessStatus& s) {
    if (key == "smooth") {
        s.reported = value == "0" || value == "1";
        s.smooth = value != "0";
    } else if (key == "late_frames") {
        s.late_frames = std::strtoull(value.c_str(), nullptr, 10);
    } else if (key == "freezes") {
        s.freezes = std::strtoull(value.c_str(), nullptr, 10);
    } else if (key == "longest_freeze_ms") {
        const double ms = std::strtod(value.c_str(), nullptr);
        s.longest_freeze_ms = ms > 0.0 && ms < 1e7 ? ms : 0.0;
    } else if (key == "gpu_user") {
        s.gpu_looked = true;
        s.gpu_user = value;
    } else if (key == "gpu_user_pct") {
        const long pct = std::strtol(value.c_str(), nullptr, 10);
        s.gpu_user_pct = pct > 0 && pct <= 100 ? static_cast<int>(pct) : 0;
    } else {
        return false;
    }
    return true;
}

}  // namespace gt
