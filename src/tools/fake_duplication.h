#pragma once

// A desktop that exists only in memory, handed to the real capture code
// through DesktopDuplicator::initialize_for_test. Used by gpu_selftest (checks
// pixels) and perf_bench (counts work); needs no display and no DXGI output.

#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <windows.h>

#include <d3d11.h>
#include <dxgi1_2.h>
#include <wrl/client.h>

#include <algorithm>
#include <cstdint>
#include <cstring>
#include <vector>

namespace gt::fake {

struct PointerState {
    bool visible = true;
    LONG x = 0;
    LONG y = 0;
};

// The "operating system" side. Changes accumulate until the capture code
// acquires a frame, exactly like polls that come less often than updates.
class Desktop {
public:
    ID3D11Device* device = nullptr;
    ID3D11DeviceContext* context = nullptr;
    UINT width = 0;
    UINT height = 0;
    DXGI_MODE_ROTATION rotation = DXGI_MODE_ROTATION_IDENTITY;

    // Current desktop image in surface (scan-out) orientation. Empty when
    // upload_pixels is off (benchmark: the content does not matter).
    std::vector<uint32_t> pixels;
    bool upload_pixels = true;

    // Update pending for the next AcquireNextFrame.
    bool image_pending = false;
    bool pointer_pending = false;
    std::vector<RECT> dirty;
    std::vector<DXGI_OUTDUPL_MOVE_RECT> moves;
    UINT accumulated = 0;
    PointerState pointer;
    DXGI_OUTDUPL_POINTER_SHAPE_INFO shape{};
    std::vector<uint8_t> shape_pixels;
    bool shape_pending = false;

    // Faults, consumed by the next frame (or call) they apply to.
    bool access_lost = false;           // until the next duplication
    bool lose_on_release = false;
    bool fail_acquire = false;
    bool fail_shape = false;
    bool fail_dirty_rects = false;
    bool fail_move_rects = false;
    bool omit_metadata = false;
    bool omit_present_time = false;     // changed image, reported as pointer-only
    bool masked = false;                // sticky
    bool first_frame_pointer_only = false;

    // What the last acquired frame showed.
    std::vector<uint32_t> acquired_pixels;
    int live_duplications = 0;
    int held_frames = 0;
    uint64_t frames_acquired = 0;

    void resize(UINT new_width, UINT new_height, DXGI_MODE_ROTATION new_rotation) {
        width = new_width;
        height = new_height;
        rotation = new_rotation;
        surface.Reset();
        dirty.clear();
        moves.clear();
        access_lost = true;
    }

    // A new surface size without DXGI_ERROR_ACCESS_LOST.
    void resize_quietly(UINT new_width, UINT new_height) {
        resize(new_width, new_height, rotation);
        access_lost = false;
    }

    bool ensure_surface() {
        if (surface) return true;
        D3D11_TEXTURE2D_DESC desc{};
        desc.Width = width;
        desc.Height = height;
        desc.MipLevels = 1;
        desc.ArraySize = 1;
        desc.Format = DXGI_FORMAT_B8G8R8A8_UNORM;
        desc.SampleDesc.Count = 1;
        desc.Usage = D3D11_USAGE_DEFAULT;
        desc.BindFlags = D3D11_BIND_RENDER_TARGET | D3D11_BIND_SHADER_RESOURCE;
        return SUCCEEDED(device->CreateTexture2D(&desc, nullptr, &surface));
    }

    Microsoft::WRL::ComPtr<ID3D11Texture2D> surface;
};

class Duplication final : public IDXGIOutputDuplication {
public:
    static HRESULT create(Desktop& desktop, IDXGIOutputDuplication** out) {
        if (desktop.live_duplications != 0) return DXGI_ERROR_NOT_CURRENTLY_AVAILABLE;
        *out = new Duplication(desktop);
        return S_OK;
    }

