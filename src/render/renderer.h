#pragma once

#include "imu/fusion.h"
#include "layout/layout.h"
#include "render/camera.h"
#include "render/desktop_rotation.h"
#include "render/overlay_panel.h"
#include "render/screen_geometry.h"
#include "render/sharpness.h"

#include <windows.h>
#include <d3d11.h>
#include <dxgi1_3.h>
#include <wrl/client.h>

#include <cstdint>
#include <cstddef>
#include <array>
#include <memory>
#include <optional>
#include <span>
#include <string>
#include <vector>

namespace gt {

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

struct TextureSize {  // in texels
    float width = 0.0f;
    float height = 0.0f;
};

class Renderer {
public:
    bool init(HWND hwnd, uint32_t width, uint32_t height, std::string& error);
    // Test and benchmark seam: renders into target() instead of a swapchain.
    // bind_unused_depth keeps a depth buffer bound (never tested or written)
    // where the layout needs none: some D3D11 emulation layers rasterise
    // slightly differently without one, which would hide real differences.
    bool init_offscreen(uint32_t width, uint32_t height, std::string& error,
                        bool bind_unused_depth = false);
    ID3D11Texture2D* target() const { return offscreen_.Get(); }
    // How the current layout resolves overlapping screens (screen_overlap.h).
    bool uses_depth() const { return depth_test_; }
    bool uses_seams() const { return seams_; }
    void shutdown();
    bool set_layout(const Layout& layout, std::string& error,
                    std::span<const std::optional<size_t>> capture_sources = {});
    // rotation: how the captured surface must be turned to be upright (a
    // rotated DXGI output delivers its unrotated scan-out image; GDI and the
    // label textures are already upright). Applied as a UV transform in the
    // pixel shaders, so the copy stays a plain copy.
    bool set_screen_texture(size_t screen_index, ID3D11ShaderResourceView* texture,
                            std::string& error,
                            DesktopRotation rotation = DesktopRotation::Identity);
    bool update_screen_cursor(size_t screen_index, const CursorUpdate& update,
                              std::string& error);

    ID3D11Device* device() const { return device_.Get(); }
    ID3D11DeviceContext* context() const { return context_.Get(); }

    void render(const Quat& head, float fov_horizontal_deg, float time_s);
    // Waits until the next frame can start: for the swapchain after a present,
    // for the display's next refresh when the last frame was not drawn.
    void wait_for_frame();
    bool present();
    // False when drawing now would show the same picture: nothing on the
    // screens changed and the view moved less than a tenth of a pixel since
    // the frame on the display. Always true when the display's refresh cannot
    // be waited for.
    bool needs_render(const Quat& head, float fov_horizontal_deg) const {
        return !output_ || picture_changes(head, fov_horizontal_deg);
    }
    // The part of needs_render() that does not depend on a display.
    bool picture_changes(const Quat& head, float fov_horizontal_deg) const;
    // Sharper filter for the desktop images (small text between two pixel
    // positions keeps its edges). Off, or strength 0: plain bilinear. See
    // sharpness.h for the strength; the default one costs nothing extra.
    void set_sharp_text(bool on, int strength_pct = kSharpnessDefaultPct) {
        const float amount = on ? sharpness_amount(strength_pct) : 0.0f;
        if (sharpness_ != amount) picture_changed_ = true;
        sharpness_ = amount;
    }
    // Brightness of the whole picture, background included: 1 = normal, 0 =
    // every pixel black (nothing is drawn, not even a cursor that inverts).
    void set_output_level(float level) {
        if (output_level_ != level) picture_changed_ = true;
        output_level_ = level;
    }
    // Draws one screen closer (screen_zoom.h) and in front of all the others.
    // -1, or a factor of 1 or less: none. True when that changed the picture.
    // set_layout() ends the zoom.
    bool set_zoom(int screen_index, float factor);
    // Looks up the display the window is on (it can move between displays and
    // modes). Cheap; call it about once a second.
    void refresh_output();
    void set_signs(const CameraSigns& signs) {
        if (signs.yaw != signs_.yaw || signs.pitch != signs_.pitch || signs.roll != signs_.roll) {
            picture_changed_ = true;
        }
        signs_ = signs;
    }
    // Colour multiplier for one screen and its cursor (brightness x tint).
    void set_screen_color(size_t screen_index, float r, float g, float b) {
        if (screen_index < screen_draws_.size()) {
            float* c = screen_draws_[screen_index].color;
            if (c[0] != r || c[1] != g || c[2] != b) picture_changed_ = true;
            c[0] = r;
            c[1] = g;
            c[2] = b;
        }
    }
    size_t screen_count() const { return screen_draws_.size(); }
    uint32_t width() const { return width_; }
    uint32_t height() const { return height_; }
    // A panel over the whole picture (overlay_panel.h) and how it looks now:
    // opacity (0 = not drawn) and a colour multiplier. The output level
    // applies to it as well.
    void set_panel(std::shared_ptr<const OverlayPanel> panel) {
        if (panel_ == panel) return;
        if (panel_opacity_ > 0.0f) picture_changed_ = true;
        panel_ = std::move(panel);
    }
    void set_panel_look(float opacity, float r, float g, float b) {
        const std::array<float, 3> color{r, g, b};
        if (panel_opacity_ != opacity || (opacity > 0.0f && panel_color_ != color)) picture_changed_ = true;
        panel_opacity_ = opacity;
        panel_color_ = color;
    }

private:
    struct ScreenDraw;

    bool create_device(bool allow_warp, std::string& error);
    bool create_pipeline(std::string& error);
    bool create_depth_buffer(std::string& error);
    bool upload_geometry();
    void upload_screen_constants(ScreenDraw& screen);
    bool update_cursor_batch();
    void draw_panel();

