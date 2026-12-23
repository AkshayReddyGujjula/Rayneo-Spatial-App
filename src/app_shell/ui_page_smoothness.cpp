// The Diagnostics page's Smoothness card: is the picture keeping up with the
// glasses, and if not, who was busy on the graphics chip.

#include "app_shell/smoothness_view.h"
#include "app_shell/ui_paint_internal.h"

#include <algorithm>
#include <string>
#include <utility>

namespace gt::ui::detail {

int diagnostics_card_smoothness(Ui& ui, int left, int top, int width) {
    const EngineProcessState process = ui.s.engine.snapshot().state;
    const SmoothnessView view = smoothness_view(
        ui.s.smoothness, process == EngineProcessState::Running || process == EngineProcessState::Starting);
    const int pad = ui.px(space::xl);
    const int inner_w = width - pad * 2;
    const int help_w = help_mark_width(ui.dpi);
    const int detail_h = wrapped_text_height(ui.c.dc(), ui.f.small, inner_w, view.detail);
    const int stat_h = ui.px(52);
    RECT frame = rect_of(left, top, width, pad + ui.px(30) + ui.px(space::md) + stat_h + ui.px(space::md) + detail_h + pad);
    card(ui, frame);

    const COLORREF color = view.tone == SmoothnessView::Tone::Ok        ? ui.t.ok
                           : view.tone == SmoothnessView::Tone::Warning ? ui.t.warning
                                                                        : ui.t.text_dim;
    const int badge_w = text_width(ui.c.dc(), ui.f.small_strong, view.badge) + ui.px(24);
    const int badge_left = frame.right - pad - help_w - ui.px(space::md) - badge_w;
    ui.c.text(ui.f.title, ui.t.text, rect_of(left + pad, top + pad, badge_left - left - pad - ui.px(space::md), ui.px(28)),
              L"Smoothness");
    draw_badge(ui.c, rect_of(badge_left, top + pad + ui.px(2), badge_w, ui.px(24)), view.badge, color, ui.f.small_strong);
    ui.help(kHelpTools, kRowSmoothness, HelpTopic::DiagSmoothness,
            rect_of(frame.right - pad - help_w, top + pad + ui.px(2) + (ui.px(24) - help_w) / 2, help_w, help_w));

    int y = top + pad + ui.px(30) + ui.px(space::md);
    const int column_w = std::min(inner_w / 2, ui.px(260));
    const std::pair<std::wstring, std::wstring> stats[] = {{view.late_label, view.late_frames},
                                                           {L"Longest freeze", view.longest_freeze}};
    int x = left + pad;
    for (const auto& [label, value] : stats) {
        ui.c.text(ui.f.small, ui.t.text_dim, rect_of(x, y, column_w, ui.px(20)), label);
        ui.c.text(ui.f.title, ui.t.text, rect_of(x, y + ui.px(22), column_w, ui.px(28)), value);
        x += column_w;
    }
    y += stat_h + ui.px(space::md);
    ui.c.text(ui.f.small, ui.t.text_dim, rect_of(left + pad, y, inner_w, detail_h), view.detail,
              DT_LEFT | DT_TOP | DT_WORDBREAK);
    return frame.bottom;
}

}  // namespace gt::ui::detail
