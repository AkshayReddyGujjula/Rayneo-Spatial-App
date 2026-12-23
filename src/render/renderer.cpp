#include "imu/pose_smoother.h"
#include "render/gpu_priority.h"
#include "render/renderer.h"
#include "render/screen_geometry.h"
#include "render/screen_overlap.h"
#include "render/screen_zoom.h"

#include <DirectXMath.h>
#include <d3dcompiler.h>

#include <algorithm>
#include <array>
#include <chrono>
#include <cmath>
#include <cstdio>
#include <cstring>
#include <string>
#include <vector>

using Microsoft::WRL::ComPtr;

namespace gt {
namespace {

constexpr float kPi = 3.14159265358979323846f;

// Position and texture coordinate, exactly as the vertex buffers hold them.
using Vertex = ScreenGeometryVertex;
static_assert(sizeof(Vertex) == 20);

const char* kShaderSource = R"(
cbuffer Transform : register(b0) {
    float4x4 g_view_proj;
};

cbuffer CursorInfo : register(b1) {
    float4 g_cursor_rect;
    uint g_cursor_mode;
    float3 g_cursor_padding;
};

// Per-screen colour multiplier: brightness (dimming) times the night tint,
// and the upright-desktop-UV -> captured-surface-UV transform for the screen's
// texture (identity unless a rotated DXGI output delivered an unrotated
// scan-out surface; see render/desktop_rotation.h). g_surface_u.w is the
// strength of the sharper filter (render/sharpness.h). g_texture_size.xy is the
// size of g_texture in texels: asking the texture itself in every pixel made the
// sharper filter's frame 11% slower on an Intel Arc 140V.
cbuffer ScreenColor : register(b2) {
    float4 g_screen_color;
    float4 g_surface_u;
    float4 g_surface_v;
    float4 g_texture_size;
};

// Planes of neighbouring screens that this one crosses: (normal, distance).
cbuffer SeamPlanes : register(b3) {
    float4 g_seams[4];
};

struct VSInput {
    float3 pos : POSITION;
    float2 uv : TEXCOORD;
};

struct PSInput {
    float4 pos : SV_POSITION;
    float2 uv : TEXCOORD;
};

Texture2D g_texture : register(t0);
Texture2D g_desktop : register(t1);
SamplerState g_sampler : register(s0);

float2 surface_uv(float2 uv) {
    float3 h = float3(uv, 1.0f);
    return float2(dot(g_surface_u.xyz, h), dot(g_surface_v.xyz, h));
}

PSInput vs_main(VSInput input) {
    PSInput output;
    output.pos = mul(float4(input.pos, 1.0f), g_view_proj);
    output.uv = input.uv;
    return output;
}

// Upright surfaces (everything but a rotated DXGI output) skip the transform.
float4 ps_main(PSInput input) : SV_TARGET {
    float4 texel = g_texture.Sample(g_sampler, input.uv);
    return float4(texel.rgb * g_screen_color.rgb, texel.a);
}

float4 ps_rotated(PSInput input) : SV_TARGET {
    float4 texel = g_texture.Sample(g_sampler, surface_uv(input.uv));
    return float4(texel.rgb * g_screen_color.rgb, texel.a);
}

// Catmull-Rom filter in five bilinear reads (the four corner texels, which weigh
// next to nothing, are left out). Bilinear averages neighbouring texels
// whenever the head is between two pixel positions, which softens small text.
float4 sample_sharp(float2 uv) {
    float2 size = g_texture_size.xy;
    float2 position = uv * size;
    float2 centre = floor(position - 0.5f) + 0.5f;
    float2 f = position - centre;
    float2 w0 = f * (-0.5f + f * (1.0f - 0.5f * f));
    float2 w1 = 1.0f + f * f * (-2.5f + 1.5f * f);
    float2 w2 = f * (0.5f + f * (2.0f - 1.5f * f));
    float2 w3 = f * f * (-0.5f + 0.5f * f);
    float2 w12 = w1 + w2;
    float2 at0 = (centre - 1.0f) / size;
    float2 at3 = (centre + 2.0f) / size;
    float2 at12 = (centre + w2 / w12) / size;
    float4 sum = g_texture.SampleLevel(g_sampler, float2(at12.x, at0.y), 0) * (w12.x * w0.y) +
                 g_texture.SampleLevel(g_sampler, float2(at0.x, at12.y), 0) * (w0.x * w12.y) +
                 g_texture.SampleLevel(g_sampler, at12, 0) * (w12.x * w12.y) +
                 g_texture.SampleLevel(g_sampler, float2(at3.x, at12.y), 0) * (w3.x * w12.y) +
                 g_texture.SampleLevel(g_sampler, float2(at12.x, at3.y), 0) * (w12.x * w3.y);
    float weight = w12.x * w0.y + w0.x * w12.y + w12.x * w12.y + w3.x * w12.y + w12.x * w3.y;
    return saturate(sum / weight);
}

float4 ps_sharp(PSInput input) : SV_TARGET {
    float4 texel = sample_sharp(input.uv);
    return float4(texel.rgb * g_screen_color.rgb, texel.a);
}

float4 ps_rotated_sharp(PSInput input) : SV_TARGET {
    float4 texel = sample_sharp(surface_uv(input.uv));
    return float4(texel.rgb * g_screen_color.rgb, texel.a);
}

// The sharper filter at any other strength. Softer: part of the way from the
// bilinear read to the default picture. Sharper: the same step continued, but
// held per colour channel between the four texels around the point (or the
// default picture where that already lies outside them). So it never rings more
// than the default does, adds no colour the text does not have, and leaves a
// point that sits exactly on a texel alone.
float4 sample_tuned(float2 uv) {
    float amount = g_surface_u.w;
    float4 sharp = sample_sharp(uv);
    [branch] if (amount <= 1.0f) {
        return lerp(g_texture.SampleLevel(g_sampler, uv, 0), sharp, amount);
    }
    float2 size = g_texture_size.xy;
    float2 position = uv * size;
    float2 centre = floor(position - 0.5f) + 0.5f;
    float2 f = position - centre;
    float2 corner = (centre + 0.5f) / size;
    // Gather order: bottom left, bottom right, top right, top left.
    float4 r = g_texture.GatherRed(g_sampler, corner);
    float4 g = g_texture.GatherGreen(g_sampler, corner);
    float4 b = g_texture.GatherBlue(g_sampler, corner);
    float4 weights = float4((1.0f - f.x) * f.y, f.x * f.y, f.x * (1.0f - f.y),
                            (1.0f - f.x) * (1.0f - f.y));
    float3 plain = float3(dot(r, weights), dot(g, weights), dot(b, weights));
    // A texel counts towards the limits only as far as the point leans on it.
    // Without this the limits would jump where the group of four changes.
    float4 reach = saturate(weights * 8.0f);
    r = plain.r + (r - plain.r) * reach;
    g = plain.g + (g - plain.g) * reach;
    b = plain.b + (b - plain.b) * reach;
    float3 low = float3(min(min(r.x, r.y), min(r.z, r.w)), min(min(g.x, g.y), min(g.z, g.w)),
                        min(min(b.x, b.y), min(b.z, b.w)));
    float3 high = float3(max(max(r.x, r.y), max(r.z, r.w)), max(max(g.x, g.y), max(g.z, g.w)),
                         max(max(b.x, b.y), max(b.z, b.w)));
    float3 pushed = plain + (sharp.rgb - plain) * amount;
    return float4(clamp(pushed, min(low, sharp.rgb), max(high, sharp.rgb)), sharp.a);
}

float4 ps_tuned(PSInput input) : SV_TARGET {
    float4 texel = sample_tuned(input.uv);
    return float4(texel.rgb * g_screen_color.rgb, texel.a);
}

float4 ps_rotated_tuned(PSInput input) : SV_TARGET {
    float4 texel = sample_tuned(surface_uv(input.uv));
    return float4(texel.rgb * g_screen_color.rgb, texel.a);
}

float4 ps_cursor_raw(PSInput input) {
    float4 cursor = g_texture.Sample(g_sampler, input.uv);
    float2 desktop_uv = g_cursor_rect.xy + input.uv * g_cursor_rect.zw;
    float4 desktop = g_desktop.Sample(g_sampler, surface_uv(desktop_uv));
    if (g_cursor_mode == 0) {
        return cursor;
    }
    if (g_cursor_mode == 1) {
        if (cursor.a < 0.5f) {
            return float4(cursor.rgb, 1.0f);
        }
        uint3 background = (uint3)round(saturate(desktop.rgb) * 255.0f);
        uint3 mask = (uint3)round(saturate(cursor.rgb) * 255.0f);
        return float4((float3)(background ^ mask) / 255.0f, 1.0f);
    }
    float and_mask = cursor.r >= 0.5f ? 1.0f : 0.0f;
    float xor_mask = cursor.g >= 0.5f ? 1.0f : 0.0f;
    float3 composed = desktop.rgb * and_mask;
    composed = xor_mask > 0.5f ? 1.0f - composed : composed;
    return float4(composed, 1.0f);
}

float4 ps_cursor(PSInput input) : SV_TARGET {
    float4 c = ps_cursor_raw(input);
    return float4(c.rgb * g_screen_color.rgb, c.a);
}

// Seam variants: drop what lies behind a neighbour's plane. The camera is at
// the origin, so "behind the plane" is what a depth test would reject.
struct SeamInput {
    PSInput base;
    float3 world : TEXCOORD1;
};

SeamInput vs_seam(VSInput input) {
    SeamInput output;
    output.base = vs_main(input);
    output.world = input.pos;
    return output;
}

void clip_seams(float3 world) {
    float4 front = float4(g_seams[0].w - dot(g_seams[0].xyz, world),
                          g_seams[1].w - dot(g_seams[1].xyz, world),
                          g_seams[2].w - dot(g_seams[2].xyz, world),
                          g_seams[3].w - dot(g_seams[3].xyz, world));
    if (any(front < 0.0f)) discard;
}

float4 ps_seam(SeamInput input) : SV_TARGET {
    clip_seams(input.world);
    return ps_rotated(input.base);
}

float4 ps_seam_sharp(SeamInput input) : SV_TARGET {
    clip_seams(input.world);
    return ps_rotated_sharp(input.base);
}

float4 ps_seam_tuned(SeamInput input) : SV_TARGET {
    clip_seams(input.world);
    return ps_rotated_tuned(input.base);
}

float4 ps_cursor_seam(SeamInput input) : SV_TARGET {
    clip_seams(input.world);
    return ps_cursor(input.base);
}
)";

struct CursorConstants {
    float u;
    float v;
    float width;
    float height;
    uint32_t mode;
    float padding[3];
};

// The compiler DLL is needed for a few milliseconds at start-up, so it is not
// kept loaded for the session. Blobs live inside the DLL: release them before
// this object.
class ShaderCompiler {
public:
    ShaderCompiler() : module_(LoadLibraryW(D3DCOMPILER_DLL_W)) {
        if (module_ != nullptr) {
            compile_ = reinterpret_cast<pD3DCompile>(
                reinterpret_cast<void*>(GetProcAddress(module_, "D3DCompile")));
        }
    }
    ~ShaderCompiler() {
        if (module_ != nullptr) FreeLibrary(module_);
    }
    ShaderCompiler(const ShaderCompiler&) = delete;
    ShaderCompiler& operator=(const ShaderCompiler&) = delete;

