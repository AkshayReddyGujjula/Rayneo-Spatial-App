#include "app/stutter_watch.h"

#include <d3d11.h>
#include <dxgi.h>
#include <wrl/client.h>

#include <cstdio>

namespace gt {

StutterWatch::StutterWatch(ID3D11Device* device, int refresh_hz) : refresh_hz_(refresh_hz) {
    Microsoft::WRL::ComPtr<IDXGIDevice> dxgi_device;
    Microsoft::WRL::ComPtr<IDXGIAdapter> adapter;
    DXGI_ADAPTER_DESC desc{};
    if (device != nullptr && SUCCEEDED(device->QueryInterface(IID_PPV_ARGS(&dxgi_device))) &&
        SUCCEEDED(dxgi_device->GetAdapter(&adapter)) && SUCCEEDED(adapter->GetDesc(&desc))) {
        adapter_ = (static_cast<uint64_t>(static_cast<uint32_t>(desc.AdapterLuid.HighPart)) << 32) |
                   desc.AdapterLuid.LowPart;
    }
}

std::string held_up_text(const LateFrameStats& stats) {
    constexpr const char* kNames[kLoopSteps] = {"waiting for the display", "copying the desktops", "drawing",
                                                "handing over the picture", "other work"};
    std::string text;
    for (size_t i = 0; i < kLoopSteps; ++i) {
        if (stats.held_up_by[i] == 0) continue;
        text += (text.empty() ? "" : ", ") + std::string(kNames[i]) + " " + std::to_string(stats.held_up_by[i]);
    }
    return text;
}

std::string StutterWatch::second() {
    const LateFrameStats now = counter_.take_second();
    smooth_.store(counter_.smooth(), std::memory_order_relaxed);
    if (now.missed == 0) return {};
    const LateFrameStats& all = counter_.session();
    char line[224];
    std::snprintf(line, sizeof(line),
                  "  late frames: %llu refreshes missed, %llu freezes, longest gap %.0f ms "
                  "(session: %llu, %llu, %.0f ms)\n",
                  static_cast<unsigned long long>(now.missed), static_cast<unsigned long long>(now.freezes),
                  now.longest_ms, static_cast<unsigned long long>(all.missed),
                  static_cast<unsigned long long>(all.freezes), all.longest_ms);
    if (const std::string by = held_up_text(now); !by.empty()) return line + ("    held up by: " + by + "\n");
    return line;
}

SmoothnessStatus StutterWatch::status() {
    SmoothnessStatus status;
    status.reported = counter_.started();
    status.smooth = counter_.smooth();
    status.late_frames = counter_.session().missed;
    status.freezes = counter_.session().freezes;
    status.longest_freeze_ms = counter_.session().longest_ms;
    const std::lock_guard<std::mutex> lock(user_mutex_);
    status.gpu_looked = looked_;
    status.gpu_user = user_.name;
    status.gpu_user_pct = user_.percent;
    return status;
}

std::string StutterWatch::session_line() const {
    const LateFrameStats& all = counter_.session();
    if (all.missed == 0) return {};
    char line[160];
    std::snprintf(line, sizeof(line), "late frames this session: %llu refreshes missed, %llu freezes, longest gap %.0f ms\n",
                  static_cast<unsigned long long>(all.missed), static_cast<unsigned long long>(all.freezes),
                  all.longest_ms);
    if (const std::string by = held_up_text(all); !by.empty()) return line + ("  held up by: " + by + "\n");
    return line;
}

std::string StutterWatch::look(double now_s) {
    switch (schedule_.step(now_s, smooth_.load(std::memory_order_relaxed))) {
        case GpuLookSchedule::Step::Begin:
            reader_.begin();
            return {};
        case GpuLookSchedule::Step::Finish:
            break;
        case GpuLookSchedule::Step::Nothing:
        default:
            return {};
    }
    const std::vector<GpuEngineUse> uses = reader_.finish();
    reader_.close();
    if (uses.empty()) {
        const bool first = !no_numbers_;
        no_numbers_ = true;
        return first ? "  graphics chip: Windows gave no usage numbers\n" : "";
    }
    GpuUser user = pick_gpu_user(uses, adapter_, process_name);
    std::string line = "  graphics chip while frames were late: no other program stood out\n";
    if (!user.name.empty()) {
        line = "  graphics chip while frames were late: likely \"" + user.name + "\" (" + user.exe + "), " +
               std::to_string(user.percent) + "% of its busiest part\n";
    }
    const std::lock_guard<std::mutex> lock(user_mutex_);
    looked_ = true;
    user_ = std::move(user);
    return line;
}

}  // namespace gt
