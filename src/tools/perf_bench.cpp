// Before/after benchmark of the capture and draw path: three 1920x1080
// desktops through the real DesktopDuplicator (over an in-memory duplication)
// and Renderer into an offscreen 1920x1080 target, with a fixed synthetic
// workload. --legacy runs the frozen original code on the same workload.
//
//   perf_bench [--legacy] [--sharp N] [--frames N] [--only SCENARIO] [--json FILE]
//
// Every scenario prints a readable line and one "@@bench {json}" line. Frames
// run back to back, each one finished on the GPU before the next. On a software
// rasteriser (WARP, llvmpipe) process CPU time includes the "GPU" work. The
// simulated desktops do no work of their own, so what is measured is ours.

#include "capture/desktop_duplication.h"
#include "layout/layout.h"
#include "render/renderer.h"
#include "tools/fake_duplication.h"
#include "tools/legacy/legacy_desktop_duplication.h"
#include "tools/legacy/legacy_renderer.h"

#include <psapi.h>

#include <algorithm>
#include <array>
#include <cmath>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <functional>
#include <memory>
#include <optional>
#include <string>
#include <type_traits>
#include <vector>

using Microsoft::WRL::ComPtr;

namespace {

constexpr UINT kWidth = 1920;
constexpr UINT kHeight = 1080;

struct Current {
    static constexpr const char* kName = "current";
    using Renderer = gt::Renderer;
    using Capture = gt::DesktopDuplicator;
    using Frame = gt::CapturedDesktop;
    using Poll = gt::CapturePollResult;
    using Cursor = gt::CursorUpdate;
    static uint64_t bytes(const Capture& capture, uint64_t) { return capture.bytes_copied(); }
};

struct Legacy {
    static constexpr const char* kName = "legacy";
    using Renderer = gt::legacy::Renderer;
    using Capture = gt::legacy::DesktopDuplicator;
    using Frame = gt::legacy::CapturedDesktop;
    using Poll = gt::legacy::CapturePollResult;
    using Cursor = gt::legacy::CursorUpdate;
    // The original copied the whole surface for every new image.
    static uint64_t bytes(const Capture&, uint64_t images) {
        return images * kWidth * kHeight * 4;
    }
};

using Desktops = std::array<gt::fake::Desktop, 3>;

void damage(gt::fake::Desktop& d, LONG x, LONG y, LONG w, LONG h) {
    d.dirty.push_back(RECT{x, y, x + w, y + h});
    d.image_pending = true;
}

struct Scenario {
    const char* name;
    bool separate_screens;  // the 1.6 m layout, whose screens do not overlap
    std::function<void(Desktops&, int)> step;
};

// Desktop updates per rendered frame, taking frames as 120 Hz.
std::vector<Scenario> make_scenarios() {
    const auto nothing = [](Desktops&, int) {};
    const auto video = [](gt::fake::Desktop& d, int frame) {
        if (frame % 2 == 0) damage(d, 0, 0, kWidth, kHeight);  // 60 fps full screen
    };
    return {
        {"idle", false, nothing},
        {"typing", false,
         [](Desktops& d, int frame) {
             // 15 characters a second, a caret blink and a clock elsewhere.
             if (frame % 8 == 0) {
                 damage(d[1], 400 + (frame / 8 % 90) * 10, 500, 24, 24);
                 damage(d[1], 410 + (frame / 8 % 90) * 10, 500, 2, 24);
             }
             if (frame % 60 == 0) damage(d[1], 1800, 1050, 100, 24);
         }},
        {"mouse", false,
         [](Desktops& d, int frame) {
             d[1].pointer = {true, 300 + frame % 1200, 200 + frame % 700};
             d[1].pointer_pending = true;
         }},
        {"scrolling", false,
         [](Desktops& d, int frame) {
             if (frame % 2 != 0) return;  // a 1200x800 window at 60 fps
             d[1].moves.push_back(
                 DXGI_OUTDUPL_MOVE_RECT{{300, 240}, RECT{300, 200, 1500, 960}});
             damage(d[1], 300, 960, 1200, 40);
             damage(d[1], 1500, 200, 16, 800);  // scroll bar
         }},
        {"video-centre", false, [video](Desktops& d, int frame) { video(d[1], frame); }},
        {"video-all", false,
         [video](Desktops& d, int frame) {
             for (gt::fake::Desktop& desktop : d) video(desktop, frame);
         }},
        {"idle-separate-screens", true, nothing},
    };
}

double process_cpu_ms() {
    FILETIME created, exited, kernel, user;
    GetProcessTimes(GetCurrentProcess(), &created, &exited, &kernel, &user);
    const auto ticks = [](const FILETIME& t) {
        return (static_cast<uint64_t>(t.dwHighDateTime) << 32) | t.dwLowDateTime;
    };
    return static_cast<double>(ticks(kernel) + ticks(user)) / 10000.0;
}

double now_ms() {
    static const double per_ms = [] {
        LARGE_INTEGER f;
        QueryPerformanceFrequency(&f);
        return static_cast<double>(f.QuadPart) / 1000.0;
    }();
    LARGE_INTEGER t;
    QueryPerformanceCounter(&t);
    return static_cast<double>(t.QuadPart) / per_ms;
}

gt::Quat yaw_pose(double degrees) {
    const double half = degrees * 3.14159265358979 / 360.0;
    return gt::Quat{static_cast<float>(std::cos(half)), 0.0f, 0.0f,
                    static_cast<float>(std::sin(half))};
}

// GPU time of one frame; stays unavailable where the driver has no timestamps.
class GpuTimer {
public:
    explicit GpuTimer(ID3D11Device* device) {
        D3D11_QUERY_DESC desc{D3D11_QUERY_TIMESTAMP_DISJOINT, 0};
        device->CreateQuery(&desc, &disjoint_);
        desc.Query = D3D11_QUERY_TIMESTAMP;
        device->CreateQuery(&desc, &begin_);
        device->CreateQuery(&desc, &end_);
    }
    void begin(ID3D11DeviceContext* context) {
        if (!usable()) return;
        context->Begin(disjoint_.Get());
        context->End(begin_.Get());
    }
    void end(ID3D11DeviceContext* context) {
        if (!usable()) return;
        context->End(end_.Get());
        context->End(disjoint_.Get());
    }
    // Call once the frame has finished.
    void collect(ID3D11DeviceContext* context) {
        if (!usable()) return;
        D3D11_QUERY_DATA_TIMESTAMP_DISJOINT disjoint{};
        UINT64 from = 0;
        UINT64 to = 0;
        if (read(context, disjoint_.Get(), &disjoint, sizeof(disjoint)) &&
            read(context, begin_.Get(), &from, sizeof(from)) &&
            read(context, end_.Get(), &to, sizeof(to)) && !disjoint.Disjoint && to > from &&
            disjoint.Frequency != 0) {
            ms_.push_back(static_cast<double>(to - from) * 1000.0 / static_cast<double>(disjoint.Frequency));
        }
    }
    // The mean moves with whatever else uses the graphics chip; the median and
    // the fastest frame hardly do, so compare builds by those.
    double mean_ms() const {
        if (ms_.empty()) return -1.0;
        double total = 0.0;
        for (const double ms : ms_) total += ms;
        return total / static_cast<double>(ms_.size());
    }
    double quantile_ms(double q) {
        if (ms_.empty()) return -1.0;
        std::sort(ms_.begin(), ms_.end());
        return ms_[static_cast<size_t>(q * static_cast<double>(ms_.size() - 1))];
    }

private:
    bool usable() const { return disjoint_ && begin_ && end_; }
    static bool read(ID3D11DeviceContext* context, ID3D11Asynchronous* query, void* data, UINT size) {
        const double limit = now_ms() + 50.0;
        while (now_ms() < limit) {
            const HRESULT result = context->GetData(query, data, size, 0);
            if (result == S_OK) return true;
            if (FAILED(result)) return false;
            Sleep(0);
        }
        return false;
    }