    bool compile(const char* entry, const char* target, ComPtr<ID3DBlob>& code,
                 std::string& error) const {
        if (compile_ == nullptr) {
            error = "the shader compiler (d3dcompiler_47.dll) is not available";
            return false;
        }
        ComPtr<ID3DBlob> messages;
        if (FAILED(compile_(kShaderSource, std::strlen(kShaderSource), "scene.hlsl", nullptr,
                            nullptr, entry, target, 0, 0, &code, &messages))) {
            error = messages ? static_cast<const char*>(messages->GetBufferPointer())
                             : std::string("shader compile failed: ") + entry;
            return false;
        }
        return true;
    }

private:
    HMODULE module_ = nullptr;
    pD3DCompile compile_ = nullptr;
};

// True when all four corners are beyond the same side of the view frustum, so
// the screen cannot produce a pixel. matrix is the row-vector view-projection.
// The margin keeps this conservative against the vertex shader's rounding.
bool outside_view(const ScreenQuad& quad, const DirectX::XMFLOAT4X4& matrix) {
    constexpr float kMargin = 1e-3f;
    constexpr size_t kCorners[4] = {0, 1, 2, 5};
    int left = 0, right = 0, below = 0, above = 0, behind = 0;
    for (const size_t corner : kCorners) {
        const ScreenGeometryVertex& p = quad[corner];
        const auto column = [&](int c) {
            return p.x * matrix.m[0][c] + p.y * matrix.m[1][c] + p.z * matrix.m[2][c] +
                   matrix.m[3][c];
        };
        const float x = column(0);
        const float y = column(1);
        const float w = column(3) + kMargin;
        left += x < -w;
        right += x > w;
        below += y < -w;
        above += y > w;
        behind += w < 0.0f;
    }
    return left == 4 || right == 4 || below == 4 || above == 4 || behind == 4;
}

// Mirrors cbuffer SeamPlanes (b3). Unused planes have no normal and a positive
// distance: everything is in front of them.
struct SeamConstants {
    float planes[ScreenOcclusion::kMaxSeams][4];
};
static_assert(sizeof(SeamConstants) == 64);

bool create_seam_planes(ID3D11Device* device, const std::vector<ScreenQuad>& quads,
                        const std::vector<size_t>& neighbours, ComPtr<ID3D11Buffer>& buffer) {
    buffer.Reset();
    if (neighbours.empty()) return true;
    SeamConstants constants{};
    for (auto& plane : constants.planes) plane[3] = 1.0f;
    for (size_t i = 0; i < neighbours.size(); ++i) {
        const ScreenPlane p = screen_plane(quads[neighbours[i]]);
        constants.planes[i][0] = static_cast<float>(p.x);
        constants.planes[i][1] = static_cast<float>(p.y);
        constants.planes[i][2] = static_cast<float>(p.z);
        constants.planes[i][3] = static_cast<float>(p.distance);
    }
    D3D11_BUFFER_DESC desc{};
    desc.ByteWidth = sizeof(constants);
    desc.Usage = D3D11_USAGE_IMMUTABLE;
    desc.BindFlags = D3D11_BIND_CONSTANT_BUFFER;
    D3D11_SUBRESOURCE_DATA data{&constants, 0, 0};
    return SUCCEEDED(device->CreateBuffer(&desc, &data, &buffer));
}

TextureSize size_of(ID3D11ShaderResourceView* view) {
    ComPtr<ID3D11Resource> resource;
    ComPtr<ID3D11Texture2D> texture;
    D3D11_TEXTURE2D_DESC desc{};
    view->GetResource(&resource);
    if (SUCCEEDED(resource.As(&texture))) texture->GetDesc(&desc);
    return {static_cast<float>(desc.Width), static_cast<float>(desc.Height)};
}

std::wstring widen(const std::string& text) {
    if (text.empty()) {
        return {};
    }
    const int count = MultiByteToWideChar(CP_UTF8, MB_ERR_INVALID_CHARS, text.data(),
                                           static_cast<int>(text.size()), nullptr, 0);
    if (count <= 0) {
        return std::wstring(text.begin(), text.end());
    }
    std::wstring output(static_cast<size_t>(count), L'\0');
    MultiByteToWideChar(CP_UTF8, MB_ERR_INVALID_CHARS, text.data(), static_cast<int>(text.size()),
                        output.data(), count);
    return output;
}

bool create_label_texture(ID3D11Device* device, const ScreenLayout& screen,
                          ComPtr<ID3D11ShaderResourceView>& view) {
    // Follow the quad's shape so a portrait (tall) screen's label is not
    // stretched: 512x288 for wide quads, 288x512 for tall ones.
    const bool tall = screen.height_m > screen.width_m;
    const int width = tall ? 288 : 512;
    const int height = tall ? 512 : 288;
    BITMAPINFO bitmap_info{};
    bitmap_info.bmiHeader.biSize = sizeof(BITMAPINFOHEADER);
    bitmap_info.bmiHeader.biWidth = width;
    bitmap_info.bmiHeader.biHeight = -height;
    bitmap_info.bmiHeader.biPlanes = 1;
    bitmap_info.bmiHeader.biBitCount = 32;
    bitmap_info.bmiHeader.biCompression = BI_RGB;
    void* pixels = nullptr;
    HBITMAP bitmap = CreateDIBSection(nullptr, &bitmap_info, DIB_RGB_COLORS, &pixels, nullptr, 0);
    HDC dc = CreateCompatibleDC(nullptr);
    if (bitmap == nullptr || dc == nullptr || pixels == nullptr) {
        if (bitmap != nullptr) DeleteObject(bitmap);
        if (dc != nullptr) DeleteDC(dc);
        return false;
    }
    const HGDIOBJ old_bitmap = SelectObject(dc, bitmap);
    const BYTE red = static_cast<BYTE>(screen.color[0] * 255.0f);
    const BYTE green = static_cast<BYTE>(screen.color[1] * 255.0f);
    const BYTE blue = static_cast<BYTE>(screen.color[2] * 255.0f);
    RECT bounds{0, 0, width, height};
    HBRUSH background = CreateSolidBrush(RGB(red, green, blue));
    FillRect(dc, &bounds, background);
    DeleteObject(background);

    HPEN border = CreatePen(PS_SOLID, 8, RGB(245, 247, 255));
    const HGDIOBJ old_pen = SelectObject(dc, border);
    const HGDIOBJ old_brush = SelectObject(dc, GetStockObject(HOLLOW_BRUSH));
    Rectangle(dc, 4, 4, width - 4, height - 4);
    SelectObject(dc, old_brush);
    SelectObject(dc, old_pen);
    DeleteObject(border);

    HFONT font = CreateFontW(72, 0, 0, 0, FW_BOLD, FALSE, FALSE, FALSE, DEFAULT_CHARSET,
                             OUT_DEFAULT_PRECIS, CLIP_DEFAULT_PRECIS, CLEARTYPE_QUALITY,
                             FF_DONTCARE, L"Segoe UI");
    const HGDIOBJ old_font = SelectObject(dc, font);
    SetBkMode(dc, TRANSPARENT);
    SetTextColor(dc, RGB(255, 255, 255));
    std::wstring label = widen(screen.id);
    DrawTextW(dc, label.data(), static_cast<int>(label.size()), &bounds,
              DT_CENTER | DT_VCENTER | DT_SINGLELINE | DT_END_ELLIPSIS);
    SelectObject(dc, old_font);
    DeleteObject(font);

    D3D11_TEXTURE2D_DESC description{};
    description.Width = width;
    description.Height = height;
    description.MipLevels = 1;
    description.ArraySize = 1;
    description.Format = DXGI_FORMAT_B8G8R8A8_UNORM;
    description.SampleDesc.Count = 1;
    description.Usage = D3D11_USAGE_IMMUTABLE;
    description.BindFlags = D3D11_BIND_SHADER_RESOURCE;
    D3D11_SUBRESOURCE_DATA data{};
    data.pSysMem = pixels;
    data.SysMemPitch = width * 4;
    ComPtr<ID3D11Texture2D> texture;
    const bool ok = SUCCEEDED(device->CreateTexture2D(&description, &data, &texture)) &&
                    SUCCEEDED(device->CreateShaderResourceView(texture.Get(), nullptr, &view));
    SelectObject(dc, old_bitmap);
    DeleteDC(dc);
    DeleteObject(bitmap);
    return ok;
}

bool create_cursor_texture(ID3D11Device* device, const CursorUpdate& update,
                           ComPtr<ID3D11Texture2D>& texture,
                           ComPtr<ID3D11ShaderResourceView>& view, uint32_t& visible_height,
                           std::string& error) {
    if (update.shape_width == 0 || update.shape_height == 0 || update.shape_pitch == 0 ||
        update.shape_pixels == nullptr || update.shape_bytes == 0) {
        error = "cursor shape metadata is incomplete";
        return false;
    }

    D3D11_TEXTURE2D_DESC description{};
    description.Width = update.shape_width;
    description.Height = update.shape_height;
    description.MipLevels = 1;
    description.ArraySize = 1;
    description.SampleDesc.Count = 1;
    description.Usage = D3D11_USAGE_IMMUTABLE;
    description.BindFlags = D3D11_BIND_SHADER_RESOURCE;
    D3D11_SUBRESOURCE_DATA data{};
    std::vector<uint32_t> monochrome;

    if (update.mode == CursorShapeMode::Monochrome) {
        if ((update.shape_height % 2) != 0) {
            error = "monochrome cursor mask height must contain equal AND and XOR halves";
            return false;
        }
        visible_height = update.shape_height / 2;
        const size_t required = static_cast<size_t>(update.shape_pitch) * update.shape_height;
        if (update.shape_bytes < required) {
            error = "monochrome cursor buffer is shorter than its pitch and height";
            return false;
        }
        description.Height = visible_height;
        description.Format = DXGI_FORMAT_R8G8B8A8_UNORM;
        monochrome.resize(static_cast<size_t>(description.Width) * visible_height);
        for (uint32_t y = 0; y < visible_height; ++y) {
            const uint8_t* and_row = update.shape_pixels + static_cast<size_t>(y) * update.shape_pitch;
            const uint8_t* xor_row =
                update.shape_pixels + static_cast<size_t>(y + visible_height) * update.shape_pitch;
            for (uint32_t x = 0; x < description.Width; ++x) {
                const uint8_t bit = static_cast<uint8_t>(0x80u >> (x % 8));
                const uint8_t and_value = (and_row[x / 8] & bit) != 0 ? 255 : 0;
                const uint8_t xor_value = (xor_row[x / 8] & bit) != 0 ? 255 : 0;
                monochrome[static_cast<size_t>(y) * description.Width + x] =
                    0xFF000000u | (static_cast<uint32_t>(xor_value) << 8) | and_value;
            }
        }
        data.pSysMem = monochrome.data();
        data.SysMemPitch = description.Width * 4;
    } else {
        visible_height = update.shape_height;
        const size_t required = static_cast<size_t>(update.shape_pitch) * update.shape_height;
        if (update.shape_bytes < required || update.shape_pitch < update.shape_width * 4) {
            error = "colour cursor buffer is shorter than its BGRA pitch and height";
            return false;
        }
        description.Format = DXGI_FORMAT_B8G8R8A8_UNORM;
        data.pSysMem = update.shape_pixels;
        data.SysMemPitch = update.shape_pitch;
    }

    texture.Reset();
    view.Reset();
    HRESULT result = device->CreateTexture2D(&description, &data, &texture);
    if (SUCCEEDED(result)) result = device->CreateShaderResourceView(texture.Get(), nullptr, &view);
    if (FAILED(result)) {
        error = "failed to create the desktop cursor texture";
        texture.Reset();
        return false;
    }
    return true;
}

Vertex interpolate_cursor_vertex(const std::array<ScreenGeometryVertex, 6>& quad, float screen_u,
                                 float screen_v, float cursor_u, float cursor_v) {
    const ScreenGeometryVertex& bottom_left = quad[0];
    const ScreenGeometryVertex& bottom_right = quad[1];
    const ScreenGeometryVertex& top_right = quad[2];
    const ScreenGeometryVertex& top_left = quad[5];
    const float top_weight = 1.0f - screen_v;
    const float bottom_weight = screen_v;
    const float left_weight = 1.0f - screen_u;
    const float right_weight = screen_u;
    const auto component = [&](float ScreenGeometryVertex::*member) {
        const float top = top_left.*member * left_weight + top_right.*member * right_weight;
        const float bottom =
            bottom_left.*member * left_weight + bottom_right.*member * right_weight;
        return (top * top_weight + bottom * bottom_weight) * 0.9995f;
    };
    return Vertex{component(&ScreenGeometryVertex::x), component(&ScreenGeometryVertex::y),
                  component(&ScreenGeometryVertex::z), cursor_u, cursor_v};
}

}  // namespace

