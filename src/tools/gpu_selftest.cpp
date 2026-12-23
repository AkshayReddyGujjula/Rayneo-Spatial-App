// Pixel proof for the capture and render paths.
//
// Capture: random desktop activity is driven through the real
// DesktopDuplicator over an in-memory duplication, next to the frozen original
// implementation, and every resulting texture is compared byte for byte with
// the desktop image. Renderer: the original draw path and the current one
// render the same scenes and the frames are compared pixel by pixel.
// Runs on any D3D11 device (hardware or WARP), needs no display.

#include "app/housekeeping.h"
#include "app/shortcut_overlay.h"
#include "app/shortcut_panel_image.h"
#include "app/view_comfort.h"
#include "capture/desktop_duplication.h"
#include "capture/dirty_rects.h"
#include "imu/pose_smoother.h"
#include "layout/layout.h"
#include "render/gpu_priority.h"
#include "render/renderer.h"
#include "render/screen_overlap.h"
#include "render/screen_zoom.h"
#include "tools/fake_duplication.h"
#include "tools/legacy/legacy_desktop_duplication.h"
#include "tools/legacy/legacy_renderer.h"

#include <algorithm>
#include <chrono>
#include <cmath>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <memory>
#include <random>
#include <string>
#include <thread>
#include <vector>

using Microsoft::WRL::ComPtr;