    HRESULT STDMETHODCALLTYPE QueryInterface(REFIID iid, void** object) override {
        if (object == nullptr) return E_POINTER;
        if (iid == __uuidof(IUnknown) || iid == __uuidof(IDXGIObject) ||
            iid == __uuidof(IDXGIOutputDuplication)) {
            *object = static_cast<IDXGIOutputDuplication*>(this);
            AddRef();
            return S_OK;
        }
        *object = nullptr;
        return E_NOINTERFACE;
    }
    ULONG STDMETHODCALLTYPE AddRef() override { return ++references_; }
    ULONG STDMETHODCALLTYPE Release() override {
        const ULONG left = --references_;
        if (left == 0) delete this;
        return left;
    }

    HRESULT STDMETHODCALLTYPE SetPrivateData(REFGUID, UINT, const void*) override {
        return E_NOTIMPL;
    }
    HRESULT STDMETHODCALLTYPE SetPrivateDataInterface(REFGUID, const IUnknown*) override {
        return E_NOTIMPL;
    }
    HRESULT STDMETHODCALLTYPE GetPrivateData(REFGUID, UINT*, void*) override { return E_NOTIMPL; }
    HRESULT STDMETHODCALLTYPE GetParent(REFIID, void**) override { return E_NOTIMPL; }

    void STDMETHODCALLTYPE GetDesc(DXGI_OUTDUPL_DESC* desc) override {
        *desc = DXGI_OUTDUPL_DESC{};
        desc->ModeDesc.Width = desktop_.width;
        desc->ModeDesc.Height = desktop_.height;
        desc->ModeDesc.Format = DXGI_FORMAT_B8G8R8A8_UNORM;
        desc->Rotation = desktop_.rotation;
    }

    HRESULT STDMETHODCALLTYPE AcquireNextFrame(UINT, DXGI_OUTDUPL_FRAME_INFO* info,
                                               IDXGIResource** resource) override {
        if (held_) return DXGI_ERROR_INVALID_CALL;
        if (desktop_.access_lost) return DXGI_ERROR_ACCESS_LOST;
        if (desktop_.fail_acquire) {
            desktop_.fail_acquire = false;
            return E_FAIL;
        }
        if (!first_ && !desktop_.image_pending && !desktop_.pointer_pending) {
            return DXGI_ERROR_WAIT_TIMEOUT;
        }
        if (!desktop_.ensure_surface()) return E_OUTOFMEMORY;
        *info = DXGI_OUTDUPL_FRAME_INFO{};
        const bool image = desktop_.image_pending || first_;
        // The real surface is complete on every frame, pointer-only or not.
        if (desktop_.upload_pixels) {
            desktop_.context->UpdateSubresource(desktop_.surface.Get(), 0, nullptr,
                                                desktop_.pixels.data(), desktop_.width * 4, 0);
        }
        desktop_.acquired_pixels = desktop_.pixels;
        dirty_.clear();
        moves_.clear();
        if (first_) {
            dirty_.push_back(RECT{0, 0, static_cast<LONG>(desktop_.width),
                                  static_cast<LONG>(desktop_.height)});
        } else {
            dirty_.swap(desktop_.dirty);
            moves_.swap(desktop_.moves);
        }
        const bool hide_present =
            desktop_.omit_present_time || (first_ && desktop_.first_frame_pointer_only);
        if (image && !hide_present) {
            info->LastPresentTime.QuadPart = ++clock_;
            info->AccumulatedFrames = (std::max)(desktop_.accumulated, 1u);
        }
        if (image && !desktop_.omit_metadata) {
            info->TotalMetadataBufferSize =
                static_cast<UINT>(dirty_.size() * sizeof(RECT) +
                                  moves_.size() * sizeof(DXGI_OUTDUPL_MOVE_RECT));
        }
        info->ProtectedContentMaskedOut = desktop_.masked;
        if (desktop_.pointer_pending || first_) {
            info->LastMouseUpdateTime.QuadPart = ++clock_;
            info->PointerPosition.Visible = desktop_.pointer.visible;
            info->PointerPosition.Position = {desktop_.pointer.x, desktop_.pointer.y};
        }
        if (desktop_.shape_pending) {
            info->PointerShapeBufferSize = static_cast<UINT>(desktop_.shape_pixels.size());
        }
        desktop_.image_pending = false;
        desktop_.pointer_pending = false;
        desktop_.shape_pending = false;
        desktop_.omit_metadata = false;
        desktop_.omit_present_time = false;
        desktop_.first_frame_pointer_only = false;
        desktop_.accumulated = 0;
        desktop_.dirty.clear();
        desktop_.moves.clear();
        first_ = false;
        held_ = true;
        ++desktop_.held_frames;
        ++desktop_.frames_acquired;
        return desktop_.surface->QueryInterface(IID_PPV_ARGS(resource));
    }