bool Renderer::create_device(bool allow_warp, std::string& error) {
    const D3D_FEATURE_LEVEL levels[] = {D3D_FEATURE_LEVEL_11_1, D3D_FEATURE_LEVEL_11_0};
    D3D_FEATURE_LEVEL level = D3D_FEATURE_LEVEL_11_0;
    for (const D3D_DRIVER_TYPE type : {D3D_DRIVER_TYPE_HARDWARE, D3D_DRIVER_TYPE_WARP}) {
        if (type == D3D_DRIVER_TYPE_WARP && !allow_warp) break;
        // The driver's own worker threads pay off for heavy scenes. A frame
        // here is a handful of draw calls, and handing those over cost more
        // than drawing: half of the engine's CPU time on an Intel Arc 140V.
        for (const UINT threading :
             {static_cast<UINT>(D3D11_CREATE_DEVICE_PREVENT_INTERNAL_THREADING_OPTIMIZATIONS), 0u}) {
            if (SUCCEEDED(D3D11CreateDevice(nullptr, type, nullptr,
                                            D3D11_CREATE_DEVICE_BGRA_SUPPORT | threading, levels, 2,
                                            D3D11_SDK_VERSION, &device_, &level, &context_))) {
                return true;
            }
        }
    }
    error = "D3D11CreateDevice failed";
    return false;
}

