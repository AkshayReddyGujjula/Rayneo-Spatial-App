#include "render/gpu_priority.h"

#include <windows.h>

namespace gt {
namespace {

// gdi32 exports these; their header belongs to the driver kit.
using NtStatus = LONG;
using SetClassFn = NtStatus(WINAPI*)(HANDLE, int);
using GetClassFn = NtStatus(WINAPI*)(HANDLE, int*);

struct OpenAdapterFromLuid {
    LUID luid;
    UINT adapter;
};
struct CloseAdapter {
    UINT adapter;
};
struct QueryAdapterInfo {
    UINT adapter;
    int type;
    void* data;
    UINT size;
};
constexpr int kWddm27Caps = 70;  // KMTQAITYPE_WDDM_2_7_CAPS
constexpr UINT kHardwareSchedulingEnabled = 1u << 1;

template <class Function>
Function gdi32_function(const char* name) {
    const HMODULE module = GetModuleHandleW(L"gdi32.dll");
    return module == nullptr
               ? nullptr
               : reinterpret_cast<Function>(reinterpret_cast<void*>(GetProcAddress(module, name)));
}

bool hardware_scheduling_enabled(const LUID& adapter) {
    const auto open = gdi32_function<NtStatus(WINAPI*)(OpenAdapterFromLuid*)>("D3DKMTOpenAdapterFromLuid");
    const auto query = gdi32_function<NtStatus(WINAPI*)(const QueryAdapterInfo*)>("D3DKMTQueryAdapterInfo");
    const auto close = gdi32_function<NtStatus(WINAPI*)(const CloseAdapter*)>("D3DKMTCloseAdapter");
    if (open == nullptr || query == nullptr || close == nullptr) return false;
    OpenAdapterFromLuid opened{adapter, 0};
    if (open(&opened) != 0) return false;
    UINT caps = 0;
    const QueryAdapterInfo request{opened.adapter, kWddm27Caps, &caps, sizeof(caps)};
    const bool enabled = query(&request) == 0 && (caps & kHardwareSchedulingEnabled) != 0;
    const CloseAdapter closing{opened.adapter};
    close(&closing);
    return enabled;
}

}  // namespace

const char* gpu_class_name(GpuClass value) {
    switch (value) {
        case GpuClass::High: return "high";
        case GpuClass::Realtime: return "realtime";
        case GpuClass::Normal: break;
    }
    return "normal";
}

bool realtime_is_risky(unsigned vendor_id, bool hardware_scheduling) {
    constexpr unsigned kNvidia = 0x10DE;
    return vendor_id == kNvidia && hardware_scheduling;
}

GpuClass choose_gpu_class(bool avoid_realtime, const std::function<bool(GpuClass)>& set) {
    if (!avoid_realtime && set(GpuClass::Realtime)) return GpuClass::Realtime;
    return set(GpuClass::High) ? GpuClass::High : GpuClass::Normal;
}

std::string claim_gpu_priority(IDXGIAdapter* adapter) {
    const auto set = gdi32_function<SetClassFn>("D3DKMTSetProcessSchedulingPriorityClass");
    DXGI_ADAPTER_DESC description{};
    if (adapter != nullptr) adapter->GetDesc(&description);
    const bool hardware_scheduling = hardware_scheduling_enabled(description.AdapterLuid);
    const bool risky = realtime_is_risky(description.VendorId, hardware_scheduling);
    const GpuClass got = choose_gpu_class(risky, [set](GpuClass wanted) {
        return set != nullptr && set(GetCurrentProcess(), static_cast<int>(wanted)) == 0;
    });
    std::string line = std::string("graphics chip priority: ") + gpu_class_name(got);
    if (hardware_scheduling) line += " (hardware scheduling on)";
    if (got != GpuClass::Realtime) line += ", the picture may freeze while other programs keep the chip busy";
    return line;
}

GpuClass current_gpu_class() {
    const auto get = gdi32_function<GetClassFn>("D3DKMTGetProcessSchedulingPriorityClass");
    int value = static_cast<int>(GpuClass::Normal);
    if (get == nullptr || get(GetCurrentProcess(), &value) != 0) return GpuClass::Normal;
    return static_cast<GpuClass>(value);
}

}  // namespace gt
