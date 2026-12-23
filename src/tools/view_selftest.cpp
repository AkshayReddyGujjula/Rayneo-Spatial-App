// view_selftest - offline "virtual glasses" harness for the spatial view.
//
// It renders the real three-screen layout through the project's exact camera
// math (gt::camera_view_matrix / gt::camera_applied_euler / gt::make_screen_quad)
// for a sequence of head poses, checks the geometry numerically, and writes a
// small dependency-free software-rasterised PPM per scenario so a human or an
// agent can LOOK at the result without the physical glasses.
//
// It deliberately links only the pure-logic translation units
// (render/camera.cpp, render/screen_geometry.cpp, layout/layout.cpp,
// imu/pose_estimator.cpp, imu/fusion.cpp) - no D3D, no image libraries, no HID.
//
// Usage: view_selftest [output_directory]   (default: "scratch")
//
// NOTE: the pan-and-return scenario drives the REAL gt::PoseEstimator, which is
// being changed concurrently. Its assertion is clearly labelled "(tunable)" and
// the measured numbers are always printed so the limit can be re-tuned later.

#include "app/capture_schedule.h"
#include "app/housekeeping.h"
#include "capture/capture_surface_state.h"
#include "imu/fusion.h"
#include "imu/pose_estimator.h"
#include "layout/layout.h"
#include "render/camera.h"
#include "render/desktop_rotation.h"
#include "render/screen_geometry.h"
#include "render/screen_visibility.h"
#include "render/screen_overlap.h"
#include "render/screen_zoom.h"

#include <DirectXMath.h>

#include <algorithm>
#include <array>
#include <chrono>
#include <cmath>
#include <cstdint>
#include <cstdio>
#include <filesystem>
#include <fstream>
#include <iterator>
#include <random>
#include <string>
#include <thread>
#include <vector>

namespace {

using namespace DirectX;

constexpr float kPi = 3.14159265358979323846f;
constexpr float kDeg = kPi / 180.0f;

constexpr int kImageWidth = 640;
constexpr int kImageHeight = 360;
constexpr float kNear = 0.05f;

int g_failures = 0;

void check(bool ok, const std::string& label) {
    std::printf("  [%s] %s\n", ok ? "PASS" : "FAIL", label.c_str());
    if (!ok) {
        ++g_failures;
    }
}

// ---------------------------------------------------------------------------
// Quaternion helpers
// ---------------------------------------------------------------------------

gt::Quat quat_axis(float ax, float ay, float az, float degrees) {
    const float n = std::sqrt(ax * ax + ay * ay + az * az);
    if (n < 1e-9f) {
        return gt::Quat{};
    }
    const float half = degrees * 0.5f * kDeg;
    const float s = std::sin(half) / n;
    return gt::Quat{std::cos(half), ax * s, ay * s, az * s};
}

gt::Quat quat_mul(const gt::Quat& a, const gt::Quat& b) {
    return gt::Quat{
        a.w * b.w - a.x * b.x - a.y * b.y - a.z * b.z,
        a.w * b.x + a.x * b.w + a.y * b.z - a.z * b.y,
        a.w * b.y - a.x * b.z + a.y * b.w + a.z * b.x,
        a.w * b.z + a.x * b.y - a.y * b.x + a.z * b.w,
    };
}

// Build the head-relative quaternion that gt::camera_applied_euler reports as
// exactly (yaw, pitch, roll) under the default CameraSigns(-1,-1,-1).
//
// camera.cpp maps euler (from quat_to_euler, the ZYX / Rz*Ry*Rx convention) as
// applied.yaw = euler.yaw*sy, applied.pitch = euler.roll*sp, applied.roll =
// euler.pitch*sr. Inverting that for signs(-1,-1,-1) gives
// euler.yaw = -yaw, euler.roll = -pitch, euler.pitch = -roll, and the matching
// quaternion is q = Rz(-yaw) * Ry(-roll) * Rx(-pitch).
gt::Quat head_from_applied_euler(float yaw_deg, float pitch_deg, float roll_deg) {
    return quat_mul(quat_mul(quat_axis(0.0f, 0.0f, 1.0f, -yaw_deg),
                             quat_axis(0.0f, 1.0f, 0.0f, -roll_deg)),
                    quat_axis(1.0f, 0.0f, 0.0f, -pitch_deg));
}

// ---------------------------------------------------------------------------
// Projection / view-space helpers
// ---------------------------------------------------------------------------

XMMATRIX make_projection(float fov_horizontal_deg, float aspect) {
    const float fov_y =
        2.0f * std::atan(std::tan(fov_horizontal_deg * kDeg * 0.5f) / aspect);
    return XMMatrixPerspectiveFovLH(fov_y, aspect, 0.05f, 200.0f);
}

XMFLOAT3 world_to_view(const XMMATRIX& view, const gt::ScreenGeometryVertex& v) {
    XMFLOAT3 out;
    XMStoreFloat3(&out, XMVector4Transform(XMVectorSet(v.x, v.y, v.z, 1.0f), view));
    return out;
}

XMFLOAT3 world_to_view(const XMMATRIX& view, float x, float y, float z) {
    XMFLOAT3 out;
    XMStoreFloat3(&out, XMVector4Transform(XMVectorSet(x, y, z, 1.0f), view));
    return out;
}

// View-space point -> normalised device coordinates (x,z roughly -1..1).
bool view_to_ndc(const XMMATRIX& proj, const XMFLOAT3& vp, XMFLOAT2& ndc) {
    XMFLOAT4 clip;
    XMStoreFloat4(&clip, XMVector4Transform(XMVectorSet(vp.x, vp.y, vp.z, 1.0f), proj));
    if (clip.w < kNear) {
        return false;
    }
    ndc.x = clip.x / clip.w;
    ndc.y = clip.y / clip.w;
    return true;
}

XMFLOAT2 ndc_to_pixel(const XMFLOAT2& ndc) {
    return XMFLOAT2{(ndc.x * 0.5f + 0.5f) * static_cast<float>(kImageWidth),
                    (1.0f - (ndc.y * 0.5f + 0.5f)) * static_cast<float>(kImageHeight)};
}

// Shortest-path clip of a view-space polygon against the z = kNear plane.
std::vector<XMFLOAT3> clip_near(const std::vector<XMFLOAT3>& poly) {
    std::vector<XMFLOAT3> out;
    if (poly.empty()) {
        return out;
    }
    for (size_t i = 0; i < poly.size(); ++i) {
        const XMFLOAT3& s = poly[i];
        const XMFLOAT3& e = poly[(i + 1) % poly.size()];
        const bool in_s = s.z >= kNear;
        const bool in_e = e.z >= kNear;
        if (in_s) {
            out.push_back(s);
        }
        if (in_s != in_e) {
            const float t = (kNear - s.z) / (e.z - s.z);
            out.push_back(XMFLOAT3{s.x + (e.x - s.x) * t, s.y + (e.y - s.y) * t, kNear});
        }
    }
    return out;
}

// ---------------------------------------------------------------------------
// Dependency-free software PPM rasteriser
// ---------------------------------------------------------------------------

uint8_t to_byte(float value) {
    const float scaled = value * 255.0f + 0.5f;
    const float clamped = scaled < 0.0f ? 0.0f : (scaled > 255.0f ? 255.0f : scaled);
    return static_cast<uint8_t>(clamped);
}

struct Image {
    std::vector<uint8_t> rgb;

    Image() : rgb(static_cast<size_t>(kImageWidth) * kImageHeight * 3, 0) {}

    void set(int x, int y, float r, float g, float b) {
        if (x < 0 || y < 0 || x >= kImageWidth || y >= kImageHeight) {
            return;
        }
        const size_t i = (static_cast<size_t>(y) * kImageWidth + x) * 3;
        rgb[i + 0] = to_byte(r);
        rgb[i + 1] = to_byte(g);
        rgb[i + 2] = to_byte(b);
    }

    void blend(int x, int y, float r, float g, float b, float a) {
        if (x < 0 || y < 0 || x >= kImageWidth || y >= kImageHeight) {
            return;
        }
        const size_t i = (static_cast<size_t>(y) * kImageWidth + x) * 3;
        const auto mix = [a](uint8_t dst, float src) {
            const float d = static_cast<float>(dst) / 255.0f;
            return to_byte(d * (1.0f - a) + src * a);
        };
        rgb[i + 0] = mix(rgb[i + 0], r);
        rgb[i + 1] = mix(rgb[i + 1], g);
        rgb[i + 2] = mix(rgb[i + 2], b);
    }

