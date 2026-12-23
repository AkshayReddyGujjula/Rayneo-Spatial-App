#pragma once

#include "app/hold_to_show.h"
#include "app/shortcuts.h"
#include "render/overlay_panel.h"

#include <atomic>
#include <cstdint>
#include <memory>

namespace gt {

class Housekeeper;
class Renderer;
struct Rgb;

// Every key of this shortcut is down right now.
bool shortcut_keys_down(HotkeyId id);

// The list of shortcuts in the glasses while Ctrl+Shift+Z is held. The picture
// is made on the housekeeping thread at the first use and kept afterwards.
// Render thread only; costs one active() check per frame while hidden.
class ShortcutOverlay {
public:
    static constexpr float kOpacity = 0.9f;

    // Shortcuts another program owns. Call before the first press().
    void set_refused(ShortcutSet refused) { refused_ = refused; }
    void press() { hold_.press(); }
    bool active() const { return hold_.active(); }
    // At once, without a fade.
    void hide(Renderer& renderer);
    // Once per frame while active(), before the frame is drawn.
    void update(double now_s, bool keys_down, const Rgb& tint, Renderer& renderer,
                Housekeeper& housekeeper);

private:
    struct Build {
        uint32_t width = 0;
        uint32_t height = 0;
        std::shared_ptr<const OverlayPanel> panel;  // null when it failed
        std::atomic<bool> done{false};              // panel may be read
    };

    HoldToShow hold_;
    ShortcutSet refused_ = 0;
    std::shared_ptr<Build> build_;
};

}  // namespace gt