bool Renderer::init(HWND hwnd, uint32_t width, uint32_t height, std::string& error) {
    width_ = width;
    height_ = height;
    if (!create_device(false, error)) return false;

    DXGI_SWAP_CHAIN_DESC1 desc{};
    desc.Width = width;
    desc.Height = height;
    desc.Format = DXGI_FORMAT_B8G8R8A8_UNORM;
    desc.SampleDesc.Count = 1;
    desc.BufferUsage = DXGI_USAGE_RENDER_TARGET_OUTPUT;
    desc.BufferCount = 2;
    desc.SwapEffect = DXGI_SWAP_EFFECT_FLIP_DISCARD;
    desc.Flags = DXGI_SWAP_CHAIN_FLAG_FRAME_LATENCY_WAITABLE_OBJECT;

    ComPtr<IDXGIDevice> dxgi_device;
    ComPtr<IDXGIAdapter> adapter;
    ComPtr<IDXGIFactory2> factory;
    HRESULT hr = device_.As(&dxgi_device);
    // Few, short jobs with a deadline every refresh: they go before those of
    // other programs. Refused is fine, it only helps on a busy graphics chip.
    if (SUCCEEDED(hr)) dxgi_device->SetGPUThreadPriority(7);
    if (SUCCEEDED(hr)) hr = dxgi_device->GetAdapter(&adapter);
    if (SUCCEEDED(hr)) std::printf("%s\n", claim_gpu_priority(adapter.Get()).c_str());
    if (SUCCEEDED(hr)) hr = adapter->GetParent(IID_PPV_ARGS(&factory));
    ComPtr<IDXGISwapChain1> swapchain1;
    if (SUCCEEDED(hr)) {
        hr = factory->CreateSwapChainForHwnd(device_.Get(), hwnd, &desc, nullptr, nullptr, &swapchain1);
    }
    if (FAILED(hr)) {
        error = "CreateSwapChainForHwnd failed";
        return false;
    }
    hr = swapchain1.As(&swapchain_);
    if (FAILED(hr)) {
        error = "IDXGISwapChain2 not available";
        return false;
    }
    swapchain_->SetMaximumFrameLatency(1);
    frame_latency_waitable_ = swapchain_->GetFrameLatencyWaitableObject();

    ComPtr<ID3D11Texture2D> backbuffer;
    hr = swapchain_->GetBuffer(0, IID_PPV_ARGS(&backbuffer));
    if (FAILED(hr) || FAILED(device_->CreateRenderTargetView(backbuffer.Get(), nullptr, &render_target_))) {
        error = "render target creation failed";
        return false;
    }
    return create_pipeline(error);
}

bool Renderer::init_offscreen(uint32_t width, uint32_t height, std::string& error,
                              bool bind_unused_depth) {
    width_ = width;
    height_ = height;
    bind_unused_depth_ = bind_unused_depth;
    if (!create_device(true, error)) return false;
    D3D11_TEXTURE2D_DESC desc{};
    desc.Width = width;
    desc.Height = height;
    desc.MipLevels = 1;
    desc.ArraySize = 1;
    desc.Format = DXGI_FORMAT_B8G8R8A8_UNORM;
    desc.SampleDesc.Count = 1;
    desc.Usage = D3D11_USAGE_DEFAULT;
    desc.BindFlags = D3D11_BIND_RENDER_TARGET;
    if (FAILED(device_->CreateTexture2D(&desc, nullptr, &offscreen_)) ||
        FAILED(device_->CreateRenderTargetView(offscreen_.Get(), nullptr, &render_target_))) {
        error = "offscreen target creation failed";
        return false;
    }
    return create_pipeline(error);
}

bool Renderer::create_depth_buffer(std::string& error) {
    D3D11_TEXTURE2D_DESC depth_desc{};
    depth_desc.Width = width_;
    depth_desc.Height = height_;
    depth_desc.MipLevels = 1;
    depth_desc.ArraySize = 1;
    depth_desc.Format = DXGI_FORMAT_D32_FLOAT;
    depth_desc.SampleDesc.Count = 1;
    depth_desc.Usage = D3D11_USAGE_DEFAULT;
    depth_desc.BindFlags = D3D11_BIND_DEPTH_STENCIL;
    ComPtr<ID3D11Texture2D> texture;
    if (FAILED(device_->CreateTexture2D(&depth_desc, nullptr, &texture)) ||
        FAILED(device_->CreateDepthStencilView(texture.Get(), nullptr, &depth_view_))) {
        error = "depth buffer creation failed";
        return false;
    }
    return true;
}

