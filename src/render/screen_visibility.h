#pragma once

#include "imu/fusion.h"
#include "render/camera.h"
#include "render/screen_geometry.h"

#include <array>
#include <span>

namespace gt {

// Half-angle tangents of the rendered view, widened by a margin.
struct ViewCone {
    float tan_x = 0.0f;
    float tan_y = 0.0f;
};

// The renderer's own field of view (fov_y derived from the horizontal one and
// the aspect, exactly as Renderer::render does it) plus margin_deg per side.
ViewCone make_view_cone(float fov_horizontal_deg, float aspect, float margin_deg);

// True when any part of the screen's quad lies inside the cone for this head
// pose. Exact for the cone (the quad is clipped against its planes, so a quad
// larger than the view, or one crossing a corner, is handled), independent of
// the depth buffer: an occluded screen still counts as visible.
bool screen_in_view(const std::array<ScreenGeometryVertex, 6>& quad, const Quat& head,
                    const CameraSigns& signs, const ViewCone& cone);

// The screen the wearer looks at: the one whose centre is nearest the middle of
// the view, by the real camera, so it holds for stacked screens and a tilted
// head too. A zoomed screen (-1: none) wins wherever its own quad covers the
// middle, because it hides the others. -1 when there are no screens.
int looked_at_screen(int zoomed, std::span<const std::array<ScreenGeometryVertex, 6>> quads,
                     const Quat& head, const CameraSigns& signs);

}  // namespace gt
