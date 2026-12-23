// The Settings page's Refresh rate card: the session's target rate and the
// one-time exact 120 Hz registration with the virtual-display driver.

#include "app_shell/ui_paint_internal.h"

#include <algorithm>
#include <string>

namespace gt::ui::detail {

int settings_card_refresh(Ui& ui, int left, int top, int width) {
    AppState& s = ui.s;
    const int pad = ui.px(space::xl);
    const int inner_w = width - pad * 2;
    const int help_w = help_mark_width(ui.dpi);
    const std::wstring description =
        L"How often the glasses and the virtual screens update while the engine runs. The glasses go "
        L"back to their own rate when it stops. Applies at the next start.";
    const int desc_h = wrapped_text_height(ui.c.dc(), ui.f.small, inner_w, description);

    ExactRefreshState state = s.exact_refresh;
    state.driver_ready = s.diagnostics.vdd_ready;
    state.engine_busy = s.engine.busy();
    const ExactRefreshView view = exact_refresh_view(state);
    const int badge_w = text_width(ui.c.dc(), ui.f.small_strong, view.badge) + ui.px(24);
    const int detail_h = wrapped_text_height(ui.c.dc(), ui.f.small, inner_w, view.detail);
    const int action_h = view.action.empty() ? 0 : ui.px(space::md) + ui.px(size::control);

    const int height = pad + ui.px(30) + desc_h + ui.px(space::lg) + ui.px(size::control) + ui.px(space::lg) + 1 +
                       ui.px(space::lg) + ui.px(26) + detail_h + action_h + pad;
    RECT frame = rect_of(left, top, width, height);
    card(ui, frame);
    ui.c.text(ui.f.title, ui.t.text, rect_of(left + pad, top + pad, inner_w, ui.px(28)), L"Refresh rate");
    int y = top + pad + ui.px(30);
    ui.c.text(ui.f.small, ui.t.text_dim, rect_of(left + pad, y, inner_w, desc_h), description,
              DT_LEFT | DT_TOP | DT_WORDBREAK);
    y += desc_h + ui.px(space::lg);
    static const wchar_t* const kNames[kRefreshHzChoiceCount] = {L"120 Hz", L"60 Hz (battery saver)"};
    RECT seg = rect_of(left + pad, y, std::min(inner_w - help_w - ui.px(space::md), ui.px(420)), ui.px(size::control));
    segmented(ui, kUiRefreshHzBase, seg, kNames, kRefreshHzChoiceCount,
              refresh_hz_choice_index(s.config.engine.refresh_hz));
    ui.help(kHelpEngine, kRowRefreshHz, HelpTopic::EngineRefreshHz,
            rect_of(seg.right + ui.px(space::md), y + (rh(seg) - help_w) / 2, help_w, help_w));
    y += rh(seg) + ui.px(space::lg);
    ui.c.fill(rect_of(left + pad, y, inner_w, 1), ui.t.border);
    y += 1 + ui.px(space::lg);

    ui.c.text(ui.f.body_strong, ui.t.text,
              rect_of(left + pad, y, inner_w - badge_w - ui.px(space::md), ui.px(22)), L"Exact 120 Hz virtual screens",
              DT_LEFT | DT_VCENTER | DT_SINGLELINE | DT_END_ELLIPSIS);
    const COLORREF badge_color = view.tone == ExactRefreshView::Tone::Ok        ? ui.t.ok
                                 : view.tone == ExactRefreshView::Tone::Warning ? ui.t.warning
                                                                                : ui.t.text_dim;
    draw_badge(ui.c, rect_of(frame.right - pad - badge_w, y - ui.px(1), badge_w, ui.px(24)), view.badge, badge_color,
               ui.f.small_strong);
    y += ui.px(26);
    ui.c.text(ui.f.small, ui.t.text_dim, rect_of(left + pad, y, inner_w, detail_h), view.detail,
              DT_LEFT | DT_TOP | DT_WORDBREAK);
    y += detail_h;
    if (!view.action.empty()) {
        y += ui.px(space::md);
        RECT action = rect_of(left + pad, y, ui.px(210), ui.px(size::control));
        button(ui, view.removes ? kUiExactRefreshOff : kUiExactRefreshOn, action, view.action,
               view.removes ? ButtonStyle::Ghost : ButtonStyle::Secondary, view.enabled);
        ui.help(kHelpEngine, kRowExactRefresh, HelpTopic::EngineExactRefresh,
                rect_of(action.right + ui.px(space::md), y + (ui.px(size::control) - help_w) / 2, help_w, help_w));
    }
    return frame.bottom;
}

}  // namespace gt::ui::detail