    bool save(const std::string& path) const {
        std::ofstream out(path, std::ios::binary);
        if (!out) {
            return false;
        }
        out << "P6\n" << kImageWidth << ' ' << kImageHeight << "\n255\n";
        out.write(reinterpret_cast<const char*>(rgb.data()),
                  static_cast<std::streamsize>(rgb.size()));
        return static_cast<bool>(out);
    }
};

void draw_line(Image& img, float x0, float y0, float x1, float y1, float r, float g, float b) {
    if (!std::isfinite(x0) || !std::isfinite(y0) || !std::isfinite(x1) || !std::isfinite(y1)) {
        return;
    }
    const float xmin = 0.0f;
    const float ymin = 0.0f;
    const float xmax = static_cast<float>(kImageWidth - 1);
    const float ymax = static_cast<float>(kImageHeight - 1);
    const float dx = x1 - x0;
    const float dy = y1 - y0;
    float t0 = 0.0f;
    float t1 = 1.0f;
    const auto clip = [&](float p, float q) -> bool {
        if (std::fabs(p) < 1e-9f) {
            return q >= 0.0f;
        }
        const float t = q / p;
        if (p < 0.0f) {
            if (t > t1) return false;
            if (t > t0) t0 = t;
        } else {
            if (t < t0) return false;
            if (t < t1) t1 = t;
        }
        return true;
    };
    if (!clip(-dx, x0 - xmin)) return;
    if (!clip(dx, xmax - x0)) return;
    if (!clip(-dy, y0 - ymin)) return;
    if (!clip(dy, ymax - y0)) return;

    const float ax = x0 + t0 * dx;
    const float ay = y0 + t0 * dy;
    const float bx = x0 + t1 * dx;
    const float by = y0 + t1 * dy;
    const int steps = static_cast<int>(std::fabs(bx - ax) + std::fabs(by - ay)) * 2 + 1;
    for (int i = 0; i <= steps; ++i) {
        const float t = static_cast<float>(i) / static_cast<float>(steps);
        img.set(static_cast<int>(std::lround(ax + (bx - ax) * t)),
                static_cast<int>(std::lround(ay + (by - ay) * t)), r, g, b);
    }
}

float edge(const XMFLOAT2& a, const XMFLOAT2& b, const XMFLOAT2& c) {
    return (b.x - a.x) * (c.y - a.y) - (b.y - a.y) * (c.x - a.x);
}

void draw_triangle(Image& img, const XMFLOAT2& a, const XMFLOAT2& b, const XMFLOAT2& c, float r,
                   float g, float bl, float alpha) {
    const float area = edge(a, b, c);
    if (std::fabs(area) < 1e-6f) {
        return;
    }
    const int min_x = std::max(0, static_cast<int>(std::floor(std::min({a.x, b.x, c.x}))));
    const int max_x =
        std::min(kImageWidth - 1, static_cast<int>(std::ceil(std::max({a.x, b.x, c.x}))));
    const int min_y = std::max(0, static_cast<int>(std::floor(std::min({a.y, b.y, c.y}))));
    const int max_y =
        std::min(kImageHeight - 1, static_cast<int>(std::ceil(std::max({a.y, b.y, c.y}))));
    for (int y = min_y; y <= max_y; ++y) {
        for (int x = min_x; x <= max_x; ++x) {
            const XMFLOAT2 p{x + 0.5f, y + 0.5f};
            const float w0 = edge(b, c, p) / area;
            const float w1 = edge(c, a, p) / area;
            const float w2 = edge(a, b, p) / area;
            if (w0 >= -1e-4f && w1 >= -1e-4f && w2 >= -1e-4f) {
                img.blend(x, y, r, g, bl, alpha);
            }
        }
    }
}

// ---------------------------------------------------------------------------
// Scenario statistics
// ---------------------------------------------------------------------------

struct ScreenStats {
    std::string id;
    int valid_corners = 0;
    bool all_in_front = false;
    float mean_x = 0.0f;
    float mean_y = 0.0f;
    float min_x = 0.0f;
    float max_x = 0.0f;
    float left_x = 0.0f;   // mean of the two left corners (BL, TL)
    float right_x = 0.0f;  // mean of the two right corners (BR, TR)
    std::array<float, 4> corner_x{};
    std::array<float, 4> corner_y{};
    std::array<float, 4> view_z{};
};

ScreenStats compute_screen_stats(const gt::ScreenLayout& screen, const XMMATRIX& view,
                                 const XMMATRIX& proj) {
    ScreenStats st;
    st.id = screen.id;
    st.min_x = 1e9f;
    st.max_x = -1e9f;
    const auto quad = gt::make_screen_quad(screen);
    const int idx[4] = {0, 1, 2, 5};  // BL, BR, TR, TL
    float sum_x = 0.0f;
    float sum_y = 0.0f;
    float sum_left = 0.0f;
    float sum_right = 0.0f;
    int n_left = 0;
    int n_right = 0;
    for (int k = 0; k < 4; ++k) {
        const XMFLOAT3 vp = world_to_view(view, quad[idx[k]]);
        st.view_z[k] = vp.z;
        XMFLOAT2 ndc;
        if (view_to_ndc(proj, vp, ndc)) {
            st.corner_x[k] = ndc.x;
            st.corner_y[k] = ndc.y;
            ++st.valid_corners;
            sum_x += ndc.x;
            sum_y += ndc.y;
            st.min_x = std::min(st.min_x, ndc.x);
            st.max_x = std::max(st.max_x, ndc.x);
            if (k == 0 || k == 3) {
                sum_left += ndc.x;
                ++n_left;
            } else {
                sum_right += ndc.x;
                ++n_right;
            }
        }
    }
    st.all_in_front = st.valid_corners == 4;
    if (st.valid_corners > 0) {
        st.mean_x = sum_x / static_cast<float>(st.valid_corners);
        st.mean_y = sum_y / static_cast<float>(st.valid_corners);
    }
    if (n_left > 0) st.left_x = sum_left / static_cast<float>(n_left);
    if (n_right > 0) st.right_x = sum_right / static_cast<float>(n_right);
    return st;
}

int find_screen(const gt::Layout& layout, const std::string& id) {
    for (size_t i = 0; i < layout.screens.size(); ++i) {
        if (layout.screens[i].id == id) {
            return static_cast<int>(i);
        }
    }
    return -1;
}

struct ScenarioResult {
    std::string name;
    gt::Euler applied;
    ScreenStats left;
    ScreenStats centre;
    ScreenStats right;
    std::string image_path;
    float fx = 0.0f;
};

// ---------------------------------------------------------------------------
// Scene rendering
// ---------------------------------------------------------------------------

void render_background(Image& img) {
    for (int y = 0; y < kImageHeight; ++y) {
        const float t = static_cast<float>(y) / static_cast<float>(kImageHeight - 1);
        const float r = 0.03f + 0.05f * (1.0f - t);
        const float g = 0.03f + 0.06f * (1.0f - t);
        const float b = 0.06f + 0.10f * (1.0f - t);
        for (int x = 0; x < kImageWidth; ++x) {
            img.set(x, y, r, g, b);
        }
    }
}

void draw_ground(Image& img, const XMMATRIX& view, const XMMATRIX& proj) {
    // Ground grid on the y = 0 plane, mirroring the app's floor grid.
    const float grid = 0.17f;
    for (int i = -10; i <= 10; ++i) {
        const float t = static_cast<float>(i) * 2.0f;
        const XMFLOAT3 a = world_to_view(view, t, 0.0f, -20.0f);
        const XMFLOAT3 b = world_to_view(view, t, 0.0f, 20.0f);
        // Draw each half separately so near-clipping stays sane.
        const auto seg = [&](const XMFLOAT3& p, const XMFLOAT3& q) {
            if (p.z < kNear && q.z < kNear) return;
            XMFLOAT3 pp = p;
            XMFLOAT3 qq = q;
            if (pp.z < kNear) {
                const float tt = (kNear - pp.z) / (qq.z - pp.z);
                pp = XMFLOAT3{pp.x + (qq.x - pp.x) * tt, pp.y + (qq.y - pp.y) * tt, kNear};
            } else if (qq.z < kNear) {
                const float tt = (kNear - qq.z) / (pp.z - qq.z);
                qq = XMFLOAT3{qq.x + (pp.x - qq.x) * tt, qq.y + (pp.y - qq.y) * tt, kNear};
            }
            XMFLOAT2 na;
            XMFLOAT2 nb;
            if (!view_to_ndc(proj, pp, na) || !view_to_ndc(proj, qq, nb)) return;
            const XMFLOAT2 pa = ndc_to_pixel(na);
            const XMFLOAT2 pb = ndc_to_pixel(nb);
            draw_line(img, pa.x, pa.y, pb.x, pb.y, grid, grid + 0.02f, grid + 0.05f);
        };
        seg(a, b);
        const XMFLOAT3 c = world_to_view(view, -20.0f, 0.0f, t);
        const XMFLOAT3 d = world_to_view(view, 20.0f, 0.0f, t);
        seg(c, d);
    }

    // The horizon: the ground direction at a large radius, drawn as a dense
    // polyline so it stays a straight line under any head rotation.
    XMFLOAT2 previous{0.0f, 0.0f};
    bool have_previous = false;
    for (int a = -100; a <= 100; ++a) {
        const float az = static_cast<float>(a) * kDeg;
        const float radius = 500.0f;
        const XMFLOAT3 vp = world_to_view(view, radius * std::sin(az), 0.0f, radius * std::cos(az));
        if (vp.z < kNear) {
            have_previous = false;
            continue;
        }
        XMFLOAT2 ndc;
        if (!view_to_ndc(proj, vp, ndc)) {
            have_previous = false;
            continue;
        }
        const XMFLOAT2 px = ndc_to_pixel(ndc);
        if (have_previous) {
            draw_line(img, previous.x, previous.y, px.x, px.y, 0.45f, 0.42f, 0.34f);
        }
        previous = px;
        have_previous = true;
    }
}

void draw_crosshair(Image& img) {
    const int cx = kImageWidth / 2;
    const int cy = kImageHeight / 2;
    for (int i = -16; i <= 16; ++i) {
        img.set(cx + i, cy, 0.95f, 0.95f, 0.95f);
        img.set(cx, cy + i, 0.95f, 0.95f, 0.95f);
    }
    for (int i = -1; i <= 1; ++i) {
        for (int j = -1; j <= 1; ++j) {
            img.set(cx + i, cy + j, 1.0f, 0.30f, 0.30f);
        }
    }
}

ScenarioResult render_scenario(const std::string& name, const gt::Quat& head, const gt::Layout& layout,
                               const gt::CameraSigns& signs, const std::string& out_dir) {
    const float aspect = static_cast<float>(kImageWidth) / static_cast<float>(kImageHeight);
    const XMMATRIX proj = make_projection(layout.fov_deg, aspect);
    const XMMATRIX view = gt::camera_view_matrix(head, signs);

    XMFLOAT4X4 proj_store;
    XMStoreFloat4x4(&proj_store, proj);
    const float fx = proj_store.m[0][0];

    ScenarioResult result;
    result.name = name;
    result.applied = gt::camera_applied_euler(head, signs);
    result.fx = fx;

    Image img;
    render_background(img);
    draw_ground(img, view, proj);

    // Screen fills first (back to front), then every outline on top so no
    // outline is buried by a nearer translucent fill.
    struct Poly {
        const gt::ScreenLayout* screen;
        std::vector<XMFLOAT2> pixels;
        float depth;
    };
    std::vector<Poly> polys;
    for (const gt::ScreenLayout& screen : layout.screens) {
        const auto quad = gt::make_screen_quad(screen);
        const int idx[4] = {0, 1, 2, 5};
        std::vector<XMFLOAT3> poly;
        float depth_sum = 0.0f;
        for (int k = 0; k < 4; ++k) {
            const XMFLOAT3 vp = world_to_view(view, quad[idx[k]]);
            depth_sum += vp.z;
            poly.push_back(vp);
        }
        const std::vector<XMFLOAT3> clipped = clip_near(poly);
        Poly entry;
        entry.screen = &screen;
        entry.depth = depth_sum * 0.25f;
        for (const XMFLOAT3& vp : clipped) {
            XMFLOAT2 ndc;
            if (view_to_ndc(proj, vp, ndc)) {
                entry.pixels.push_back(ndc_to_pixel(ndc));
            }
        }
        if (entry.pixels.size() >= 3) {
            polys.push_back(std::move(entry));
        }
    }
    std::sort(polys.begin(), polys.end(),
              [](const Poly& a, const Poly& b) { return a.depth > b.depth; });
    for (const Poly& poly : polys) {
        const float r = poly.screen->color[0];
        const float g = poly.screen->color[1];
        const float b = poly.screen->color[2];
        for (size_t i = 1; i + 1 < poly.pixels.size(); ++i) {
            draw_triangle(img, poly.pixels[0], poly.pixels[i], poly.pixels[i + 1], r, g, b, 0.18f);
        }
    }
    for (const Poly& poly : polys) {
        const float r = poly.screen->color[0];
        const float g = poly.screen->color[1];
        const float b = poly.screen->color[2];
        for (size_t i = 0; i < poly.pixels.size(); ++i) {
            const XMFLOAT2& a = poly.pixels[i];
            const XMFLOAT2& c = poly.pixels[(i + 1) % poly.pixels.size()];
            draw_line(img, a.x, a.y, c.x, c.y, r, g, b);
        }
    }
    draw_crosshair(img);

    const std::string path = out_dir + "/view_" + name + ".ppm";
    if (!img.save(path)) {
        std::printf("  !! failed to write %s\n", path.c_str());
        ++g_failures;
    }
    result.image_path = path;

    const auto stats_for = [&](const std::string& id) {
        const int index = find_screen(layout, id);
        if (index < 0) {
            return ScreenStats{};
        }
        return compute_screen_stats(layout.screens[static_cast<size_t>(index)], view, proj);
    };
    result.left = stats_for("left");
    result.centre = stats_for("centre");
    result.right = stats_for("right");
    return result;
}

void print_scenario(const ScenarioResult& s, const gt::Layout& layout) {
    (void)layout;
    std::printf("scenario %-22s applied yaw=%+7.2f pitch=%+7.2f roll=%+7.2f\n", s.name.c_str(),
                s.applied.yaw_deg, s.applied.pitch_deg, s.applied.roll_deg);
    const auto line = [](const char* label, const ScreenStats& st) {
        std::printf("    %-7s mean ndc x=%+8.4f y=%+8.4f  [%.4f..%.4f]  corners x:", label,
                    st.mean_x, st.mean_y, st.min_x, st.max_x);
        for (float x : st.corner_x) {
            std::printf(" %+7.4f", x);
        }
        std::printf("  behind=%d\n", 4 - st.valid_corners);
    };
    line("left", s.left);
    line("centre", s.centre);
    line("right", s.right);
    std::printf("    image: %s\n", s.image_path.c_str());
}

// ---------------------------------------------------------------------------
// Synthetic-IMU helper (copied from pose_selftest.cpp)
// ---------------------------------------------------------------------------

struct Mat3 {
    float m[3][3];
};

Mat3 rotation_about(float ax, float ay, float az, float angle_rad) {
    const float n = std::sqrt(ax * ax + ay * ay + az * az);
    ax /= n;
    ay /= n;
    az /= n;
    const float c = std::cos(angle_rad);
    const float s = std::sin(angle_rad);
    const float t = 1.0f - c;
    Mat3 r{};
    r.m[0][0] = t * ax * ax + c;
    r.m[0][1] = t * ax * ay - s * az;
    r.m[0][2] = t * ax * az + s * ay;
    r.m[1][0] = t * ax * ay + s * az;
    r.m[1][1] = t * ay * ay + c;
    r.m[1][2] = t * ay * az - s * ax;
    r.m[2][0] = t * ax * az - s * ay;
    r.m[2][1] = t * ay * az + s * ax;
    r.m[2][2] = t * az * az + c;
    return r;
}

Mat3 mat_mul(const Mat3& a, const Mat3& b) {
    Mat3 r{};
    for (int i = 0; i < 3; ++i) {
        for (int j = 0; j < 3; ++j) {
            r.m[i][j] = a.m[i][0] * b.m[0][j] + a.m[i][1] * b.m[1][j] + a.m[i][2] * b.m[2][j];
        }
    }
    return r;
}

gt::Vec3 earth_to_body(const Mat3& r, const gt::Vec3& v) {
    return gt::Vec3{r.m[0][0] * v.x + r.m[1][0] * v.y + r.m[2][0] * v.z,
                    r.m[0][1] * v.x + r.m[1][1] * v.y + r.m[2][1] * v.z,
                    r.m[0][2] * v.x + r.m[1][2] * v.y + r.m[2][2] * v.z};
}

gt::Vec3 package_from_body(const gt::Vec3& body) {
    return gt::Vec3{body.x, body.z, -body.y};
}

}  // namespace