    ComPtr<ID3D11Query> disjoint_;
    ComPtr<ID3D11Query> begin_;
    ComPtr<ID3D11Query> end_;
    std::vector<double> ms_;
};

template <typename Impl>
int run(int frames, std::FILE* json, int sharp, const std::string& only) {
    typename Impl::Renderer renderer;
    std::string error;
    const double init_from = now_ms();
    if (!renderer.init_offscreen(kWidth, kHeight, error)) {
        std::printf("perf_bench: no usable D3D11 device: %s\n", error.c_str());
        return 1;
    }
    std::printf("perf_bench: renderer ready after %.1f ms\n", now_ms() - init_from);
    ID3D11Device* device = renderer.device();
    ID3D11DeviceContext* context = renderer.context();

    Desktops desktops;
    std::array<std::unique_ptr<typename Impl::Capture>, 3> captures;
    for (size_t i = 0; i < 3; ++i) {
        gt::fake::Desktop& d = desktops[i];
        d.device = device;
        d.context = context;
        d.width = kWidth;
        d.height = kHeight;
        d.upload_pixels = false;
        d.pointer.visible = i == 1;
        d.pointer.x = 900;
        d.pointer.y = 500;
        d.shape.Type = DXGI_OUTDUPL_POINTER_SHAPE_TYPE_COLOR;
        d.shape.Width = 32;
        d.shape.Height = 32;
        d.shape.Pitch = 128;
        d.shape_pixels.assign(32 * 128, 0xC0);
        d.shape_pending = true;
        captures[i] = std::make_unique<typename Impl::Capture>();
        if (!captures[i]->initialize_for_test(
                device, context,
                [&d](IDXGIOutputDuplication** out) { return gt::fake::Duplication::create(d, out); },
                error)) {
            std::printf("perf_bench: capture start failed: %s\n", error.c_str());
            return 1;
        }
    }

    // A one-pixel read-back ends every frame: it blocks until the frame is done.
    D3D11_TEXTURE2D_DESC pixel{};
    pixel.Width = pixel.Height = pixel.MipLevels = pixel.ArraySize = 1;
    pixel.Format = DXGI_FORMAT_B8G8R8A8_UNORM;
    pixel.SampleDesc.Count = 1;
    pixel.Usage = D3D11_USAGE_STAGING;
    pixel.CPUAccessFlags = D3D11_CPU_ACCESS_READ;
    ComPtr<ID3D11Texture2D> fence;
    if (FAILED(device->CreateTexture2D(&pixel, nullptr, &fence))) return 1;

    gt::Layout separate = gt::default_layout();
    gt::Layout shipped = separate;  // config/layouts/default.json
    for (gt::ScreenLayout& s : shipped.screens) {
        s.width_m = 1.7f;
        s.height_m = 0.95625f;
    }
    const std::vector<std::optional<size_t>> keep{0, 1, 2};
    if constexpr (std::is_same_v<Impl, Current>) {
        renderer.set_sharp_text(sharp >= 0, sharp);
    } else {
        (void)sharp;
    }

    uint64_t images = 0;
    const auto frame_work = [&](int frame) {
        for (size_t i = 0; i < 3; ++i) {
            typename Impl::Frame captured;
            if (captures[i]->poll(captured, error) != Impl::Poll::Frame) continue;
            if (captured.desktop_updated) {
                ++images;
                renderer.set_screen_texture(i, captured.texture.Get(), error, captured.rotation);
            }
            typename Impl::Cursor cursor;
            cursor.position_updated = captured.pointer.position_updated;
            cursor.visible = captured.pointer.visible;
            cursor.x = captured.pointer.x;
            cursor.y = captured.pointer.y;
            cursor.desktop_width = captured.width;
            cursor.desktop_height = captured.height;
            cursor.shape_updated = captured.pointer.shape_updated;
            cursor.shape_width = captured.pointer.shape.Width;
            cursor.shape_height = captured.pointer.shape.Height;
            cursor.shape_pitch = captured.pointer.shape.Pitch;
            cursor.shape_pixels = captured.pointer.pixels.data();
            cursor.shape_bytes = captured.pointer.pixels.size();
            if (cursor.position_updated || cursor.shape_updated) {
                renderer.update_screen_cursor(i, cursor, error);
            }
        }
        renderer.render(yaw_pose(8.0 * std::sin(frame * 0.05)), 46.0f, 0.0f);
    };
    const auto finish_frame = [&] {
        const D3D11_BOX box{0, 0, 0, 1, 1, 1};
        context->CopySubresourceRegion(fence.Get(), 0, 0, 0, 0, renderer.target(), 0, &box);
        D3D11_MAPPED_SUBRESOURCE mapped{};
        if (SUCCEEDED(context->Map(fence.Get(), 0, D3D11_MAP_READ, 0, &mapped))) {
            context->Unmap(fence.Get(), 0);
        }
    };
    const auto copied = [&] {
        uint64_t total = Impl::bytes(*captures[0], images);
        if constexpr (std::is_same_v<Impl, Current>) {
            total += Impl::bytes(*captures[1], 0) + Impl::bytes(*captures[2], 0);
        }
        return total;
    };

    std::printf("perf_bench %s: %d frames of %ux%u per scenario\n", Impl::kName, frames, kWidth, kHeight);
    std::printf("  %-22s %12s %12s %12s %10s %12s %10s %8s\n", "scenario", "MB copied/f",
                "submit ms/f", "process ms/f", "frame ms", "gpu ms/f", "median", "min");
    const auto emit = [&](const std::string& line) {
        std::printf("@@bench %s\n", line.c_str());
        if (json != nullptr) std::fprintf(json, "%s\n", line.c_str());
    };
    char line[512];
    for (const Scenario& scenario : make_scenarios()) {
        if (!only.empty() && only != scenario.name) continue;
        if (!renderer.set_layout(scenario.separate_screens ? separate : shipped, error, keep)) {
            std::printf("perf_bench: set_layout failed: %s\n", error.c_str());
            return 1;
        }
        GpuTimer timer(device);
        for (int warm = 0; warm < 20; ++warm) {
            scenario.step(desktops, warm);
            frame_work(warm);
            finish_frame();
        }
        const uint64_t copied_before = copied();
        const double cpu_before = process_cpu_ms();
        const double start = now_ms();
        double submit = 0.0;
        for (int frame = 0; frame < frames; ++frame) {
            scenario.step(desktops, frame);
            timer.begin(context);
            const double from = now_ms();
            frame_work(frame);
            submit += now_ms() - from;
            timer.end(context);
            finish_frame();
            timer.collect(context);
        }
        const double wall = (now_ms() - start) / frames;
        const double cpu = (process_cpu_ms() - cpu_before) / frames;
        const double bytes = static_cast<double>(copied() - copied_before) / frames;
        std::printf("  %-22s %12.3f %12.4f %12.3f %10.3f %12.3f %10.3f %8.3f\n", scenario.name,
                    bytes / 1e6, submit / frames, cpu, wall, timer.mean_ms(),
                    timer.quantile_ms(0.5), timer.quantile_ms(0.0));
        std::snprintf(line, sizeof(line),
                      "{\"impl\":\"%s\",\"scenario\":\"%s\",\"frames\":%d,\"bytes_copied_per_frame\":%.0f,"
                      "\"render_thread_ms_per_frame\":%.5f,\"process_cpu_ms_per_frame\":%.4f,"
                      "\"frame_ms\":%.4f,\"gpu_ms_per_frame\":%.4f,\"gpu_ms_median\":%.4f,"
                      "\"gpu_ms_min\":%.4f}",
                      Impl::kName, scenario.name, frames, bytes, submit / frames, cpu, wall,
                      timer.mean_ms(), timer.quantile_ms(0.5), timer.quantile_ms(0.0));
        emit(line);
    }

    PROCESS_MEMORY_COUNTERS_EX memory{};
    memory.cb = sizeof(memory);
    GetProcessMemoryInfo(GetCurrentProcess(), reinterpret_cast<PROCESS_MEMORY_COUNTERS*>(&memory),
                         sizeof(memory));
    // The same number under two names on Windows; Wine fills only the second.
    if (memory.PrivateUsage == 0) memory.PrivateUsage = memory.PagefileUsage;
    const bool compiler = GetModuleHandleW(L"d3dcompiler_47.dll") != nullptr;
    std::printf("  memory: private %.1f MB, working set %.1f MB, shader compiler DLL %s\n",
                static_cast<double>(memory.PrivateUsage) / 1e6,
                static_cast<double>(memory.WorkingSetSize) / 1e6, compiler ? "loaded" : "unloaded");
    std::snprintf(line, sizeof(line),
                  "{\"impl\":\"%s\",\"scenario\":\"memory\",\"private_bytes\":%llu,"
                  "\"working_set_bytes\":%llu,\"shader_compiler_loaded\":%s}",
                  Impl::kName, static_cast<unsigned long long>(memory.PrivateUsage),
                  static_cast<unsigned long long>(memory.WorkingSetSize), compiler ? "true" : "false");
    emit(line);
    captures = {};
    renderer.shutdown();
    return 0;
}

}  // namespace

