#pragma once

// Decides at layout time how screens hide each other, so that the renderer can
// usually do without a depth buffer.
//
// The camera sits at the origin and only rotates, so what a screen covers is a
// fixed cone of directions, and which of two screens is nearer in a given
// direction is fixed too: neither depends on the head pose.
//   * No two screens overlap: every pixel is drawn at most once.
//   * Neighbours only cross at a seam (the shipped default: 1.7 m screens every
//     45 degrees overlap by one degree): each screen's hidden part lies behind
//     the other's plane, so a plane test on the later-drawn screen decides
//     exactly what the depth test would.
//   * Anything else keeps the depth buffer.

#include "render/screen_geometry.h"

#include <algorithm>
#include <array>
#include <cmath>
#include <cstddef>
#include <numeric>
#include <span>
#include <vector>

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

// A screen's plane: normal . p = distance, with distance > 0.
struct ScreenPlane {
    double x = 0.0, y = 0.0, z = 0.0, distance = 1.0;
};

inline ScreenPlane screen_plane(const ScreenQuad& quad) {
    using namespace screen_overlap_detail;
    const Direction u{quad[1].x - static_cast<double>(quad[0].x),
                      quad[1].y - static_cast<double>(quad[0].y),
                      quad[1].z - static_cast<double>(quad[0].z)};
    const Direction v{quad[5].x - static_cast<double>(quad[0].x),
                      quad[5].y - static_cast<double>(quad[0].y),
                      quad[5].z - static_cast<double>(quad[0].z)};
    Direction n = cross(u, v);
    normalize(n);
    const double d = dot(n, {quad[0].x, quad[0].y, quad[0].z});
    return d < 0.0 ? ScreenPlane{-n.x, -n.y, -n.z, -d} : ScreenPlane{n.x, n.y, n.z, d};
}

// True when some part of `screen` lies behind the plane of `other` and all of
// that part is covered by `other` (its corners by more than a pixel): then
// "behind the plane" and "hidden by the other screen" are the same thing.
inline bool behind_plane_means_hidden(const ScreenQuad& screen, const ScreenQuad& other) {
    using namespace screen_overlap_detail;
    constexpr double kInside = 0.0005;     // radians, about one pixel
    constexpr double kOnTheSeam = -1e-6;  // equal neighbours end level there
    constexpr size_t kCorners[4] = {0, 1, 2, 5};
    const ScreenPlane plane = screen_plane(other);
    const auto behind = [&](const Direction& p) {
        return plane.x * p.x + plane.y * p.y + plane.z * p.z - plane.distance;
    };
    std::array<Direction, 4> edges{};  // inward normals of the other's cone
    Direction centre{0, 0, 0};
    for (size_t i = 0; i < 4; ++i) {
        const ScreenGeometryVertex& c = other[kCorners[i]];
        centre = {centre.x + c.x, centre.y + c.y, centre.z + c.z};
    }
    for (size_t i = 0; i < 4; ++i) {
        const ScreenGeometryVertex& a = other[kCorners[i]];
        const ScreenGeometryVertex& b = other[kCorners[(i + 1) % 4]];
        edges[i] = cross({a.x, a.y, a.z}, {b.x, b.y, b.z});
        if (!normalize(edges[i])) return false;
        if (dot(edges[i], centre) < 0.0) edges[i] = {-edges[i].x, -edges[i].y, -edges[i].z};
    }
    const auto covered = [&](Direction p, double margin) {
        if (!normalize(p)) return false;
        for (const Direction& edge : edges) {
            if (dot(edge, p) < margin) return false;
        }
        return true;
    };
    // The part behind the plane is a convex polygon: check its corners.
    bool any = false;
    for (size_t i = 0; i < 4; ++i) {
        const ScreenGeometryVertex& va = screen[kCorners[i]];
        const ScreenGeometryVertex& vb = screen[kCorners[(i + 1) % 4]];
        const Direction a{va.x, va.y, va.z};
        const Direction b{vb.x, vb.y, vb.z};
        const double sa = behind(a);
        const double sb = behind(b);
        if (sa >= 0.0) {
            any = true;
            if (!covered(a, kInside)) return false;
        }
        if ((sa >= 0.0) != (sb >= 0.0)) {
            const double t = sa / (sa - sb);
            if (!covered({a.x + (b.x - a.x) * t, a.y + (b.y - a.y) * t, a.z + (b.z - a.z) * t},
                         kOnTheSeam)) {
                return false;
            }
        }
    }
    return any;
}

struct ScreenOcclusion {
    static constexpr size_t kMaxSeams = 4;  // per screen

    bool needs_depth = false;
    // Draw order: most central first, so the screen that fills the view is the
    // one that never needs a plane test.
    std::vector<size_t> order;
    // Per screen: the neighbours it crosses. Drawn later than a neighbour, it
    // skips its own part behind that neighbour's plane; its cursor (drawn after
    // every screen) does so for all of them.
    std::vector<std::vector<size_t>> seams;

    bool has_seams() const {
        return std::any_of(seams.begin(), seams.end(), [](const auto& s) { return !s.empty(); });
    }
};

inline ScreenOcclusion plan_screen_occlusion(std::span<const ScreenQuad> quads) {
    ScreenOcclusion plan;
    plan.order.resize(quads.size());
    std::iota(plan.order.begin(), plan.order.end(), size_t{0});
    plan.seams.resize(quads.size());
    for (size_t i = 0; i < quads.size(); ++i) {
        for (size_t j = i + 1; j < quads.size(); ++j) {
            if (!screens_may_overlap(quads[i], quads[j])) continue;
            if (!behind_plane_means_hidden(quads[i], quads[j]) ||
                !behind_plane_means_hidden(quads[j], quads[i]) ||
                plan.seams[i].size() == ScreenOcclusion::kMaxSeams ||
                plan.seams[j].size() == ScreenOcclusion::kMaxSeams) {
                plan.needs_depth = true;
                plan.seams.assign(quads.size(), {});
                return plan;
            }
            plan.seams[i].push_back(j);
            plan.seams[j].push_back(i);
        }
    }
    const auto forwardness = [&](size_t index) {
        const double x = quads[index][0].x + static_cast<double>(quads[index][2].x);
        const double y = quads[index][0].y + static_cast<double>(quads[index][2].y);
        const double z = quads[index][0].z + static_cast<double>(quads[index][2].z);
        return z / std::sqrt(x * x + y * y + z * z);
    };
    std::stable_sort(plan.order.begin(), plan.order.end(),
                     [&](size_t a, size_t b) { return forwardness(a) > forwardness(b); });
    return plan;
}

}  // namespace gt
