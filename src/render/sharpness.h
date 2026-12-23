#pragma once

#include <algorithm>

namespace gt {

// "Sharper text" strength as the slider shows it, 0..100 %.
inline constexpr int kSharpnessDefaultPct = 50;

// How far the picture is pushed from the plain bilinear one (0) along the line
// to the Catmull-Rom one (1, the default slider position) and as far again
// beyond it (2). Pushed further, words look bold or thin depending on how they
// fall between the pixels (gpu_selftest prints that as "uneven").
inline float sharpness_amount(int pct) {
    return static_cast<float>(std::clamp(pct, 0, 100)) / static_cast<float>(kSharpnessDefaultPct);
}

}  // namespace gt