namespace {

int g_failures = 0;

void check(bool ok, const std::string& name) {
    std::printf("[%s] %s\n", ok ? "PASS" : "FAIL", name.c_str());
    if (!ok) ++g_failures;
}

using Rng = std::mt19937;

int pick(Rng& rng, int low, int high) {  // inclusive; same sequence on every compiler
    return low + static_cast<int>(rng() % static_cast<uint32_t>(high - low + 1));
}

bool chance(Rng& rng, int percent) {
    return pick(rng, 0, 99) < percent;
}

RECT random_rect(Rng& rng, UINT width, UINT height, int max_size) {
    const int w = pick(rng, 1, (std::min)(max_size, static_cast<int>(width)));
    const int h = pick(rng, 1, (std::min)(max_size, static_cast<int>(height)));
    const int x = pick(rng, 0, static_cast<int>(width) - w);
    const int y = pick(rng, 0, static_cast<int>(height) - h);
    return RECT{x, y, x + w, y + h};
}

bool read_texture(ID3D11Device* device, ID3D11DeviceContext* context, ID3D11Texture2D* texture,
                  std::vector<uint32_t>& pixels, UINT& width, UINT& height) {
    D3D11_TEXTURE2D_DESC desc{};
    texture->GetDesc(&desc);
    width = desc.Width;
    height = desc.Height;
    desc.Usage = D3D11_USAGE_STAGING;
    desc.BindFlags = 0;
    desc.CPUAccessFlags = D3D11_CPU_ACCESS_READ;
    desc.MiscFlags = 0;
    ComPtr<ID3D11Texture2D> staging;
    if (FAILED(device->CreateTexture2D(&desc, nullptr, &staging))) return false;
    context->CopyResource(staging.Get(), texture);
    D3D11_MAPPED_SUBRESOURCE mapped{};
    if (FAILED(context->Map(staging.Get(), 0, D3D11_MAP_READ, 0, &mapped))) return false;
    pixels.resize(static_cast<size_t>(width) * height);
    for (UINT y = 0; y < height; ++y) {
        std::memcpy(pixels.data() + static_cast<size_t>(y) * width,
                    static_cast<const uint8_t*>(mapped.pData) + static_cast<size_t>(y) * mapped.RowPitch,
                    width * 4);
    }
    context->Unmap(staging.Get(), 0);
    return true;
}

bool read_view(ID3D11Device* device, ID3D11DeviceContext* context, ID3D11ShaderResourceView* view,
               std::vector<uint32_t>& pixels) {
    ComPtr<ID3D11Resource> resource;
    view->GetResource(&resource);
    ComPtr<ID3D11Texture2D> texture;
    UINT width = 0;
    UINT height = 0;
    return SUCCEEDED(resource.As(&texture)) &&
           read_texture(device, context, texture.Get(), pixels, width, height);
}

// ---------------------------------------------------------------- pure parts

void test_copy_plan() {
    Rng rng(1);
    bool covered = true;
    bool inside = true;
    bool bounded = true;
    size_t partial = 0;
    size_t merged_from = 0;
    size_t merged_to = 0;
    for (int round = 0; round < 3000; ++round) {
        const int width = pick(rng, 16, 900);
        const int height = pick(rng, 16, 900);
        gt::FrameCopyPlan plan(static_cast<uint32_t>(width), static_cast<uint32_t>(height));
        std::vector<uint8_t> wanted(static_cast<size_t>(width) * height);
        const int rects = pick(rng, 1, 60);
        const int size = pick(rng, 1, 120);
        for (int i = 0; i < rects; ++i) {
            const RECT r = random_rect(rng, static_cast<UINT>(width), static_cast<UINT>(height), size);
            plan.add({r.left, r.top, r.right, r.bottom});
            for (long y = r.top; y < r.bottom; ++y) {
                std::fill_n(wanted.begin() + y * width + r.left, r.right - r.left, uint8_t{1});
            }
        }
        if (plan.full_copy()) continue;
        ++partial;
        merged_from += static_cast<size_t>(rects);
        merged_to += plan.size();
        bounded = bounded && plan.size() <= gt::FrameCopyPlan::kMaxRects;
        for (size_t i = 0; i < plan.size(); ++i) {
            const gt::CaptureRect& r = plan[i];
            if (r.left < 0 || r.top < 0 || r.right > width || r.bottom > height) {
                inside = false;
                continue;
            }
            for (long y = r.top; y < r.bottom; ++y) {
                std::fill_n(wanted.begin() + y * width + r.left, r.right - r.left, uint8_t{0});
            }
        }
        covered = covered && std::find(wanted.begin(), wanted.end(), uint8_t{1}) == wanted.end();
    }
    std::printf("  copy plan: %zu partial plans of 3000, %.1f rects in -> %.1f copies on average\n",
                partial, static_cast<double>(merged_from) / static_cast<double>(partial),
                static_cast<double>(merged_to) / static_cast<double>(partial));
    check(partial > 500 && covered, "copy plan covers every changed pixel");
    check(inside, "copy plan stays inside the surface");
    check(bounded, "copy plan is capped at 32 copies");

    gt::FrameCopyPlan outside(100, 100);
    outside.add({90, 90, 101, 95});
    gt::FrameCopyPlan negative(100, 100);
    negative.add({-1, 0, 5, 5});
    gt::FrameCopyPlan inverted(100, 100);
    inverted.add({20, 10, 10, 20});
    check(outside.full_copy() && negative.full_copy() && inverted.full_copy(),
          "a malformed rect forces a full copy");
    gt::FrameCopyPlan empty(100, 100);
    empty.add({5, 5, 5, 9});
    check(!empty.full_copy() && empty.size() == 0, "an empty rect is ignored");
    gt::FrameCopyPlan most(100, 100);
    most.add({0, 0, 100, 76});
    gt::FrameCopyPlan some(100, 100);
    some.add({0, 0, 100, 70});
    check(most.full_copy() && !some.full_copy(), "most of the surface changed: one full copy");
}

bool quad_contains(const gt::ScreenQuad& quad, double x, double y, double z) {
    // Same side of all four edge planes through the origin.
    constexpr size_t kCorners[4] = {0, 1, 2, 5};
    int positive = 0;
    int negative = 0;
    for (size_t i = 0; i < 4; ++i) {
        const auto& a = quad[kCorners[i]];
        const auto& b = quad[kCorners[(i + 1) % 4]];
        const double side = (static_cast<double>(a.y) * b.z - static_cast<double>(a.z) * b.y) * x +
                            (static_cast<double>(a.z) * b.x - static_cast<double>(a.x) * b.z) * y +
                            (static_cast<double>(a.x) * b.y - static_cast<double>(a.y) * b.x) * z;
        positive += side > 0;
        negative += side < 0;
    }
    // The centre is within 90 degrees of the whole cone; its mirror is not.
    const double facing = (quad[0].x + quad[2].x) * x + (quad[0].y + quad[2].y) * y +
                          (quad[0].z + quad[2].z) * z;
    return (positive == 4 || negative == 4) && facing > 0;
}

void test_overlap() {
    Rng rng(2);
    int overlapping = 0;
    int separate = 0;
    int missed = 0;
    int cautious = 0;
    for (int round = 0; round < 4000; ++round) {
        gt::ScreenLayout screens[2];
        for (gt::ScreenLayout& s : screens) {
            s.yaw_deg = static_cast<float>(pick(rng, -900, 900)) / 10.0f;
            s.pitch_deg = static_cast<float>(pick(rng, -600, 600)) / 10.0f;
            s.roll_deg = static_cast<float>(pick(rng, -450, 450)) / 10.0f;
            s.distance_m = static_cast<float>(pick(rng, 5, 50)) / 10.0f;
            s.width_m = static_cast<float>(pick(rng, 2, 40)) / 10.0f;
            s.height_m = static_cast<float>(pick(rng, 2, 40)) / 10.0f;
        }
        const gt::ScreenQuad a = gt::make_screen_quad(screens[0]);
        const gt::ScreenQuad b = gt::make_screen_quad(screens[1]);
        bool hit = false;
        for (int i = 0; i <= 24 && !hit; ++i) {
            for (int j = 0; j <= 24 && !hit; ++j) {
                const double u = i / 24.0;
                const double v = j / 24.0;
                const auto at = [&](float gt::ScreenGeometryVertex::*m) {
                    return a[0].*m + (a[1].*m - a[0].*m) * u + (a[5].*m - a[0].*m) * v;
                };
                hit = quad_contains(b, at(&gt::ScreenGeometryVertex::x),
                                    at(&gt::ScreenGeometryVertex::y),
                                    at(&gt::ScreenGeometryVertex::z));
            }
        }
        const bool reported = gt::screens_may_overlap(a, b);
        overlapping += hit;
        separate += !hit;
        missed += hit && !reported;
        cautious += !hit && reported;
    }
    std::printf("  overlap: %d overlapping pairs, %d missed; %d separate pairs, %d reported anyway "
                "(slivers below the sampling grid or the 0.06 deg margin)\n",
                overlapping, missed, separate, cautious);
    check(overlapping > 500 && separate > 500 && missed == 0, "no overlapping pair is missed");
    check(cautious * 20 < separate, "separate screens are recognised (< 5% cautious)");
}

// ------------------------------------------------------------------- capture

struct CaptureRig {
    gt::fake::Desktop desktop;
    std::unique_ptr<gt::DesktopDuplicator> current;
    std::unique_ptr<gt::legacy::DesktopDuplicator> legacy;
    std::vector<uint32_t> shown;  // image the capture texture must hold
    std::vector<uint32_t> texture;
};

void paint(gt::fake::Desktop& d, const RECT& r, uint32_t seed) {
    for (LONG y = r.top; y < r.bottom; ++y) {
        for (LONG x = r.left; x < r.right; ++x) {
            seed = seed * 1664525u + 1013904223u;
            d.pixels[static_cast<size_t>(y) * d.width + static_cast<size_t>(x)] = seed ^ (seed >> 13);
        }
    }
}

// One random desktop event, applied identically to every desktop in the list.
void random_activity(Rng& rng, const std::vector<gt::fake::Desktop*>& desktops, bool allow_mode) {
    const int kind = pick(rng, 0, 99);
    const uint32_t seed = rng();
    gt::fake::Desktop& first = *desktops[0];
    if (kind < 45) {  // repaint a few areas
        const int count = pick(rng, 1, chance(rng, 5) ? 80 : 5);
        const int size = chance(rng, 10) ? 400 : pick(rng, 2, 60);
        for (int i = 0; i < count; ++i) {
            const RECT r = random_rect(rng, first.width, first.height, size);
            for (gt::fake::Desktop* d : desktops) {
                paint(*d, r, seed + static_cast<uint32_t>(i));
                d->dirty.push_back(r);
            }
        }
        for (gt::fake::Desktop* d : desktops) {
            d->image_pending = true;
            ++d->accumulated;
        }
    } else if (kind < 65) {  // move a block (scroll), repaint what it uncovered
        const RECT from = random_rect(rng, first.width, first.height, 120);
        const LONG w = from.right - from.left;
        const LONG h = from.bottom - from.top;
        const LONG x = pick(rng, 0, static_cast<int>(first.width - w));
        const LONG y = pick(rng, 0, static_cast<int>(first.height - h));
        const bool as_dirty = chance(rng, 30);
        for (gt::fake::Desktop* d : desktops) {
            const std::vector<uint32_t> before = d->pixels;
            for (LONG row = 0; row < h; ++row) {
                std::copy_n(before.begin() + (from.top + row) * static_cast<LONG>(d->width) + from.left,
                            w, d->pixels.begin() + (y + row) * static_cast<LONG>(d->width) + x);
            }
            const RECT to{x, y, x + w, y + h};
            if (as_dirty) {
                d->dirty.push_back(to);
            } else {
                d->moves.push_back(DXGI_OUTDUPL_MOVE_RECT{{from.left, from.top}, to});
            }
            paint(*d, from, seed);
            d->dirty.push_back(from);
            d->image_pending = true;
            ++d->accumulated;
        }
    } else if (kind < 80) {
        const LONG x = pick(rng, -20, static_cast<int>(first.width));
        const LONG y = pick(rng, -20, static_cast<int>(first.height));
        const bool visible = chance(rng, 80);
        const bool shape = chance(rng, 20);
        for (gt::fake::Desktop* d : desktops) {
            d->pointer = {visible, x, y};
            d->pointer_pending = true;
            if (shape) {
                d->shape = {};
                d->shape.Type = DXGI_OUTDUPL_POINTER_SHAPE_TYPE_COLOR;
                d->shape.Width = 8;
                d->shape.Height = 8;
                d->shape.Pitch = 32;
                d->shape_pixels.assign(8 * 32, static_cast<uint8_t>(seed));
                d->shape_pending = true;
            }
        }
    } else if (kind < 84 && allow_mode) {
        const UINT width = static_cast<UINT>(pick(rng, 5, 40) * 16);
        const UINT height = static_cast<UINT>(pick(rng, 5, 40) * 16);
        const bool keep_size = chance(rng, 40);
        const auto rotation = static_cast<DXGI_MODE_ROTATION>(pick(rng, 1, 4));
        const bool pointer_first = chance(rng, 50);
        for (gt::fake::Desktop* d : desktops) {
            d->resize(keep_size ? d->width : width, keep_size ? d->height : height, rotation);
            d->pixels.assign(static_cast<size_t>(d->width) * d->height, 0);
            paint(*d, RECT{0, 0, static_cast<LONG>(d->width), static_cast<LONG>(d->height)}, seed);
            d->first_frame_pointer_only = pointer_first;
        }
    } else if (kind < 88) {
        for (gt::fake::Desktop* d : desktops) d->access_lost = true;
    } else {
        const int fault = pick(rng, 0, 7);
        for (gt::fake::Desktop* d : desktops) {
            switch (fault) {
                case 0: d->fail_dirty_rects = true; break;
                case 1: d->fail_move_rects = true; break;
                case 2: d->omit_metadata = true; break;
                case 3: d->omit_present_time = true; break;
                case 4: d->fail_shape = true; break;
                case 5: d->fail_acquire = true; break;
                case 6: d->masked = !d->masked; break;
                default: d->lose_on_release = true; break;
            }
        }
    }
}

template <typename Frame>
std::string describe(const Frame& f) {
    std::string text = std::to_string(f.width) + "x" + std::to_string(f.height) + " " +
                       std::to_string(f.surface_width) + "x" + std::to_string(f.surface_height) +
                       " r" + std::to_string(static_cast<int>(f.rotation)) + " u" +
                       std::to_string(f.desktop_updated) + " m" +
                       std::to_string(f.protected_content_masked) + " p" +
                       std::to_string(f.pointer.position_updated) + std::to_string(f.pointer.visible) +
                       " " + std::to_string(f.pointer.x) + "," + std::to_string(f.pointer.y) + " s" +
                       std::to_string(f.pointer.shape_updated) + " b" +
                       std::to_string(f.pointer.pixels.size()) + (f.texture ? " t" : "");
    for (const uint8_t b : f.pointer.pixels) text += static_cast<char>('a' + b % 26);
    return text;
}

void test_capture(ID3D11Device* device, ID3D11DeviceContext* context, bool hold) {
    Rng rng(hold ? 11u : 10u);
    CaptureRig rig;
    gt::fake::Desktop reference;  // same activity, polled by the original code
    std::vector<gt::fake::Desktop*> desktops{&rig.desktop};
    if (!hold) desktops.push_back(&reference);
    for (gt::fake::Desktop* d : desktops) {
        d->device = device;
        d->context = context;
        d->width = 480;
        d->height = 320;
        d->pixels.assign(480 * 320, 0);
        paint(*d, RECT{0, 0, 480, 320}, 7);
    }
    std::string error;
    rig.current = std::make_unique<gt::DesktopDuplicator>();
    rig.current->set_hold_frames(hold);
    bool ready = rig.current->initialize_for_test(
        device, context,
        [&](IDXGIOutputDuplication** out) { return gt::fake::Duplication::create(rig.desktop, out); },
        error);
    if (!hold) {
        rig.legacy = std::make_unique<gt::legacy::DesktopDuplicator>();
        ready = ready && rig.legacy->initialize_for_test(
                             device, context,
                             [&](IDXGIOutputDuplication** out) {
                                 return gt::fake::Duplication::create(reference, out);
                             },
                             error);
    }
    const std::string mode = hold ? "capture (hold until next poll): " : "capture: ";
    if (!ready) {
        check(false, mode + "initialises: " + error);
        return;
    }

    constexpr int kPolls = 2500;
    int frames = 0;
    int image_frames = 0;
    int reinitialized = 0;
    int failed = 0;
    int wrong_pixels = 0;
    int differs_from_original = 0;
    uint64_t full_bytes = 0;
    ID3D11ShaderResourceView* last_view = nullptr;
    gt::CapturedDesktop frame;  // reused, as the engine may do
    std::vector<uint32_t> reference_texture;
    for (int poll = 0; poll < kPolls; ++poll) {
        for (int events = pick(rng, 0, 3); events > 0; --events) {
            random_activity(rng, desktops, true);
        }
        const gt::CapturePollResult result = rig.current->poll(frame, error);
        failed += result == gt::CapturePollResult::Failed;
        reinitialized += result == gt::CapturePollResult::Reinitialized;
        // Also on a poll that fails after the copy (pointer shape): the
        // texture then already shows the newer image, as it always did.
        if (frame.desktop_updated) {
            ++image_frames;
            rig.shown = rig.desktop.acquired_pixels;
            full_bytes += rig.shown.size() * 4;
            last_view = frame.texture.Get();
        }
        if (result == gt::CapturePollResult::Frame) {
            ++frames;
            if (frame.texture.Get() != last_view ||
                !read_view(device, context, frame.texture.Get(), rig.texture) ||
                rig.texture != rig.shown) {
                if (wrong_pixels++ == 0) std::printf("  first wrong texture at poll %d\n", poll);
            }
        }
        if (hold) continue;
        gt::legacy::CapturedDesktop original;
        const gt::legacy::CapturePollResult original_result = rig.legacy->poll(original, error);
        bool same = static_cast<int>(result) == static_cast<int>(original_result);
        if (same && result == gt::CapturePollResult::Frame) {
            same = describe(frame) == describe(original) &&
                   read_view(device, context, original.texture.Get(), reference_texture) &&
                   reference_texture == rig.texture;
        }
        if (!same && differs_from_original++ == 0) {
            std::printf("  first difference at poll %d: result %d/%d\n    now      %s\n"
                        "    original %s\n",
                        poll, static_cast<int>(result), static_cast<int>(original_result),
                        describe(frame).substr(0, 90).c_str(),
                        describe(original).substr(0, 90).c_str());
        }
    }
    const double copied = static_cast<double>(rig.current->bytes_copied()) / static_cast<double>(full_bytes);
    std::printf("  %s%d polls, %d frames (%d with a new image), %d re-duplications, %d failures; "
                "copied %.1f%% of the bytes of full copies\n",
                mode.c_str(), kPolls, frames, image_frames, reinitialized, failed, copied * 100.0);
    check(image_frames > 700 && reinitialized > 50 && failed > 20,
          mode + "the random run covers images, access loss and failures");
    check(wrong_pixels == 0, mode + "every texture equals the desktop byte for byte");
    check(copied < 0.8, mode + "partial copies are actually used");
    if (hold) {
        check(rig.desktop.held_frames <= 1, mode + "at most one frame is held");
    } else {
        check(differs_from_original == 0,
              mode + "results, metadata and pixels equal the original implementation");
        check(rig.desktop.held_frames == 0, mode + "no frame stays held between polls");
    }
    rig.current.reset();
    check(rig.desktop.held_frames == 0 && rig.desktop.live_duplications == 0,
          mode + "destruction releases the frame and the duplication");
}

// The comparison above must be able to fail: change pixels without a rect.
void test_capture_control(ID3D11Device* device, ID3D11DeviceContext* context) {
    gt::fake::Desktop desktop;
    desktop.device = device;
    desktop.context = context;
    desktop.width = 64;
    desktop.height = 64;
    desktop.pixels.assign(64 * 64, 0xFF102030u);
    gt::DesktopDuplicator capture;
    std::string error;
    gt::CapturedDesktop frame;
    std::vector<uint32_t> texture;
    const auto source = [&](IDXGIOutputDuplication** out) {
        return gt::fake::Duplication::create(desktop, out);
    };
    if (!capture.initialize_for_test(device, context, source, error) ||
        capture.poll(frame, error) != gt::CapturePollResult::Frame) {
        check(false, "control: capture starts");
        return;
    }
    desktop.pixels[0] = 1;
    desktop.pixels[2000] = 2;
    desktop.dirty.push_back(RECT{0, 0, 1, 1});
    desktop.image_pending = true;
    bool ok = capture.poll(frame, error) == gt::CapturePollResult::Frame &&
              read_view(device, context, frame.texture.Get(), texture);
    check(ok && texture[0] == 1 && texture[2000] != 2,
          "control: an unreported change is visible to the comparison");
    desktop.pixels[2001] = 3;
    desktop.dirty.push_back(RECT{0, 0, 1, 1});
    desktop.image_pending = true;
    capture.set_full_copies(true);
    ok = capture.poll(frame, error) == gt::CapturePollResult::Frame &&
         read_view(device, context, frame.texture.Get(), texture);
    check(ok && texture == desktop.pixels, "set_full_copies ignores the dirty rects");
}

// Windows blacks out protected content in the surface it hands out. When that
// starts or stops the image changes without any rect: the copy must be whole.
// A surface that changes size on a live duplication gets a new, empty copy
// texture: copying only the changed rectangles into it left the rest black.
void test_capture_new_size(ID3D11Device* device, ID3D11DeviceContext* context) {
    gt::fake::Desktop desktop;
    desktop.device = device;
    desktop.context = context;
    desktop.width = 64;
    desktop.height = 64;
    desktop.pixels.assign(64 * 64, 0xFF102030u);
    gt::DesktopDuplicator capture;
    std::string error;
    gt::CapturedDesktop frame;
    std::vector<uint32_t> texture;
    const auto source = [&](IDXGIOutputDuplication** out) {
        return gt::fake::Duplication::create(desktop, out);
    };
    bool ok = capture.initialize_for_test(device, context, source, error);
    ok = ok && capture.poll(frame, error) == gt::CapturePollResult::Frame;
    desktop.resize_quietly(96, 48);
    desktop.pixels.assign(96 * 48, 0xFF405060u);
    desktop.pixels[5] = 0xFFFFFFFFu;
    desktop.dirty.push_back(RECT{5, 0, 6, 1});
    desktop.image_pending = true;
    ok = ok && capture.poll(frame, error) == gt::CapturePollResult::Frame && frame.desktop_updated &&
         read_view(device, context, frame.texture.Get(), texture);
    check(ok && texture == desktop.pixels, "a new surface size is copied whole, not only its changed part");
}

// Measured on an Intel Arc 140V: the first frame of a duplication carries no
// present time and an all-zero surface.
void test_capture_placeholder(ID3D11Device* device, ID3D11DeviceContext* context) {
    gt::fake::Desktop desktop;
    desktop.device = device;
    desktop.context = context;
    desktop.width = 64;
    desktop.height = 64;
    desktop.pixels.assign(64 * 64, 0u);
    gt::DesktopDuplicator capture;
    std::string error;
    gt::CapturedDesktop frame;
    std::vector<uint32_t> texture;
    const auto source = [&](IDXGIOutputDuplication** out) {
        desktop.first_frame_pointer_only = true;
        return gt::fake::Duplication::create(desktop, out);
    };
    bool ok = capture.initialize_for_test(device, context, source, error) &&
              capture.poll(frame, error) == gt::CapturePollResult::Frame && frame.desktop_updated;
    desktop.pixels.assign(64 * 64, 0xFF203040u);
    desktop.dirty.push_back(RECT{0, 0, 1, 1});
    desktop.image_pending = true;
    ok = ok && capture.poll(frame, error) == gt::CapturePollResult::Frame &&
         read_view(device, context, frame.texture.Get(), texture);
    check(ok && texture == desktop.pixels, "the picture after an empty first frame is copied whole");
}

void test_capture_masking(ID3D11Device* device, ID3D11DeviceContext* context) {
    gt::fake::Desktop desktop;
    desktop.device = device;
    desktop.context = context;
    desktop.width = 64;
    desktop.height = 64;
    desktop.pixels.assign(64 * 64, 0xFF102030u);
    gt::DesktopDuplicator capture;
    std::string error;
    gt::CapturedDesktop frame;
    std::vector<uint32_t> texture;
    bool ok = capture.initialize_for_test(
                  device, context,
                  [&](IDXGIOutputDuplication** out) {
                      return gt::fake::Duplication::create(desktop, out);
                  },
                  error) &&
              capture.poll(frame, error) == gt::CapturePollResult::Frame;
    for (const bool masked : {true, false}) {
        desktop.masked = masked;
        std::fill_n(desktop.pixels.begin() + 1024, 640, masked ? 0xFF000000u : 0xFF405060u);
        desktop.dirty.push_back(RECT{0, 0, 1, 1});
        desktop.image_pending = true;
        ok = ok && capture.poll(frame, error) == gt::CapturePollResult::Frame &&
             read_view(device, context, frame.texture.Get(), texture) && texture == desktop.pixels;
        check(ok, masked ? "protected content appears: whole copy, no stale pixels"
                         : "protected content goes away: whole copy, no black patch left");
    }
}

// ------------------------------------------------------------------ renderer

struct DesktopImage {
    UINT width = 0;
    UINT height = 0;
    std::vector<uint32_t> pixels;
    ComPtr<ID3D11ShaderResourceView> original;  // on each renderer's own device
    ComPtr<ID3D11ShaderResourceView> reference;
    ComPtr<ID3D11ShaderResourceView> current;
    ComPtr<ID3D11ShaderResourceView> shipping;
};

ComPtr<ID3D11ShaderResourceView> upload(ID3D11Device* device, const DesktopImage& image) {
    D3D11_TEXTURE2D_DESC desc{};
    desc.Width = image.width;
    desc.Height = image.height;
    desc.MipLevels = 1;
    desc.ArraySize = 1;
    desc.Format = DXGI_FORMAT_B8G8R8A8_UNORM;
    desc.SampleDesc.Count = 1;
    desc.Usage = D3D11_USAGE_DEFAULT;
    desc.BindFlags = D3D11_BIND_SHADER_RESOURCE;
    D3D11_SUBRESOURCE_DATA data{image.pixels.data(), image.width * 4, 0};
    ComPtr<ID3D11Texture2D> texture;
    ComPtr<ID3D11ShaderResourceView> view;
    if (SUCCEEDED(device->CreateTexture2D(&desc, &data, &texture))) {
        device->CreateShaderResourceView(texture.Get(), nullptr, &view);
    }
    return view;
}

struct Difference {
    int64_t any = 0;
    int64_t large = 0;  // by more than 1/255
    int largest = 0;

