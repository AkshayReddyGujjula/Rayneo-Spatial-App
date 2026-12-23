#pragma once

// Decides which parts of a new desktop surface must be copied into the
// capture texture. Free of Windows/DXGI so gpu_selftest can fuzz it.
//
// The surface DXGI hands out is always the complete desktop image, and the
// capture texture already holds the previous one, so copying the changed
// rectangles (dirty rects plus the destinations of the move rects) gives the
// same pixels as copying everything. A rectangle may therefore always grow:
// copying more than needed is never wrong. Anything doubtful becomes a full
// copy.

#include "capture/capture_surface_state.h"

#include <array>
#include <cstddef>
#include <cstdint>

namespace gt {

class FrameCopyPlan {
public:
    static constexpr size_t kMaxRects = 32;
    // Two rects become one when their bounding box adds no more than this many
    // unchanged pixels (16 KiB): cheaper than another copy command.
    static constexpr int64_t kMergeSlackPixels = 64 * 64;

    FrameCopyPlan(uint32_t width, uint32_t height)
        : width_(static_cast<long>(width)), height_(static_cast<long>(height)) {}

    // Empty rects are ignored. A rect outside the surface means that the
    // metadata does not describe this surface: copy everything.
    void add(CaptureRect rect) {
        if (full_ || rect.right == rect.left || rect.bottom == rect.top) return;
        if (rect.left < 0 || rect.top < 0 || rect.right < rect.left || rect.bottom < rect.top ||
            rect.right > width_ || rect.bottom > height_) {
            full_ = true;
            return;
        }
        // Absorb every rect that merges without much waste; the grown rect may
        // reach further ones, so start again after each merge.
        for (size_t i = 0; i < count_;) {
            const CaptureRect box = bounds(rects_[i], rect);
            if (area(box) <= area(rects_[i]) + area(rect) + kMergeSlackPixels) {
                rect = box;
                rects_[i] = rects_[--count_];
                i = 0;
            } else {
                ++i;
            }
        }
        if (count_ == kMaxRects) {
            // Too many separate areas: join the pair that wastes least.
            size_t best = 0;
            int64_t best_waste = INT64_MAX;
            for (size_t i = 0; i < count_; ++i) {
                const int64_t waste = area(bounds(rects_[i], rect)) - area(rects_[i]) - area(rect);
                if (waste < best_waste) {
                    best_waste = waste;
                    best = i;
                }
            }
            rects_[best] = bounds(rects_[best], rect);
            return;
        }
        rects_[count_++] = rect;
    }

    void require_full_copy() { full_ = true; }

    // One whole-surface copy is a single command that also keeps the driver's
    // compression state simple, so it wins once most of the surface changed.
    bool full_copy() const { return full_ || pixels() * 4 >= area({0, 0, width_, height_}) * 3; }
    size_t size() const { return count_; }
    const CaptureRect& operator[](size_t index) const { return rects_[index]; }
    int64_t pixels() const {
        int64_t total = 0;
        for (size_t i = 0; i < count_; ++i) total += area(rects_[i]);
        return total;
    }

private:
    static int64_t area(const CaptureRect& r) {
        return static_cast<int64_t>(r.right - r.left) * (r.bottom - r.top);
    }
    static CaptureRect bounds(const CaptureRect& a, const CaptureRect& b) {
        return {a.left < b.left ? a.left : b.left, a.top < b.top ? a.top : b.top,
                a.right > b.right ? a.right : b.right, a.bottom > b.bottom ? a.bottom : b.bottom};
    }

    long width_;
    long height_;
    bool full_ = false;
    size_t count_ = 0;
    std::array<CaptureRect, kMaxRects> rects_{};
};

}  // namespace gt
