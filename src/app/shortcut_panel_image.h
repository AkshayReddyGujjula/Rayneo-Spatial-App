#pragma once

#include "app/shortcuts.h"
#include "render/overlay_panel.h"

#include <string>
#include <vector>

namespace gt {

struct ShortcutPanelImage {
    PanelImage image;
    std::vector<HotkeyId> listed;  // the rows, top to bottom
    bool fits = false;             // no text is cut off, and the size limits are kept
};

// Paints the list of shortcuts for a display of this size, in the controller's
// dark theme. refused: shortcuts another program owns (shown dimmed).
// Takes tens of milliseconds the first time (GDI+ and fonts are loaded): not
// for the render thread.
bool paint_shortcut_panel(int view_width, int view_height, ShortcutSet refused,
                          ShortcutPanelImage& panel, std::string& error);

}  // namespace gt
