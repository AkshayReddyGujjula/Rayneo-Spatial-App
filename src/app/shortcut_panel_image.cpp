#include "app/shortcut_panel_image.h"

#include "app_shell/ui_theme.h"

#include <algorithm>
#include <cmath>
#include <memory>
#include <string_view>

#include <objidl.h>

namespace Gdiplus {
using std::max;
using std::min;
}  // namespace Gdiplus

#include <gdiplus.h>

namespace gt {
namespace {

using Gdiplus::REAL;

constexpr wchar_t kTitle[] = L"Keyboard shortcuts";
constexpr wchar_t kHint[] = L"Let go to close";
constexpr wchar_t kRefusedNote[] = L"used by another app";

class GdiplusUse {
public:
    GdiplusUse() {
        const Gdiplus::GdiplusStartupInput input;
        ok_ = Gdiplus::GdiplusStartup(&token_, &input, nullptr) == Gdiplus::Ok;
    }
    ~GdiplusUse() {
        if (ok_) Gdiplus::GdiplusShutdown(token_);
    }
    GdiplusUse(const GdiplusUse&) = delete;
    GdiplusUse& operator=(const GdiplusUse&) = delete;
    bool ok() const { return ok_; }

private:
    ULONG_PTR token_ = 0;
    bool ok_ = false;
};

Gdiplus::Color opaque(COLORREF color) {
    return Gdiplus::Color(255, GetRValue(color), GetGValue(color), GetBValue(color));
}

struct TypeFace {
    TypeFace(const wchar_t* name, const wchar_t* fallback, int fallback_style, REAL pixels)
        : family(name), size(pixels) {
        int style = Gdiplus::FontStyleRegular;
        const Gdiplus::FontFamily* chosen = &family;
        if (!family.IsAvailable()) {
            other = std::make_unique<Gdiplus::FontFamily>(fallback);
            style = fallback_style;
            chosen = other->IsAvailable() ? other.get() : Gdiplus::FontFamily::GenericSansSerif();
        }
        font = std::make_unique<Gdiplus::Font>(chosen, size, style, Gdiplus::UnitPixel);
        ascent = size * static_cast<REAL>(chosen->GetCellAscent(style)) /
                 static_cast<REAL>(std::max<UINT16>(chosen->GetEmHeight(style), 1));
    }
    Gdiplus::FontFamily family;
    std::unique_ptr<Gdiplus::FontFamily> other;
    std::unique_ptr<Gdiplus::Font> font;
    REAL size;
    REAL ascent;
};

class Painter {
public:
    explicit Painter(Gdiplus::Bitmap& bitmap)
        : graphics_(&bitmap), format_(Gdiplus::StringFormat::GenericTypographic()) {
        graphics_.SetSmoothingMode(Gdiplus::SmoothingModeAntiAlias);
        graphics_.SetPixelOffsetMode(Gdiplus::PixelOffsetModeHalf);
        // Grey antialiasing: ClearType's colour fringes assume a fixed background.
        graphics_.SetTextRenderingHint(Gdiplus::TextRenderingHintAntiAliasGridFit);
        format_.SetFormatFlags(Gdiplus::StringFormatFlagsNoWrap | Gdiplus::StringFormatFlagsNoClip);
    }

    REAL width(std::wstring_view text, const TypeFace& face) const {
        Gdiplus::RectF bounds;
        graphics_.MeasureString(text.data(), static_cast<INT>(text.size()), face.font.get(),
                                Gdiplus::PointF(0, 0), &format_, &bounds);
        return bounds.Width;
    }

    // middle_y: the middle of the capital letters, so that every size of text
    // in a row stands level.
    void text(std::wstring_view text, const TypeFace& face, REAL x, REAL middle_y, COLORREF color) {
        constexpr REAL kHalfCapHeight = 0.35f;  // of the font size, Segoe UI
        const REAL baseline = std::round(middle_y + kHalfCapHeight * face.size);
        const Gdiplus::SolidBrush brush(opaque(color));
        graphics_.DrawString(text.data(), static_cast<INT>(text.size()), face.font.get(),
                             Gdiplus::PointF(std::round(x), baseline - face.ascent), &format_, &brush);
    }

