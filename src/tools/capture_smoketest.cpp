#include "capture/desktop_duplication.h"

#include <windows.h>
#include <d3d11.h>
#include <dwmapi.h>
#include <dxgi1_2.h>
#include <wrl/client.h>

#include <algorithm>
#include <climits>
#include <chrono>
#include <cstdint>
#include <cstdio>
#include <cstring>
#include <random>
#include <string>
#include <vector>

using Microsoft::WRL::ComPtr;

namespace {

// A window that paints and scrolls, so that Windows produces real dirty and
// move rects for the output it is on.
class ActivityWindow {
public:
    explicit ActivityWindow(const RECT& desktop) {
        WNDCLASSW wc{};
        wc.lpfnWndProc = DefWindowProcW;
        wc.hInstance = GetModuleHandleW(nullptr);
        wc.lpszClassName = L"rayneo_capture_smoketest";
        RegisterClassW(&wc);
        width_ = (std::min)(700L, desktop.right - desktop.left);
        height_ = (std::min)(500L, desktop.bottom - desktop.top);
        window_ = CreateWindowExW(WS_EX_TOPMOST | WS_EX_NOACTIVATE | WS_EX_TOOLWINDOW,
                                  wc.lpszClassName, L"", WS_POPUP, desktop.left, desktop.top, width_,
                                  height_, nullptr, nullptr, wc.hInstance, nullptr);
        if (window_ != nullptr) ShowWindow(window_, SW_SHOWNOACTIVATE);
        pump();
    }
    ~ActivityWindow() {
        if (window_ != nullptr) DestroyWindow(window_);
        pump();
    }
    bool ok() const { return window_ != nullptr; }
    // Coordinates of the desktop surface; the window sits in its corner.
    bool contains(LONG x, LONG y) const { return x < width_ && y < height_; }
    static void pump() {
        MSG message;
        while (PeekMessageW(&message, nullptr, 0, 0, PM_REMOVE)) DispatchMessageW(&message);
    }
    void draw() {
        pump();
        if (rng_() % 4 == 0) {
            ScrollWindowEx(window_, 0, -static_cast<int>(rng_() % 40) - 1, nullptr, nullptr, nullptr,
                           nullptr, 0);
        }
        HDC dc = GetDC(window_);
        for (int i = 0; i < 3; ++i) {
            const LONG x = static_cast<LONG>(rng_() % static_cast<uint32_t>(width_));
            const LONG y = static_cast<LONG>(rng_() % static_cast<uint32_t>(height_));
            const RECT r{x, y, x + 1 + static_cast<LONG>(rng_() % 120),
                         y + 1 + static_cast<LONG>(rng_() % 60)};
            HBRUSH brush = CreateSolidBrush(rng_() & 0xFFFFFF);
            FillRect(dc, &r, brush);
            DeleteObject(brush);
        }
        ReleaseDC(window_, dc);
        GdiFlush();
    }

private:
    HWND window_ = nullptr;
    LONG width_ = 0;
    LONG height_ = 0;
    std::mt19937 rng_{42};
};

bool read_back(ID3D11Device* device, ID3D11DeviceContext* context, ID3D11ShaderResourceView* view,
               std::vector<uint32_t>& pixels) {
    ComPtr<ID3D11Resource> resource;
    ComPtr<ID3D11Texture2D> texture;
    view->GetResource(&resource);
    if (FAILED(resource.As(&texture))) return false;
    D3D11_TEXTURE2D_DESC desc{};
    texture->GetDesc(&desc);
    desc.Usage = D3D11_USAGE_STAGING;
    desc.BindFlags = 0;
    desc.CPUAccessFlags = D3D11_CPU_ACCESS_READ;
    ComPtr<ID3D11Texture2D> staging;
    if (FAILED(device->CreateTexture2D(&desc, nullptr, &staging))) return false;
    context->CopyResource(staging.Get(), texture.Get());
    D3D11_MAPPED_SUBRESOURCE mapped{};
    if (FAILED(context->Map(staging.Get(), 0, D3D11_MAP_READ, 0, &mapped))) return false;
    pixels.resize(static_cast<size_t>(desc.Width) * desc.Height);
    for (UINT y = 0; y < desc.Height; ++y) {
        std::memcpy(pixels.data() + static_cast<size_t>(y) * desc.Width,
                    static_cast<const uint8_t*>(mapped.pData) + static_cast<size_t>(y) * mapped.RowPitch,
                    desc.Width * 4);
    }
    context->Unmap(staging.Get(), 0);
    return true;
}

// Follows real desktop activity with partial copies, then compares the result
// with the first (always complete) copy of a fresh duplication.
bool check_partial_copies(ID3D11Device* device, ID3D11DeviceContext* context,
                          const DXGI_OUTPUT_DESC& output, bool full_copies) {
    ActivityWindow activity(output.DesktopCoordinates);
    if (!activity.ok()) {
        std::printf("capture_smoketest: could not create the activity window\n");
        return false;
    }
    int matched = 0;
    size_t window_differences = 0;  // where only this test draws
    uint64_t copied = 0;
    uint64_t full = 0;
    constexpr int kRounds = 8;
    for (int round = 0; round < kRounds; ++round) {
        size_t different = 0;
        // Something else on the desktop may change between the two captures:
        // allow a few tries before calling it a mismatch.
        for (int attempt = 0; attempt < 4; ++attempt) {
            std::string error;
            gt::CapturedDesktop frame;
            ComPtr<ID3D11ShaderResourceView> view;
            std::vector<uint32_t> partial;
            std::vector<uint32_t> complete;
            {
                gt::DesktopDuplicator capture;
                if (!capture.initialize(device, context, output.DeviceName, error)) return false;
                capture.set_full_copies(full_copies);
                int quiet = 0;
                for (int step = 0; step < 200 && quiet < 5; ++step) {
                    if (step < 40) activity.draw();
                    DwmFlush();
                    const auto result = capture.poll(frame, error);
                    if (result == gt::CapturePollResult::Failed) {
                        std::printf("capture_smoketest: %s\n", error.c_str());
                        return false;
                    }
                    if (result == gt::CapturePollResult::Frame && frame.desktop_updated) {
                        view = frame.texture;
                        full += static_cast<uint64_t>(frame.surface_width) * frame.surface_height * 4;
                        quiet = 0;
                    } else if (step >= 40) {
                        ++quiet;
                    }
                }
                copied += capture.bytes_copied();
                if (!view || !read_back(device, context, view.Get(), partial)) return false;
            }
            gt::DesktopDuplicator fresh;
            if (!fresh.initialize(device, context, output.DeviceName, error)) return false;
            for (int step = 0; step < 100; ++step) {
                if (fresh.poll(frame, error) == gt::CapturePollResult::Frame && frame.desktop_updated) {
                    if (!read_back(device, context, frame.texture.Get(), complete)) return false;
                    // The first frame can be an empty placeholder (all zero).
                    if (std::any_of(complete.begin(), complete.end(),
                                    [](uint32_t pixel) { return pixel != 0; })) {
                        break;
                    }
                }
                Sleep(5);
            }
            different = partial.size() == complete.size() ? 0 : partial.size();
            RECT changed{LONG_MAX, LONG_MAX, -1, -1};
            size_t in_window = 0;
            const LONG width = static_cast<LONG>(frame.surface_width);
            for (size_t i = 0; different != partial.size() && width > 0 && i < partial.size(); ++i) {
                if (partial[i] == complete[i]) continue;
                ++different;
                const LONG x = static_cast<LONG>(i) % width;
                const LONG y = static_cast<LONG>(i) / width;
                changed = {std::min(changed.left, x), std::min(changed.top, y),
                           std::max(changed.right, x + 1), std::max(changed.bottom, y + 1)};
                in_window += activity.contains(x, y) ? 1 : 0;
            }
            if (different == 0) break;
            std::printf("  round %d try %d: %zu pixels differ in (%ld,%ld)-(%ld,%ld), %zu of them in "
                        "the activity window\n",
                        round + 1, attempt + 1, different, changed.left, changed.top, changed.right,
                        changed.bottom, in_window);
            window_differences += in_window;
        }
        matched += different == 0;
    }
    // A program that animates (a spinner, a clock) differs between the two
    // captures however they are made; --full-copies shows how much. Only the
    // test itself draws in its window, so a difference there is a real one.
    std::printf("capture_smoketest: %s copies %s: %d of %d rounds identical to a full copy%s, "
                "%.1f%% of the bytes of full copies\n",
                full_copies ? "full" : "partial", window_differences == 0 ? "PASS" : "FAIL", matched,
                kRounds,
                matched == kRounds         ? ""
                : window_differences == 0 ? " (the rest differ only where other programs draw)"
                                           : "",
                full == 0 ? 0.0 : 100.0 * static_cast<double>(copied) / static_cast<double>(full));
    return window_differences == 0;
}

// Does releasing a frame only at the next poll (what Microsoft recommends)
// delay updates for a caller that polls without waiting? For each drawing the
// first poll afterwards should already see it. Informational.
void measure_hold(ID3D11Device* device, ID3D11DeviceContext* context, const DXGI_OUTPUT_DESC& output) {
    ActivityWindow activity(output.DesktopCoordinates);
    for (const int gap_frames : {1, 6, 30}) {
        for (const bool hold : {false, true}) {
            gt::DesktopDuplicator capture;
            std::string error;
            if (!capture.initialize(device, context, output.DeviceName, error)) return;
            capture.set_hold_frames(hold);
            gt::CapturedDesktop frame;
            for (int i = 0; i < 10; ++i) {
                DwmFlush();
                capture.poll(frame, error);
            }
            int first = 0;
            int second = 0;
            double worst_ms = 0.0;
            double total_ms = 0.0;
            const int trials = gap_frames == 30 ? 12 : 60;
            for (int trial = 0; trial < trials; ++trial) {
                for (int i = 0; i < gap_frames; ++i) {
                    activity.draw();
                    DwmFlush();
                }
                Sleep(3);  // composition is done; the update is waiting
                const auto from = std::chrono::steady_clock::now();
                const auto seen = [&] {
                    return capture.poll(frame, error) == gt::CapturePollResult::Frame &&
                           frame.desktop_updated;
                };
                if (seen()) {
                    ++first;
                } else {
                    Sleep(8);
                    second += seen();
                }
                const double ms = std::chrono::duration<double, std::milli>(
                                      std::chrono::steady_clock::now() - from)
                                      .count();
                total_ms += ms;
                worst_ms = (std::max)(worst_ms, ms);
            }
            std::printf("capture_smoketest: hold=%d, %2d desktop updates per poll: seen on the first "
                        "poll %d/%d, on the next one %d; poll %.2f ms mean, %.2f ms worst\n",
                        hold ? 1 : 0, gap_frames, first, trials, second, total_ms / trials, worst_ms);
        }
    }
}

}  // namespace

