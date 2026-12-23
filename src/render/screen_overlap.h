#pragma once

// Decides at layout time whether any two screens can cover the same pixel.
//
// The camera sits at the origin and only rotates, so what a screen covers is a
// fixed cone of directions: whether two screens overlap does not depend on the
// head pose. Without an overlap every pixel is drawn at most once and the depth
// buffer has nothing to decide.

#include "render/screen_geometry.h"

#include <array>
#include <cmath>
#include <cstddef>
#include <span>

namespace gt {

using ScreenQuad = std::array<ScreenGeometryVertex, 6>;

namespace screen_overlap_detail {

struct Direction {
    double x, y, z;
};

inline double dot(const Direction& a, const Direction& b) {
    return a.x * b.x + a.y * b.y + a.z * b.z;
}
inline bool normalize(Direction& d) {
    const double length = std::sqrt(dot(d, d));
    if (!(length > 1e-9)) return false;
    d = {d.x / length, d.y / length, d.z / length};
    return true;
}
inline Direction cross(const Direction& a, const Direction& b) {
    return {a.y * b.z - a.z * b.y, a.z * b.x - a.x * b.z, a.x * b.y - a.y * b.x};
}

// Quads are convex, so two of them are apart exactly when a plane through the
// origin separates their corners. kGap (radians) is more than one pixel of the
// glasses (46 deg / 1920 = 0.0004), which covers rasteriser rounding.
inline bool separated_by(Direction normal, const std::array<Direction, 4>& a,
                         const std::array<Direction, 4>& b) {
    constexpr double kGap = 0.001;
    constexpr double kRounding = 1e-9;
    if (!normalize(normal)) return false;
    double min_a = 1.0, max_a = -1.0, min_b = 1.0, max_b = -1.0;
    for (size_t i = 0; i < 4; ++i) {
        const double da = dot(normal, a[i]);
        const double db = dot(normal, b[i]);
        min_a = da < min_a ? da : min_a;
        max_a = da > max_a ? da : max_a;
        min_b = db < min_b ? db : min_b;
        max_b = db > max_b ? db : max_b;
    }
    return (min_a >= -kRounding && max_b <= kRounding && min_a - max_b >= kGap) ||
           (min_b >= -kRounding && max_a <= kRounding && min_b - max_a >= kGap);
}

}  // namespace screen_overlap_detail

// True when the two screens may touch or overlap as seen from the origin.
// Errs towards true: an unnecessary depth buffer is only a cost.
inline bool screens_may_overlap(const ScreenQuad& first, const ScreenQuad& second) {
    using namespace screen_overlap_detail;
    // make_screen_quad order: bottom-left, bottom-right, top-right, ..., top-left.
    constexpr size_t kCorners[4] = {0, 1, 2, 5};
    std::array<Direction, 4> a{};
    std::array<Direction, 4> b{};
    for (size_t i = 0; i < 4; ++i) {
        const ScreenGeometryVertex& va = first[kCorners[i]];
        const ScreenGeometryVertex& vb = second[kCorners[i]];
        a[i] = {va.x, va.y, va.z};
        b[i] = {vb.x, vb.y, vb.z};
        if (!normalize(a[i]) || !normalize(b[i])) return true;
    }
    for (size_t i = 0; i < 4; ++i) {
        if (separated_by(cross(a[i], a[(i + 1) % 4]), a, b)) return false;
        if (separated_by(cross(b[i], b[(i + 1) % 4]), a, b)) return false;
        for (size_t j = 0; j < 4; ++j) {
            if (separated_by(cross(a[i], b[j]), a, b)) return false;
        }
    }
    return true;
}

inline bool any_screens_may_overlap(std::span<const ScreenQuad> quads) {
    for (size_t i = 0; i < quads.size(); ++i) {
        for (size_t j = i + 1; j < quads.size(); ++j) {
            if (screens_may_overlap(quads[i], quads[j])) return true;
        }
    }
    return false;
}

}  // namespace gt
