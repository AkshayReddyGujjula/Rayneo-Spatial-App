#include "render/screen_visibility.h"

#include <algorithm>
#include <cmath>
#include <cstddef>

namespace gt {
namespace {

constexpr float kPi = 3.14159265358979323846f;
constexpr float kNearPlane = 0.05f;  // Renderer::render's near plane

struct Point {
    float x;
    float y;
    float z;
};

// Signed distance (any positive scale) to each clip plane; inside is >= 0.
float plane_distance(int plane, const Point& p, const ViewCone& cone) {
    switch (plane) {
        case 0: return p.z - kNearPlane;
        case 1: return p.z * cone.tan_x - p.x;
        case 2: return p.z * cone.tan_x + p.x;
        case 3: return p.z * cone.tan_y - p.y;
        default: return p.z * cone.tan_y + p.y;
    }
}

}  // namespace

ViewCone make_view_cone(float fov_horizontal_deg, float aspect, float margin_deg) {
    const float half_x = fov_horizontal_deg * kPi / 360.0f;
    const float half_y = std::atan(std::tan(half_x) / aspect);
    const float margin = margin_deg * kPi / 180.0f;
    // The planes only make sense below 90 degrees per side.
    constexpr float kLimit = 85.0f * kPi / 180.0f;
    return ViewCone{std::tan(std::clamp(half_x + margin, 0.0f, kLimit)),
                    std::tan(std::clamp(half_y + margin, 0.0f, kLimit))};
}

bool screen_in_view(const std::array<ScreenGeometryVertex, 6>& quad, const Quat& head,
                    const CameraSigns& signs, const ViewCone& cone) {
    DirectX::XMFLOAT4X4 view;
    DirectX::XMStoreFloat4x4(&view, camera_view_matrix(head, signs));
    // Corners in order around the quad (see make_screen_quad). Each of the
    // five planes can add at most one vertex to the convex polygon.
    constexpr size_t kCorners[4] = {0, 1, 2, 5};
    std::array<Point, 12> polygon{};
    size_t count = 0;
    for (const size_t corner : kCorners) {
        const ScreenGeometryVertex& v = quad[corner];
        polygon[count++] = Point{
            v.x * view._11 + v.y * view._21 + v.z * view._31 + view._41,
            v.x * view._12 + v.y * view._22 + v.z * view._32 + view._42,
            v.x * view._13 + v.y * view._23 + v.z * view._33 + view._43,
        };
    }
    for (int plane = 0; plane < 5; ++plane) {
        std::array<Point, 12> clipped{};
        size_t kept = 0;
        for (size_t i = 0; i < count; ++i) {
            const Point& a = polygon[i];
            const Point& b = polygon[(i + 1) % count];
            const float da = plane_distance(plane, a, cone);
            const float db = plane_distance(plane, b, cone);
            if (da >= 0.0f) clipped[kept++] = a;
            if ((da >= 0.0f) != (db >= 0.0f)) {
                const float t = da / (da - db);
                clipped[kept++] = Point{a.x + (b.x - a.x) * t, a.y + (b.y - a.y) * t,
                                        a.z + (b.z - a.z) * t};
            }
        }
        if (kept == 0) return false;
        polygon = clipped;
        count = kept;
    }
    return true;
}

int looked_at_screen(int zoomed, std::span<const std::array<ScreenGeometryVertex, 6>> quads,
                     const Quat& head, const CameraSigns& signs) {
    constexpr ViewCone kStraightAhead{1e-4f, 1e-4f};
    if (zoomed >= 0 && static_cast<size_t>(zoomed) < quads.size() &&
        screen_in_view(quads[static_cast<size_t>(zoomed)], head, signs, kStraightAhead)) {
        return zoomed;
    }
    DirectX::XMFLOAT4X4 view;
    DirectX::XMStoreFloat4x4(&view, camera_view_matrix(head, signs));
    int nearest = -1;
    float best = -2.0f;
    for (size_t i = 0; i < quads.size(); ++i) {
        // Twice the centre: bottom left plus top right (see make_screen_quad).
        const float x = quads[i][0].x + quads[i][2].x;
        const float y = quads[i][0].y + quads[i][2].y;
        const float z = quads[i][0].z + quads[i][2].z;
        const float ahead = x * view._13 + y * view._23 + z * view._33;
        const float cosine = ahead / std::sqrt(x * x + y * y + z * z);
        if (cosine > best) {
            best = cosine;
            nearest = static_cast<int>(i);
        }
    }
    return nearest;
}

}  // namespace gt