// ---------------------------------------------------------------------------
// Portrait screens and rotated Desktop Duplication surfaces
// ---------------------------------------------------------------------------

// Independent oracle: the Windows "DXGI desktop duplication" sample's
// DisplayManager::SetDirtyVert destination-rect formulas, applied to the one-pixel
// surface rect (sx, sy, sx+1, sy+1). W x H is the upright desktop size.
void oracle_desktop_pixel(gt::DesktopRotation rotation, int sx, int sy, int W, int H, int& dx,
                          int& dy) {
    switch (rotation) {
        case gt::DesktopRotation::Rotate90:  // left = W - bottom, top = left
            dx = W - (sy + 1);
            dy = sx;
            break;
        case gt::DesktopRotation::Rotate180:  // left = W - right, top = H - bottom
            dx = W - (sx + 1);
            dy = H - (sy + 1);
            break;
        case gt::DesktopRotation::Rotate270:  // left = top, top = H - right
            dx = sy;
            dy = H - (sx + 1);
            break;
        default:
            dx = sx;
            dy = sy;
            break;
    }
}

// Number of surface pixels whose desktop pixel, sampled at its centre through
// `transform`, does not land back on that surface pixel.
int count_rotation_mismatches(gt::DesktopRotation rotation, const gt::SurfaceUvTransform& transform,
                              int desktop_w, int desktop_h, int stride) {
    uint32_t sw = 0;
    uint32_t sh = 0;
    gt::desktop_size_from_surface(rotation, static_cast<uint32_t>(desktop_w),
                                  static_cast<uint32_t>(desktop_h), sw, sh);
    int mismatches = 0;
    const auto visit = [&](int sx, int sy) {
        int dx = 0;
        int dy = 0;
        oracle_desktop_pixel(rotation, sx, sy, desktop_w, desktop_h, dx, dy);
        if (dx < 0 || dy < 0 || dx >= desktop_w || dy >= desktop_h) {
            ++mismatches;
            return;
        }
        float su = 0.0f;
        float sv = 0.0f;
        gt::apply_surface_uv_transform(transform, (dx + 0.5f) / desktop_w, (dy + 0.5f) / desktop_h,
                                       su, sv);
        const int px = static_cast<int>(std::floor(su * static_cast<float>(sw)));
        const int py = static_cast<int>(std::floor(sv * static_cast<float>(sh)));
        if (px != sx || py != sy) ++mismatches;
    };
    for (int sy = 0; sy < static_cast<int>(sh); sy += stride) {
        for (int sx = 0; sx < static_cast<int>(sw); sx += stride) visit(sx, sy);
        visit(static_cast<int>(sw) - 1, sy);
    }
    for (int sx = 0; sx < static_cast<int>(sw); sx += stride) visit(sx, static_cast<int>(sh) - 1);
    visit(static_cast<int>(sw) - 1, static_cast<int>(sh) - 1);
    return mismatches;
}

