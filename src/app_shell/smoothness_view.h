#pragma once

// What the Diagnostics page's Smoothness card says, from the engine's numbers.

#include "app/smoothness_status.h"

#include <string>

namespace gt {

struct SmoothnessView {
    enum class Tone { Neutral, Ok, Warning };
    std::wstring badge;
    Tone tone = Tone::Neutral;
    std::wstring late_label;
    std::wstring late_frames;     // "1,204", or a dash without numbers
    std::wstring longest_freeze;  // "108 ms", "None", or a dash
    std::wstring detail;
};

// engine_running: the numbers are live; otherwise they are the last session's.
SmoothnessView smoothness_view(const SmoothnessStatus& status, bool engine_running);

}  // namespace gt
