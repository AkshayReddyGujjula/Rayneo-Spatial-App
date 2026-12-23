#include "render/overlay_panel.h"

#include <d3dcompiler.h>

#include <cstring>

using Microsoft::WRL::ComPtr;

namespace gt {
namespace {

const char* kPanelShader = R"(
cbuffer Panel : register(b4) {
    float4 g_corners;  // left, top, right, bottom in clip space
    float4 g_color;    // rgb multiplier, opacity
    float2 g_origin;   // top left pixel
    float2 g_padding;
};
Texture2D g_picture : register(t0);

float4 vs_panel(uint id : SV_VertexID) : SV_POSITION {
    return float4((id & 1) != 0 ? g_corners.z : g_corners.x,
                  (id & 2) != 0 ? g_corners.w : g_corners.y, 0.0f, 1.0f);
}

float4 ps_panel(float4 position : SV_POSITION) : SV_TARGET {
    float4 texel = g_picture.Load(int3(position.xy - g_origin, 0));
    return float4(texel.rgb * g_color.rgb, texel.a) * g_color.a;
}
)";

struct PanelConstants {
    float corners[4];
    float color[4];
    float origin[2];
    float padding[2];
};
static_assert(sizeof(PanelConstants) == 48);

}  // namespace

std::shared_ptr<const OverlayPanel> OverlayPanel::create(ID3D11Device* device,
                                                         const PanelImage& image,
                                                         std::string& error) {
    if (device == nullptr || image.width <= 0 || image.height <= 0 ||
        image.pixels.size() != static_cast<size_t>(image.width) * static_cast<size_t>(image.height)) {
        error = "the panel has no picture";
        return nullptr;
    }
    auto panel = std::make_shared<OverlayPanel>();
    panel->width_ = image.width;
    panel->height_ = image.height;

    // As in renderer.cpp: the compiler DLL is loaded only while it is needed.
    const HMODULE compiler = LoadLibraryW(D3DCOMPILER_DLL_W);
    const auto compile = compiler == nullptr
                             ? nullptr
                             : reinterpret_cast<pD3DCompile>(reinterpret_cast<void*>(
                                   GetProcAddress(compiler, "D3DCompile")));
    bool ok = compile != nullptr;
    if (ok) {
        ComPtr<ID3DBlob> vs, ps, messages;
        ok = SUCCEEDED(compile(kPanelShader, std::strlen(kPanelShader), "panel.hlsl", nullptr, nullptr,
                               "vs_panel", "vs_5_0", 0, 0, &vs, &messages)) &&
             SUCCEEDED(compile(kPanelShader, std::strlen(kPanelShader), "panel.hlsl", nullptr, nullptr,
                               "ps_panel", "ps_5_0", 0, 0, &ps, messages.ReleaseAndGetAddressOf())) &&
             SUCCEEDED(device->CreateVertexShader(vs->GetBufferPointer(), vs->GetBufferSize(), nullptr,
                                                  &panel->vertex_shader_)) &&
             SUCCEEDED(device->CreatePixelShader(ps->GetBufferPointer(), ps->GetBufferSize(), nullptr,
                                                 &panel->pixel_shader_));
    }
    if (compiler != nullptr) FreeLibrary(compiler);
    if (!ok) {
        error = "the panel's shaders could not be created";
        return nullptr;
    }

    D3D11_TEXTURE2D_DESC texture_desc{};
    texture_desc.Width = static_cast<UINT>(image.width);
    texture_desc.Height = static_cast<UINT>(image.height);
    texture_desc.MipLevels = 1;
    texture_desc.ArraySize = 1;
    texture_desc.Format = DXGI_FORMAT_B8G8R8A8_UNORM;
    texture_desc.SampleDesc.Count = 1;
    texture_desc.Usage = D3D11_USAGE_IMMUTABLE;
    texture_desc.BindFlags = D3D11_BIND_SHADER_RESOURCE;
    const D3D11_SUBRESOURCE_DATA data{image.pixels.data(), static_cast<UINT>(image.width) * 4, 0};
    ComPtr<ID3D11Texture2D> texture;

    D3D11_BUFFER_DESC constants_desc{};
    constants_desc.ByteWidth = sizeof(PanelConstants);
    constants_desc.Usage = D3D11_USAGE_DEFAULT;
    constants_desc.BindFlags = D3D11_BIND_CONSTANT_BUFFER;

    D3D11_BLEND_DESC blend_desc{};
    auto& target = blend_desc.RenderTarget[0];
    target.BlendEnable = TRUE;
    target.SrcBlend = target.SrcBlendAlpha = D3D11_BLEND_ONE;
    target.DestBlend = target.DestBlendAlpha = D3D11_BLEND_INV_SRC_ALPHA;
    target.BlendOp = target.BlendOpAlpha = D3D11_BLEND_OP_ADD;
    target.RenderTargetWriteMask = D3D11_COLOR_WRITE_ENABLE_ALL;

    D3D11_DEPTH_STENCIL_DESC depth_desc{};  // no test, no write
    depth_desc.DepthFunc = D3D11_COMPARISON_ALWAYS;

    if (FAILED(device->CreateTexture2D(&texture_desc, &data, &texture)) ||
        FAILED(device->CreateShaderResourceView(texture.Get(), nullptr, &panel->texture_)) ||
        FAILED(device->CreateBuffer(&constants_desc, nullptr, &panel->constants_)) ||
        FAILED(device->CreateBlendState(&blend_desc, &panel->blend_)) ||
        FAILED(device->CreateDepthStencilState(&depth_desc, &panel->no_depth_))) {
        error = "the panel's texture could not be created";
        return nullptr;
    }
    return panel;
}

void OverlayPanel::draw(ID3D11DeviceContext* context, uint32_t target_width, uint32_t target_height,
                        const float (&color)[3], float opacity) const {
    const int left = (static_cast<int>(target_width) - width_) / 2;
    const int top = (static_cast<int>(target_height) - height_) / 2;
    const auto clip_x = [&](int x) { return 2.0f * static_cast<float>(x) / static_cast<float>(target_width) - 1.0f; };
    const auto clip_y = [&](int y) { return 1.0f - 2.0f * static_cast<float>(y) / static_cast<float>(target_height); };
    const PanelConstants constants{
        {clip_x(left), clip_y(top), clip_x(left + width_), clip_y(top + height_)},
        {color[0], color[1], color[2], opacity},
        {static_cast<float>(left), static_cast<float>(top)},
        {}};
    context->UpdateSubresource(constants_.Get(), 0, nullptr, &constants, 0, 0);

    const float blend_factor[4] = {};
    context->OMSetBlendState(blend_.Get(), blend_factor, 0xFFFFFFFFu);
    context->OMSetDepthStencilState(no_depth_.Get(), 0);
    context->IASetInputLayout(nullptr);
    context->IASetPrimitiveTopology(D3D11_PRIMITIVE_TOPOLOGY_TRIANGLESTRIP);
    context->VSSetShader(vertex_shader_.Get(), nullptr, 0);
    context->PSSetShader(pixel_shader_.Get(), nullptr, 0);
    context->VSSetConstantBuffers(4, 1, constants_.GetAddressOf());
    context->PSSetConstantBuffers(4, 1, constants_.GetAddressOf());
    context->PSSetShaderResources(0, 1, texture_.GetAddressOf());
    context->Draw(4, 0);
    ID3D11ShaderResourceView* const none = nullptr;
    context->PSSetShaderResources(0, 1, &none);
    context->OMSetBlendState(nullptr, blend_factor, 0xFFFFFFFFu);
}

}  // namespace gt
