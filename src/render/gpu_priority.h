#pragma once

#include <dxgi.h>

#include <functional>
#include <string>

namespace gt {

// Windows lets the graphics work of the active window's program interrupt long
// jobs of others, and makes everybody else wait for the end of such a job. The
// glasses' picture is hardly ever the active window: it waited 50 ms at a time
// beside a speech model or a game. The realtime class gives this process the
// same right (docs/performance/shared-gpu.md).

// Values of D3DKMT_SCHEDULINGPRIORITYCLASS.
enum class GpuClass : int { Normal = 2, High = 4, Realtime = 5 };

const char* gpu_class_name(GpuClass value);

// Realtime can hang NVIDIA drivers while hardware scheduling is on, as other
// programs found out. Measured on an Intel Arc 140V with it on: realtime is
// needed there and works, High changes nothing.
bool realtime_is_risky(unsigned vendor_id, bool hardware_scheduling);

// Asks for the best class. set returns whether Windows accepted the class.
GpuClass choose_gpu_class(bool avoid_realtime, const std::function<bool(GpuClass)>& set);

// Does it for this process; needs no administrator. Returns a line for the log.
std::string claim_gpu_priority(IDXGIAdapter* adapter);

// The class this process has now; Normal when Windows does not say.
GpuClass current_gpu_class();

}  // namespace gt