// Upright test desktop: red block top-left, green band along the bottom,
// grey elsewhere. Asymmetric under every rotation and mirror.
std::array<float, 3> desktop_pattern(int x, int y, int W, int H) {
    if (x < W * 2 / 5 && y < H / 4) return {0.95f, 0.15f, 0.15f};
    if (y >= H * 9 / 10) return {0.15f, 0.85f, 0.25f};
    return {0.55f, 0.55f, 0.6f};
}

// What a rotated output's duplication delivers: the upright pattern laid out in
// the unrotated scan-out orientation (built through the oracle, not the
// transform under test).
struct Surface {
    int width = 0;
    int height = 0;
    std::vector<std::array<float, 3>> texels;
    std::array<float, 3> sample(float u, float v) const {
        const int x = std::clamp(static_cast<int>(std::floor(u * width)), 0, width - 1);
        const int y = std::clamp(static_cast<int>(std::floor(v * height)), 0, height - 1);
        return texels[static_cast<size_t>(y) * width + x];
    }
};

Surface make_surface(gt::DesktopRotation rotation, int desktop_w, int desktop_h) {
    uint32_t sw = 0;
    uint32_t sh = 0;
    gt::desktop_size_from_surface(rotation, static_cast<uint32_t>(desktop_w),
                                  static_cast<uint32_t>(desktop_h), sw, sh);
    Surface surface;
    surface.width = static_cast<int>(sw);
    surface.height = static_cast<int>(sh);
    surface.texels.resize(static_cast<size_t>(sw) * sh);
    for (int sy = 0; sy < surface.height; ++sy) {
        for (int sx = 0; sx < surface.width; ++sx) {
            int dx = 0;
            int dy = 0;
            oracle_desktop_pixel(rotation, sx, sy, desktop_w, desktop_h, dx, dy);
            surface.texels[static_cast<size_t>(sy) * surface.width + sx] =
                desktop_pattern(dx, dy, desktop_w, desktop_h);
        }
    }
    return surface;
}

// World position of upright desktop UV (u, v) on a screen quad (BL, BR, TR, TL
// are quad[0], quad[1], quad[2], quad[5]; v = 0 is the top edge).
gt::ScreenGeometryVertex quad_point(const std::array<gt::ScreenGeometryVertex, 6>& quad, float u,
                                    float v) {
    const auto& bl = quad[0];
    const auto& br = quad[1];
    const auto& tr = quad[2];
    const auto& tl = quad[5];
    const auto mix = [&](float a_tl, float a_tr, float a_bl, float a_br) {
        const float top = a_tl * (1.0f - u) + a_tr * u;
        const float bottom = a_bl * (1.0f - u) + a_br * u;
        return top * (1.0f - v) + bottom * v;
    };
    return gt::ScreenGeometryVertex{mix(tl.x, tr.x, bl.x, br.x), mix(tl.y, tr.y, bl.y, br.y),
                                    mix(tl.z, tr.z, bl.z, br.z), u, v};
}

bool project_to_pixel(const XMMATRIX& view, const XMMATRIX& proj,
                      const gt::ScreenGeometryVertex& point, XMFLOAT2& pixel) {
    XMFLOAT2 ndc;
    if (!view_to_ndc(proj, world_to_view(view, point), ndc)) return false;
    pixel = ndc_to_pixel(ndc);
    return true;
}

// Capture bookkeeping (desktop_duplication.cpp follows these two rules).
void run_capture_state_checks() {
    std::printf("\n== capture surface state ==\n");
    using gt::CaptureRect;
    using gt::GdiRectChange;
    const CaptureRect landscape{0, 0, 1920, 1080};
    const CaptureRect portrait{0, 0, 1080, 1920};
    check(gt::classify_gdi_rect_change(true, landscape, landscape) == GdiRectChange::None,
          "GDI rect unchanged: keep the surface");
    check(gt::classify_gdi_rect_change(false, landscape, portrait) == GdiRectChange::None,
          "GDI monitor transiently absent: keep the surface");
    check(gt::classify_gdi_rect_change(true, landscape, CaptureRect{0, 0, 0, 1080}) ==
              GdiRectChange::None,
          "GDI degenerate rect: keep the surface");
    check(gt::classify_gdi_rect_change(true, landscape, CaptureRect{1920, 0, 3840, 1080}) ==
              GdiRectChange::Move,
          "GDI same size elsewhere: move only, no reallocation");
    // A failed allocation leaves the committed rect untouched, so the very
    // next rect check must still see the resize pending (the old code stored
    // the new rect before allocating and then reported "unchanged").
    CaptureRect committed = landscape;
    bool allocation_ok = false;
    for (int poll = 0; poll < 3; ++poll) {
        const GdiRectChange change = gt::classify_gdi_rect_change(true, committed, portrait);
        check(change == GdiRectChange::Resize,
              "GDI resize stays pending after " + std::to_string(poll) + " failed allocations");
        if (change == GdiRectChange::Resize && allocation_ok) committed = portrait;
        allocation_ok = poll == 1;  // fail twice, then succeed
    }
    check(committed.right == 1080 && committed.bottom == 1920,
          "GDI resize commits the new rect once allocation succeeds");
    check(gt::classify_gdi_rect_change(true, committed, portrait) == GdiRectChange::None,
          "GDI resize no longer pending after the commit");

    // Publishing: a pointer-only frame (presented == false) must still publish
    // when the cache was invalidated or the geometry/rotation changed.
    using gt::DesktopRotation;
    gt::PublishedDesktop published;
    check(gt::desktop_publish_required(false, published, DesktopRotation::Rotate90, 1920, 1080),
          "first frame after re-duplication publishes even when pointer-only");
    published.valid = true;
    published.rotation = DesktopRotation::Identity;
    published.surface_width = 1920;
    published.surface_height = 1080;
    check(!gt::desktop_publish_required(false, published, DesktopRotation::Identity, 1920, 1080),
          "pointer-only frame with unchanged geometry keeps the cached texture");
    check(gt::desktop_publish_required(true, published, DesktopRotation::Identity, 1920, 1080),
          "presented frame always publishes");
    check(gt::desktop_publish_required(false, published, DesktopRotation::Rotate90, 1920, 1080),
          "pointer-only frame after a rotation change publishes texture and rotation together");
    check(gt::desktop_publish_required(false, published, DesktopRotation::Identity, 2560, 1440),
          "pointer-only frame after a surface resize publishes");
    published = gt::PublishedDesktop{};  // copy texture replaced
    check(gt::desktop_publish_required(false, published, DesktopRotation::Identity, 1920, 1080),
          "pointer-only frame after a copy-texture replacement publishes");
}

