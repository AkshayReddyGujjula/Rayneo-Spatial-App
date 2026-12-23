#include "imu/raw_log.h"

#include <charconv>
#include <cmath>
#include <cstdint>
#include <cstdio>

namespace gt {

char* format_fixed(char* out, float value, int decimals) {
    static constexpr double kScale[] = {1.0, 10.0, 100.0, 1000.0, 10000.0};
    const double magnitude = std::fabs(static_cast<double>(value));
    if (!(magnitude < 1e9)) {  // also NaN: never seen from the sensor
        return out + std::snprintf(out, 48, "%.*f", decimals, static_cast<double>(value));
    }
    // Exact: 24 significant bits times at most 14. Ties go to even, as the
    // C library does for an exactly representable tie.
    const double scaled = magnitude * kScale[decimals];
    uint64_t units = static_cast<uint64_t>(scaled);
    const double rest = scaled - static_cast<double>(units);
    if (rest > 0.5 || (rest == 0.5 && (units & 1u) != 0u)) {
        ++units;
    }
    if (std::signbit(value)) {
        *out++ = '-';  // printf keeps the sign of a value that rounds to zero
    }
    const uint64_t scale = static_cast<uint64_t>(kScale[decimals]);
    uint64_t fraction = units % scale;
    out = std::to_chars(out, out + 20, units / scale).ptr;
    if (decimals > 0) {
        *out = '.';
        for (int i = decimals; i > 0; --i) {
            out[i] = static_cast<char>('0' + fraction % 10);
            fraction /= 10;
        }
        out += decimals + 1;
    }
    return out;
}

size_t format_raw_log_row(char (&out)[kRawLogRowMax], long long host_us, const ImuSample& sample) {
    char* p = std::to_chars(out, out + 24, host_us).ptr;
    *p++ = ',';
    p = std::to_chars(p, p + 12, sample.tick_100us).ptr;
    const auto column = [&p](float value, int decimals) {
        *p++ = ',';
        p = format_fixed(p, value, decimals);
    };
    column(sample.accel_mps2.x, 4);
    column(sample.accel_mps2.y, 4);
    column(sample.accel_mps2.z, 4);
    column(sample.gyro_degs.x, 4);
    column(sample.gyro_degs.y, 4);
    column(sample.gyro_degs.z, 4);
    column(sample.mag_ut.x, 2);
    column(sample.mag_ut.y, 2);
    column(sample.mag_ut.z, 2);
    column(sample.temp_c, 2);
    *p++ = '\n';
    return static_cast<size_t>(p - out);
}

}  // namespace gt
