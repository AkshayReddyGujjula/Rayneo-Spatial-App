#pragma once

// Retained frame: repaints only the parts of the window that changed.
//
// The UI is immediate mode: every paint walks the whole page. Walking it is
// cheap; rasterising 5 megapixels is not. A Canvas with a DisplayList records
// its draw calls instead of executing them, and RetainedFrame compares the
// list with the previous frame's. No difference means nothing is drawn at
// all; otherwise the calls that touch the changed rectangles are replayed,
// clipped to them, over the bitmap that still holds the previous frame.
//
// Why the pixels are the same as a full repaint: a pixel outside every
// changed call's bounds is covered by exactly the same calls in the same
// order as before, and a pixel inside is redrawn by every call that covers
// it. ui_snapshot compares the two byte for byte over all pages.

#include "app_shell/ui_theme.h"

#include <windows.h>

#include <cstddef>
#include <cstdint>
#include <string>
#include <vector>

namespace gt::ui {

struct DrawOp {
    enum class Kind : uint8_t {
        Fill,
        FillRound,
        OutlineRound,
        FillCircle,
        Ring,
        Line,
        Polyline,
        FillPolygon,
        Arc,
        Shadow,
        Text,
    };
    Kind kind = Kind::Fill;
    RECT clip{};    // effective clip when the call was made
    RECT bounds{};  // every pixel the call may touch (conservative, clipped)
    RECT rect{};
    float f[5] = {};
    int i[2] = {};
    COLORREF color = 0;
    int alpha = 255;
    HFONT font = nullptr;
    UINT format = 0;
    std::wstring text;
    std::vector<POINT> points;
};

class DisplayList {
public:
    void begin(const RECT& client);
    // The next call, with the current clip filled in and its other fields
    // reset. Storage is reused from frame to frame.
    DrawOp& add(DrawOp::Kind kind, const RECT& bounds);
    void push_clip(const RECT& rect);
    void pop_clip();
    size_t size() const { return count_; }
    const DrawOp& operator[](size_t index) const { return ops_[index]; }

private:
    std::vector<DrawOp> ops_;
    size_t count_ = 0;
    std::vector<RECT> clips_;
};

class RetainedFrame {
public:
    // The list to record the next frame into (pass it to Canvas).
    DisplayList& begin(const RECT& client);
    // Draws the difference to the frame dc's bitmap holds and returns the
    // rectangles that changed (empty: nothing was drawn).
    const std::vector<RECT>& present(HDC dc, const Theme& theme, UINT dpi);
    // The bitmap no longer holds the last presented frame (new bitmap, new
    // fonts, something else was drawn over it): the next present draws all.
    void invalidate() { valid_ = false; }

private:
    DisplayList current_;
    DisplayList previous_;
    std::vector<RECT> dirty_;
    RECT client_{};
    bool valid_ = false;
};

}  // namespace gt::ui