    Microsoft::WRL::ComPtr<ID3D11Device> device_;
    Microsoft::WRL::ComPtr<ID3D11DeviceContext> context_;
    Microsoft::WRL::ComPtr<IDXGISwapChain2> swapchain_;
    Microsoft::WRL::ComPtr<ID3D11Texture2D> offscreen_;
    Microsoft::WRL::ComPtr<ID3D11RenderTargetView> render_target_;
    // Present only while the layout needs a depth test.
    Microsoft::WRL::ComPtr<ID3D11DepthStencilView> depth_view_;
    Microsoft::WRL::ComPtr<ID3D11VertexShader> vertex_shader_;
    // Variants for screens that cross a neighbour (plane test instead of depth).
    Microsoft::WRL::ComPtr<ID3D11VertexShader> seam_vertex_shader_;
    Microsoft::WRL::ComPtr<ID3D11PixelShader> seam_pixel_shader_;
    Microsoft::WRL::ComPtr<ID3D11PixelShader> seam_cursor_pixel_shader_;
    Microsoft::WRL::ComPtr<ID3D11PixelShader> pixel_shader_;
    Microsoft::WRL::ComPtr<ID3D11PixelShader> rotated_pixel_shader_;
    Microsoft::WRL::ComPtr<ID3D11PixelShader> cursor_pixel_shader_;
    // The three desktop shaders with the sharper filter at its default
    // strength, and at any other one.
    Microsoft::WRL::ComPtr<ID3D11PixelShader> sharp_pixel_shader_;
    Microsoft::WRL::ComPtr<ID3D11PixelShader> sharp_rotated_pixel_shader_;
    Microsoft::WRL::ComPtr<ID3D11PixelShader> sharp_seam_pixel_shader_;
    Microsoft::WRL::ComPtr<ID3D11PixelShader> tuned_pixel_shader_;
    Microsoft::WRL::ComPtr<ID3D11PixelShader> tuned_rotated_pixel_shader_;
    Microsoft::WRL::ComPtr<ID3D11PixelShader> tuned_seam_pixel_shader_;
    Microsoft::WRL::ComPtr<ID3D11InputLayout> input_layout_;
    Microsoft::WRL::ComPtr<ID3D11Buffer> vertex_buffer_;
    Microsoft::WRL::ComPtr<ID3D11Buffer> constant_buffer_;
    Microsoft::WRL::ComPtr<ID3D11Buffer> cursor_vertex_buffer_;
    Microsoft::WRL::ComPtr<ID3D11RasterizerState> rasterizer_;
    Microsoft::WRL::ComPtr<ID3D11DepthStencilState> depth_state_;
    Microsoft::WRL::ComPtr<ID3D11DepthStencilState> cursor_depth_state_;
    Microsoft::WRL::ComPtr<ID3D11DepthStencilState> no_depth_state_;
    Microsoft::WRL::ComPtr<ID3D11BlendState> cursor_blend_state_;
    Microsoft::WRL::ComPtr<ID3D11SamplerState> sampler_;

    // Mirrors cbuffer ScreenColor (b2).
    struct ScreenConstants {
        float color[4];
        float surface_u[4];  // [3]: sharpness_amount()
        float surface_v[4];
        float texture_size[4];  // width and height in texels
    };
    static_assert(sizeof(ScreenConstants) == 64);

    struct ScreenDraw {
        UINT vertex_start = 0;
        Microsoft::WRL::ComPtr<ID3D11ShaderResourceView> label_texture;
        Microsoft::WRL::ComPtr<ID3D11ShaderResourceView> live_texture;
        TextureSize label_size;
        TextureSize live_size;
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
        // Constants live in one buffer per screen and are uploaded on change.
        Microsoft::WRL::ComPtr<ID3D11Buffer> constants;
        std::optional<ScreenConstants> uploaded_constants;
        Microsoft::WRL::ComPtr<ID3D11Buffer> cursor_constants;
        // Planes of the neighbours that can hide this screen / its cursor.
        Microsoft::WRL::ComPtr<ID3D11Buffer> seam_planes;
        Microsoft::WRL::ComPtr<ID3D11Buffer> cursor_seam_planes;
        bool in_view = false;  // this frame
    };
    std::vector<ScreenDraw> screen_draws_;
    std::vector<size_t> draw_order_;
    bool depth_test_ = false;
    bool seams_ = false;
    bool bind_unused_depth_ = false;

    // Screens with a drawable cursor, in cursor vertex buffer order. Rebuilt
    // only when a cursor, a live texture or the layout changed.
    std::array<size_t, 8> cursor_screens_{};
    size_t cursor_count_ = 0;
    bool cursor_batch_dirty_ = true;

    uint32_t width_ = 0;
    uint32_t height_ = 0;
    HANDLE frame_latency_waitable_ = nullptr;
    // The swapchain signals once per present: after a frame that was not
    // drawn its slot is still ours, and waiting again would block.
    bool frame_slot_free_ = false;
    Microsoft::WRL::ComPtr<IDXGIOutput> output_;
    int early_vblanks_ = 0;
    // What the frame on the display was drawn from.
    bool picture_changed_ = true;
    float output_level_ = 1.0f;
    float sharpness_ = 0.0f;  // sharpness_amount(), 0 = plain bilinear
    std::shared_ptr<const OverlayPanel> panel_;
    float panel_opacity_ = 0.0f;
    std::array<float, 3> panel_color_{1.0f, 1.0f, 1.0f};
    int zoom_screen_ = -1;
    float zoom_factor_ = 1.0f;
    bool geometry_dirty_ = false;  // a zoom step is not in the vertex buffer yet
    Quat drawn_head_;
    float drawn_fov_ = 0.0f;
    CameraSigns signs_;
};

}  // namespace gt
