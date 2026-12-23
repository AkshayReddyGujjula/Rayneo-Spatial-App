// Frozen copy of src/render/renderer.h as it was before the performance work (commit
// bbf1180). Benchmark and pixel-comparison reference only; never fix or
// improve it. Changes against the original: the gt::legacy namespace and the
// offscreen/test entry points marked "legacy seam".
#pragma once

#include "imu/fusion.h"
#include "layout/layout.h"
#include "render/camera.h"
#include "render/desktop_rotation.h"
#include "render/screen_geometry.h"

#include <windows.h>
#include <d3d11.h>
#include <dxgi1_3.h>
#include <wrl/client.h>

#include <cstdint>
#include <cstddef>
#include <array>
#include <optional>
#include <span>
#include <string>
#include <vector>

namespace gt::legacy {

enum class CursorShapeMode : uint32_t {
    Color = 0,
    MaskedColor = 1,
    Monochrome = 2,
};

struct CursorUpdate {
    bool position_updated = false;
    bool visible = false;
    int x = 0;
    int y = 0;
    uint32_t desktop_width = 0;
    uint32_t desktop_height = 0;
    bool shape_updated = false;
    CursorShapeMode mode = CursorShapeMode::Color;
    uint32_t shape_width = 0;
    uint32_t shape_height = 0;
    uint32_t shape_pitch = 0;
    const uint8_t* shape_pixels = nullptr;
    size_t shape_bytes = 0;
};

class Renderer {
public:
    bool init(HWND hwnd, uint32_t width, uint32_t height, std::string& error);
    bool init_offscreen(uint32_t width, uint32_t height, std::string& error);  // legacy seam
    ID3D11Texture2D* target() const { return offscreen_.Get(); }               // legacy seam
    // legacy seam, for gpu_selftest: leave the (constant) vertex colour out of
    // the shaders (call before init_offscreen), and the depth buffer unbound.
    void set_no_vertex_colour() { no_vertex_colour_ = true; }
    void set_depth_unbound(bool unbound) { depth_unbound_ = unbound; }
    void shutdown();
    bool set_layout(const Layout& layout, std::string& error,
                    std::span<const std::optional<size_t>> capture_sources = {});
    // rotation: how the captured surface must be turned to be upright (a
    // rotated DXGI output delivers its unrotated scan-out image; GDI and the
    // label textures are already upright). Applied as a UV transform in the
    // pixel shaders, so the copy stays a plain CopyResource.
    bool set_screen_texture(size_t screen_index, ID3D11ShaderResourceView* texture,
                            std::string& error,
                            DesktopRotation rotation = DesktopRotation::Identity);
    bool update_screen_cursor(size_t screen_index, const CursorUpdate& update,
                              std::string& error);

    ID3D11Device* device() const { return device_.Get(); }
    ID3D11DeviceContext* context() const { return context_.Get(); }

    void render(const Quat& head, float fov_horizontal_deg, float time_s);
    void wait_for_frame();
    bool present();
    void set_signs(const CameraSigns& signs) { signs_ = signs; }
    // Colour multiplier for one screen and its cursor (brightness x tint).
    void set_screen_color(size_t screen_index, float r, float g, float b) {
        if (screen_index < screen_draws_.size()) {
            float* c = screen_draws_[screen_index].color;
            c[0] = r;
            c[1] = g;
            c[2] = b;
        }
    }
    size_t screen_count() const { return screen_draws_.size(); }

private:
    Microsoft::WRL::ComPtr<ID3D11Device> device_;
    Microsoft::WRL::ComPtr<ID3D11DeviceContext> context_;
    Microsoft::WRL::ComPtr<IDXGISwapChain2> swapchain_;
    Microsoft::WRL::ComPtr<ID3D11RenderTargetView> render_target_;
    Microsoft::WRL::ComPtr<ID3D11Texture2D> depth_texture_;
    Microsoft::WRL::ComPtr<ID3D11DepthStencilView> depth_view_;
    Microsoft::WRL::ComPtr<ID3D11VertexShader> vertex_shader_;
    Microsoft::WRL::ComPtr<ID3D11PixelShader> pixel_shader_;
    Microsoft::WRL::ComPtr<ID3D11PixelShader> cursor_pixel_shader_;
    Microsoft::WRL::ComPtr<ID3D11InputLayout> input_layout_;
    Microsoft::WRL::ComPtr<ID3D11Buffer> vertex_buffer_;
    Microsoft::WRL::ComPtr<ID3D11Buffer> constant_buffer_;
    Microsoft::WRL::ComPtr<ID3D11Buffer> cursor_vertex_buffer_;
    Microsoft::WRL::ComPtr<ID3D11Buffer> cursor_constant_buffer_;
    Microsoft::WRL::ComPtr<ID3D11Buffer> screen_color_buffer_;
    Microsoft::WRL::ComPtr<ID3D11RasterizerState> rasterizer_;
    Microsoft::WRL::ComPtr<ID3D11DepthStencilState> depth_state_;
    Microsoft::WRL::ComPtr<ID3D11DepthStencilState> cursor_depth_state_;
    Microsoft::WRL::ComPtr<ID3D11BlendState> cursor_blend_state_;
    Microsoft::WRL::ComPtr<ID3D11SamplerState> sampler_;

    struct ScreenDraw {
        UINT vertex_start = 0;
        Microsoft::WRL::ComPtr<ID3D11ShaderResourceView> label_texture;
        Microsoft::WRL::ComPtr<ID3D11ShaderResourceView> live_texture;
        DesktopRotation live_rotation = DesktopRotation::Identity;
        ScreenLayout layout;
        std::array<ScreenGeometryVertex, 6> geometry{};
        bool cursor_visible = false;
        int cursor_x = 0;
        int cursor_y = 0;
        uint32_t desktop_width = 0;
        uint32_t desktop_height = 0;
        uint32_t cursor_width = 0;
        uint32_t cursor_height = 0;
        CursorShapeMode cursor_mode = CursorShapeMode::Color;
        Microsoft::WRL::ComPtr<ID3D11Texture2D> cursor_texture;
        Microsoft::WRL::ComPtr<ID3D11ShaderResourceView> cursor_view;
        float color[4] = {1.0f, 1.0f, 1.0f, 1.0f};
    };
    std::vector<ScreenDraw> screen_draws_;

    Microsoft::WRL::ComPtr<ID3D11Texture2D> offscreen_;  // legacy seam
    bool no_vertex_colour_ = false;                      // legacy seam
    bool depth_unbound_ = false;                         // legacy seam

    uint32_t width_ = 0;
    uint32_t height_ = 0;
    HANDLE frame_latency_waitable_ = nullptr;
    CameraSigns signs_;
};

}  // namespace gt::legacy