    void box(REAL x, REAL y, REAL w, REAL h, REAL radius, COLORREF fill, COLORREF border, REAL line) {
        // The outline lies fully inside: border first, the filling on top.
        rounded(x, y, w, h, radius, border);
        rounded(x + line, y + line, w - 2 * line, h - 2 * line, radius - line, fill);
    }

    void rule(REAL x, REAL y, REAL w, REAL h, COLORREF color) {
        const Gdiplus::SolidBrush brush(opaque(color));
        graphics_.FillRectangle(&brush, x, y, w, h);
    }

private:
    void rounded(REAL x, REAL y, REAL w, REAL h, REAL r, COLORREF color) {
        Gdiplus::GraphicsPath path;
        const REAL d = 2 * r;
        path.AddArc(x, y, d, d, 180, 90);
        path.AddArc(x + w - d, y, d, d, 270, 90);
        path.AddArc(x + w - d, y + h - d, d, d, 0, 90);
        path.AddArc(x, y + h - d, d, d, 90, 90);
        path.CloseFigure();
        const Gdiplus::SolidBrush brush(opaque(color));
        graphics_.FillPath(&brush, &path);
    }

    Gdiplus::Graphics graphics_;
    Gdiplus::StringFormat format_;
};

std::vector<std::wstring_view> key_caps(std::wstring_view keys) {
    std::vector<std::wstring_view> caps;
    for (;;) {
        const size_t plus = keys.find(L'+');
        caps.push_back(keys.substr(0, plus));
        if (plus == std::wstring_view::npos) return caps;
        keys.remove_prefix(plus + 1);
    }
}

}  // namespace

bool paint_shortcut_panel(int view_width, int view_height, ShortcutSet refused,
                          ShortcutPanelImage& panel, std::string& error) {
    panel = {};
    if (view_width <= 0 || view_height <= 0) {
        error = "the display has no size";
        return false;
    }
    const GdiplusUse gdiplus;
    if (!gdiplus.ok()) {
        error = "GDI+ did not start";
        return false;
    }
    // Sizes below are for a 1920x1080 display.
    const REAL scale = std::min(static_cast<REAL>(view_width) / 1920.0f,
                                static_cast<REAL>(view_height) / 1080.0f);
    const auto px = [&](REAL value) { return std::max(1.0f, std::round(value * scale)); };
    const ui::Theme& theme = ui::dark_theme();
    // Clearly weaker than the rest, still readable over a white desktop.
    const COLORREF refused_text = ui::mix(theme.disabled_text, theme.text_faint, 0.6f);

    const TypeFace title(L"Segoe UI Semibold", L"Segoe UI", Gdiplus::FontStyleBold, px(32));
    const TypeFace body(L"Segoe UI", L"Arial", Gdiplus::FontStyleRegular, px(24));
    const TypeFace strong(L"Segoe UI Semibold", L"Segoe UI", Gdiplus::FontStyleBold, px(22));
    const TypeFace cap(L"Segoe UI Semibold", L"Segoe UI", Gdiplus::FontStyleBold, px(19));
    const TypeFace note(L"Segoe UI", L"Arial", Gdiplus::FontStyleRegular, px(20));

    const REAL pad_x = px(48);
    const REAL pad_top = px(36);
    const REAL pad_bottom = px(34);
    const REAL title_h = px(44);
    const REAL title_gap = px(22);  // above and below the line under the title
    const REAL row_h = px(46);
    const REAL group_gap = px(13);  // above and below the line between groups
    const REAL cap_h = px(34);
    const REAL cap_pad = px(11);
    const REAL cap_gap = px(7);
    const REAL column_gap = px(30);
    const REAL line = px(1);

    // Measure first: the columns are as wide as their widest entry.
    std::vector<uint32_t> scratch_pixels(1);
    Gdiplus::Bitmap scratch(1, 1, 4, PixelFormat32bppPARGB, reinterpret_cast<BYTE*>(scratch_pixels.data()));
    const Painter measure(scratch);
    const auto cap_width = [&](std::wstring_view text) {
        return std::max(cap_h, std::ceil(measure.width(text, cap)) + 2 * cap_pad);
    };
    REAL group_w = 0, keys_w = 0, text_w = 0;
    int separators = 0;
    for (size_t i = 0; i < std::size(kShortcuts); ++i) {
        const Shortcut& shortcut = kShortcuts[i];
        separators += i > 0 && kShortcuts[i - 1].group != shortcut.group;
        group_w = std::max(group_w, measure.width(shortcut_group_name(shortcut.group), strong));
        REAL caps_w = -cap_gap;
        for (const std::wstring_view key : key_caps(shortcut.keys)) caps_w += cap_width(key) + cap_gap;
        keys_w = std::max(keys_w, caps_w);
        REAL w = measure.width(shortcut.description, body);
        if ((refused & shortcut_bit(shortcut.id)) != 0) w += column_gap + measure.width(kRefusedNote, note);
        text_w = std::max(text_w, w);
    }
    const REAL group_x = pad_x;
    const REAL keys_x = std::ceil(group_x + group_w + column_gap);
    const REAL text_x = std::ceil(keys_x + keys_w + column_gap);
    const REAL width = std::max(px(960), std::ceil(text_x + text_w + pad_x));
    const REAL height = pad_top + title_h + 2 * title_gap + line +
                        static_cast<REAL>(std::size(kShortcuts)) * row_h +
                        static_cast<REAL>(separators) * (2 * group_gap + line) + pad_bottom;

    PanelImage& image = panel.image;
    image.width = static_cast<int>(width);
    image.height = static_cast<int>(height);
    image.pixels.assign(static_cast<size_t>(image.width) * static_cast<size_t>(image.height), 0u);
    Gdiplus::Bitmap bitmap(image.width, image.height, image.width * 4, PixelFormat32bppPARGB,
                           reinterpret_cast<BYTE*>(image.pixels.data()));
    if (bitmap.GetLastStatus() != Gdiplus::Ok) {
        error = "the panel's bitmap could not be created";
        return false;
    }
    Painter paint(bitmap);
    paint.box(0, 0, width, height, px(20), theme.surface, theme.border_strong, px(1.5f));

    REAL y = pad_top;
    paint.text(kTitle, title, pad_x, y + title_h / 2, theme.text);
    paint.text(kHint, note, width - pad_x - measure.width(kHint, note), y + title_h / 2, theme.text_dim);
    y += title_h + title_gap;
    paint.rule(pad_x, y, width - 2 * pad_x, line, theme.border_strong);
    y += line + title_gap;

    for (size_t i = 0; i < std::size(kShortcuts); ++i) {
        const Shortcut& shortcut = kShortcuts[i];
        const bool first = i == 0 || kShortcuts[i - 1].group != shortcut.group;
        if (first && i > 0) {
            y += group_gap;
            paint.rule(keys_x, y, width - pad_x - keys_x, line, theme.border_strong);
            y += line + group_gap;
        }
        const REAL middle = y + row_h / 2;
        if (first) paint.text(shortcut_group_name(shortcut.group), strong, group_x, middle, theme.accent);
        const bool works = (refused & shortcut_bit(shortcut.id)) == 0;
        REAL x = keys_x;
        for (const std::wstring_view key : key_caps(shortcut.keys)) {
            const REAL w = cap_width(key);
            paint.box(x, std::round(middle - cap_h / 2), w, cap_h, px(8),
                      works ? theme.surface_hover : theme.surface,
                      works ? theme.border_strong : theme.border, line);
            paint.text(key, cap, x + (w - measure.width(key, cap)) / 2, middle,
                       works ? theme.text : refused_text);
            x += w + cap_gap;
        }
        paint.text(shortcut.description, body, text_x, middle, works ? theme.text : refused_text);
        if (!works) {
            paint.text(kRefusedNote, note, width - pad_x - measure.width(kRefusedNote, note), middle,
                       theme.text_dim);
        }
        panel.listed.push_back(shortcut.id);
        y += row_h;
    }
    panel.fits = width <= 0.6f * static_cast<REAL>(view_width) && height <= 0.75f * static_cast<REAL>(view_height);
    return true;
}

}  // namespace gt
