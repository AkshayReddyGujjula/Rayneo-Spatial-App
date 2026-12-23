#pragma once

// Which other program is using the graphics chip. Windows' "GPU Engine"
// counters give, per process and per part of the chip, the share of the last
// interval it was busy; no administrator rights needed, elevated programs are
// included. Measured on the laptop (450 counters): the first look costs up to 390 ms
// of one background thread, because Windows loads its counter tables, later
// ones 1 to 2 ms. D3DKMTQueryStatistics costs 16 to 22 ms every time and is
// refused for half of the processes.
//
// Only the housekeeping thread may use GpuUsageReader.

#include <cstdint>
#include <functional>
#include <string>
#include <vector>

namespace gt {

struct GpuEngineUse {
    uint32_t pid = 0;
    uint64_t adapter = 0;  // LUID, high part in the upper half
    std::wstring engine;   // "3D", "Compute", "VideoDecode"...; can be empty
    double percent = 0.0;
};

struct GpuUser {
    std::string name;  // UTF-8, empty = no other program stood out
    std::string exe;   // "murmur.exe"
    int percent = 0;
};

// "pid_1234_luid_0x00000000_0x000111AF_phys_0_eng_0_engtype_3D"
bool parse_gpu_engine_instance(const std::wstring& instance, GpuEngineUse& use);

// Our own programs and the parts of Windows that every picture goes through.
bool never_blamed_for_gpu(const std::wstring& exe_name);

struct ProcessName {
    std::wstring exe;       // file name; empty when the process is gone
    std::wstring friendly;  // the program's own description, may be empty
};

// Below this share a program is not named.
inline constexpr double kGpuUserMinPercent = 10.0;

// The program with the busiest single part of the given adapter (0 = any), as
// Task Manager counts it. The video decoder and encoder are separate hardware
// that does not hold up drawing, so they do not count. name_of is asked only
// for candidates, busiest first.
GpuUser pick_gpu_user(const std::vector<GpuEngineUse>& uses, uint64_t adapter,
                      const std::function<ProcessName(uint32_t)>& name_of);

ProcessName process_name(uint32_t pid);

// One look = begin(), at least a second of waiting, finish().
class GpuUsageReader {
public:
    GpuUsageReader() = default;
    ~GpuUsageReader() { close(); }
    GpuUsageReader(const GpuUsageReader&) = delete;
    GpuUsageReader& operator=(const GpuUsageReader&) = delete;

    bool begin();
    std::vector<GpuEngineUse> finish();
    void close();

private:
    void* query_ = nullptr;
    void* counter_ = nullptr;
};

}  // namespace gt