void run_portrait_checks(const gt::Layout& base, const gt::CameraSigns& signs,
                         const std::string& out_dir) {
    std::printf("\n== portrait screens and rotated capture surfaces ==\n");

    // 1. DXGI enum mapping (DXGI_MODE_ROTATION: UNSPECIFIED 0 .. ROTATE270 4).
    check(gt::desktop_rotation_from_dxgi(0) == gt::DesktopRotation::Identity &&
              gt::desktop_rotation_from_dxgi(1) == gt::DesktopRotation::Identity &&
              gt::desktop_rotation_from_dxgi(2) == gt::DesktopRotation::Rotate90 &&
              gt::desktop_rotation_from_dxgi(3) == gt::DesktopRotation::Rotate180 &&
              gt::desktop_rotation_from_dxgi(4) == gt::DesktopRotation::Rotate270,
          "DXGI_MODE_ROTATION values map to the four desktop rotations");

    // 2. The UV transform inverts the sample's surface->desktop formulas, for
    //    a 1080x1920 portrait desktop (1920x1080 scan-out surface at 90/270).
    const gt::DesktopRotation rotations[4] = {
        gt::DesktopRotation::Identity, gt::DesktopRotation::Rotate90,
        gt::DesktopRotation::Rotate180, gt::DesktopRotation::Rotate270};
    for (const gt::DesktopRotation rotation : rotations) {
        uint32_t sw = 0;
        uint32_t sh = 0;
        gt::desktop_size_from_surface(rotation, 1080, 1920, sw, sh);
        const int mismatches = count_rotation_mismatches(
            rotation, gt::surface_uv_transform(rotation), 1080, 1920, 7);
        std::printf("  rotation %3d: surface %ux%u for desktop 1080x1920, %d mismatched pixels\n",
                    gt::desktop_rotation_degrees(rotation), sw, sh, mismatches);
        check(mismatches == 0, "rotation " + std::to_string(gt::desktop_rotation_degrees(rotation)) +
                                   ": desktop UV -> surface UV matches the duplication sample");
        // The test discriminates: sampling a rotated surface as if upright fails.
        if (rotation != gt::DesktopRotation::Identity) {
            const int unrotated = count_rotation_mismatches(
                rotation, gt::surface_uv_transform(gt::DesktopRotation::Identity), 1080, 1920, 7);
            check(unrotated > 0, "rotation " +
                                     std::to_string(gt::desktop_rotation_degrees(rotation)) +
                                     ": an ignored rotation is detected (" +
                                     std::to_string(unrotated) + " mismatches)");
        }
        // Landscape desktops too (a rotated landscape output is 1920 wide again).
        check(count_rotation_mismatches(rotation, gt::surface_uv_transform(rotation), 1920, 1080,
                                        7) == 0,
              "rotation " + std::to_string(gt::desktop_rotation_degrees(rotation)) +
                  ": 1920x1080 desktop also maps exactly");
    }

    // 3. Portrait geometry: the editor swaps width_m/height_m, so the quad is tall
    //    and its UV (0,0) corner is the upright desktop's top-left.
    gt::ScreenLayout portrait = base.screens.empty() ? gt::ScreenLayout{} : base.screens[0];
    for (const gt::ScreenLayout& screen : base.screens) {
        if (screen.id == "centre") portrait = screen;
    }
    portrait.id = "portrait";
    portrait.portrait = true;
    portrait.yaw_deg = 0.0f;
    portrait.pitch_deg = 0.0f;
    portrait.roll_deg = 0.0f;
    portrait.width_m = 0.956f;
    portrait.height_m = 1.7f;
    portrait.distance_m = 2.0f;
    {
        const float aspect = static_cast<float>(kImageWidth) / static_cast<float>(kImageHeight);
        const XMMATRIX proj = make_projection(base.fov_deg, aspect);
        const XMMATRIX view = gt::camera_view_matrix(head_from_applied_euler(0.0f, 0.0f, 0.0f), signs);
        const auto quad = gt::make_screen_quad(portrait);
        XMFLOAT2 tl{};
        XMFLOAT2 tr{};
        XMFLOAT2 bl{};
        const bool ok = project_to_pixel(view, proj, quad[5], tl) &&
                        project_to_pixel(view, proj, quad[2], tr) &&
                        project_to_pixel(view, proj, quad[0], bl);
        const float pixel_w = tr.x - tl.x;
        const float pixel_h = bl.y - tl.y;
        // Square pixels and a quad facing the camera: the projected aspect is
        // the metric one, 1.7 / 0.956 (the 16:9 desktop stood on end).
        const float expected = 1.7f / 0.956f;
        std::printf("  portrait 0.956 x 1.7 m at 2 m: %.1f x %.1f px (h/w %.3f, expected %.3f)\n",
                    pixel_w, pixel_h, pixel_h / pixel_w, expected);
        check(ok && pixel_w > 0.0f && pixel_h > pixel_w,
              "portrait quad projects taller than wide, upright (TL left of TR, above BL)");
        check(ok && std::fabs(pixel_h / pixel_w - expected) < 0.01f * expected,
              "portrait quad aspect is 1.7/0.956 within 1%");
        check(quad[5].u == 0.0f && quad[5].v == 0.0f && quad[1].u == 1.0f && quad[1].v == 1.0f,
              "portrait quad UV (0,0) is top-left and (1,1) bottom-right");
    }

    // 4. Composite: four portrait screens, each fed a 108x192 desktop through a
    //    surface of a different rotation, sampled exactly as the pixel shader
    //    does (desktop UV -> surface_uv_transform -> surface). All four must
    //    show the same upright desktop. Writes view_portrait_rotations.ppm.
    gt::Layout layout = base;
    layout.screens.clear();
    const float yaws[4] = {-16.5f, -5.5f, 5.5f, 16.5f};
    for (int i = 0; i < 4; ++i) {
        gt::ScreenLayout screen = portrait;
        screen.id = "portrait_" + std::to_string(gt::desktop_rotation_degrees(rotations[i]));
        screen.yaw_deg = yaws[i];
        screen.distance_m = 5.5f;  // 9.9 deg wide, 17.6 deg tall: four fit in the view
        layout.screens.push_back(screen);
    }
    const float aspect = static_cast<float>(kImageWidth) / static_cast<float>(kImageHeight);
    const XMMATRIX proj = make_projection(layout.fov_deg, aspect);
    const XMMATRIX view = gt::camera_view_matrix(head_from_applied_euler(0.0f, 0.0f, 0.0f), signs);
    Image img;
    render_background(img);
    constexpr int kDesktopW = 108;
    constexpr int kDesktopH = 192;
    constexpr int kGridU = 300;
    constexpr int kGridV = 520;
    int marker_hits = 0;
    int band_hits = 0;
    for (int i = 0; i < 4; ++i) {
        const Surface surface = make_surface(rotations[i], kDesktopW, kDesktopH);
        const gt::SurfaceUvTransform transform = gt::surface_uv_transform(rotations[i]);
        const auto quad = gt::make_screen_quad(layout.screens[static_cast<size_t>(i)]);
        for (int gv = 0; gv < kGridV; ++gv) {
            for (int gu = 0; gu < kGridU; ++gu) {
                const float u = (gu + 0.5f) / kGridU;
                const float v = (gv + 0.5f) / kGridV;
                float su = 0.0f;
                float sv = 0.0f;
                gt::apply_surface_uv_transform(transform, u, v, su, sv);
                const auto colour = surface.sample(su, sv);
                XMFLOAT2 pixel{};
                if (project_to_pixel(view, proj, quad_point(quad, u, v), pixel)) {
                    img.set(static_cast<int>(pixel.x), static_cast<int>(pixel.y), colour[0],
                            colour[1], colour[2]);
                }
            }
        }
        // Read the composited image back where the upright desktop's top-left
        // block and bottom band must be.
        const auto read = [&](float u, float v) {
            XMFLOAT2 pixel{};
            project_to_pixel(view, proj, quad_point(quad, u, v), pixel);
            const size_t at = (static_cast<size_t>(pixel.y) * kImageWidth +
                               static_cast<size_t>(pixel.x)) * 3;
            return std::array<int, 3>{img.rgb[at], img.rgb[at + 1], img.rgb[at + 2]};
        };
        const auto marker = read(0.15f, 0.1f);
        const auto band = read(0.5f, 0.96f);
        const auto opposite = read(0.85f, 0.1f);
        if (marker[0] > 200 && marker[1] < 80 && opposite[0] < 200) ++marker_hits;
        if (band[1] > 180 && band[0] < 80) ++band_hits;
    }
    draw_crosshair(img);
    const std::string path = out_dir + "/view_portrait_rotations.ppm";
    if (!img.save(path)) {
        std::printf("  !! failed to write %s\n", path.c_str());
        ++g_failures;
    }
    std::printf("  composite %s: top-left marker on %d/4 screens, bottom band on %d/4\n",
                path.c_str(), marker_hits, band_hits);
    check(marker_hits == 4 && band_hits == 4,
          "all four rotations composite to the same upright portrait desktop");
}