bool Renderer::create_pipeline(std::string& error) {
    const ShaderCompiler compiler;
    ComPtr<ID3DBlob> vs_blob;
    ComPtr<ID3DBlob> ps_blob;
    ComPtr<ID3DBlob> rotated_ps_blob;
    ComPtr<ID3DBlob> cursor_ps_blob;
    ComPtr<ID3DBlob> seam_vs_blob;
    ComPtr<ID3DBlob> seam_ps_blob;
    ComPtr<ID3DBlob> seam_cursor_ps_blob;
    ComPtr<ID3DBlob> sharp_ps_blob;
    ComPtr<ID3DBlob> sharp_rotated_ps_blob;
    ComPtr<ID3DBlob> sharp_seam_ps_blob;
    ComPtr<ID3DBlob> tuned_ps_blob;
    ComPtr<ID3DBlob> tuned_rotated_ps_blob;
    ComPtr<ID3DBlob> tuned_seam_ps_blob;
    if (!compiler.compile("vs_main", "vs_5_0", vs_blob, error) ||
        !compiler.compile("ps_main", "ps_5_0", ps_blob, error) ||
        !compiler.compile("ps_rotated", "ps_5_0", rotated_ps_blob, error) ||
        !compiler.compile("ps_cursor", "ps_5_0", cursor_ps_blob, error) ||
        !compiler.compile("vs_seam", "vs_5_0", seam_vs_blob, error) ||
        !compiler.compile("ps_seam", "ps_5_0", seam_ps_blob, error) ||
        !compiler.compile("ps_cursor_seam", "ps_5_0", seam_cursor_ps_blob, error) ||
        !compiler.compile("ps_sharp", "ps_5_0", sharp_ps_blob, error) ||
        !compiler.compile("ps_rotated_sharp", "ps_5_0", sharp_rotated_ps_blob, error) ||
        !compiler.compile("ps_seam_sharp", "ps_5_0", sharp_seam_ps_blob, error) ||
        !compiler.compile("ps_tuned", "ps_5_0", tuned_ps_blob, error) ||
        !compiler.compile("ps_rotated_tuned", "ps_5_0", tuned_rotated_ps_blob, error) ||
        !compiler.compile("ps_seam_tuned", "ps_5_0", tuned_seam_ps_blob, error)) {
        return false;
    }
    const auto create_vertex_shader = [&](ID3DBlob* blob, ComPtr<ID3D11VertexShader>& shader) {
        return SUCCEEDED(device_->CreateVertexShader(
            blob->GetBufferPointer(), blob->GetBufferSize(), nullptr, &shader));
    };
    const auto create_pixel_shader = [&](ID3DBlob* blob, ComPtr<ID3D11PixelShader>& shader) {
        return SUCCEEDED(device_->CreatePixelShader(blob->GetBufferPointer(), blob->GetBufferSize(),
                                                    nullptr, &shader));
    };
    if (!create_vertex_shader(vs_blob.Get(), vertex_shader_) ||
        !create_vertex_shader(seam_vs_blob.Get(), seam_vertex_shader_) ||
        !create_pixel_shader(seam_ps_blob.Get(), seam_pixel_shader_) ||
        !create_pixel_shader(seam_cursor_ps_blob.Get(), seam_cursor_pixel_shader_) ||
        !create_pixel_shader(ps_blob.Get(), pixel_shader_) ||
        !create_pixel_shader(rotated_ps_blob.Get(), rotated_pixel_shader_) ||
        !create_pixel_shader(cursor_ps_blob.Get(), cursor_pixel_shader_) ||
        !create_pixel_shader(sharp_ps_blob.Get(), sharp_pixel_shader_) ||
        !create_pixel_shader(sharp_rotated_ps_blob.Get(), sharp_rotated_pixel_shader_) ||
        !create_pixel_shader(sharp_seam_ps_blob.Get(), sharp_seam_pixel_shader_) ||
        !create_pixel_shader(tuned_ps_blob.Get(), tuned_pixel_shader_) ||
        !create_pixel_shader(tuned_rotated_ps_blob.Get(), tuned_rotated_pixel_shader_) ||
        !create_pixel_shader(tuned_seam_ps_blob.Get(), tuned_seam_pixel_shader_)) {
        error = "shader creation failed";
        return false;
    }

    const D3D11_INPUT_ELEMENT_DESC elements[] = {
        {"POSITION", 0, DXGI_FORMAT_R32G32B32_FLOAT, 0, 0, D3D11_INPUT_PER_VERTEX_DATA, 0},
        {"TEXCOORD", 0, DXGI_FORMAT_R32G32_FLOAT, 0, 12, D3D11_INPUT_PER_VERTEX_DATA, 0},
    };
    if (FAILED(device_->CreateInputLayout(elements, 2, vs_blob->GetBufferPointer(), vs_blob->GetBufferSize(),
                                          &input_layout_))) {
        error = "input layout creation failed";
        return false;
    }

    D3D11_BUFFER_DESC vb_desc{};
    constexpr UINT kMaximumVertices = 8 * 6;
    vb_desc.ByteWidth = kMaximumVertices * sizeof(Vertex);
    vb_desc.Usage = D3D11_USAGE_DYNAMIC;
    vb_desc.BindFlags = D3D11_BIND_VERTEX_BUFFER;
    vb_desc.CPUAccessFlags = D3D11_CPU_ACCESS_WRITE;
    if (FAILED(device_->CreateBuffer(&vb_desc, nullptr, &vertex_buffer_))) {
        error = "vertex buffer creation failed";
        return false;
    }
    vb_desc.ByteWidth = 8 * 6 * sizeof(Vertex);
    if (FAILED(device_->CreateBuffer(&vb_desc, nullptr, &cursor_vertex_buffer_))) {
        error = "cursor vertex buffer creation failed";
        return false;
    }

    D3D11_SAMPLER_DESC sampler_desc{};
    sampler_desc.Filter = D3D11_FILTER_MIN_MAG_MIP_LINEAR;
    sampler_desc.AddressU = D3D11_TEXTURE_ADDRESS_CLAMP;
    sampler_desc.AddressV = D3D11_TEXTURE_ADDRESS_CLAMP;
    sampler_desc.AddressW = D3D11_TEXTURE_ADDRESS_CLAMP;
    sampler_desc.MaxLOD = D3D11_FLOAT32_MAX;
    if (FAILED(device_->CreateSamplerState(&sampler_desc, &sampler_))) {
        error = "sampler creation failed";
        return false;
    }

    D3D11_BUFFER_DESC cb_desc{};
    cb_desc.ByteWidth = 64;
    cb_desc.Usage = D3D11_USAGE_DEFAULT;
    cb_desc.BindFlags = D3D11_BIND_CONSTANT_BUFFER;
    if (FAILED(device_->CreateBuffer(&cb_desc, nullptr, &constant_buffer_))) {
        error = "constant buffer creation failed";
        return false;
    }

    D3D11_RASTERIZER_DESC rast{};
    rast.FillMode = D3D11_FILL_SOLID;
    rast.CullMode = D3D11_CULL_NONE;
    rast.DepthClipEnable = TRUE;
    if (FAILED(device_->CreateRasterizerState(&rast, &rasterizer_))) {
        error = "rasterizer state creation failed";
        return false;
    }

    D3D11_DEPTH_STENCIL_DESC depth_desc_state{};
    depth_desc_state.DepthEnable = TRUE;
    depth_desc_state.DepthWriteMask = D3D11_DEPTH_WRITE_MASK_ALL;
    depth_desc_state.DepthFunc = D3D11_COMPARISON_LESS;
    depth_desc_state.StencilEnable = FALSE;
    if (FAILED(device_->CreateDepthStencilState(&depth_desc_state, &depth_state_))) {
        error = "depth stencil state creation failed";
        return false;
    }
    depth_desc_state.DepthEnable = TRUE;
    depth_desc_state.DepthWriteMask = D3D11_DEPTH_WRITE_MASK_ZERO;
    depth_desc_state.DepthFunc = D3D11_COMPARISON_LESS_EQUAL;
    if (FAILED(device_->CreateDepthStencilState(&depth_desc_state, &cursor_depth_state_))) {
        error = "cursor depth state creation failed";
        return false;
    }
    depth_desc_state.DepthEnable = FALSE;
    if (FAILED(device_->CreateDepthStencilState(&depth_desc_state, &no_depth_state_))) {
        error = "flat depth state creation failed";
        return false;
    }

    D3D11_BLEND_DESC blend{};
    blend.RenderTarget[0].BlendEnable = TRUE;
    blend.RenderTarget[0].SrcBlend = D3D11_BLEND_SRC_ALPHA;
    blend.RenderTarget[0].DestBlend = D3D11_BLEND_INV_SRC_ALPHA;
    blend.RenderTarget[0].BlendOp = D3D11_BLEND_OP_ADD;
    blend.RenderTarget[0].SrcBlendAlpha = D3D11_BLEND_ONE;
    blend.RenderTarget[0].DestBlendAlpha = D3D11_BLEND_INV_SRC_ALPHA;
    blend.RenderTarget[0].BlendOpAlpha = D3D11_BLEND_OP_ADD;
    blend.RenderTarget[0].RenderTargetWriteMask = D3D11_COLOR_WRITE_ENABLE_ALL;
    if (FAILED(device_->CreateBlendState(&blend, &cursor_blend_state_))) {
        error = "cursor blend state creation failed";
        return false;
    }
    return set_layout(default_layout(), error);
}