    void add(const std::vector<uint32_t>& a, const std::vector<uint32_t>& b) {
        for (size_t i = 0; i < a.size(); ++i) {
            if (a[i] == b[i]) continue;
            int worst = 0;
            for (int shift = 0; shift < 32; shift += 8) {
                worst = (std::max)(worst, std::abs(static_cast<int>((a[i] >> shift) & 0xFF) -
                                                   static_cast<int>((b[i] >> shift) & 0xFF)));
            }
            ++any;
            large += worst > 1;
            largest = (std::max)(largest, worst);
        }
    }
    std::string text() const {
        return std::to_string(any) + " pixels differ, " + std::to_string(large) +
               " by more than 1/255 (largest " + std::to_string(largest) + ")";
    }
};

// How far apart the two nearest screens are in the direction of a pixel,
// relative to their distance. A pixel on a screen's outline counts both ways.
double nearest_gap(const gt::Layout& layout, const gt::Quat& head, float fov, int px, int py,
                   int width, int height) {
    DirectX::XMFLOAT4X4 view;
    DirectX::XMStoreFloat4x4(&view, gt::camera_view_matrix(head, gt::CameraSigns{}));
    const double tan_x = std::tan(fov * 3.14159265358979 / 360.0);
    const double tan_y = tan_x * height / width;
    const double cx = ((px + 0.5) / width * 2.0 - 1.0) * tan_x;
    const double cy = (1.0 - (py + 0.5) / height * 2.0) * tan_y;
    // The view matrix is a pure rotation: its transpose turns the ray back.
    const double x = cx * view._11 + cy * view._12 + view._13;
    const double y = cx * view._21 + cy * view._22 + view._23;
    const double z = cx * view._31 + cy * view._32 + view._33;
    std::vector<double> hits;
    for (const gt::ScreenLayout& s : layout.screens) {
        const gt::ScreenPlane p = gt::screen_plane(gt::make_screen_quad(s));
        const double along = p.x * x + p.y * y + p.z * z;
        if (along <= 0.0) continue;
        gt::ScreenLayout grown = s;  // include the outline pixels
        grown.width_m *= 1.003f;
        grown.height_m *= 1.003f;
        if (quad_contains(gt::make_screen_quad(grown), x, y, z)) hits.push_back(p.distance / along);
    }
    std::sort(hits.begin(), hits.end());
    return hits.size() < 2 ? 1.0 : (hits[1] - hits[0]) / hits[0];
}

// True when `value` lies within the range of the reference pixels around index
// i in every channel and at most 16/255 from the reference pixel itself: the
// same picture sampled a fraction of a texel away, not another screen.
bool between_neighbours(const std::vector<uint32_t>& reference, uint32_t value, size_t i,
                        UINT width, UINT height) {
    const int x = static_cast<int>(i % width);
    const int y = static_cast<int>(i / width);
    if (x < 1 || y < 1 || x + 1 >= static_cast<int>(width) || y + 1 >= static_cast<int>(height)) {
        return false;
    }
    for (int shift = 0; shift < 24; shift += 8) {
        const auto channel = [&](uint32_t pixel) { return static_cast<int>((pixel >> shift) & 255u); };
        int low = 255;
        int high = 0;
        for (int dy = -1; dy <= 1; ++dy) {
            for (int dx = -1; dx <= 1; ++dx) {
                const int c = channel(reference[static_cast<size_t>(y + dy) * width +
                                                static_cast<size_t>(x + dx)]);
                low = std::min(low, c);
                high = std::max(high, c);
            }
        }
        const int c = channel(value);
        if (c < low || c > high || std::abs(c - channel(reference[i])) > 16) return false;
    }
    return true;
}

// Four renderers get the same calls:
//   original   the untouched draw path
//   reference  the same without the vertex colour (a factor of exactly 1 that
//              software rasterisers interpolate to 0.9999999)
//   current    must equal the reference; a depth buffer stays bound (unused)
//              so that both run through the same path of the D3D11 emulation
//   shipping   as the engine uses it, without a depth buffer where possible
struct RenderRig {
    gt::legacy::Renderer original;
    gt::legacy::Renderer reference;
    gt::Renderer current;
    gt::Renderer shipping;
    gt::Layout layout;
    int equally_near = 0;  // differing pixels where two screens tie for nearest
    // Differing pixels that show the right screen a fraction of a texel off. A
    // hardware rasteriser rounds the interpolated texture position differently
    // when a shader carries one more value. Measured on an Intel Arc 140V: one
    // pixel in 27.6 million, 13/255 on this noise; none on WARP.
    int resampled = 0;
    std::vector<DesktopImage> images;
    std::vector<uint32_t> a;
    std::vector<uint32_t> b;
    std::vector<uint32_t> c;
    std::vector<uint32_t> d;
    int frames = 0;
    int not_blank = 0;
    Difference from_reference;
    Difference from_original;
    std::string error;

    void add_image(Rng& rng, UINT width, UINT height) {
        DesktopImage image;
        image.width = width;
        image.height = height;
        image.pixels.resize(static_cast<size_t>(width) * height);
        for (UINT y = 0; y < height; ++y) {
            for (UINT x = 0; x < width; ++x) {
                // Text-like strokes over noise: worst case for any sampling shift.
                const uint32_t noise = rng();
                const bool stroke = ((x / 3 + y / 5) % 4) == 0;
                image.pixels[static_cast<size_t>(y) * width + x] =
                    stroke ? 0xFF000000u : (noise | 0xFF000000u);
            }
        }
        image.original = upload(original.device(), image);
        image.reference = upload(reference.device(), image);
        image.current = upload(current.device(), image);
        image.shipping = upload(shipping.device(), image);
        images.push_back(std::move(image));
    }

    bool set_layout(const gt::Layout& next,
                    const std::vector<std::optional<size_t>>& sources = {}) {
        layout = next;
        return original.set_layout(next, error, sources) &&
               reference.set_layout(next, error, sources) &&
               current.set_layout(next, error, sources) &&
               shipping.set_layout(next, error, sources);
    }
    bool set_texture(size_t screen, int image, gt::DesktopRotation rotation) {
        const DesktopImage* chosen = image < 0 ? nullptr : &images[static_cast<size_t>(image)];
        return original.set_screen_texture(screen, chosen ? chosen->original.Get() : nullptr, error,
                                           rotation) &&
               reference.set_screen_texture(screen, chosen ? chosen->reference.Get() : nullptr,
                                            error, rotation) &&
               current.set_screen_texture(screen, chosen ? chosen->current.Get() : nullptr, error,
                                          rotation) &&
               shipping.set_screen_texture(screen, chosen ? chosen->shipping.Get() : nullptr,
                                           error, rotation);
    }
    bool set_cursor(size_t screen, const gt::CursorUpdate& u) {
        gt::legacy::CursorUpdate old;
        old.position_updated = u.position_updated;
        old.visible = u.visible;
        old.x = u.x;
        old.y = u.y;
        old.desktop_width = u.desktop_width;
        old.desktop_height = u.desktop_height;
        old.shape_updated = u.shape_updated;
        old.mode = static_cast<gt::legacy::CursorShapeMode>(u.mode);
        old.shape_width = u.shape_width;
        old.shape_height = u.shape_height;
        old.shape_pitch = u.shape_pitch;
        old.shape_pixels = u.shape_pixels;
        old.shape_bytes = u.shape_bytes;
        return original.update_screen_cursor(screen, old, error) &&
               reference.update_screen_cursor(screen, old, error) &&
               current.update_screen_cursor(screen, u, error) &&
               shipping.update_screen_cursor(screen, u, error);
    }
    void set_color(size_t screen, float r, float g, float b_value) {
        original.set_screen_color(screen, r, g, b_value);
        reference.set_screen_color(screen, r, g, b_value);
        current.set_screen_color(screen, r, g, b_value);
        shipping.set_screen_color(screen, r, g, b_value);
    }