int main(int argc, char** argv) {
    const bool full_copies = argc > 1 && std::strcmp(argv[1], "--full-copies") == 0;
    ComPtr<ID3D11Device> device;
    ComPtr<ID3D11DeviceContext> context;
    D3D_FEATURE_LEVEL level{};
    const D3D_FEATURE_LEVEL requested[] = {D3D_FEATURE_LEVEL_11_1, D3D_FEATURE_LEVEL_11_0};
    HRESULT result = D3D11CreateDevice(nullptr, D3D_DRIVER_TYPE_HARDWARE, nullptr,
                                       D3D11_CREATE_DEVICE_BGRA_SUPPORT, requested, 2,
                                       D3D11_SDK_VERSION, &device, &level, &context);
    if (FAILED(result)) {
        std::printf("capture_smoketest: D3D11CreateDevice failed (0x%08lx)\n",
                    static_cast<unsigned long>(result));
        return 1;
    }

    ComPtr<IDXGIDevice> dxgi_device;
    ComPtr<IDXGIAdapter> adapter;
    if (FAILED(device.As(&dxgi_device)) || FAILED(dxgi_device->GetAdapter(&adapter))) {
        std::printf("capture_smoketest: could not inspect the D3D adapter\n");
        return 1;
    }
    ComPtr<IDXGIOutput> output;
    if (FAILED(adapter->EnumOutputs(0, &output))) {
        std::printf("capture_smoketest: the D3D adapter has no active outputs\n");
        return 1;
    }
    DXGI_OUTPUT_DESC output_description{};
    if (FAILED(output->GetDesc(&output_description))) {
        std::printf("capture_smoketest: could not read the first output description\n");
        return 1;
    }

    gt::DesktopDuplicator capture;
    std::string error;
    if (!capture.initialize(device.Get(), context.Get(), output_description.DeviceName, error)) {
        std::printf("capture_smoketest: initialization failed: %s\n", error.c_str());
        return 1;
    }

    const auto deadline = std::chrono::steady_clock::now() + std::chrono::seconds(2);
    bool dxgi_passed = false;
    while (std::chrono::steady_clock::now() < deadline) {
        gt::CapturedDesktop frame;
        const gt::CapturePollResult poll = capture.poll(frame, error);
        if (poll == gt::CapturePollResult::Frame && frame.texture && frame.width > 0 &&
            frame.height > 0) {
            std::printf("capture_smoketest: PASS (%ls, desktop %ux%u, surface %ux%u, rotation %d "
                        "deg, cursor=%s)\n",
                        output_description.DeviceName, frame.width, frame.height,
                        frame.surface_width, frame.surface_height,
                        gt::desktop_rotation_degrees(frame.rotation),
                        frame.pointer.visible ? "visible" : "separate cursor not visible");
            dxgi_passed = true;
            break;
        }
        if (poll == gt::CapturePollResult::Failed) {
            std::printf("capture_smoketest: capture failed: %s\n", error.c_str());
            return 1;
        }
        Sleep(10);
    }
    if (!dxgi_passed) {
        std::printf("capture_smoketest: no desktop frame arrived within two seconds\n");
        return 1;
    }
    const bool duplicated = capture.backend() == gt::CaptureBackend::DesktopDuplication;
    capture.reset();
    if (duplicated) {
        if (!check_partial_copies(device.Get(), context.Get(), output_description, full_copies)) return 1;
        measure_hold(device.Get(), context.Get(), output_description);
    }

    gt::DesktopDuplicator fallback;
    if (!fallback.initialize(device.Get(), context.Get(), output_description.DeviceName, error,
                             true)) {
        std::printf("capture_smoketest: forced GDI fallback initialization failed: %s\n",
                    error.c_str());
        return 1;
    }
    gt::CapturedDesktop fallback_frame;
    if (fallback.poll(fallback_frame, error) != gt::CapturePollResult::Frame ||
        !fallback_frame.texture || fallback_frame.width == 0 || fallback_frame.height == 0) {
        std::printf("capture_smoketest: forced GDI fallback failed: %s\n", error.c_str());
        return 1;
    }
    std::printf("capture_smoketest: GDI fallback PASS (%ux%u)\n", fallback_frame.width,
                fallback_frame.height);
    return 0;
}