bool Renderer::set_layout(const Layout& layout, std::string& error,
                          std::span<const std::optional<size_t>> capture_sources) {
    if (!device_ || !context_ || !vertex_buffer_) {
        error = "renderer is not initialized";
        return false;
    }
    if (!validate_layout(layout, error)) {
        return false;
    }

    std::vector<Vertex> vertices;
    vertices.reserve(layout.screens.size() * 6);

    std::vector<ScreenDraw> new_draws;
    new_draws.reserve(layout.screens.size());
    std::vector<ScreenQuad> quads;
    quads.reserve(layout.screens.size());
    D3D11_BUFFER_DESC constants_desc{};
    constants_desc.Usage = D3D11_USAGE_DEFAULT;
    constants_desc.BindFlags = D3D11_BIND_CONSTANT_BUFFER;
    for (size_t i = 0; i < layout.screens.size(); ++i) {
        const ScreenLayout& screen = layout.screens[i];
        ScreenDraw draw;
        // A reused capture may have no new frame on a quiet desktop. Carry
        // its last texture and cursor along with it, including across a reorder.
        if (i < capture_sources.size() && capture_sources[i] &&
            *capture_sources[i] < screen_draws_.size()) {
            draw = screen_draws_[*capture_sources[i]];
        }
        draw.vertex_start = static_cast<UINT>(vertices.size());
        draw.layout = screen;
        if (!create_label_texture(device_.Get(), screen, draw.label_texture)) {
            error = "failed to create label texture for screen '" + screen.id + "'";
            return false;
        }
        draw.label_size = size_of(draw.label_texture.Get());
        constants_desc.ByteWidth = sizeof(ScreenConstants);
        if (!draw.constants &&
            FAILED(device_->CreateBuffer(&constants_desc, nullptr, &draw.constants))) {
            error = "screen colour constant buffer creation failed";
            return false;
        }
        constants_desc.ByteWidth = sizeof(CursorConstants);
        if (!draw.cursor_constants &&
            FAILED(device_->CreateBuffer(&constants_desc, nullptr, &draw.cursor_constants))) {
            error = "cursor constant buffer creation failed";
            return false;
        }
        const auto geometry = make_screen_quad(screen);
        draw.geometry = geometry;
        vertices.insert(vertices.end(), geometry.begin(), geometry.end());
        quads.push_back(geometry);
        new_draws.push_back(std::move(draw));
    }
    const ScreenOcclusion occlusion = plan_screen_occlusion(quads);
    std::vector<size_t> drawn;
    for (const size_t index : occlusion.order) {
        const std::vector<size_t>& neighbours = occlusion.seams[index];
        std::vector<size_t> earlier;
        for (const size_t n : neighbours) {
            if (std::find(drawn.begin(), drawn.end(), n) != drawn.end()) earlier.push_back(n);
        }
        drawn.push_back(index);
        if (!create_seam_planes(device_.Get(), quads, earlier, new_draws[index].seam_planes) ||
            !create_seam_planes(device_.Get(), quads, neighbours,
                                new_draws[index].cursor_seam_planes)) {
            error = "seam constant buffer creation failed";
            return false;
        }
    }
    const bool keep_depth_buffer = occlusion.needs_depth || bind_unused_depth_;
    if (keep_depth_buffer && !depth_view_ && !create_depth_buffer(error)) {
        return false;
    }

    D3D11_MAPPED_SUBRESOURCE mapped{};
    if (FAILED(context_->Map(vertex_buffer_.Get(), 0, D3D11_MAP_WRITE_DISCARD, 0, &mapped))) {
        error = "failed to update screen geometry";
        return false;
    }
    std::memcpy(mapped.pData, vertices.data(), vertices.size() * sizeof(Vertex));
    context_->Unmap(vertex_buffer_.Get(), 0);

    picture_changed_ = true;
    zoom_screen_ = -1;
    zoom_factor_ = 1.0f;
    geometry_dirty_ = false;
    screen_draws_ = std::move(new_draws);
    cursor_batch_dirty_ = true;
    draw_order_ = occlusion.order;
    depth_test_ = occlusion.needs_depth;
    seams_ = occlusion.has_seams();
    if (!keep_depth_buffer && depth_view_) {
        ID3D11RenderTargetView* targets[] = {render_target_.Get()};
        context_->OMSetRenderTargets(1, targets, nullptr);  // drops the context's reference
        depth_view_.Reset();
    }
    return true;
}

bool Renderer::set_zoom(int screen_index, float factor) {
    if (screen_index < 0 || static_cast<size_t>(screen_index) >= screen_draws_.size() ||
        !(factor > 1.0f)) {
        screen_index = -1;
        factor = 1.0f;
    }
    if (screen_index == zoom_screen_ && factor == zoom_factor_) return false;
    if (zoom_screen_ >= 0 && zoom_screen_ != screen_index) {
        ScreenDraw& old = screen_draws_[static_cast<size_t>(zoom_screen_)];
        old.geometry = make_screen_quad(old.layout);
    }
    if (screen_index >= 0) {
        ScreenDraw& screen = screen_draws_[static_cast<size_t>(screen_index)];
        screen.geometry = make_screen_quad(zoomed_screen(screen.layout, factor));
    }
    zoom_screen_ = screen_index;
    zoom_factor_ = factor;
    geometry_dirty_ = true;
    cursor_batch_dirty_ = true;
    picture_changed_ = true;
    return true;
}

bool Renderer::upload_geometry() {
    D3D11_MAPPED_SUBRESOURCE mapped{};
    if (FAILED(context_->Map(vertex_buffer_.Get(), 0, D3D11_MAP_WRITE_DISCARD, 0, &mapped))) {
        return false;
    }
    for (const ScreenDraw& screen : screen_draws_) {
        std::memcpy(static_cast<Vertex*>(mapped.pData) + screen.vertex_start,
                    screen.geometry.data(), sizeof(screen.geometry));
    }
    context_->Unmap(vertex_buffer_.Get(), 0);
    geometry_dirty_ = false;
    return true;
}

bool Renderer::set_screen_texture(size_t screen_index, ID3D11ShaderResourceView* texture,
                                  std::string& error, DesktopRotation rotation) {
    if (screen_index >= screen_draws_.size()) {
        error = "screen texture index is out of range";
        return false;
    }
    ScreenDraw& screen = screen_draws_[screen_index];
    // The cursor is drawn only over a live desktop.
    if ((screen.live_texture.Get() != nullptr) != (texture != nullptr)) cursor_batch_dirty_ = true;
    picture_changed_ = true;  // the caller copied a new desktop image into it
    if (texture != nullptr && texture != screen.live_texture.Get()) screen.live_size = size_of(texture);
    screen.live_texture = texture;
    screen.live_rotation = texture != nullptr ? rotation : DesktopRotation::Identity;
    return true;
}

bool Renderer::update_screen_cursor(size_t screen_index, const CursorUpdate& update,
                                    std::string& error) {
    if (screen_index >= screen_draws_.size()) {
        error = "screen cursor index is out of range";
        return false;
    }
    ScreenDraw& screen = screen_draws_[screen_index];
    if (update.position_updated || update.shape_updated) {
        cursor_batch_dirty_ = true;
        picture_changed_ = true;
    }
    if (update.position_updated) {
        if (update.desktop_width == 0 || update.desktop_height == 0) {
            error = "cursor position update requires non-zero desktop dimensions";
            return false;
        }
        screen.cursor_visible = update.visible;
        screen.cursor_x = update.x;
        screen.cursor_y = update.y;
        screen.desktop_width = update.desktop_width;
        screen.desktop_height = update.desktop_height;
    }
    if (update.shape_updated) {
        uint32_t visible_height = 0;
        if (!create_cursor_texture(device_.Get(), update, screen.cursor_texture,
                                   screen.cursor_view, visible_height, error)) {
            return false;
        }
        screen.cursor_width = update.shape_width;
        screen.cursor_height = visible_height;
        screen.cursor_mode = update.mode;
    }
    return true;
}

void Renderer::shutdown() {
    if (context_) {
        context_->ClearState();
    }
    if (frame_latency_waitable_ != nullptr) CloseHandle(frame_latency_waitable_);
    frame_latency_waitable_ = nullptr;
    frame_slot_free_ = false;
    picture_changed_ = true;
    output_.Reset();
    swapchain_.Reset();
    offscreen_.Reset();
    render_target_.Reset();
    depth_view_.Reset();
    sharp_pixel_shader_.Reset();
    sharp_rotated_pixel_shader_.Reset();
    sharp_seam_pixel_shader_.Reset();
    tuned_pixel_shader_.Reset();
    tuned_rotated_pixel_shader_.Reset();
    tuned_seam_pixel_shader_.Reset();
    vertex_shader_.Reset();
    seam_vertex_shader_.Reset();
    seam_pixel_shader_.Reset();
    seam_cursor_pixel_shader_.Reset();
    pixel_shader_.Reset();
    rotated_pixel_shader_.Reset();
    cursor_pixel_shader_.Reset();
    input_layout_.Reset();
    vertex_buffer_.Reset();
    cursor_vertex_buffer_.Reset();
    constant_buffer_.Reset();
    rasterizer_.Reset();
    depth_state_.Reset();
    cursor_depth_state_.Reset();
    no_depth_state_.Reset();
    cursor_blend_state_.Reset();
    sampler_.Reset();
    screen_draws_.clear();
    panel_.reset();
    panel_opacity_ = 0.0f;
    zoom_screen_ = -1;
    zoom_factor_ = 1.0f;
    geometry_dirty_ = false;
    cursor_count_ = 0;
    cursor_batch_dirty_ = true;
    context_.Reset();
    device_.Reset();
}