// The engine's frame loop helpers: which screens are in view, when each one is
// captured, and the background writer that keeps file IO off the render thread.
static void run_frame_loop_checks(const gt::Layout& layout, const gt::CameraSigns& signs,
                           const std::filesystem::path& out_dir) {
    std::printf("\nframe loop: in-view test, capture cadence, background writer\n");
    std::mt19937 rng(20261223);
    std::uniform_real_distribution<float> unit(-1.0f, 1.0f);

    // In-view test against brute force: sample each quad densely and project
    // the samples with the renderer's own view matrix.
    int missed = 0, spurious = 0, seen = 0, unseen = 0;
    for (int trial = 0; trial < 4000; ++trial) {
        gt::ScreenLayout screen;
        screen.yaw_deg = 180.0f * unit(rng);
        screen.pitch_deg = 60.0f * unit(rng);
        screen.roll_deg = 45.0f * unit(rng);
        screen.distance_m = 1.6f + 0.9f * unit(rng);
        screen.width_m = 1.7f + 1.2f * unit(rng);
        screen.height_m = 1.0f + 0.7f * unit(rng);
        const auto quad = gt::make_screen_quad(screen);
        const gt::Quat head = head_from_applied_euler(screen.yaw_deg + 70.0f * unit(rng),
                                                      50.0f * unit(rng), 30.0f * unit(rng));
        const gt::ViewCone cone = gt::make_view_cone(46.0f, 16.0f / 9.0f, 0.0f);
        const gt::ViewCone wider = gt::make_view_cone(46.0f, 16.0f / 9.0f, 1.0f);
        DirectX::XMFLOAT4X4 view;
        DirectX::XMStoreFloat4x4(&view, gt::camera_view_matrix(head, signs));
        bool inside = false, inside_wider = false;
        constexpr int kSteps = 80;
        for (int iy = 0; iy <= kSteps && !inside; ++iy) {
            for (int ix = 0; ix <= kSteps && !inside; ++ix) {
                const float u = static_cast<float>(ix) / kSteps;
                const float v = static_cast<float>(iy) / kSteps;
                const auto mix = [&](float gt::ScreenGeometryVertex::*m) {
                    const float top = quad[5].*m * (1.0f - u) + quad[2].*m * u;
                    const float bottom = quad[0].*m * (1.0f - u) + quad[1].*m * u;
                    return top * (1.0f - v) + bottom * v;
                };
                const float x = mix(&gt::ScreenGeometryVertex::x);
                const float y = mix(&gt::ScreenGeometryVertex::y);
                const float z = mix(&gt::ScreenGeometryVertex::z);
                const float vx = x * view._11 + y * view._21 + z * view._31;
                const float vy = x * view._12 + y * view._22 + z * view._32;
                const float vz = x * view._13 + y * view._23 + z * view._33;
                if (vz < 0.05f) continue;
                inside |= std::fabs(vx) < vz * cone.tan_x && std::fabs(vy) < vz * cone.tan_y;
                inside_wider |= std::fabs(vx) < vz * wider.tan_x && std::fabs(vy) < vz * wider.tan_y;
            }
        }
        const bool reported = gt::screen_in_view(quad, head, signs, cone);
        if (inside) ++seen; else ++unseen;
        if (inside && !reported) ++missed;
        if (reported && !inside_wider) ++spurious;
    }
    std::printf("  4000 random screens and poses: %d in view, %d not; missed %d, spurious %d\n", seen,
                unseen, missed, spurious);
    check(seen > 500 && unseen > 500, "the random poses cover both outcomes");
    check(missed == 0, "a screen with any visible sample is always reported in view");
    check(spurious == 0, "a screen more than 1 degree outside the view is never reported in view");

    // The user-visible defect of the angle-only rule: 14 degrees of head turn
    // puts a wide strip of the side screen on the glasses, yet it refreshed once
    // a second (its centre is still 31 degrees away).
    {
        const gt::ScreenLayout& right = *std::max_element(
            layout.screens.begin(), layout.screens.end(),
            [](const auto& a, const auto& b) { return a.yaw_deg < b.yaw_deg; });
        const float turned = right.yaw_deg - layout.capture_policy.enter_deg - 1.0f;
        const gt::Quat head = head_from_applied_euler(turned, 0.0f, 0.0f);
        const bool in_view = gt::screen_in_view(gt::make_screen_quad(right), head, signs,
                                                gt::make_view_cone(layout.fov_deg, 16.0f / 9.0f, 0.0f));
        const float delta = right.yaw_deg - turned;
        check(in_view && delta >= layout.capture_policy.enter_deg,
              "a side screen is on the glasses while the old rule still called it idle");
        check(gt::capture_tier_for(layout.capture_policy, in_view, delta, 2) == 0,
              "a screen in view is captured at the active rate");
        check(gt::capture_tier_for(layout.capture_policy, false, 45.0f, 0) == 2,
              "a screen out of view beyond the enter cone is idle");
        check(gt::capture_tier_for(layout.capture_policy, false, 0.0f, 0) == 1,
              "a screen out of view is never active, even straight below the view");
    }

    // Capture cadence with realistic frame jitter. `legacy` is the previous
    // rule: poll when now >= last poll + interval.
    const auto simulate = [&](double hz, int active_fps, bool legacy) {
        gt::CapturePolicy policy;
        policy.active_fps = active_fps;
        std::mt19937 jitter_rng(7);
        std::normal_distribution<double> jitter(0.0, 0.00015);
        gt::CaptureTier tier;
        double legacy_next = 0.0;
        int polls = 0;
        const int frames = static_cast<int>(hz * 20.0);
        double previous = 0.0;
        for (int i = 0; i < frames; ++i) {
            const double now = i / hz + std::clamp(jitter(jitter_rng), -0.0006, 0.0006) + 0.001;
            const double frame = i == 0 ? 1.0 / hz : now - previous;
            previous = now;
            if (legacy) {
                if (now < legacy_next) continue;
                legacy_next = now + 1.0 / active_fps;
                ++polls;
            } else if (gt::capture_due(tier, policy, true, 0.0f, now, frame)) {
                ++polls;
            }
        }
        return polls / 20.0;
    };
    const double legacy_120 = simulate(120.0, 120, true);
    const double fixed_120 = simulate(120.0, 120, false);
    const double fixed_119 = simulate(119.88, 120, false);
    const double fixed_60 = simulate(60.0, 120, false);
    const double fixed_144 = simulate(144.0, 120, false);
    const double fixed_30 = simulate(120.0, 30, false);
    std::printf("  captures per second in view: 120 Hz display %.1f (old rule %.1f), 119.88 Hz %.1f, "
                "60 Hz %.1f, 144 Hz %.1f, 30 fps policy on 120 Hz %.1f\n",
                fixed_120, legacy_120, fixed_119, fixed_60, fixed_144, fixed_30);
    check(legacy_120 < 95.0, "the old rule skipped frames at 120 Hz (defect present)");
    check(fixed_120 > 119.9 && fixed_119 > 119.7, "every frame is captured at 120 Hz");
    check(fixed_60 > 59.9, "every frame is captured at 60 Hz");
    check(std::fabs(fixed_144 - 120.0) < 1.0, "a 144 Hz display still honours a 120 fps policy");
    check(std::fabs(fixed_30 - 30.0) < 0.5, "a 30 fps policy is honoured");
    {
        gt::CapturePolicy policy;
        gt::CaptureTier tier;
        gt::capture_due(tier, policy, false, 90.0f, 10.0, 1.0 / 120.0);
        check(!gt::capture_due(tier, policy, false, 90.0f, 10.5, 1.0 / 120.0),
              "an idle screen waits for its slow poll");
        check(gt::capture_due(tier, policy, true, 20.0f, 10.508, 1.0 / 120.0),
              "a screen entering the view is captured in that very frame");
    }

    // Background writer: same bytes as writing directly, posted jobs in order,
    // nothing lost at stop().
    {
        const std::filesystem::path log = out_dir / "housekeeper_log.csv";
        std::error_code ignored;
        std::filesystem::remove(log, ignored);
        std::string expected = "header\n";
        std::vector<int> order;
        int periodic = 0;
        {
            gt::Housekeeper keeper;
            check(keeper.open_log(log, "header\n"), "the diagnostics file opens");
            keeper.start([&] { ++periodic; }, 0.02);
            for (int i = 0; i < 5000; ++i) {
                const std::string row = std::to_string(i) + ",row\n";
                expected += row;
                keeper.append_log(row);
                if (i % 50 == 0) {
                    keeper.post([&order, i] { order.push_back(i); });
                    std::this_thread::sleep_for(std::chrono::milliseconds(1));
                }
            }
            keeper.stop();
        }
        std::ifstream file(log, std::ios::in);
        const std::string written((std::istreambuf_iterator<char>(file)),
                                  std::istreambuf_iterator<char>());
        check(written == expected, "the background writer loses and reorders nothing");
        check(order.size() == 100 && std::is_sorted(order.begin(), order.end()),
              "posted jobs all run, in order");
        check(periodic >= 1, "the periodic task runs");
        file.close();
        {
            gt::Housekeeper keeper;
            keeper.open_log(log, "header\n");
            keeper.append_log("again\n");
        }
        std::ifstream reopened(log, std::ios::in);
        const std::string appended((std::istreambuf_iterator<char>(reopened)),
                                   std::istreambuf_iterator<char>());
        check(appended == expected + "again\n", "an existing file is appended to, without a second header");
    }
}