    bool compare(const gt::Quat& head, float fov) {
        original.render(head, fov, 0.0f);
        reference.render(head, fov, 0.0f);
        current.render(head, fov, 0.0f);
        shipping.render(head, fov, 0.0f);
        UINT width = 0;
        UINT height = 0;
        if (!read_texture(original.device(), original.context(), original.target(), a, width, height) ||
            !read_texture(reference.device(), reference.context(), reference.target(), b, width,
                          height) ||
            !read_texture(current.device(), current.context(), current.target(), c, width,
                          height) ||
            !read_texture(shipping.device(), shipping.context(), shipping.target(), d, width,
                          height)) {
            return false;
        }
        ++frames;
        int64_t lit = 0;
        for (size_t i = 0; i < a.size(); ++i) {
            lit += a[i] != a[0];
        }
        if (current.uses_seams()) {
            // Where two screens are equally near, the original's choice was
            // depth-buffer rounding. Such pixels are counted, not compared.
            // 2e-5 of the distance is 0.04 mm at 2 m, or the crossing line
            // within about 1/25 pixel of the pixel's centre. Measured on
            // Windows' software rasteriser (WARP): ties up to 1.06e-5.
            for (size_t i = 0; i < b.size(); ++i) {
                if (b[i] == c[i]) continue;
                const double gap = nearest_gap(layout, head, fov, static_cast<int>(i % width),
                                               static_cast<int>(i / width), static_cast<int>(width),
                                               static_cast<int>(height));
                if (gap < 2e-5) {
                    ++equally_near;
                    c[i] = b[i];
                } else if (between_neighbours(b, c[i], i, width, height)) {
                    ++resampled;
                    c[i] = b[i];
                } else {
                    std::printf("    frame %d pixel (%d,%d): nearest screens %.2e apart, "
                                "reference %08X, current %08X\n",
                                frames, static_cast<int>(i % width), static_cast<int>(i / width),
                                gap, b[i], c[i]);
                }
            }
        }
        from_reference.add(b, c);
        from_original.add(a, d);
        not_blank += lit > 1000;
        return true;
    }
};

gt::Quat head_pose(float yaw_deg, float pitch_deg, float roll_deg) {
    // Head frame: X right (nod), Y forward (tilt), Z up (turn).
    const auto axis = [](float degrees, float x, float y, float z) {
        const float half = degrees * 3.14159265f / 360.0f;
        const float s = std::sin(half);
        return gt::Quat{std::cos(half), x * s, y * s, z * s};
    };
    const auto multiply = [](const gt::Quat& p, const gt::Quat& q) {
        return gt::Quat{p.w * q.w - p.x * q.x - p.y * q.y - p.z * q.z,
                        p.w * q.x + p.x * q.w + p.y * q.z - p.z * q.y,
                        p.w * q.y - p.x * q.z + p.y * q.w + p.z * q.x,
                        p.w * q.z + p.x * q.y - p.y * q.x + p.z * q.w};
    };
    return multiply(axis(yaw_deg, 0, 0, 1),
                    multiply(axis(pitch_deg, 1, 0, 0), axis(roll_deg, 0, 1, 0)));
}

struct CursorShape {
    gt::CursorUpdate update;
    std::vector<uint8_t> pixels;
};

CursorShape make_cursor(Rng& rng, gt::CursorShapeMode mode) {
    CursorShape shape;
    shape.update.shape_updated = true;
    shape.update.mode = mode;
    shape.update.shape_width = 32;
    if (mode == gt::CursorShapeMode::Monochrome) {
        shape.update.shape_height = 64;
        shape.update.shape_pitch = 4;
    } else {
        shape.update.shape_height = 48;
        shape.update.shape_pitch = 32 * 4;
    }
    shape.pixels.resize(static_cast<size_t>(shape.update.shape_pitch) * shape.update.shape_height);
    for (uint8_t& b : shape.pixels) b = static_cast<uint8_t>(rng());
    if (mode == gt::CursorShapeMode::MaskedColor) {
        for (size_t i = 3; i < shape.pixels.size(); i += 4) shape.pixels[i] = (rng() & 1) ? 255 : 0;
    }
    return shape;
}

gt::ScreenLayout screen(const char* id, int index, float yaw, float pitch, float distance,
                        float width, float height) {
    gt::ScreenLayout s;
    s.id = id;
    s.vdd_index = index;
    s.yaw_deg = yaw;
    s.pitch_deg = pitch;
    s.distance_m = distance;
    s.width_m = width;
    s.height_m = height;
    s.portrait = height > width;
    return s;
}

struct Scene {
    const char* name;
    gt::Layout layout;
    char hiding;  // expected: '-' no overlap, 's' seams, 'd' depth buffer
    std::vector<gt::DesktopRotation> rotation;  // per screen, default upright
};

std::vector<Scene> scenes() {
    using R = gt::DesktopRotation;
    std::vector<Scene> list;
    const auto add = [&](const char* name, std::vector<gt::ScreenLayout> screens, char hiding,
                         std::vector<R> rotation = {}) {
        Scene s{name, gt::Layout{}, hiding, std::move(rotation)};
        s.layout.screens = std::move(screens);
        s.rotation.resize(s.layout.screens.size(), R::Identity);
        list.push_back(std::move(s));
    };
    add("built-in default (1.6 m)", gt::default_layout().screens, '-');
    add("shipped default (1.7 m, screens cross at the seams)",
        {screen("left", 1, -45, 0, 2, 1.7f, 0.95625f), screen("centre", 2, 0, 0, 2, 1.7f, 0.95625f),
         screen("right", 3, 45, 0, 2, 1.7f, 0.95625f)},
        's');
    add("four screens crossing deeply",
        {screen("a", 1, -40, 0, 2, 1.7f, 0.95625f), screen("b", 2, 0, 0, 2, 1.7f, 0.95625f),
         screen("c", 3, 40, 0, 2, 1.7f, 0.95625f), screen("d", 4, 80, 0, 2, 1.7f, 0.95625f)},
        's', {R::Identity, R::Rotate180, R::Rotate180, R::Identity});
    add("two rows crossing",
        {screen("top", 1, 0, 26, 2, 1.7f, 0.95625f), screen("centre", 2, 0, 0, 2, 1.7f, 0.95625f)},
        's');
    add("portrait beside the centre",
        {screen("left", 1, -36, 0, 2, 0.9f, 1.6f), screen("centre", 2, 0, 0, 2, 1.6f, 0.9f),
         screen("right", 3, 36, 0, 2, 0.9f, 1.6f)},
        '-', {R::Rotate90, R::Identity, R::Rotate270});
    add("upside down", {screen("only", 1, 5, -4, 2, 1.6f, 0.9f)}, '-', {R::Rotate180});
    add("overlapping at different distances",
        {screen("far", 1, -8, 3, 3, 1.7f, 0.95f), screen("near", 2, 6, -4, 1.5f, 0.8f, 0.45f),
         screen("middle", 3, 14, 6, 2, 1.2f, 0.7f)},
        'd');
    add("stacked",
        {screen("centre", 1, 0, 0, 2, 1.6f, 0.9f), screen("top", 2, 0, 30, 2, 1.6f, 0.9f),
         screen("side", 3, 47, 0, 2, 1.6f, 0.9f)},
        '-');
    return list;
}

// Skipping a frame must be invisible, and nothing that changes the picture may
// be skipped.
void test_unchanged_frames() {
    Rng rng(77);
    RenderRig rig;
    if (!rig.original.init_offscreen(1280, 720, rig.error) ||
        !rig.reference.init_offscreen(1280, 720, rig.error) ||
        !rig.current.init_offscreen(1280, 720, rig.error, true) ||
        !rig.shipping.init_offscreen(1280, 720, rig.error)) {
        check(false, "unchanged frames: offscreen start: " + rig.error);
        return;
    }
    gt::Renderer& r = rig.shipping;
    const auto drawn = [&](const gt::Quat& pose) { r.render(pose, 46.0f, 0.0f); };
    const gt::Quat pose = head_pose(3.0f, -1.0f, 0.5f);
    const float pixel_deg = 46.0f / 1280.0f;
    rig.set_layout(gt::default_layout());
    check(r.picture_changes(pose, 46.0f), "unchanged frames: a new layout is drawn");
    drawn(pose);
    check(!r.picture_changes(pose, 46.0f), "unchanged frames: the same view again is not");
    check(!r.picture_changes(head_pose(3.0f + 0.05f * pixel_deg, -1.0f, 0.5f), 46.0f) &&
              r.picture_changes(head_pose(3.0f + 0.2f * pixel_deg, -1.0f, 0.5f), 46.0f) &&
              r.picture_changes(head_pose(3.0f, -1.0f + 0.2f * pixel_deg, 0.5f), 46.0f),
          "unchanged frames: a twentieth of a pixel is skipped, a fifth is drawn");
    check(r.picture_changes(pose, 45.0f), "unchanged frames: a new field of view is drawn");
    int slow_steps = 0;
    int slow_drawn = 0;
    float worst = 0.0f;
    gt::Quat shown = pose;
    for (; slow_steps < 400; ++slow_steps) {  // a creep of 0.03 px per frame
        const gt::Quat now = head_pose(3.0f + 0.03f * pixel_deg * static_cast<float>(slow_steps), -1.0f, 0.5f);
        if (r.picture_changes(now, 46.0f)) {
            drawn(now);
            shown = now;
            ++slow_drawn;
        }
        worst = std::max(worst, gt::quat_angle_deg(gt::quat_multiply(gt::quat_conjugate(shown), now)));
    }
    std::printf("  a creep of 0.03 px/frame: %d of %d frames drawn, at most %.3f px behind\n",
                slow_drawn, slow_steps, worst / pixel_deg);
    check(slow_drawn > 80 && slow_drawn < 140 && worst < 0.11f * pixel_deg,
          "unchanged frames: a slow creep is followed within a tenth of a pixel");
    const auto redraws = [&](const char* what, auto&& change) {
        drawn(shown);
        const bool before = r.picture_changes(shown, 46.0f);
        change();
        check(!before && r.picture_changes(shown, 46.0f), std::string("unchanged frames: ") + what + " is drawn");
    };
    rig.add_image(rng, 480, 270);
    redraws("a new desktop image", [&] { rig.set_texture(0, 0, gt::DesktopRotation::Identity); });
    redraws("the same texture with new content", [&] { rig.set_texture(0, 0, gt::DesktopRotation::Identity); });
    CursorShape shape = make_cursor(rng, gt::CursorShapeMode::Color);
    gt::CursorUpdate u = shape.update;
    u.shape_pixels = shape.pixels.data();
    u.shape_bytes = shape.pixels.size();
    u.position_updated = true;
    u.visible = true;
    u.desktop_width = 480;
    u.desktop_height = 270;
    redraws("a cursor move", [&] { rig.set_cursor(0, u); });
    redraws("a brightness change", [&] { r.set_screen_color(1, 0.5f, 0.5f, 0.5f); });
    redraws("the sharper filter", [&] { r.set_sharp_text(true); });
    redraws("a changed output level", [&] { r.set_output_level(0.5f); });
    redraws("the way back to full brightness", [&] { r.set_output_level(1.0f); });
    redraws("another strength of it", [&] { r.set_sharp_text(true, 70); });
    redraws("a zoom step", [&] { r.set_zoom(1, 1.2f); });
    redraws("the next zoom step", [&] { r.set_zoom(1, 1.3f); });
    drawn(shown);
    r.set_screen_color(1, 0.5f, 0.5f, 0.5f);
    r.set_sharp_text(true, 70);
    r.set_zoom(1, 1.3f);
    check(!r.picture_changes(shown, 46.0f), "unchanged frames: setting the same values again is not");
}

// Resting glasses (app/rest_mode.h): level 0 is black everywhere, even under a
// cursor that inverts what is below it, and level 1 is the picture as before.
void test_output_level() {
    Rng rng(31);
    for (const auto mode : {gt::CursorShapeMode::Color, gt::CursorShapeMode::MaskedColor,
                            gt::CursorShapeMode::Monochrome}) {
        gt::Renderer r;
        std::string error;
        if (!r.init_offscreen(1280, 720, error)) {
            check(false, "output level: offscreen start: " + error);
            return;
        }
        const gt::Layout layout = gt::default_layout();
        r.set_layout(layout, error);
        DesktopImage white;
        white.width = 480;
        white.height = 270;
        white.pixels.assign(480 * 270, 0xFFFFFFFFu);
        const auto view = upload(r.device(), white);
        CursorShape shape = make_cursor(rng, mode);
        gt::CursorUpdate u = shape.update;
        u.shape_pixels = shape.pixels.data();
        u.shape_bytes = shape.pixels.size();
        u.position_updated = true;
        u.visible = true;
        u.x = 230;
        u.y = 130;
        u.desktop_width = 480;
        u.desktop_height = 270;
        for (size_t s = 0; s < layout.screens.size(); ++s) {
            r.set_screen_texture(s, view.Get(), error);
            r.update_screen_cursor(s, u, error);
        }
        const auto shot = [&](float level) {
            std::vector<uint32_t> pixels;
            UINT w = 0;
            UINT h = 0;
            r.set_output_level(level);
            r.render(head_pose(4.0f, 2.0f, 0.0f), 46.0f, 0.0f);
            read_texture(r.device(), r.context(), r.target(), pixels, w, h);
            return pixels;
        };
        const auto brightest = [](const std::vector<uint32_t>& p) {
            uint32_t top = 0;
            for (const uint32_t c : p) top = std::max({top, c & 255u, (c >> 8) & 255u, (c >> 16) & 255u});
            return top;
        };
        const auto before = shot(1.0f);
        const auto half = shot(0.5f);
        const auto dark = shot(0.0f);
        const auto after = shot(1.0f);
        const std::string name = " (cursor kind " + std::to_string(static_cast<int>(mode)) + ")";
        check(brightest(before) == 255u && brightest(dark) == 0u, "output level: 0 is black everywhere" + name);
        check(brightest(half) > 120u && brightest(half) < 136u, "output level: half is half as bright" + name);
        check(before == after, "output level: 1 gives the same picture back" + name);
    }
}

// The sharper filter: flat areas stay exact, edges get more contrast, and
// switching it off gives back the plain picture.
void test_sharp_text() {
    gt::Renderer r;
    std::string error;
    if (!r.init_offscreen(1280, 720, error)) {
        check(false, "sharper text: offscreen start: " + error);
        return;
    }
    gt::Layout layout = gt::default_layout();
    r.set_layout(layout, error);
    const auto upload_to = [&](DesktopImage& image) { return upload(r.device(), image); };
    DesktopImage flat;
    flat.width = 1920;
    flat.height = 1080;
    flat.pixels.assign(1920 * 1080, 0xFF6E5A3Cu);
    DesktopImage text = flat;
    for (UINT y = 0; y < text.height; ++y) {
        for (UINT x = 0; x < text.width; ++x) {
            text.pixels[static_cast<size_t>(y) * text.width + x] =
                (x % 7 == 0 || y % 11 == 0) ? 0xFF101010u : 0xFFF0F0F0u;
        }
    }
    const auto flat_view = upload_to(flat);
    const auto text_view = upload_to(text);
    const auto shot = [&](const auto& view, bool sharp, gt::DesktopRotation rotation) {
        std::vector<uint32_t> pixels;
        UINT w = 0;
        UINT h = 0;
        for (size_t s = 0; s < layout.screens.size(); ++s) {
            r.set_screen_texture(s, view.Get(), error, rotation);
        }
        r.set_sharp_text(sharp);
        r.render(head_pose(0.013f, 0.007f, 0.0f), 46.0f, 0.0f);
        read_texture(r.device(), r.context(), r.target(), pixels, w, h);
        return pixels;
    };
    const auto contrast = [](const std::vector<uint32_t>& p) {
        double sum = 0.0;
        for (size_t y = 200; y < 500; ++y) {
            for (size_t x = 300; x < 980; ++x) {
                sum += std::abs(static_cast<int>(p[y * 1280 + x] & 255u) -
                                static_cast<int>(p[y * 1280 + x + 1] & 255u));
            }
        }
        return sum / (300.0 * 680.0);
    };
    for (const auto rotation : {gt::DesktopRotation::Identity, gt::DesktopRotation::Rotate180}) {
        const auto plain = shot(text_view, false, rotation);
        const auto sharp = shot(text_view, true, rotation);
        const auto again = shot(text_view, false, rotation);
        const std::string name = rotation == gt::DesktopRotation::Identity ? "upright" : "rotated";
        std::printf("  %s: mean edge contrast %.1f plain, %.1f sharper\n", name.c_str(),
                    contrast(plain), contrast(sharp));
        check(contrast(sharp) > contrast(plain) * 1.08, "sharper text: more edge contrast, " + name);
        check(plain == again, "sharper text: off gives the plain picture back, " + name);
        const auto a = shot(flat_view, false, rotation);
        const auto b = shot(flat_view, true, rotation);
        int worst = 0;
        for (size_t i = 0; i < a.size(); ++i) {
            for (int shift = 0; shift < 24; shift += 8) {
                worst = std::max(worst, std::abs(static_cast<int>((a[i] >> shift) & 255u) -
                                                 static_cast<int>((b[i] >> shift) & 255u)));
            }
        }
        check(worst <= 1, "sharper text: flat areas keep their colour, " + name);
    }
}

std::string g_picture_dir;  // argv[1]: pictures to look at

void save_picture(const std::string& name, const std::vector<uint32_t>& pixels, UINT width, UINT height) {
    if (g_picture_dir.empty()) return;
    std::FILE* file = nullptr;
    if (fopen_s(&file, (g_picture_dir + "/gpu_" + name + ".ppm").c_str(), "wb") != 0) return;
    std::fprintf(file, "P6\n%u %u\n255\n", width, height);
    std::vector<uint8_t> rgb;
    rgb.reserve(pixels.size() * 3);
    for (const uint32_t p : pixels) {
        rgb.push_back(static_cast<uint8_t>(p >> 16));
        rgb.push_back(static_cast<uint8_t>(p >> 8));
        rgb.push_back(static_cast<uint8_t>(p));
    }
    std::fwrite(rgb.data(), 1, rgb.size(), file);
    std::fclose(file);
}

// A desktop full of small ClearType text, as an editor or a browser shows it.
DesktopImage text_desktop(UINT width, UINT height, COLORREF ink, COLORREF paper) {
    DesktopImage image;
    image.width = width;
    image.height = height;
    BITMAPINFO info{};
    info.bmiHeader.biSize = sizeof(BITMAPINFOHEADER);
    info.bmiHeader.biWidth = static_cast<LONG>(width);
    info.bmiHeader.biHeight = -static_cast<LONG>(height);
    info.bmiHeader.biPlanes = 1;
    info.bmiHeader.biBitCount = 32;
    void* bits = nullptr;
    HDC dc = CreateCompatibleDC(nullptr);
    HBITMAP bitmap = CreateDIBSection(nullptr, &info, DIB_RGB_COLORS, &bits, nullptr, 0);
    const HGDIOBJ old_bitmap = SelectObject(dc, bitmap);
    RECT all{0, 0, static_cast<LONG>(width), static_cast<LONG>(height)};
    SetBkColor(dc, paper);
    SetTextColor(dc, ink);
    ExtTextOutW(dc, 0, 0, ETO_OPAQUE, &all, nullptr, 0, nullptr);
    HFONT font = CreateFontW(-12, 0, 0, 0, FW_NORMAL, FALSE, FALSE, FALSE, DEFAULT_CHARSET, OUT_DEFAULT_PRECIS,
                             CLIP_DEFAULT_PRECIS, CLEARTYPE_QUALITY, FF_DONTCARE, L"Segoe UI");
    const HGDIOBJ old_font = SelectObject(dc, font);
    const std::wstring line =
        L"The quick brown fox jumps over the lazy dog 0123456789 (illicit will) [x+y] = {a_b}; "
        L"Sphinx of black quartz, judge my vow. ";
    for (int y = 2; y < static_cast<int>(height); y += 17) {
        for (int x = 4; x < static_cast<int>(width); x += 700) {
            TextOutW(dc, x, y, line.c_str(), static_cast<int>(line.size()));
        }
    }
    GdiFlush();
    const auto* source = static_cast<const uint32_t*>(bits);
    image.pixels.assign(source, source + static_cast<size_t>(width) * height);
    for (uint32_t& p : image.pixels) p |= 0xFF000000u;
    SelectObject(dc, old_font);
    SelectObject(dc, old_bitmap);
    DeleteObject(font);
    DeleteObject(bitmap);
    DeleteDC(dc);
    return image;
}

int channel_of(uint32_t pixel, int shift) {
    return static_cast<int>((pixel >> shift) & 255u);
}

int largest_difference(const std::vector<uint32_t>& a, const std::vector<uint32_t>& b) {
    int worst = a.size() == b.size() ? 0 : 255;
    for (size_t i = 0; i < a.size() && i < b.size(); ++i) {
        for (int shift = 0; shift < 24; shift += 8) {
            worst = std::max(worst, std::abs(channel_of(a[i], shift) - channel_of(b[i], shift)));
        }
    }
    return worst;
}

// The strength slider of the sharper filter.
void test_sharp_strength() {
    gt::Renderer r;
    std::string error;
    constexpr UINT kW = 1920;
    constexpr UINT kH = 1080;
    if (!r.init_offscreen(kW, kH, error)) {
        check(false, "sharpness: offscreen start: " + error);
        return;
    }
    gt::Layout layout = gt::default_layout();
    for (gt::ScreenLayout& s : layout.screens) {  // the shipped layout, with seams
        s.width_m = 1.7f;
        s.height_m = 0.95625f;
    }
    r.set_layout(layout, error);
    check(r.uses_seams(), "sharpness: the test layout has seams");
    DesktopImage black = text_desktop(1920, 1080, RGB(0, 0, 0), RGB(255, 255, 255));
    DesktopImage grey = text_desktop(1920, 1080, RGB(64, 64, 64), RGB(176, 176, 176));
    DesktopImage turned = black;
    std::reverse(turned.pixels.begin(), turned.pixels.end());
    const auto black_view = upload(r.device(), black);
    const auto grey_view = upload(r.device(), grey);
    const auto turned_view = upload(r.device(), turned);
    const auto shot = [&](const auto& view, bool on, int pct, const gt::Quat& pose,
                          gt::DesktopRotation rotation = gt::DesktopRotation::Identity) {
        std::vector<uint32_t> pixels;
        UINT w = 0;
        UINT h = 0;
        for (size_t s = 0; s < layout.screens.size(); ++s) {
            r.set_screen_texture(s, view.Get(), error, rotation);
        }
        r.set_sharp_text(on, pct);
        r.render(pose, 46.0f, 0.0f);
        read_texture(r.device(), r.context(), r.target(), pixels, w, h);
        return pixels;
    };
    const auto contrast = [](const std::vector<uint32_t>& p) {
        double sum = 0.0;
        for (size_t y = 200; y < 880; ++y) {
            for (size_t x = 200; x < 1720; ++x) {
                sum += std::abs(channel_of(p[y * kW + x], 8) - channel_of(p[y * kW + x + 1], 8));
            }
        }
        return sum / (680.0 * 1520.0);
    };
    const auto colour = [](const std::vector<uint32_t>& p) {  // how coloured the text looks
        double sum = 0.0;
        for (size_t y = 200; y < 880; ++y) {
            for (size_t x = 200; x < 1720; ++x) {
                const uint32_t v = p[y * kW + x];
                const int red = channel_of(v, 16), green = channel_of(v, 8), blue = channel_of(v, 0);
                sum += std::max({red, green, blue}) - std::min({red, green, blue});
            }
        }
        return sum / (680.0 * 1520.0);
    };
    const auto ringing = [](const std::vector<uint32_t>& p) {  // beyond ink or paper of `grey`
        int worst = 0;
        for (size_t y = 200; y < 880; ++y) {
            for (size_t x = 200; x < 1720; ++x) {
                const int v = channel_of(p[y * kW + x], 8);
                worst = std::max({worst, 64 - v, v - 176});
            }
        }
        return worst;
    };

    // How much bolder or thinner single words get than their neighbours: the
    // ink of 24x17 pixel blocks against the plain picture.
    const auto unevenness = [](const std::vector<uint32_t>& p, const std::vector<uint32_t>& reference) {
        double sum = 0.0;
        double squares = 0.0;
        int count = 0;
        for (size_t top = 200; top + 17 <= 880; top += 17) {
            for (size_t left = 200; left + 24 <= 1720; left += 24) {
                double ink = 0.0;
                double plain_ink = 0.0;
                for (size_t y = top; y < top + 17; ++y) {
                    for (size_t x = left; x < left + 24; ++x) {
                        ink += 255 - channel_of(p[y * kW + x], 8);
                        plain_ink += 255 - channel_of(reference[y * kW + x], 8);
                    }
                }
                if (plain_ink < 10.0 * 17 * 24) continue;  // hardly any text
                const double ratio = ink / plain_ink;
                sum += ratio;
                squares += ratio * ratio;
                ++count;
            }
        }
        const double mean = sum / count;
        return std::sqrt(std::max(0.0, squares / count - mean * mean));
    };

    // The default slider position: the filter as it was before the slider,
    // worked out again here from the desktop image.
    {
        const auto drawn = shot(grey_view, true, gt::kSharpnessDefaultPct, gt::Quat{});
        const auto texel = [&](int x, int y) {
            x = std::clamp(x, 0, 1919);
            y = std::clamp(y, 0, 1079);
            return static_cast<double>(channel_of(grey.pixels[static_cast<size_t>(y) * 1920 + static_cast<size_t>(x)], 8));
        };
        const auto weights = [](double f) {
            return std::array<double, 4>{f * (-0.5 + f * (1.0 - 0.5 * f)), 1.0 + f * f * (-2.5 + 1.5 * f),
                                         f * (0.5 + f * (2.0 - 1.5 * f)), f * f * (-0.5 + 0.5 * f)};
        };
        const double half_view = 2.0 * std::tan(23.0 * 3.14159265358979 / 180.0);
        double error_sum = 0.0;
        double plain_sum = 0.0;
        int count = 0;
        for (int py = 200; py < 880; py += 3) {
            for (int px = 200; px < 1720; px += 3) {
                const double sx = ((px + 0.5) / kW * 2.0 - 1.0) * half_view;
                const double sy = ((py + 0.5) / kH * 2.0 - 1.0) * half_view * kH / kW;
                const double tx = (sx / 1.7f + 0.5) * 1920.0 - 0.5;
                const double ty = (sy / 0.95625f + 0.5) * 1080.0 - 0.5;
                const int ix = static_cast<int>(std::floor(tx));
                const int iy = static_cast<int>(std::floor(ty));
                const auto wx = weights(tx - ix);
                const auto wy = weights(ty - iy);
                double sum = 0.0;
                double weight = 0.0;
                for (int j = 0; j < 4; ++j) {
                    for (int i = 0; i < 4; ++i) {
                        if ((i == 0 || i == 3) && (j == 0 || j == 3)) continue;  // the left-out corners
                        const double w = wx[static_cast<size_t>(i)] * wy[static_cast<size_t>(j)];
                        sum += w * texel(ix + i - 1, iy + j - 1);
                        weight += w;
                    }
                }
                const double fx = tx - ix, fy = ty - iy;
                const double plain = (texel(ix, iy) * (1 - fx) + texel(ix + 1, iy) * fx) * (1 - fy) +
                                     (texel(ix, iy + 1) * (1 - fx) + texel(ix + 1, iy + 1) * fx) * fy;
                const double got = channel_of(drawn[static_cast<size_t>(py) * kW + static_cast<size_t>(px)], 8);
                error_sum += std::fabs(got - sum / weight);
                plain_sum += std::fabs(got - plain);
                ++count;
            }
        }
        std::printf("  default strength: mean difference %.3f/255 from the original formula, %.3f from bilinear\n",
                    error_sum / count, plain_sum / count);
        check(error_sum / count < 0.5 && plain_sum / count > 1.0,
              "sharpness: the default strength is the original filter");
    }

    const gt::Quat pose = head_pose(0.013f, 0.007f, 0.6f);
    const auto plain = shot(black_view, false, 50, pose);
    check(shot(black_view, true, 0, pose) == plain, "sharpness: strength 0 is the plain picture");
    const auto standard = shot(black_view, true, 50, pose);
    check(standard == shot(black_view, true, 50, pose) && standard != plain, "sharpness: 50 is repeatable");
    const int below = largest_difference(standard, shot(black_view, true, 49, pose));
    const int above = largest_difference(standard, shot(black_view, true, 51, pose));
    std::printf("  one step from the default: at most %d/255 below, %d/255 above\n", below, above);
    check(below > 0 && above > 0 && below <= 4 && above <= 4, "sharpness: no jump next to the default");
    save_picture("sharp_off", plain, kW, kH);
    double last_contrast = contrast(plain);
    const double plain_colour = colour(plain);
    int default_ringing = 0;
    bool rising = true;
    bool calm = true;
    double most_uneven = 0.0;
    std::printf("  strength   edge contrast   colour   ringing on grey   uneven\n");
    std::printf("  %8s %15.2f %8.2f %17d %8.3f\n", "off", last_contrast, plain_colour,
                ringing(shot(grey_view, false, 50, pose)), 0.0);
    for (const int pct : {25, 50, 75, 100}) {
        const auto picture = shot(black_view, true, pct, pose);
        const int rings = ringing(shot(grey_view, true, pct, pose));
        const double c = contrast(picture);
        std::printf("  %8d %15.2f %8.2f %17d %8.3f\n", pct, c, colour(picture), rings, unevenness(picture, plain));
        most_uneven = std::max(most_uneven, unevenness(picture, plain));
        rising = rising && c > last_contrast * 1.01;
        last_contrast = c;
        if (pct == 50) default_ringing = rings;
        if (pct > 50) calm = calm && rings <= default_ringing;
        save_picture("sharp_" + std::to_string(pct), picture, kW, kH);
    }
    check(rising, "sharpness: every quarter of the slider adds edge contrast");
    check(calm, "sharpness: beyond the default nothing rings more than the default");

    check(most_uneven < 0.055, "sharpness: words keep an even weight up to the end of the slider");

    // Rotated screens and seams use their own shaders.
    const gt::Quat at_seam = head_pose(22.5f, 0.0f, 0.3f);
    for (const int pct : {25, 100}) {
        const std::string name = " at " + std::to_string(pct);
        const int rotated = largest_difference(
            shot(black_view, true, pct, pose),
            shot(turned_view, true, pct, pose, gt::DesktopRotation::Rotate180));
        std::printf("  strength %d: a turned desktop differs by at most %d/255\n", pct, rotated);
        // The chip rounds texture positions to 1/256 texel, up to 2/255 here,
        // and the strength multiplies that. Limits that jump where a point
        // enters the next group of four texels gave 42.
        check(rotated <= (pct > 50 ? 6 : 3), "sharpness: a rotated screen looks the same" + name);
        const auto seam = shot(black_view, true, pct, at_seam);
        const auto seam_standard = shot(black_view, true, 50, at_seam);
        const double change = contrast(seam) - contrast(seam_standard);
        // Both halves of the view: each side of the seam must follow the slider.
        int64_t moved[2] = {0, 0};
        for (size_t y = 200; y < 880; ++y) {
            for (size_t x = 200; x < 1720; ++x) moved[x >= kW / 2] += seam[y * kW + x] != seam_standard[y * kW + x];
        }
        check((pct > 50 ? change > 0.0 : change < 0.0) && moved[0] > 20000 && moved[1] > 20000,
              "sharpness: screens at a seam follow the slider" + name);
    }
    // The filter gets the size of the desktop image as a number. After images of
    // another size, and after none at all (the label picture), it must be the
    // size of what is drawn now: the same picture as from a new renderer.
    {
        const DesktopImage narrow = text_desktop(1366, 768, RGB(0, 0, 0), RGB(255, 255, 255));
        const auto picture = [&](gt::Renderer& renderer, const auto& view, int pct) {
            std::vector<uint32_t> pixels;
            UINT w = 0;
            UINT h = 0;
            bool set = true;
            for (size_t s = 0; s < layout.screens.size(); ++s) {
                set = renderer.set_screen_texture(s, view.Get(), error) && set;
            }
            renderer.set_sharp_text(true, pct);
            renderer.render(pose, 46.0f, 0.0f);
            check(set && read_texture(renderer.device(), renderer.context(), renderer.target(), pixels, w, h) &&
                      w == kW && h == kH,
                  "sharpness: picture drawn and read");
            return pixels;
        };
        gt::Renderer fresh;
        check(fresh.init_offscreen(kW, kH, error) && fresh.set_layout(layout, error),
              "sharpness: second renderer");
        const auto narrow_view = upload(r.device(), narrow);
        const auto fresh_view = upload(fresh.device(), narrow);
        const ComPtr<ID3D11ShaderResourceView> none;
        for (const int pct : {50, 100}) {
            const auto label = picture(fresh, none, pct);
            const auto expected = picture(fresh, fresh_view, pct);
            check(narrow_view && fresh_view && expected != label, "sharpness: the desktop is drawn, not the label");
            picture(r, black_view, pct);
            check(picture(r, narrow_view, pct) == expected && picture(r, none, pct) == label &&
                      picture(r, narrow_view, pct) == expected,
                  "sharpness: follows a change of the desktop size at " + std::to_string(pct));
        }
    }
    DesktopImage flat;
    flat.width = 640;
    flat.height = 360;
    flat.pixels.assign(640 * 360, 0xFF6E5A3Cu);
    const auto flat_view = upload(r.device(), flat);
    const auto flat_plain = shot(flat_view, false, 50, pose);
    int worst = 0;
    for (const int pct : {10, 75, 100}) worst = std::max(worst, largest_difference(flat_plain, shot(flat_view, true, pct, pose)));
    check(worst <= 1, "sharpness: flat areas keep their colour at every strength");
}

// The zoom shortcut: the zoomed screen is drawn whole and in front, everything
// it does not cover stays as it was, and it leaves no trace afterwards.
void test_zoom() {
    constexpr int kW = 1280;
    constexpr int kH = 720;
    gt::Renderer r;
    std::string error;
    if (!r.init_offscreen(kW, kH, error)) {
        check(false, "zoom: offscreen start: " + error);
        return;
    }
    const auto snap = [&](const gt::Quat& pose) {
        std::vector<uint32_t> pixels;
        UINT w = 0;
        UINT h = 0;
        r.render(pose, 46.0f, 0.0f);
        read_texture(r.device(), r.context(), r.target(), pixels, w, h);
        return pixels;
    };
    gt::Layout seams = gt::default_layout();
    for (gt::ScreenLayout& s : seams.screens) {
        s.width_m = 1.7f;
        s.height_m = 0.95625f;
    }
    gt::Layout stacked = seams;  // heavy overlap: needs the depth buffer
    stacked.screens[2].yaw_deg = 20.0f;
    stacked.screens[2].distance_m = 1.6f;
    constexpr uint32_t kColours[3] = {0xFF204060u, 0xFF60A040u, 0xFFA04070u};
    Rng rng(5);
    CursorShape shape = make_cursor(rng, gt::CursorShapeMode::Color);
    for (const gt::Layout* layout : {&seams, &stacked}) {
        const std::string kind = layout == &seams ? "seams" : "depth buffer";
        r.set_layout(*layout, error);
        check(layout == &seams ? r.uses_seams() : r.uses_depth(), "zoom: the test layout uses " + kind);
        for (size_t s = 0; s < 3; ++s) {
            DesktopImage flat;
            flat.width = 64;
            flat.height = 36;
            flat.pixels.assign(64 * 36, kColours[s]);
            const auto view = upload(r.device(), flat);
            r.set_screen_texture(s, view.Get(), error);
        }
        int64_t wrong = 0;
        int64_t covered = 0;
        bool restored = true;
        bool changes = true;
        for (const float yaw : {0.0f, -12.0f, -22.5f, -40.0f, 25.0f}) {
            const gt::Quat pose = head_pose(yaw, 3.0f, 4.0f);
            DirectX::XMFLOAT4X4 view;
            DirectX::XMStoreFloat4x4(&view, gt::camera_view_matrix(pose, gt::CameraSigns{}));
            const auto before = snap(pose);
            for (int screen = 0; screen < 3; ++screen) {
                for (const float factor : {1.02f, 1.5f}) {
                    changes = r.set_zoom(screen, factor) && changes;
                    const auto zoomed = snap(pose);
                    const gt::ScreenLayout drawn = gt::zoomed_screen(layout->screens[static_cast<size_t>(screen)], factor);
                    gt::ScreenLayout inner = drawn, outer = drawn;
                    inner.width_m *= 0.997f;
                    inner.height_m *= 0.997f;
                    outer.width_m *= 1.003f;
                    outer.height_m *= 1.003f;
                    const auto inner_quad = gt::make_screen_quad(inner);
                    const auto outer_quad = gt::make_screen_quad(outer);
                    const double tan_x = std::tan(23.0 * 3.14159265358979 / 180.0);
                    for (int py = 0; py < kH; py += 2) {
                        for (int px = 0; px < kW; px += 2) {
                            const double cx = ((px + 0.5) / kW * 2.0 - 1.0) * tan_x;
                            const double cy = (1.0 - (py + 0.5) / kH * 2.0) * tan_x * kH / kW;
                            const double x = cx * view._11 + cy * view._12 + view._13;
                            const double y = cx * view._21 + cy * view._22 + view._23;
                            const double z = cx * view._31 + cy * view._32 + view._33;
                            const size_t i = static_cast<size_t>(py) * kW + static_cast<size_t>(px);
                            if (quad_contains(inner_quad, x, y, z)) {
                                ++covered;
                                wrong += (zoomed[i] & 0xFFFFFFu) != (kColours[screen] & 0xFFFFFFu);
                            } else if (!quad_contains(outer_quad, x, y, z)) {
                                wrong += zoomed[i] != before[i];
                            }
                        }
                    }
                }
            }
            r.set_zoom(-1, 1.5f);
            restored = restored && snap(pose) == before;
        }
        std::printf("  %s: %lld pixels of zoomed screens checked, %lld wrong\n", kind.c_str(),
                    static_cast<long long>(covered), static_cast<long long>(wrong));
        check(covered > 500000 && wrong == 0, "zoom: drawn whole, in front, and nothing else changes, " + kind);
        check(changes, "zoom: every new size is reported as a change, " + kind);
        check(restored, "zoom: putting the screen back gives the same picture as before, " + kind);

        // Pointers: the neighbour's is drawn in front of the zoomed screen.
        const auto put_cursor = [&](size_t s, bool visible, int x) {
            gt::CursorUpdate u = shape.update;
            u.shape_pixels = shape.pixels.data();
            u.shape_bytes = shape.pixels.size();
            u.position_updated = true;
            u.visible = visible;
            u.x = x;
            u.y = 135;
            u.desktop_width = 480;
            u.desktop_height = 270;
            r.update_screen_cursor(s, u, error);
        };
        const gt::Quat pose = head_pose(-17.0f, 0.0f, 0.0f);
        put_cursor(1, false, 0);
        const auto rest = snap(pose);
        r.set_zoom(2, 1.5f);
        const auto clean = snap(pose);
        put_cursor(1, true, 400);
        const bool neighbour_shown = snap(pose) != clean;
        r.set_zoom(-1, 1.0f);
        const bool neighbour_back = layout != &seams || snap(pose) != rest;
        r.set_zoom(2, 1.5f);
        put_cursor(1, false, 0);
        put_cursor(2, true, 200);
        const bool own_shown = snap(pose) != clean;
        put_cursor(2, false, 0);
        check(neighbour_shown && neighbour_back && own_shown,
              "zoom: a neighbour's pointer stays visible in front of it, and so does its own, " + kind);
        check(!r.set_zoom(2, 1.5f) && r.set_zoom(7, 1.5f) && !r.set_zoom(0, 1.0f) && snap(pose) == rest,
              "zoom: a screen that does not exist, or a factor of 1, means none, " + kind);
        r.set_zoom(2, 1.5f);
        const std::vector<std::optional<size_t>> keep{0, 1, 2};
        r.set_layout(*layout, error, keep);
        check(snap(pose) == rest && !r.set_zoom(-1, 1.0f), "zoom: a new layout ends it, " + kind);
    }

    // Pictures: desktops full of text, before and after.
    if (g_picture_dir.empty()) return;
    gt::Renderer big;
    if (!big.init_offscreen(1920, 1080, error)) return;
    big.set_layout(seams, error);
    const COLORREF papers[3] = {RGB(232, 240, 255), RGB(255, 255, 255), RGB(255, 240, 226)};
    for (size_t s = 0; s < 3; ++s) {
        big.set_screen_texture(s, upload(big.device(), text_desktop(1920, 1080, RGB(20, 20, 20), papers[s])).Get(), error);
    }
    const auto save = [&](const std::string& name, const gt::Quat& pose) {
        std::vector<uint32_t> pixels;
        UINT w = 0;
        UINT h = 0;
        big.render(pose, 46.0f, 0.0f);
        read_texture(big.device(), big.context(), big.target(), pixels, w, h);
        save_picture(name, pixels, w, h);
    };
    const gt::Quat pose = head_pose(-18.0f, 0.0f, 0.0f);
    save("zoom_side_before", pose);
    big.set_zoom(2, 1.25f);
    save("zoom_side_halfway", pose);
    big.set_zoom(2, 1.5f);
    save("zoom_side_full", pose);
    big.set_zoom(1, 1.5f);
    save("zoom_centre_full", head_pose(0.0f, 0.0f, 0.0f));
}

// The list of shortcuts in the glasses (Ctrl+Shift+Z held).
void test_shortcut_panel() {
    std::string error;
    constexpr int kW = 1920;
    constexpr int kH = 1080;
    gt::Renderer r;      // with the panel
    gt::Renderer plain;  // never sees one
    if (!r.init_offscreen(kW, kH, error) || !plain.init_offscreen(kW, kH, error)) {
        check(false, "shortcuts panel: offscreen start: " + error);
        return;
    }
    const gt::Quat pose = head_pose(-9.0f, 2.0f, 3.0f);
    const auto snap = [&](gt::Renderer& which) {
        std::vector<uint32_t> pixels;
        UINT w = 0;
        UINT h = 0;
        which.render(pose, 46.0f, 0.0f);
        read_texture(which.device(), which.context(), which.target(), pixels, w, h);
        return pixels;
    };
    gt::Layout seams = gt::default_layout();
    for (gt::ScreenLayout& s : seams.screens) {
        s.width_m = 1.7f;
        s.height_m = 0.95625f;
    }
    gt::Layout stacked = seams;
    stacked.screens[2].yaw_deg = 20.0f;
    stacked.screens[2].distance_m = 1.6f;
    const DesktopImage desktop = text_desktop(1920, 1080, RGB(20, 20, 20), RGB(255, 250, 240));
    Rng rng(8);
    const CursorShape shape = make_cursor(rng, gt::CursorShapeMode::Color);
    const auto prepare = [&](gt::Renderer& which, const gt::Layout& layout) {
        which.set_layout(layout, error);
        const auto view = upload(which.device(), desktop);
        for (size_t s = 0; s < 3; ++s) which.set_screen_texture(s, view.Get(), error);
        gt::CursorUpdate u = shape.update;
        u.shape_pixels = shape.pixels.data();
        u.shape_bytes = shape.pixels.size();
        u.position_updated = true;
        u.visible = true;
        u.x = 900;
        u.y = 500;
        u.desktop_width = 1920;
        u.desktop_height = 1080;
        which.update_screen_cursor(1, u, error);
    };
    prepare(r, seams);
    prepare(plain, seams);

    // The whole path, with the keys and the clock played by the test. The
    // worker starts late, so the wait for the picture is covered as well.
    gt::ShortcutOverlay overlay;
    gt::Housekeeper keeper;
    const gt::Rgb white{};
    double now = 10.0;
    const auto turn = [&](bool keys, const gt::Rgb& tint) {
        overlay.update(now += 1.0 / 120.0, keys, tint, r, keeper);
        const bool draw = r.needs_render(pose, 46.0f) && r.picture_changes(pose, 46.0f);
        if (draw) r.render(pose, 46.0f, 0.0f);
        return draw;
    };
    overlay.set_refused(gt::shortcut_bit(gt::kHotkeyTogglePitch));
    const auto before = snap(r);
    check(before == snap(plain), "shortcuts panel: before the first use the picture is that of a renderer without it");
    overlay.press();
    bool drew_early = false;
    for (int i = 0; i < 20; ++i) drew_early = turn(true, white) || drew_early;
    check(!drew_early && overlay.active(), "shortcuts panel: nothing is drawn while its picture is being made");
    keeper.start([] {}, 0.05);
    int fade_in = 0;
    for (int i = 0; i < 1000 && fade_in == 0; ++i) {
        fade_in = turn(true, white) ? 1 : 0;
        if (fade_in == 0) std::this_thread::sleep_for(std::chrono::milliseconds(5));
    }
    while (fade_in > 0 && fade_in < 100 && turn(true, white)) ++fade_in;
    bool steady = true;
    for (int i = 0; i < 50; ++i) steady = !turn(true, white) && steady;
    std::printf("  shortcuts panel: %d frames of fading in at 120 Hz\n", fade_in);
    check(fade_in >= 11 && fade_in <= 14, "shortcuts panel: every frame of the fade is drawn");
    check(steady && overlay.active(), "shortcuts panel: once it is fully shown, unchanged frames are skipped again");

    // Every pixel against the painted picture: 90% panel, 10% of what is behind.
    gt::ShortcutPanelImage painted;
    gt::paint_shortcut_panel(kW, kH, gt::shortcut_bit(gt::kHotkeyTogglePitch), painted, error);
    const int left = (kW - painted.image.width) / 2;
    const int top = (kH - painted.image.height) / 2;
    const auto compare = [&](const std::vector<uint32_t>& behind, const std::vector<uint32_t>& shown,
                             const gt::Rgb& tint, const std::string& name) {
        int64_t outside = 0;
        int worst = 0;
        for (int y = 0; y < kH; ++y) {
            for (int x = 0; x < kW; ++x) {
                const size_t i = static_cast<size_t>(y) * kW + static_cast<size_t>(x);
                const int px = x - left;
                const int py = y - top;
                if (px < 0 || py < 0 || px >= painted.image.width || py >= painted.image.height) {
                    outside += behind[i] != shown[i];
                    continue;
                }
                const uint32_t p = painted.image.pixels[static_cast<size_t>(py) * static_cast<size_t>(painted.image.width) +
                                                        static_cast<size_t>(px)];
                const float cover = 0.9f * static_cast<float>(p >> 24) / 255.0f;
                const float tints[3] = {tint.b, tint.g, tint.r};
                for (int c = 0; c < 3; ++c) {
                    const float want = 0.9f * tints[c] * static_cast<float>(channel_of(p, 8 * c)) +
                                       (1.0f - cover) * static_cast<float>(channel_of(behind[i], 8 * c));
                    worst = std::max(worst, std::abs(channel_of(shown[i], 8 * c) - static_cast<int>(std::lround(want))));
                }
            }
        }
        std::printf("  shortcuts panel, %s: %lld pixels outside it differ, inside at most %d/255 off\n", name.c_str(),
                    static_cast<long long>(outside), worst);
        check(outside == 0 && worst <= 1, "shortcuts panel: 90% over the picture, nothing outside changes, " + name);
    };
    const auto shown = snap(r);
    compare(before, shown, white, "plain");
    // One pixel by hand: the panel's background (25,28,35) left of the text.
    const size_t spot = static_cast<size_t>(kH / 2) * kW + static_cast<size_t>(left + 20);
    const int blue = static_cast<int>(std::lround(0.9 * 35 + 0.1 * channel_of(before[spot], 0)));
    const int red = static_cast<int>(std::lround(0.9 * 25 + 0.1 * channel_of(before[spot], 16)));
    std::printf("  one background pixel: behind %06X, shown %06X\n", before[spot] & 0xFFFFFFu, shown[spot] & 0xFFFFFFu);
    check(std::abs(channel_of(shown[spot], 0) - blue) <= 1 && std::abs(channel_of(shown[spot], 16) - red) <= 1,
          "shortcuts panel: the background is 90% opaque");

    // Night tint, a zoomed screen with a pointer, and overlapping screens.
    const gt::Rgb warm = gt::night_tint_rgb(60);
    check(turn(true, warm) && !turn(true, warm), "shortcuts panel: a new night tint is drawn once");
    for (gt::Renderer* each : {&r, &plain}) each->set_zoom(1, 1.5f);
    compare(snap(plain), snap(r), warm, "zoomed screen and night tint");
    for (gt::Renderer* each : {&r, &plain}) prepare(*each, stacked);
    check(r.uses_depth(), "shortcuts panel: the test layout uses the depth buffer");
    compare(snap(plain), snap(r), warm, "overlapping screens");
    r.set_output_level(0.0f);
    const auto dark = snap(r);
    check(std::all_of(dark.begin(), dark.end(), [](uint32_t p) { return (p & 0xFFFFFFu) == 0; }),
          "shortcuts panel: a resting picture stays black");
    r.set_output_level(1.0f);
    prepare(r, seams);
    prepare(plain, seams);
    snap(r);

    int fade_out = 0;
    while (overlay.active() && fade_out < 100) fade_out += turn(false, warm) ? 1 : 0;
    check(fade_out >= 11 && fade_out <= 14 && !overlay.active(), "shortcuts panel: every frame of the fade-out is drawn");
    check(!r.picture_changes(pose, 46.0f) && snap(r) == snap(plain),
          "shortcuts panel: it leaves no trace, and frames are skipped again");
    overlay.press();
    turn(true, white);
    check(turn(true, white), "shortcuts panel: the second time it is there at once");
    for (int i = 0; i < 20; ++i) turn(true, white);
    const bool was_shown = snap(r) != snap(plain);
    overlay.hide(r);
    check(was_shown && !overlay.active() && r.picture_changes(pose, 46.0f) && snap(r) == snap(plain),
          "shortcuts panel: gone at once when the workspace closes, with the keys still down");
    keeper.stop();

    constexpr gt::ShortcutSet kAllRefused = ~gt::ShortcutSet{0};
    for (const auto& [w, h] : {std::pair{1280, 720}, {1920, 1080}, {1920, 1200}, {2560, 1440}, {3840, 2160}}) {
        bool ok = true;
        for (const gt::ShortcutSet refused : {gt::ShortcutSet{0}, kAllRefused}) {
            gt::ShortcutPanelImage p;
            ok = gt::paint_shortcut_panel(w, h, refused, p, error) && ok;
            std::vector<gt::HotkeyId> wanted;
            for (const gt::Shortcut& s : gt::kShortcuts) wanted.push_back(s.id);
            ok = ok && p.fits && p.listed == wanted;
            std::printf("  shortcuts panel for %dx%d%s: %dx%d (%.0f%% x %.0f%%)\n", w, h, refused ? ", all refused" : "",
                        p.image.width, p.image.height, 100.0 * p.image.width / w, 100.0 * p.image.height / h);
        }
        check(ok, "shortcuts panel: lists every registered shortcut and fits on " + std::to_string(w) + "x" + std::to_string(h));
    }

    // No picture possible (a display without a size stands in for any failure).
    gt::Renderer broken;
    gt::ShortcutOverlay unlucky;
    gt::Housekeeper worker;
    unlucky.press();
    unlucky.update(1.0, true, white, broken, worker);
    worker.start([] {}, 0.05);
    worker.stop();  // runs what was posted
    unlucky.update(1.1, true, white, broken, worker);
    check(!unlucky.active(), "shortcuts panel: a failure hides it and nothing else happens");

    if (g_picture_dir.empty()) return;
    for (const auto& [w, h] : {std::pair{1920, 1080}, {2560, 1440}}) {
        gt::Renderer big;
        if (!big.init_offscreen(static_cast<uint32_t>(w), static_cast<uint32_t>(h), error)) return;
        big.set_layout(seams, error);
        const COLORREF papers[3] = {RGB(232, 240, 255), RGB(255, 255, 255), RGB(30, 32, 38)};
        for (size_t s = 0; s < 3; ++s) {
            const COLORREF ink = s == 2 ? RGB(210, 215, 225) : RGB(20, 20, 20);
            big.set_screen_texture(s, upload(big.device(), text_desktop(1920, 1080, ink, papers[s])).Get(), error);
        }
        gt::ShortcutPanelImage p;
        gt::paint_shortcut_panel(w, h, gt::shortcut_bit(gt::kHotkeyTogglePitch), p, error);
        big.set_panel(gt::OverlayPanel::create(big.device(), p.image, error));
        big.set_panel_look(gt::ShortcutOverlay::kOpacity, 1.0f, 1.0f, 1.0f);
        std::vector<uint32_t> pixels;
        UINT tw = 0;
        UINT th = 0;
        big.render(head_pose(-12.0f, 1.0f, 0.0f), 46.0f, 0.0f);
        read_texture(big.device(), big.context(), big.target(), pixels, tw, th);
        save_picture("shortcuts_" + std::to_string(w) + "x" + std::to_string(h), pixels, tw, th);
    }
}

void test_renderer() {
    Rng rng(20);
    RenderRig rig;
    rig.reference.set_no_vertex_colour();
    if (!rig.original.init_offscreen(1280, 720, rig.error) ||
        !rig.reference.init_offscreen(1280, 720, rig.error) ||
        !rig.current.init_offscreen(1280, 720, rig.error, true) ||
        !rig.shipping.init_offscreen(1280, 720, rig.error)) {
        check(false, "renderer: offscreen start: " + rig.error);
        return;
    }
    rig.add_image(rng, 480, 270);
    rig.add_image(rng, 480, 270);
    rig.add_image(rng, 480, 270);
    const gt::Quat poses[] = {head_pose(0, 0, 0),       head_pose(3.3f, -2.1f, 1.7f),
                              head_pose(22.5f, 0, 0),   head_pose(-31, 8, -6),
                              head_pose(-47, -3, 12),   head_pose(1, 24, 0),
                              head_pose(120, 10, 30)};
    CursorShape shapes[] = {make_cursor(rng, gt::CursorShapeMode::Color),
                            make_cursor(rng, gt::CursorShapeMode::MaskedColor),
                            make_cursor(rng, gt::CursorShapeMode::Monochrome)};
    const auto cursor_at = [&](size_t s, const Scene& scene, CursorShape* shape, int x, int y) {
        gt::CursorUpdate u;
        if (shape != nullptr) {
            u = shape->update;
            u.shape_pixels = shape->pixels.data();
            u.shape_bytes = shape->pixels.size();
        }
        const bool swapped = gt::desktop_rotation_swaps_axes(scene.rotation[s]);
        u.position_updated = true;
        u.visible = true;
        u.desktop_width = swapped ? 270 : 480;
        u.desktop_height = swapped ? 480 : 270;
        u.x = x;
        u.y = y;
        return rig.set_cursor(s, u);
    };
    const auto report = [&](const std::string& name, bool ran) {
        const int64_t pixels = static_cast<int64_t>(rig.frames) * 1280 * 720;
        std::printf("  %s: %d frames of 1280x720\n    against the reference: %s; %d pixels where "
                    "two screens are equally near\n    against the original:  %s\n",
                    name.c_str(), rig.frames, rig.from_reference.text().c_str(), rig.equally_near,
                    rig.from_original.text().c_str());
        check(ran && rig.not_blank > 0 && rig.from_reference.any == 0,
              "renderer: " + name + ": identical to the reference");
        check(rig.equally_near < 10 * rig.frames,
              "renderer: " + name + ": at most 10 equally-near seam pixels per frame");
        // Rounding of a colour factor of 0.9999999 (up to 1/255), and single
        // pixels where an emulation layer handles a missing depth buffer
        // differently (seen on wined3d; D3D11 itself makes no difference).
        check(rig.from_original.any * 100 < pixels && rig.from_original.large * 100000 < pixels,
              "renderer: " + name + ": original within 1/255 except < 0.001% of the pixels");
        check(rig.resampled <= 1 + rig.frames / 30,
              "renderer: " + name + ": at most one sub-texel rounding pixel per 30 frames");
        if (rig.resampled > 0) {
            std::printf("    %d pixels sampled a fraction of a texel away\n", rig.resampled);
        }
        rig.frames = rig.not_blank = rig.equally_near = rig.resampled = 0;
        rig.from_reference = rig.from_original = Difference{};
    };

    for (const Scene& scene : scenes()) {
        bool ran = rig.set_layout(scene.layout);
        const size_t count = scene.layout.screens.size();
        const char hiding =
            rig.shipping.uses_depth() ? 'd' : (rig.shipping.uses_seams() ? 's' : '-');
        check(hiding == scene.hiding,
              std::string("renderer: ") + scene.name + ": " +
                  (hiding == 'd' ? "depth buffer" : hiding == 's' ? "seam planes" : "no overlap"));
        for (const gt::Quat& pose : poses) ran = ran && rig.compare(pose, 46.0f);  // labels
        for (size_t s = 0; s < count; ++s) {
            ran = ran && rig.set_texture(s, static_cast<int>(s % 3), scene.rotation[s]);
        }
        for (const gt::Quat& pose : poses) ran = ran && rig.compare(pose, 46.0f);
        // Cursors of all three kinds, one per screen, inside and across edges.
        for (size_t s = 0; s < count; ++s) {
            ran = ran && cursor_at(s, scene, &shapes[s % 3], 200, 120);
        }
        ran = ran && rig.compare(poses[0], 46.0f) && rig.compare(poses[2], 46.0f);
        for (size_t s = 0; s < count; ++s) ran = ran && cursor_at(s, scene, nullptr, -12, 255);
        for (const gt::Quat& pose : poses) ran = ran && rig.compare(pose, 46.0f);
        for (size_t s = 0; s < count; ++s) {  // other shapes, dimming and tint
            ran = ran && cursor_at(s, scene, &shapes[(s + 1) % 3], 140, 90);
            rig.set_color(s, 0.35f + 0.2f * static_cast<float>(s), 0.31f, 0.2f);
        }
        for (const gt::Quat& pose : poses) ran = ran && rig.compare(pose, 46.0f);
        report(scene.name, ran);
    }

    // Everything mixed: any order of updates the engine could send. This is
    // what catches a stale cached constant, cursor batch or depth decision.
    std::vector<Scene> all = scenes();
    const Scene* scene = &all[0];
    bool ran = rig.set_layout(scene->layout);
    for (int step = 0; step < 250 && ran; ++step) {
        const size_t count = scene->layout.screens.size();
        const size_t s = static_cast<size_t>(pick(rng, 0, static_cast<int>(count) - 1));
        switch (pick(rng, 0, 7)) {
            case 0: {
                scene = &all[static_cast<size_t>(pick(rng, 0, static_cast<int>(all.size()) - 1))];
                std::vector<std::optional<size_t>> sources;
                if (chance(rng, 70)) {
                    std::vector<size_t> order(count);
                    for (size_t i = 0; i < count; ++i) order[i] = i;
                    for (size_t i = count; i > 1; --i) {
                        std::swap(order[i - 1],
                                  order[static_cast<size_t>(pick(rng, 0, static_cast<int>(i) - 1))]);
                    }
                    for (size_t i = 0; i < scene->layout.screens.size(); ++i) {
                        sources.push_back(i < count && chance(rng, 80) ? std::optional<size_t>(order[i])
                                                                       : std::nullopt);
                    }
                }
                ran = rig.set_layout(scene->layout, sources);
                break;
            }
            case 1: ran = rig.set_texture(s, -1, gt::DesktopRotation::Identity); break;
            case 2:
            case 3:
                ran = rig.set_texture(s, pick(rng, 0, 2),
                                      static_cast<gt::DesktopRotation>(pick(rng, 0, 3)));
                break;
            case 4: ran = cursor_at(s, *scene, &shapes[pick(rng, 0, 2)], pick(rng, -40, 480),
                                    pick(rng, -40, 270));
                break;
            case 5: ran = cursor_at(s, *scene, nullptr, pick(rng, -40, 480), pick(rng, -40, 270)); break;
            case 6: {
                gt::CursorUpdate hide;
                hide.position_updated = true;
                hide.desktop_width = 480;
                hide.desktop_height = 270;
                ran = rig.set_cursor(s, hide);
                break;
            }
            default:
                rig.set_color(s, static_cast<float>(pick(rng, 0, 100)) / 100.0f,
                              static_cast<float>(pick(rng, 0, 100)) / 100.0f, 1.0f);
                break;
        }
        const gt::Quat pose =
            head_pose(static_cast<float>(pick(rng, -600, 600)) / 10.0f,
                      static_cast<float>(pick(rng, -300, 300)) / 10.0f,
                      static_cast<float>(pick(rng, -200, 200)) / 10.0f);
        ran = ran && rig.compare(pose, static_cast<float>(pick(rng, 30, 100)));
    }
    if (!ran) std::printf("  stopped: %s\n", rig.error.c_str());
    report("250 random updates", ran);
    rig.original.shutdown();
    rig.reference.shutdown();
    rig.current.shutdown();
    rig.shipping.shutdown();
}

// Which class is asked for, and that starting the renderer on a window really
// puts this process into it. Last: the class stays for the whole process.
void test_gpu_priority() {
    const auto choose = [](bool avoid_realtime, std::vector<gt::GpuClass> accepted) {
        std::string asked;
        const gt::GpuClass got = gt::choose_gpu_class(avoid_realtime, [&](gt::GpuClass wanted) {
            asked += std::string(gt::gpu_class_name(wanted)) + " ";
            return std::find(accepted.begin(), accepted.end(), wanted) != accepted.end();
        });
        return asked + "-> " + gt::gpu_class_name(got);
    };
    using enum gt::GpuClass;
    check(choose(false, {Realtime, High}) == "realtime -> realtime", "graphics priority: realtime first");
    check(choose(false, {High}) == "realtime high -> high", "graphics priority: high when realtime is refused");
    check(choose(false, {}) == "realtime high -> normal", "graphics priority: carries on when all is refused");
    check(choose(true, {Realtime, High}) == "high -> high",
          "graphics priority: no realtime where it is risky");
    check(gt::realtime_is_risky(0x10DE, true) && !gt::realtime_is_risky(0x10DE, false) &&
              !gt::realtime_is_risky(0x8086, true) && !gt::realtime_is_risky(0x1002, true),
          "graphics priority: risky only on NVIDIA with hardware scheduling");

    const HWND window = CreateWindowExW(0, L"Static", L"gpu_selftest", WS_POPUP, 0, 0, 64, 64, nullptr,
                                        nullptr, GetModuleHandleW(nullptr), nullptr);
    gt::Renderer renderer;
    std::string error;
    const gt::GpuClass before = gt::current_gpu_class();
    if (window == nullptr || !renderer.init(window, 64, 64, error)) {
        std::printf("  graphics priority: no window or no graphics hardware here, live part skipped (%s)\n",
                    error.c_str());
    } else {
        const gt::GpuClass after = gt::current_gpu_class();
        std::printf("  graphics priority of this process: %s before, %s with the renderer\n",
                    gt::gpu_class_name(before), gt::gpu_class_name(after));
        check(before == Normal && after != Normal, "graphics priority: the renderer raises it");
    }
    renderer.shutdown();
    if (window != nullptr) DestroyWindow(window);
}

}  // namespace

