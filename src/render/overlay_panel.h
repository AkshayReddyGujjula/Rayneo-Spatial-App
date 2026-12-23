#pragma once

#include <d3d11.h>
#include <wrl/client.h>

#include <cstdint>
#include <memory>
#include <string>
#include <vector>

namespace gt {

struct PanelImage {
    int width = 0;
    int height = 0;
    std::vector<uint32_t> pixels;  // BGRA, premultiplied alpha
};

// A picture in the middle of the display, over everything else and fixed to
// the display, not to the world. One texel is one pixel, so text stays sharp.
class OverlayPanel {
public:
    // Uses only the device, never the context, so any thread may call it.
    static std::shared_ptr<const OverlayPanel> create(ID3D11Device* device, const PanelImage& image,
                                                      std::string& error);

    // color: multiplies the picture (night tint, brightness). opacity: of the
    // panel as a whole. Leaves blending off and no texture bound.
    void draw(ID3D11DeviceContext* context, uint32_t target_width, uint32_t target_height,
              const float (&color)[3], float opacity) const;

private:
    int width_ = 0;
    int height_ = 0;
    Microsoft::WRL::ComPtr<ID3D11ShaderResourceView> texture_;
    Microsoft::WRL::ComPtr<ID3D11VertexShader> vertex_shader_;
    Microsoft::WRL::ComPtr<ID3D11PixelShader> pixel_shader_;
    Microsoft::WRL::ComPtr<ID3D11Buffer> constants_;
    Microsoft::WRL::ComPtr<ID3D11BlendState> blend_;
    Microsoft::WRL::ComPtr<ID3D11DepthStencilState> no_depth_;
};

}  // namespace gt