// The zoom shortcut: movement, geometry, and which screen counts as looked at.
void run_zoom_checks(const gt::Layout& layout, const gt::CameraSigns& signs) {
    std::printf("\n== zoom shortcut ==\n");
    for (const float hz : {60.0f, 120.0f}) {
        gt::ScreenZoom zoom;
        zoom.toggle(2);
        float previous = 1.0f;
        float largest_step = 0.0f;
        bool rises = true;
        int frames = 0;
        while (zoom.factor(1.5f) < 1.5f && frames < 1000) {
            zoom.update(1.0f / hz);
            const float now = zoom.factor(1.5f);
            rises = rises && now >= previous;
            largest_step = std::max(largest_step, now - previous);
            previous = now;
            ++frames;
        }
        std::printf("  %.0f Hz: full size after %.0f ms, largest step %.3f\n", hz,
                    1000.0f * static_cast<float>(frames) / hz, largest_step);
        check(rises && zoom.screen() == 2 && std::fabs(static_cast<float>(frames) / hz - 0.2f) < 0.02f,
              "zoom grows smoothly to full size in about 200 ms");
        zoom.toggle(0);  // looking at another screen by now: still puts it back
        for (int i = 0; i < static_cast<int>(hz * 0.1f); ++i) zoom.update(1.0f / hz);
        const float halfway = zoom.factor(1.5f);
        check(zoom.screen() == 2 && halfway > 1.05f && halfway < 1.45f, "the second press moves it back");
        zoom.toggle(2);
        zoom.update(1.0f / hz);
        check(zoom.screen() == 2 && zoom.factor(1.5f) > halfway, "a press on the way back turns it around");
        zoom.toggle(2);
        for (int i = 0; i < static_cast<int>(hz * 0.25f); ++i) zoom.update(1.0f / hz);
        check(zoom.screen() == -1 && zoom.factor(1.5f) == 1.0f, "afterwards nothing is zoomed");
    }
    {
        gt::ScreenZoom zoom;
        zoom.toggle(-1);
        check(zoom.screen() == -1, "no screen, no zoom");
        zoom.toggle(1);
        zoom.update(3.0f);
        check(zoom.factor(2.0f) > 1.0f && zoom.factor(2.0f) < 1.5f, "a stalled frame does not skip the movement");
        zoom.cancel();
        check(zoom.screen() == -1 && zoom.factor(2.0f) == 1.0f, "a layout change ends the zoom at once");
        zoom.toggle(0);
        zoom.update(0.02f);
        zoom.toggle(0);
        zoom.toggle(1);
        check(zoom.screen() == 1 && zoom.factor(2.0f) == 1.0f, "a zoom of another screen starts from its own size");
    }

    const auto quads_with = [&](int zoomed, float factor) {
        std::vector<std::array<gt::ScreenGeometryVertex, 6>> quads;
        for (const gt::ScreenLayout& screen : layout.screens) {
            quads.push_back(gt::make_screen_quad(static_cast<int>(quads.size()) == zoomed
                                                     ? gt::zoomed_screen(screen, factor) : screen));
        }
        return quads;
    };
    const auto plain = quads_with(-1, 1.0f);
    const auto near_right = quads_with(2, 1.5f);
    // Seen from the wearer, every corner moves outwards on the line from the
    // screen's centre by exactly the factor.
    bool magnified = true;
    const gt::ScreenPlane from = gt::screen_plane(plain[2]);
    for (const size_t corner : {0, 1, 2, 5}) {
        const auto offset = [&](const gt::ScreenGeometryVertex& p) {
            const double along = from.x * p.x + from.y * p.y + from.z * p.z;
            return std::array<double, 3>{p.x / along - from.x, p.y / along - from.y, p.z / along - from.z};
        };
        const auto a = offset(plain[2][corner]);
        const auto b = offset(near_right[2][corner]);
        for (size_t i = 0; i < 3; ++i) magnified = magnified && std::fabs(b[i] - 1.5 * a[i]) < 1e-5;
    }
    check(magnified, "the zoomed screen is 1.5 times as big around its own centre and still faces the wearer");
    // The capture must run at the full rate as soon as a grown edge shows.
    const gt::ViewCone cone = gt::make_view_cone(layout.fov_deg, 16.0f / 9.0f, 0.0f);
    const gt::Quat left_of_centre = head_from_applied_euler(-5.0f, 0.0f, 0.0f);
    check(!gt::screen_in_view(plain[2], left_of_centre, signs, cone) &&
              gt::screen_in_view(near_right[2], left_of_centre, signs, cone),
          "a zoomed screen counts as in view where only its grown edge shows");
    const gt::Quat at_grown_edge = head_from_applied_euler(18.0f, 0.0f, 0.0f);
    const gt::Quat straight = head_from_applied_euler(0.0f, 0.0f, 0.0f);
    const gt::Quat at_right = head_from_applied_euler(40.0f, 5.0f, 0.0f);
    check(gt::looked_at_screen(-1, plain, at_grown_edge, signs) == 1 &&
              gt::looked_at_screen(2, near_right, at_grown_edge, signs) == 2 &&
              gt::looked_at_screen(2, near_right, straight, signs) == 1 &&
              gt::looked_at_screen(7, near_right, straight, signs) == 1,
          "a zoomed screen is the looked-at one wherever it covers the middle of the view");
    check(gt::looked_at_screen(-1, plain, at_right, signs) == 2 &&
              gt::looked_at_screen(-1, plain, head_from_applied_euler(-30.0f, 0.0f, 0.0f), signs) == 0 &&
              gt::looked_at_screen(-1, {}, straight, signs) == -1,
          "without a zoom it is the one with the nearest centre");

    // Screens above and below the centre. Head X points right, so a positive
    // turn about it looks up; a tilted head must not change the answer.
    std::vector<std::array<gt::ScreenGeometryVertex, 6>> stacked;
    for (const float pitch : {0.0f, 25.0f, -25.0f}) {
        gt::ScreenLayout screen = layout.screens[1];
        screen.yaw_deg = 0.0f;
        screen.pitch_deg = pitch;
        stacked.push_back(gt::make_screen_quad(screen));
    }
    bool right_one = true;
    for (const float tilt : {0.0f, 30.0f, -30.0f}) {
        const gt::Quat roll = quat_axis(0.0f, 1.0f, 0.0f, tilt);
        const auto looks_at = [&](float up_deg) {
            return gt::looked_at_screen(-1, stacked, quat_mul(quat_axis(1.0f, 0.0f, 0.0f, up_deg), roll), signs);
        };
        right_one = right_one && looks_at(22.0f) == 1 && looks_at(-22.0f) == 2 && looks_at(4.0f) == 0;
    }
    check(right_one, "looking up finds the screen above, looking down the one below");
}

void run_next_due_checks() {
    std::printf("\n== once a second, also after the PC slept ==\n");
    double due = 1.0;
    int turns = 0;
    for (double now = 0.0; now < 10.0; now += 1.0 / 120.0) {
        if (now < due) continue;
        due = gt::next_due_s(due, 1.0, now);
        ++turns;
    }
    check(turns == 9 && std::fabs(due - 10.0) < 1e-9, "whole intervals, no drift");
    const double woke = 3 * 3600.0;
    turns = 0;
    for (double now = woke; now < woke + 2.5; now += 1.0 / 120.0) {
        if (now < due) continue;
        due = gt::next_due_s(due, 1.0, now);
        ++turns;
    }
    std::printf("  %d turns in the 2.5 s after 3 hours of sleep\n", turns);
    check(turns == 3, "missed seconds are not caught up on");
}

