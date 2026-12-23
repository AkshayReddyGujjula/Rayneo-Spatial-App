#include "app_shell/smoothness_view.h"

#include "util/utf8_path.h"

#include <cmath>

namespace gt {
namespace {

std::wstring grouped(uint64_t value) {
    std::wstring digits = std::to_wstring(value);
    for (size_t at = digits.size(); at > 3; at -= 3) {
        digits.insert(at - 3, 1, L',');
    }
    return digits;
}

}  // namespace

SmoothnessView smoothness_view(const SmoothnessStatus& status, bool engine_running) {
    SmoothnessView view;
    view.late_label = engine_running ? L"Late frames this session" : L"Late frames";
    view.late_frames = view.longest_freeze = L"\u2013";
    if (!status.reported) {
        view.badge = engine_running ? L"Not measured yet" : L"Not running";
        view.detail = engine_running
                          ? L"Counting starts a moment after head tracking begins."
                          : L"While the workspace is running, this shows whether the picture keeps up with the glasses.";
        return view;
    }
    if (!engine_running) {
        view.badge = L"Last session";
    } else if (status.smooth) {
        view.badge = L"Smooth";
        view.tone = SmoothnessView::Tone::Ok;
    } else {
        view.badge = L"Not smooth right now";
        view.tone = SmoothnessView::Tone::Warning;
    }
    view.late_frames = grouped(status.late_frames);
    view.longest_freeze =
        status.freezes == 0 ? L"None" : grouped(static_cast<uint64_t>(std::llround(status.longest_freeze_ms))) + L" ms";
    if (status.late_frames == 0) {
        view.detail = L"Every frame was on time.";
        return view;
    }
    if (status.freezes == 0) {
        view.detail = L"Some frames were late, but the picture never froze.";
    } else {
        view.detail = status.freezes == 1 ? L"The picture froze briefly once."
                                          : L"The picture froze briefly " + grouped(status.freezes) + L" times.";
    }
    if (!status.gpu_looked) {
        return view;
    }
    if (status.gpu_user.empty()) {
        view.detail += L" No other program used much of the graphics chip.";
    } else {
        view.detail += L" Possible cause: " + path_from_utf8(status.gpu_user).wstring() +
                       L" was using the graphics chip";
        if (status.gpu_user_pct > 0) {
            view.detail += L" (" + std::to_wstring(status.gpu_user_pct) + L"%)";
        }
        view.detail += L".";
    }
    return view;
}

}  // namespace gt