    HRESULT STDMETHODCALLTYPE GetFrameDirtyRects(UINT size, RECT* rects, UINT* required) override {
        if (!held_) return DXGI_ERROR_INVALID_CALL;
        if (desktop_.fail_dirty_rects) {
            desktop_.fail_dirty_rects = false;
            return E_FAIL;
        }
        return copy_out(dirty_, size, rects, required);
    }
    HRESULT STDMETHODCALLTYPE GetFrameMoveRects(UINT size, DXGI_OUTDUPL_MOVE_RECT* rects,
                                                UINT* required) override {
        if (!held_) return DXGI_ERROR_INVALID_CALL;
        if (desktop_.fail_move_rects) {
            desktop_.fail_move_rects = false;
            return E_FAIL;
        }
        return copy_out(moves_, size, rects, required);
    }
    HRESULT STDMETHODCALLTYPE GetFramePointerShape(UINT size, void* buffer, UINT* required,
                                                   DXGI_OUTDUPL_POINTER_SHAPE_INFO* info) override {
        if (!held_) return DXGI_ERROR_INVALID_CALL;
        if (desktop_.fail_shape) {
            desktop_.fail_shape = false;
            return E_FAIL;
        }
        *info = desktop_.shape;
        return copy_out(desktop_.shape_pixels, size, static_cast<uint8_t*>(buffer), required);
    }
    HRESULT STDMETHODCALLTYPE MapDesktopSurface(DXGI_MAPPED_RECT*) override {
        return DXGI_ERROR_UNSUPPORTED;
    }
    HRESULT STDMETHODCALLTYPE UnMapDesktopSurface() override { return DXGI_ERROR_INVALID_CALL; }

    HRESULT STDMETHODCALLTYPE ReleaseFrame() override {
        if (!held_) return DXGI_ERROR_INVALID_CALL;
        held_ = false;
        --desktop_.held_frames;
        // The surface is not ours to read after this: make a late read visible.
        if (desktop_.upload_pixels && desktop_.surface) {
            garbage_.assign(static_cast<size_t>(desktop_.width) * desktop_.height, 0xDEADBEEFu);
            desktop_.context->UpdateSubresource(desktop_.surface.Get(), 0, nullptr,
                                                garbage_.data(), desktop_.width * 4, 0);
        }
        if (desktop_.lose_on_release || desktop_.access_lost) {
            desktop_.lose_on_release = false;
            desktop_.access_lost = true;
            return DXGI_ERROR_ACCESS_LOST;
        }
        return S_OK;
    }

private:
    explicit Duplication(Desktop& desktop) : desktop_(desktop) {
        ++desktop_.live_duplications;
        desktop_.access_lost = false;
        desktop_.lose_on_release = false;
    }
    ~Duplication() {
        --desktop_.live_duplications;
        if (held_) --desktop_.held_frames;
    }

    template <typename T>
    static HRESULT copy_out(const std::vector<T>& source, UINT size, T* target, UINT* required) {
        const UINT bytes = static_cast<UINT>(source.size() * sizeof(T));
        *required = bytes;
        if (bytes > size) return DXGI_ERROR_MORE_DATA;
        if (bytes != 0) std::memcpy(target, source.data(), bytes);
        return S_OK;
    }

    Desktop& desktop_;
    ULONG references_ = 1;
    bool first_ = true;
    bool held_ = false;
    LONGLONG clock_ = 0;
    std::vector<RECT> dirty_;
    std::vector<DXGI_OUTDUPL_MOVE_RECT> moves_;
    std::vector<uint32_t> garbage_;
};

}  // namespace gt::fake