int main(int argc, char** argv) {
    const std::string out_dir = argc > 1 ? argv[1] : "scratch";
    std::error_code ec;
    std::filesystem::create_directories(out_dir, ec);

    std::printf("view_selftest: offline spatial-view verification (%dx%d PPM)\n", kImageWidth,
                kImageHeight);

    gt::Layout layout;
    std::string layout_error;
    std::string layout_source;
    bool loaded = false;
    for (const char* candidate :
         {"config/layouts/default.json", "../config/layouts/default.json",
          "../../config/layouts/default.json"}) {
        if (std::filesystem::exists(candidate) && gt::load_layout(candidate, layout, layout_error)) {
            layout_source = candidate;
            loaded = true;
            break;
        }
    }
    if (!loaded) {
        layout = gt::default_layout();
        layout_source = "hard-coded gt::default_layout()";
    }
    std::printf("layout: %s (%zu screens, fov %.1f deg)\n", layout_source.c_str(),
                layout.screens.size(), layout.fov_deg);

    const gt::CameraSigns signs;  // defaults yaw=-1, pitch=-1, roll=-1

    const float aspect = static_cast<float>(kImageWidth) / static_cast<float>(kImageHeight);
    XMFLOAT4X4 proj_store;
    XMStoreFloat4x4(&proj_store, make_projection(layout.fov_deg, aspect));
    const float fx_scale = proj_store.m[0][0];  // 1 / tan(fov_x / 2)

    // --- direct-Euler scenarios -------------------------------------------------
    std::printf("\n== direct head poses (applied Euler) ==\n");

    const ScenarioResult zero =
        render_scenario("zero", head_from_applied_euler(0.0f, 0.0f, 0.0f), layout, signs, out_dir);
    print_scenario(zero, layout);

    const ScenarioResult yaw_right = render_scenario(
        "yaw_right_40", head_from_applied_euler(40.0f, 0.0f, 0.0f), layout, signs, out_dir);
    print_scenario(yaw_right, layout);

    const ScenarioResult yaw_left = render_scenario(
        "yaw_left_40", head_from_applied_euler(-40.0f, 0.0f, 0.0f), layout, signs, out_dir);
    print_scenario(yaw_left, layout);

    const ScenarioResult nod_down = render_scenario(
        "nod_down_20", head_from_applied_euler(0.0f, 20.0f, 0.0f), layout, signs, out_dir);
    print_scenario(nod_down, layout);

    // --- numeric assertions -----------------------------------------------------
    std::printf("\n== numeric assertions ==\n");

    // Round-trip: our Euler -> quaternion -> camera_applied_euler must recover
    // exactly the requested Euler angles.
    {
        const gt::Euler rt = gt::camera_applied_euler(head_from_applied_euler(40.0f, 20.0f, -15.0f), signs);
        const float err = std::fabs(rt.yaw_deg - 40.0f) + std::fabs(rt.pitch_deg - 20.0f) +
                          std::fabs(rt.roll_deg + 15.0f);
        std::printf("  Euler round-trip error: %.6f deg\n", err);
        check(err < 1e-3f, "head_from_applied_euler inverts camera_applied_euler");
    }

    // Zero pose: the centre screen is centred and symmetric.
    {
        std::printf("  centre mean ndc x = %+.6f (|left| %+.5f vs |right| %+.5f)\n",
                    zero.centre.mean_x, zero.centre.left_x, zero.centre.right_x);
        check(zero.centre.all_in_front, "centre screen corners are all in front of the camera");
        check(std::fabs(zero.centre.mean_x) < 1e-4f,
              "zero pose: centre screen mean projected x ~ 0");
        check(std::fabs(zero.centre.left_x + zero.centre.right_x) < 1e-4f,
              "zero pose: centre screen corners are symmetric about x = 0");
        check(std::fabs(std::fabs(zero.centre.left_x) - std::fabs(zero.centre.right_x)) < 1e-4f,
              "zero pose: |x| of the two halves match within epsilon");
        check(std::fabs(zero.centre.mean_y) < 1e-4f,
              "zero pose: centre screen is vertically centred too");
    }

    // Ordering left < centre < right at zero pose.
    {
        const bool ordered = zero.left.mean_x < zero.centre.mean_x &&
                             zero.centre.mean_x < zero.right.mean_x;
        std::printf("  order zero: left %.4f < centre %.4f < right %.4f\n", zero.left.mean_x,
                    zero.centre.mean_x, zero.right.mean_x);
        check(ordered, "zero pose: screens stay ordered left < centre < right");
    }

    // +40 yaw: the previously-right screen swings toward the middle.
    {
        std::printf("  right screen mean ndc x: zero %+.4f -> yaw+40 %+.4f\n", zero.right.mean_x,
                    yaw_right.right.mean_x);
        check(std::fabs(yaw_right.applied.yaw_deg - 40.0f) < 1e-3f,
              "+40 yaw pose reports applied yaw = +40 deg");
        check(std::fabs(yaw_right.right.mean_x) < std::fabs(zero.right.mean_x),
              "+40 yaw: right screen is closer to the centre than at zero pose");
        check(yaw_right.right.mean_x < zero.right.mean_x - 1e-3f,
              "+40 yaw: right screen moves inward (toward smaller x), not outward");
        check(yaw_right.right.mean_x > -0.05f,
              "+40 yaw: right screen is at or right of the view centre");
        const bool ordered = yaw_right.left.mean_x < yaw_right.centre.mean_x &&
                             yaw_right.centre.mean_x < yaw_right.right.mean_x;
        std::printf("  order yaw+40: left %.4f < centre %.4f < right %.4f\n", yaw_right.left.mean_x,
                    yaw_right.centre.mean_x, yaw_right.right.mean_x);
        check(ordered, "+40 yaw: screens stay ordered left < centre < right");
        check(yaw_right.centre.mean_x < zero.centre.mean_x,
              "+40 yaw: centre screen moves left as the view pans right");
    }

    // Mirror check: -40 yaw swings the left screen toward the middle.
    {
        std::printf("  left screen mean ndc x: zero %+.4f -> yaw-40 %+.4f\n", zero.left.mean_x,
                    yaw_left.left.mean_x);
        check(std::fabs(yaw_left.left.mean_x) < std::fabs(zero.left.mean_x),
              "-40 yaw: left screen is closer to the centre than at zero pose");
        check(yaw_left.left.mean_x < 0.05f,
              "-40 yaw: left screen is at or left of the view centre");
    }

    // --- pan-and-return driven through the real estimator -----------------------
    std::printf("\n== pan-and-return via gt::PoseEstimator (synthetic IMU) ==\n");
    ScenarioResult pan_mid;
    ScenarioResult pan_return;
    float return_yaw_residual = 0.0f;
    {
        gt::PoseEstimator estimator;  // default config; no field names referenced
        Mat3 attitude = rotation_about(0.0f, 0.0f, 1.0f, 0.0f);
        uint32_t tick = 300000;
        const float dt = 21.0f * 1e-4f;

        const auto feed = [&](const gt::Vec3& omega_earth_degs, int samples) {
            for (int i = 0; i < samples; ++i) {
                const gt::Vec3 accel_body = earth_to_body(attitude, gt::Vec3{0.0f, 0.0f, 9.81f});
                const gt::Vec3 gyro_body = earth_to_body(attitude, omega_earth_degs);
                gt::ImuSample s;
                s.accel_mps2 = package_from_body(accel_body);
                s.gyro_degs = package_from_body(gyro_body);
                s.tick_100us = tick += 21;
                estimator.add_sample(s);
                if (omega_earth_degs.z != 0.0f) {
                    attitude = mat_mul(
                        rotation_about(0.0f, 0.0f, 1.0f, omega_earth_degs.z * kDeg * dt), attitude);
                }
            }
        };

        feed(gt::Vec3{0.0f, 0.0f, 0.0f}, 3000);  // settle + calibrate
        const gt::Euler baseline = estimator.euler();
        std::printf("  baseline after calibration: yaw=%+.3f pitch=%+.3f roll=%+.3f (bias_done=%d)\n",
                    baseline.yaw_deg, baseline.pitch_deg, baseline.roll_deg,
                    estimator.bias_done() ? 1 : 0);

        feed(gt::Vec3{0.0f, 0.0f, -25.0f}, 476);  // 1 s pan to the right (~ +25 applied yaw)
        pan_mid = render_scenario("pan_estimator_mid", estimator.quat(), layout, signs, out_dir);
        print_scenario(pan_mid, layout);

        feed(gt::Vec3{0.0f, 0.0f, 25.0f}, 476);  // 1 s back
        feed(gt::Vec3{0.0f, 0.0f, 0.0f}, 476);   // 1 s settle

        pan_return = render_scenario("pan_return", estimator.quat(), layout, signs, out_dir);
        print_scenario(pan_return, layout);

        return_yaw_residual = pan_return.applied.yaw_deg;
        const float equivalent_deg = return_yaw_residual;
        std::printf("  measured residual: euler.yaw=%+.4f deg, applied yaw=%+.4f deg, centre mean ndc x=%+.6f\n",
                    estimator.euler().yaw_deg, return_yaw_residual, pan_return.centre.mean_x);
        std::printf("  (equivalent recentre angle %.4f deg; screen-centre tolerance for 0.3 deg ~ %.4f ndc)\n",
                    equivalent_deg, fx_scale * std::tan(0.3f * kDeg) + 1e-4f);

        // 0.3 deg equivalent recentring - TUNABLE: the estimator is under
        // concurrent change, so re-tune this limit against the printed number.
        const float kReturnLimitDeg = 0.3f;
        check(std::fabs(return_yaw_residual) < kReturnLimitDeg,
              "pan-and-return: applied yaw returns to 0 within 0.3 deg (tunable)");
        check(std::fabs(pan_return.centre.mean_x) < fx_scale * std::tan(0.8f * kDeg),
              "pan-and-return: centre screen returns to centred (tunable)");

        // Sanity: the mid-pan pose really did pan right.
        check(pan_mid.applied.yaw_deg > 15.0f,
              "mid-pan pose reports a right pan (applied yaw > 15 deg)");
    }

    run_portrait_checks(layout, signs, out_dir);
    run_capture_state_checks();
    run_frame_loop_checks(layout, signs, out_dir);
    run_zoom_checks(layout, signs);
    run_next_due_checks();

    std::printf("\nview_selftest: %s (%d failures)\n", g_failures == 0 ? "PASS" : "FAIL", g_failures);
    return g_failures == 0 ? 0 : 1;
}