void Renderer::upload_screen_constants(ScreenDraw& screen) {
    // The label texture is drawn upright; only a live capture is rotated (its
    // rotation is Identity whenever there is no live texture).
    const SurfaceUvTransform t = surface_uv_transform(screen.live_rotation);
    ScreenConstants constants{};
    for (int i = 0; i < 3; ++i) constants.color[i] = screen.color[i] * output_level_;
    constants.color[3] = screen.color[3];
    for (int i = 0; i < 3; ++i) {
        constants.surface_u[i] = t.row0[i];
        constants.surface_v[i] = t.row1[i];
    }
    constants.surface_u[3] = sharpness_;
    const TextureSize size = screen.live_texture ? screen.live_size : screen.label_size;
    constants.texture_size[0] = size.width;
    constants.texture_size[1] = size.height;
    if (screen.uploaded_constants &&
        std::memcmp(&*screen.uploaded_constants, &constants, sizeof(constants)) == 0) {
        return;
    }
    context_->UpdateSubresource(screen.constants.Get(), 0, nullptr, &constants, 0, 0);
    screen.uploaded_constants = constants;
}

bool Renderer::update_cursor_batch() {
    if (!cursor_batch_dirty_) return true;
    // validate_layout limits the workspace to eight screens. Keep the cursor
    // batch on the stack so a moving pointer does not allocate every frame.
    std::array<Vertex, 8 * 6> cursor_vertices;
    cursor_count_ = 0;
    for (size_t index = 0; index < screen_draws_.size(); ++index) {
        const ScreenDraw& screen = screen_draws_[index];
        if (!screen.cursor_visible || !screen.cursor_view || !screen.live_texture ||
            screen.desktop_width == 0 || screen.desktop_height == 0 ||
            screen.cursor_width == 0 || screen.cursor_height == 0) {
            continue;
        }
        const float left = static_cast<float>(screen.cursor_x) / screen.desktop_width;
        const float top = static_cast<float>(screen.cursor_y) / screen.desktop_height;
        const float right = static_cast<float>(screen.cursor_x + static_cast<int>(screen.cursor_width)) /
                            screen.desktop_width;
        const float bottom =
            static_cast<float>(screen.cursor_y + static_cast<int>(screen.cursor_height)) /
            screen.desktop_height;
        const float clipped_left = std::clamp(left, 0.0f, 1.0f);
        const float clipped_top = std::clamp(top, 0.0f, 1.0f);
        const float clipped_right = std::clamp(right, 0.0f, 1.0f);
        const float clipped_bottom = std::clamp(bottom, 0.0f, 1.0f);
        if (clipped_left >= clipped_right || clipped_top >= clipped_bottom) continue;

        const float cursor_u0 = (clipped_left - left) / (right - left);
        const float cursor_v0 = (clipped_top - top) / (bottom - top);
        const float cursor_u1 = (clipped_right - left) / (right - left);
        const float cursor_v1 = (clipped_bottom - top) / (bottom - top);
        const Vertex top_left = interpolate_cursor_vertex(screen.geometry, clipped_left, clipped_top,
                                                           cursor_u0, cursor_v0);
        const Vertex top_right = interpolate_cursor_vertex(screen.geometry, clipped_right, clipped_top,
                                                            cursor_u1, cursor_v0);
        const Vertex bottom_right = interpolate_cursor_vertex(
            screen.geometry, clipped_right, clipped_bottom, cursor_u1, cursor_v1);
        const Vertex bottom_left = interpolate_cursor_vertex(screen.geometry, clipped_left, clipped_bottom,
                                                              cursor_u0, cursor_v1);
        const size_t vertex_start = cursor_count_ * 6;
        cursor_vertices[vertex_start + 0] = bottom_left;
        cursor_vertices[vertex_start + 1] = bottom_right;
        cursor_vertices[vertex_start + 2] = top_right;
        cursor_vertices[vertex_start + 3] = bottom_left;
        cursor_vertices[vertex_start + 4] = top_right;
        cursor_vertices[vertex_start + 5] = top_left;
        cursor_screens_[cursor_count_++] = index;

        CursorConstants constants{};
        constants.u = static_cast<float>(screen.cursor_x) / screen.desktop_width;
        constants.v = static_cast<float>(screen.cursor_y) / screen.desktop_height;
        constants.width = static_cast<float>(screen.cursor_width) / screen.desktop_width;
        constants.height = static_cast<float>(screen.cursor_height) / screen.desktop_height;
        constants.mode = static_cast<uint32_t>(screen.cursor_mode);
        context_->UpdateSubresource(screen.cursor_constants.Get(), 0, nullptr, &constants, 0, 0);
    }
    if (cursor_count_ != 0) {
        D3D11_MAPPED_SUBRESOURCE mapped{};
        if (FAILED(context_->Map(cursor_vertex_buffer_.Get(), 0, D3D11_MAP_WRITE_DISCARD, 0,
                                 &mapped))) {
            return false;  // still dirty: no cursor this frame, retried on the next
        }
        std::memcpy(mapped.pData, cursor_vertices.data(), cursor_count_ * 6 * sizeof(Vertex));
        context_->Unmap(cursor_vertex_buffer_.Get(), 0);
    }
    cursor_batch_dirty_ = false;
    return true;
}

