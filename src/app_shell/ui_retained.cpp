#include "app_shell/ui_retained.h"

#include "app_shell/ui_widgets.h"

#include <algorithm>
#include <cstring>
#include <utility>

namespace gt::ui {
namespace {

// More separate rectangles than this are merged: each one is a replay pass.
constexpr size_t kMaxDirtyRects = 6;
// How far the comparison looks for a matching call after a difference.
constexpr size_t kResyncWindow = 96;

bool same_rect(const RECT& a, const RECT& b) {
    return a.left == b.left && a.top == b.top && a.right == b.right && a.bottom == b.bottom;
}

bool same_op(const DrawOp& a, const DrawOp& b) {
    return a.kind == b.kind && a.color == b.color && a.alpha == b.alpha && a.font == b.font &&
           a.format == b.format && same_rect(a.rect, b.rect) && same_rect(a.clip, b.clip) &&
           std::equal(std::begin(a.f), std::end(a.f), std::begin(b.f)) &&
           std::equal(std::begin(a.i), std::end(a.i), std::begin(b.i)) && a.text == b.text &&
           std::equal(a.points.begin(), a.points.end(), b.points.begin(), b.points.end(),
                      [](const POINT& p, const POINT& q) { return p.x == q.x && p.y == q.y; });
}

int64_t area(const RECT& r) {
    return static_cast<int64_t>(r.right - r.left) * static_cast<int64_t>(r.bottom - r.top);
}

void add_dirty(std::vector<RECT>& dirty, RECT rect) {
    if (IsRectEmpty(&rect)) {
        return;
    }
    // Keep the rectangles disjoint: no pixel is replayed twice.
    for (size_t i = 0; i < dirty.size();) {
        RECT overlap{};
        if (IntersectRect(&overlap, &dirty[i], &rect)) {
            RECT joined{};
            UnionRect(&joined, &dirty[i], &rect);
            rect = joined;
            dirty.erase(dirty.begin() + static_cast<std::ptrdiff_t>(i));
            i = 0;
        } else {
            ++i;
        }
    }
    if (dirty.size() < kMaxDirtyRects) {
        dirty.push_back(rect);
        return;
    }
    size_t best = 0;
    int64_t best_growth = INT64_MAX;
    for (size_t i = 0; i < dirty.size(); ++i) {
        RECT joined{};
        UnionRect(&joined, &dirty[i], &rect);
        const int64_t growth = area(joined) - area(dirty[i]);
        if (growth < best_growth) {
            best_growth = growth;
            best = i;
        }
    }
    RECT joined{};
    UnionRect(&joined, &dirty[best], &rect);
    dirty.erase(dirty.begin() + static_cast<std::ptrdiff_t>(best));
    add_dirty(dirty, joined);  // may now overlap another one
}

// Marks every call that is not part of an order-preserving match between the
// two frames. Any such match is correct; a longer one repaints less.
void diff(const DisplayList& before, const DisplayList& after, std::vector<RECT>& dirty) {
    size_t a = 0;
    size_t b = 0;
    while (a < before.size() && b < after.size()) {
        if (same_op(before[a], after[b])) {
            ++a;
            ++b;
            continue;
        }
        // The nearest pair that matches again, by calls skipped in total.
        size_t skip_a = 0;
        size_t skip_b = 0;
        bool found = false;
        for (size_t total = 1; total <= kResyncWindow && !found; ++total) {
            // A changed call (one skipped on each side) is the common case.
            for (size_t step = 0; step <= total && !found; ++step) {
                const size_t half = total / 2;
                const size_t sa = step % 2 == 0 ? half + step / 2 : half - std::min(half, step / 2 + 1);
                if (sa > total) {
                    continue;
                }
                const size_t sb = total - sa;
                if (a + sa < before.size() && b + sb < after.size() && same_op(before[a + sa], after[b + sb])) {
                    skip_a = sa;
                    skip_b = sb;
                    found = true;
                }
            }
        }
        if (!found) {
            skip_a = std::min<size_t>(kResyncWindow, before.size() - a);
            skip_b = std::min<size_t>(kResyncWindow, after.size() - b);
        }
        for (size_t k = 0; k < skip_a; ++k) {
            add_dirty(dirty, before[a + k].bounds);
        }
        for (size_t k = 0; k < skip_b; ++k) {
            add_dirty(dirty, after[b + k].bounds);
        }
        a += skip_a;
        b += skip_b;
    }
    for (; a < before.size(); ++a) {
        add_dirty(dirty, before[a].bounds);
    }
    for (; b < after.size(); ++b) {
        add_dirty(dirty, after[b].bounds);
    }
}

void execute(const Canvas& canvas, const DrawOp& op) {
    switch (op.kind) {
        case DrawOp::Kind::Fill:
            canvas.fill(op.rect, op.color);
            break;
        case DrawOp::Kind::FillRound:
            canvas.fill_round(op.rect, op.i[0], op.color, op.alpha);
            break;
        case DrawOp::Kind::OutlineRound:
            canvas.outline_round(op.rect, op.i[0], op.f[0], op.color, op.alpha);
            break;
        case DrawOp::Kind::FillCircle:
            canvas.fill_circle(op.i[0], op.i[1], op.f[0], op.color, op.alpha);
            break;
        case DrawOp::Kind::Ring:
            canvas.ring(op.i[0], op.i[1], op.f[0], op.f[1], op.color, op.alpha);
            break;
        case DrawOp::Kind::Line:
            canvas.line(op.f[0], op.f[1], op.f[2], op.f[3], op.f[4], op.color, op.alpha);
            break;
        case DrawOp::Kind::Polyline:
            canvas.polyline(op.points.data(), static_cast<int>(op.points.size()), op.f[0], op.color);
            break;
        case DrawOp::Kind::FillPolygon:
            canvas.fill_polygon(op.points.data(), static_cast<int>(op.points.size()), op.color, op.alpha);
            break;
        case DrawOp::Kind::Arc:
            canvas.arc(op.i[0], op.i[1], op.f[0], op.f[1], op.f[2], op.f[3], op.color);
            break;
        case DrawOp::Kind::Shadow:
            canvas.shadow(op.rect, op.i[0], op.i[1]);
            break;
        case DrawOp::Kind::Text:
            canvas.text(op.font, op.color, op.rect, op.text, op.format);
            break;
    }
}

void replay(HDC dc, const DisplayList& list, const RECT& client, const RECT& dirty, const Theme& theme, UINT dpi) {
    const Canvas canvas(dc, client, theme, dpi);
    const int saved = SaveDC(dc);
    IntersectClipRect(dc, dirty.left, dirty.top, dirty.right, dirty.bottom);
    RECT active = dirty;  // clip currently set on dc
    int inner = 0;
    for (size_t index = 0; index < list.size(); ++index) {
        const DrawOp& op = list[index];
        RECT touched{};
        if (!IntersectRect(&touched, &op.bounds, &dirty)) {
            continue;
        }
        RECT wanted{};
        IntersectRect(&wanted, &op.clip, &dirty);
        if (!same_rect(wanted, active)) {
            if (inner != 0) {
                RestoreDC(dc, inner);
                inner = 0;
            }
            if (!same_rect(wanted, dirty)) {
                inner = SaveDC(dc);
                IntersectClipRect(dc, wanted.left, wanted.top, wanted.right, wanted.bottom);
            }
            active = wanted;
        }
        execute(canvas, op);
    }
    RestoreDC(dc, saved);
}

}  // namespace

void DisplayList::begin(const RECT& client) {
    count_ = 0;
    clips_.assign(1, client);
}

DrawOp& DisplayList::add(DrawOp::Kind kind, const RECT& bounds) {
    if (count_ == ops_.size()) {
        ops_.emplace_back();
    }
    DrawOp& op = ops_[count_++];
    op.kind = kind;
    op.clip = clips_.back();
    IntersectRect(&op.bounds, &bounds, &op.clip);
    op.rect = RECT{};
    std::fill(std::begin(op.f), std::end(op.f), 0.0f);
    std::fill(std::begin(op.i), std::end(op.i), 0);
    op.color = 0;
    op.alpha = 255;
    op.font = nullptr;
    op.format = 0;
    op.text.clear();
    op.points.clear();
    return op;
}

void DisplayList::push_clip(const RECT& rect) {
    RECT clipped{};
    IntersectRect(&clipped, &clips_.back(), &rect);
    clips_.push_back(clipped);
}

void DisplayList::pop_clip() {
    if (clips_.size() > 1) {
        clips_.pop_back();
    }
}

DisplayList& RetainedFrame::begin(const RECT& client) {
    if (!same_rect(client, client_)) {
        client_ = client;
        valid_ = false;
    }
    current_.begin(client);
    return current_;
}

const std::vector<RECT>& RetainedFrame::present(HDC dc, const Theme& theme, UINT dpi) {
    dirty_.clear();
    if (valid_) {
        diff(previous_, current_, dirty_);
    } else {
        add_dirty(dirty_, client_);
    }
    for (const RECT& rect : dirty_) {
        replay(dc, current_, client_, rect, theme, dpi);
    }
    std::swap(previous_, current_);
    valid_ = true;
    return dirty_;
}

}  // namespace gt::ui