int main(int argc, char** argv) {
    std::setvbuf(stdout, nullptr, _IONBF, 0);
    bool legacy = false;
    int frames = 240;
    int sharp = -1;
    std::string only;
    std::FILE* json = nullptr;
    for (int i = 1; i < argc; ++i) {
        if (std::strcmp(argv[i], "--legacy") == 0) {
            legacy = true;
        } else if (std::strcmp(argv[i], "--frames") == 0 && i + 1 < argc) {
            frames = (std::max)(1, std::atoi(argv[++i]));
        } else if (std::strcmp(argv[i], "--sharp") == 0 && i + 1 < argc) {
            sharp = std::atoi(argv[++i]);  // strength of the sharper filter
        } else if (std::strcmp(argv[i], "--only") == 0 && i + 1 < argc) {
            only = argv[++i];
        } else if (std::strcmp(argv[i], "--json") == 0 && i + 1 < argc && json == nullptr) {
            if (fopen_s(&json, argv[++i], "w") != 0) json = nullptr;
        } else {
            std::printf("usage: perf_bench [--legacy] [--sharp 0..100] [--frames N] [--only SCENARIO] "
                        "[--json FILE]\n");
            return 2;
        }
    }
    const int result = legacy ? run<Legacy>(frames, json, sharp, only)
                              : run<Current>(frames, json, sharp, only);
    if (json != nullptr) std::fclose(json);
    return result;
}
