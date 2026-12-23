#include "app/shortcut_overlay.h"

#include "app/housekeeping.h"
#include "app/shortcut_panel_image.h"
#include "app/view_comfort.h"
#include "render/renderer.h"

#include <chrono>
#include <cstdio>
#include <exception>
#include <string>

namespace gt {

bool shortcut_keys_down(HotkeyId id) {
    const auto down = [](UINT key) { return (GetAsyncKeyState(static_cast<int>(key)) & 0x8000) != 0; };
    for (const Shortcut& shortcut : kShortcuts) {
        if (shortcut.id != id) continue;
        return down(shortcut.key) && ((shortcut.modifiers & MOD_CONTROL) == 0 || down(VK_CONTROL)) &&
               ((shortcut.modifiers & MOD_SHIFT) == 0 || down(VK_SHIFT)) &&
               ((shortcut.modifiers & MOD_ALT) == 0 || down(VK_MENU));
    }
    return false;
}

void ShortcutOverlay::update(double now_s, bool keys_down, const Rgb& tint, Renderer& renderer,
                             Housekeeper& housekeeper) {
    const bool built = build_ && build_->width == renderer.width() && build_->height == renderer.height();
    const bool done = built && build_->done.load(std::memory_order_acquire);
    if (done && !build_->panel) {  // it could not be made: said once, not tried again
        hold_.cancel();
        renderer.set_panel_look(0.0f, tint.r, tint.g, tint.b);
        return;
    }
    if (done) renderer.set_panel(build_->panel);
    hold_.update(now_s, keys_down, done);
    renderer.set_panel_look(done ? kOpacity * hold_.level() : 0.0f, tint.r, tint.g, tint.b);
    if (built || !hold_.held()) return;

    build_ = std::make_shared<Build>();
    build_->width = renderer.width();
    build_->height = renderer.height();
    housekeeper.post([build = build_, refused = refused_,
                      device = Microsoft::WRL::ComPtr<ID3D11Device>(renderer.device())] {
        const auto start = std::chrono::steady_clock::now();
        std::string error;
        try {
            ShortcutPanelImage painted;
            if (paint_shortcut_panel(static_cast<int>(build->width), static_cast<int>(build->height),
                                     refused, painted, error)) {
                build->panel = OverlayPanel::create(device.Get(), painted.image, error);
            }
        } catch (const std::exception& failure) {
            error = failure.what();
        }
        if (build->panel) {
            const std::chrono::duration<double, std::milli> took = std::chrono::steady_clock::now() - start;
            std::printf("  shortcuts panel made in %.1f ms\n", took.count());
        } else {
            std::printf("  the shortcuts panel is not available: %s\n", error.c_str());
        }
        build->done.store(true, std::memory_order_release);
    });
}

}  // namespace gt