void Renderer::render(const Quat& head, float fov_horizontal_deg, float time_s) {
    (void)time_s;
    picture_changed_ = false;
    drawn_head_ = head;
    drawn_fov_ = fov_horizontal_deg;
    const float clear_color[4] = {0.02f * output_level_, 0.02f * output_level_,
                                  0.03f * output_level_, 1.0f};
    if (geometry_dirty_ && !upload_geometry()) picture_changed_ = true;  // draw again
    context_->ClearRenderTargetView(render_target_.Get(), clear_color);
    if (output_level_ <= 0.0f) return;
    if (depth_test_) {
        context_->ClearDepthStencilView(depth_view_.Get(), D3D11_CLEAR_DEPTH, 1.0f, 0);
    }

    ID3D11RenderTargetView* targets[] = {render_target_.Get()};
    context_->OMSetRenderTargets(1, targets, depth_view_.Get());
    context_->OMSetDepthStencilState(depth_test_ ? depth_state_.Get() : no_depth_state_.Get(), 0);

    D3D11_VIEWPORT viewport{};
    viewport.Width = static_cast<float>(width_);
    viewport.Height = static_cast<float>(height_);
    viewport.MaxDepth = 1.0f;
    context_->RSSetViewports(1, &viewport);
    context_->RSSetState(rasterizer_.Get());

    const UINT stride = sizeof(Vertex);
    const UINT offset = 0;
    ID3D11Buffer* buffers[] = {vertex_buffer_.Get()};
    context_->IASetVertexBuffers(0, 1, buffers, &stride, &offset);
    context_->IASetInputLayout(input_layout_.Get());
    ID3D11SamplerState* samplers[] = {sampler_.Get()};
    context_->PSSetSamplers(0, 1, samplers);
    ID3D11Buffer* cb_buffers[] = {constant_buffer_.Get()};
    context_->VSSetConstantBuffers(0, 1, cb_buffers);

    const float aspect = static_cast<float>(width_) / static_cast<float>(height_);
    const float fov_y =
        2.0f * std::atan(std::tan(fov_horizontal_deg * kPi / 360.0f) / aspect);
    const DirectX::XMMATRIX projection =
        DirectX::XMMatrixPerspectiveFovLH(fov_y, aspect, 0.05f, 200.0f);

    const DirectX::XMMATRIX view = camera_view_matrix(head, signs_);

    const DirectX::XMMATRIX view_projection = view * projection;
    DirectX::XMFLOAT4X4 matrix;
    DirectX::XMStoreFloat4x4(&matrix, DirectX::XMMatrixTranspose(view_projection));
    context_->UpdateSubresource(constant_buffer_.Get(), 0, nullptr, &matrix, 0, 0);
    DirectX::XMStoreFloat4x4(&matrix, view_projection);

    context_->IASetPrimitiveTopology(D3D11_PRIMITIVE_TOPOLOGY_TRIANGLELIST);
    ID3D11PixelShader* bound_shader = nullptr;
    const auto filter_shader = [&](const ComPtr<ID3D11PixelShader>& plain,
                                   const ComPtr<ID3D11PixelShader>& sharp,
                                   const ComPtr<ID3D11PixelShader>& tuned) {
        return sharpness_ == 0.0f ? plain.Get() : sharpness_ == 1.0f ? sharp.Get() : tuned.Get();
    };
    ID3D11PixelShader* const seam_shader =
        filter_shader(seam_pixel_shader_, sharp_seam_pixel_shader_, tuned_seam_pixel_shader_);
    ID3D11PixelShader* const upright_shader =
        filter_shader(pixel_shader_, sharp_pixel_shader_, tuned_pixel_shader_);
    ID3D11PixelShader* const rotated_shader = filter_shader(
        rotated_pixel_shader_, sharp_rotated_pixel_shader_, tuned_rotated_pixel_shader_);
    // on_top: the zoomed screen covers its neighbours, so no seam cuts it.
    const auto draw_screen = [&](ScreenDraw& screen, bool on_top) {
        screen.in_view = !outside_view(screen.geometry, matrix);
        if (!screen.in_view) return;
        upload_screen_constants(screen);
        const bool seam = screen.seam_planes && !on_top;
        ID3D11PixelShader* shader =
            seam                                                ? seam_shader
            : screen.live_rotation == DesktopRotation::Identity ? upright_shader
                                                                : rotated_shader;
        if (shader != bound_shader) {
            context_->VSSetShader(seam ? seam_vertex_shader_.Get() : vertex_shader_.Get(), nullptr,
                                  0);
            context_->PSSetShader(shader, nullptr, 0);
            bound_shader = shader;
        }
        ID3D11ShaderResourceView* texture[] = {
            screen.live_texture ? screen.live_texture.Get() : screen.label_texture.Get()};
        context_->PSSetShaderResources(0, 1, texture);
        ID3D11Buffer* constants[] = {screen.constants.Get(), screen.seam_planes.Get()};
        context_->PSSetConstantBuffers(2, 2, constants);
        context_->Draw(6, screen.vertex_start);
    };
    const bool cursors_ready = update_cursor_batch();
    if (!cursors_ready) picture_changed_ = true;  // the cursor is missing: draw again
    const float blend_factor[4] = {};
    // The cursors of the zoomed screen, or those of all the others.
    const auto draw_cursors = [&](bool zoomed) {
        if (!cursors_ready || cursor_count_ == 0) return;
        ID3D11Buffer* cursor_buffers[] = {cursor_vertex_buffer_.Get()};
        context_->IASetVertexBuffers(0, 1, cursor_buffers, &stride, &offset);
        if (depth_test_ && !zoomed) context_->OMSetDepthStencilState(cursor_depth_state_.Get(), 0);
        context_->OMSetBlendState(cursor_blend_state_.Get(), blend_factor, 0xFFFFFFFFu);
        for (size_t cursor_index = 0; cursor_index < cursor_count_; ++cursor_index) {
            const size_t index = cursor_screens_[cursor_index];
            const ScreenDraw& screen = screen_draws_[index];
            if (!screen.in_view || (static_cast<int>(index) == zoom_screen_) != zoomed) continue;
            // The screen's own draw uploaded its colour and rotation.
            const bool seam = screen.cursor_seam_planes && !zoomed;
            context_->VSSetShader(seam ? seam_vertex_shader_.Get() : vertex_shader_.Get(), nullptr, 0);
            context_->PSSetShader(
                seam ? seam_cursor_pixel_shader_.Get() : cursor_pixel_shader_.Get(), nullptr, 0);
            ID3D11Buffer* constants[] = {screen.cursor_constants.Get(), screen.constants.Get(),
                                         screen.cursor_seam_planes.Get()};
            context_->PSSetConstantBuffers(1, 3, constants);
            ID3D11ShaderResourceView* textures[] = {screen.cursor_view.Get(),
                                                    screen.live_texture.Get()};
            context_->PSSetShaderResources(0, 2, textures);
            context_->Draw(6, static_cast<UINT>(cursor_index * 6));
        }
        ID3D11ShaderResourceView* unbound[] = {nullptr, nullptr};
        context_->PSSetShaderResources(0, 2, unbound);
        context_->OMSetBlendState(nullptr, blend_factor, 0xFFFFFFFFu);
    };

    for (const size_t index : draw_order_) {
        if (static_cast<int>(index) != zoom_screen_) draw_screen(screen_draws_[index], false);
    }
    if (zoom_screen_ < 0) {
        draw_cursors(false);
        if (panel_opacity_ > 0.0f) draw_panel();
        return;
    }
    // Last and without a depth test: in front of everything drawn so far. It
    // only grows around its own centre, so it also covers the seam its
    // neighbours leave to it.
    context_->OMSetDepthStencilState(no_depth_state_.Get(), 0);
    context_->IASetVertexBuffers(0, 1, buffers, &stride, &offset);
    bound_shader = nullptr;
    draw_screen(screen_draws_[static_cast<size_t>(zoom_screen_)], true);
    // A pointer that moves on to a neighbour stays visible in front of the
    // zoomed screen, or the mouse would be gone for up to 40% of that screen.
    draw_cursors(false);
    context_->OMSetDepthStencilState(no_depth_state_.Get(), 0);
    draw_cursors(true);
    if (panel_opacity_ > 0.0f) draw_panel();
}

void Renderer::draw_panel() {
    if (!panel_) return;
    const float color[3] = {panel_color_[0] * output_level_, panel_color_[1] * output_level_,
                            panel_color_[2] * output_level_};
    panel_->draw(context_.Get(), width_, height_, color, panel_opacity_);
}

void Renderer::wait_for_frame() {
    if (!frame_slot_free_) {
        if (frame_latency_waitable_ != nullptr) {
            frame_slot_free_ =
                WaitForSingleObjectEx(frame_latency_waitable_, 1000, FALSE) == WAIT_OBJECT_0;
        } else {
            frame_slot_free_ = true;
        }
        return;
    }
    const auto before = std::chrono::steady_clock::now();
    if (output_ && SUCCEEDED(output_->WaitForVBlank())) {
        // A display that is switched off can return at once: draw every frame
        // again rather than spin.
        const bool early =
            std::chrono::steady_clock::now() - before < std::chrono::microseconds(300);
        early_vblanks_ = early ? early_vblanks_ + 1 : 0;
        if (early_vblanks_ < 8) return;
    }
    output_.Reset();
    early_vblanks_ = 0;
}

void Renderer::refresh_output() {
    output_.Reset();
    if (swapchain_ && FAILED(swapchain_->GetContainingOutput(&output_))) output_.Reset();
}

bool Renderer::picture_changes(const Quat& head, float fov_horizontal_deg) const {
    if (picture_changed_ || fov_horizontal_deg != drawn_fov_ || width_ == 0) return true;
    constexpr float kInvisiblePixels = 0.1f;
    const float moved_deg = quat_angle_deg(quat_multiply(quat_conjugate(drawn_head_), head));
    return !(moved_deg < kInvisiblePixels * fov_horizontal_deg / static_cast<float>(width_));
}

bool Renderer::present() {
    if (!swapchain_) {
        return false;
    }
    frame_slot_free_ = false;
    return SUCCEEDED(swapchain_->Present(1, 0));
}

}  // namespace gt