int main(int argc, char** argv) {
    std::setvbuf(stdout, nullptr, _IONBF, 0);
    if (argc > 1) g_picture_dir = argv[1];
    test_copy_plan();
    test_overlap();

    ComPtr<ID3D11Device> device;
    ComPtr<ID3D11DeviceContext> context;
    D3D_FEATURE_LEVEL level{};
    for (const D3D_DRIVER_TYPE type : {D3D_DRIVER_TYPE_HARDWARE, D3D_DRIVER_TYPE_WARP}) {
        if (SUCCEEDED(D3D11CreateDevice(nullptr, type, nullptr, D3D11_CREATE_DEVICE_BGRA_SUPPORT,
                                        nullptr, 0, D3D11_SDK_VERSION, &device, &level, &context))) {
            break;
        }
    }
    if (!device) {
        std::printf("gpu_selftest: SKIPPED the capture and renderer checks: this machine cannot "
                    "create any D3D11 device (hardware or WARP)\n");
        return g_failures == 0 ? 0 : 1;
    }
    test_capture(device.Get(), context.Get(), false);
    test_capture(device.Get(), context.Get(), true);
    test_capture_control(device.Get(), context.Get());
    test_capture_masking(device.Get(), context.Get());
    test_capture_new_size(device.Get(), context.Get());
    test_capture_placeholder(device.Get(), context.Get());
    test_unchanged_frames();
    test_output_level();
    test_sharp_text();
    test_sharp_strength();
    test_zoom();
    test_shortcut_panel();
    test_renderer();
    test_gpu_priority();
    std::printf("gpu_selftest: %s (%d failures)\n", g_failures == 0 ? "PASS" : "FAIL", g_failures);
    return g_failures == 0 ? 0 : 1;
}
