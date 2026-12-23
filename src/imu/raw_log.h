#pragma once

// Row formatter of the raw sample log (logs/imu_raw.csv, --log).
//
// printf was about 90% of the IMU thread's time while logging (imu_bench).
// The columns are floats with 2 or 4 decimals, and a float times 10^4 is
// exact in double, so the decimal rounding is one exact integer step. The
// text is byte-identical to printf("%.4f") / ("%.2f"); protocol_selftest
// compares the two.

#include "imu/gt_protocol.h"

#include <cstddef>

namespace gt {

inline constexpr const char* kRawLogHeader = "host_us,tick_100us,ax,ay,az,gx,gy,gz,mx,my,mz,temp_c\n";

// Longest possible row: 10 floats of up to 45 characters plus the integers.
inline constexpr size_t kRawLogRowMax = 512;

// Writes value like printf("%.*f", decimals, value) and returns the end of the
// text (not terminated). decimals is 0..4; out needs room for 48 characters.
char* format_fixed(char* out, float value, int decimals);

// One CSV row including the newline; returns its length (not terminated).
size_t format_raw_log_row(char (&out)[kRawLogRowMax], long long host_us, const ImuSample& sample);

}  // namespace gt
