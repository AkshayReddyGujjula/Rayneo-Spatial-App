#include "imu/gt_protocol.h"
#include "imu/raw_log.h"

#include <array>
#include <cmath>
#include <cstdio>
#include <cstring>
#include <limits>
#include <string>

namespace {

int failures = 0;

void check(bool condition, const char* label) {
    std::printf("  [%s] %s\n", condition ? "PASS" : "FAIL", label);
    if (!condition) {
        ++failures;
    }
}

void put_float(std::array<uint8_t, 64>& report, size_t offset, float value) {
    std::memcpy(report.data() + offset, &value, sizeof(value));
}

std::array<uint8_t, 64> valid_imu_report() {
    std::array<uint8_t, 64> report{};
    report[0] = 0x99;
    report[1] = 0x65;
    report[2] = gt::kBoardGt;
    put_float(report, 4, 0.1f);
    put_float(report, 8, -0.2f);
    put_float(report, 12, 9.81f);
    put_float(report, 16, 1.0f);
    put_float(report, 20, 2.0f);
    put_float(report, 24, 3.0f);
    put_float(report, 28, 39.5f);
    put_float(report, 32, 11.0f);
    put_float(report, 36, 12.0f);
    const uint32_t tick = 1234567;
    std::memcpy(report.data() + 40, &tick, sizeof(tick));
    put_float(report, 52, 13.0f);
    return report;
}

std::string fixed_text(float value, int decimals) {
    char text[64];
    return std::string(text, gt::format_fixed(text, value, decimals));
}

// The raw log's formatter must print exactly what printf prints: recorded
// sessions are replayed through the estimator.
void check_raw_log_format() {
    std::printf("protocol_selftest: raw log rows are byte-identical to printf\n");
    uint64_t compared = 0;
    uint64_t different = 0;
    const auto compare = [&](float value) {
        for (const int decimals : {2, 4}) {
            char expected[64];
            std::snprintf(expected, sizeof(expected), "%.*f", decimals, static_cast<double>(value));
            ++compared;
            if (fixed_text(value, decimals) != expected) {
                if (different++ < 5) {
                    std::printf("    %.9g with %d decimals: \"%s\", printf \"%s\"\n", static_cast<double>(value),
                                decimals, fixed_text(value, decimals).c_str(), expected);
                }
            }
        }
    };
    // Exact ties (n/32 has five decimals ending in 5) and whole numbers.
    for (int n = -64 * 2000; n <= 64 * 2000; ++n) {
        compare(static_cast<float>(n) / 64.0f);
    }
    uint32_t seed = 2463534242u;
    const auto next = [&seed] {
        seed ^= seed << 13;
        seed ^= seed >> 17;
        seed ^= seed << 5;
        return seed;
    };
    // Sensor ranges, then every kind of finite float including denormals.
    for (int i = 0; i < 1500000; ++i) {
        const float unit = static_cast<float>(next()) / 4294967296.0f * 2.0f - 1.0f;
        compare(unit * (i % 3 == 0 ? 0.02f : (i % 3 == 1 ? 20.0f : 2000.0f)));
    }
    for (int i = 0; i < 500000; ++i) {
        const uint32_t bits = next();
        float value = 0.0f;
        std::memcpy(&value, &bits, sizeof(value));
        if (std::isfinite(value)) {
            compare(value);
        }
    }
    for (const float value : {0.0f, -0.0f, -0.00004f, 0.00005f, 999999999.0f, 1e9f, -1e9f, 3.4e38f}) {
        compare(value);
    }
    std::printf("    %llu values compared, %llu different\n", static_cast<unsigned long long>(compared),
                static_cast<unsigned long long>(different));
    check(different == 0, "every value matches printf");

    gt::ImuSample sample;
    sample.tick_100us = 4294967295u;
    sample.accel_mps2 = {-0.03125f, 9.81f, -3.4e38f};
    sample.gyro_degs = {-0.00001f, 2000.0f, -123.4567f};
    sample.mag_ut = {0.125f, -48.905f, 1e30f};
    sample.temp_c = 39.5f;
    char expected[gt::kRawLogRowMax];
    std::snprintf(expected, sizeof(expected), "%lld,%u,%.4f,%.4f,%.4f,%.4f,%.4f,%.4f,%.2f,%.2f,%.2f,%.2f\n",
                  9223372036854775807LL, sample.tick_100us, sample.accel_mps2.x, sample.accel_mps2.y,
                  sample.accel_mps2.z, sample.gyro_degs.x, sample.gyro_degs.y, sample.gyro_degs.z,
                  sample.mag_ut.x, sample.mag_ut.y, sample.mag_ut.z, sample.temp_c);
    char row[gt::kRawLogRowMax];
    const size_t length = gt::format_raw_log_row(row, 9223372036854775807LL, sample);
    check(std::string(row, length) == expected, "a whole row matches the printf row");
}

}  // namespace

int main() {
    std::printf("protocol_selftest: command framing\n");
    uint8_t command[64];
    gt::build_command(gt::kCmdStreamOn, command);
    check(command[0] == 0x00 && command[1] == 0x66 && command[2] == gt::kCmdStreamOn,
          "output report includes report ID, tag, and opcode");
    bool tail_zero = true;
    for (size_t i = 3; i < sizeof(command); ++i) {
        tail_zero = tail_zero && command[i] == 0;
    }
    check(tail_zero, "command tail is zero-filled");

    std::printf("protocol_selftest: IMU validation\n");
    auto bytes = valid_imu_report();
    const gt::Report valid = gt::decode_report(bytes.data(), bytes.size());
    check(valid.kind == gt::ReportKind::Imu && valid.imu.tick_100us == 1234567,
          "finite 99 65 report decodes");
    check(std::fabs(valid.imu.accel_mps2.z - 9.81f) < 1e-5f &&
              std::fabs(valid.imu.mag_ut.z - 13.0f) < 1e-5f,
          "documented sensor offsets decode correctly");

    put_float(bytes, 16, std::numeric_limits<float>::quiet_NaN());
    const gt::Report invalid = gt::decode_report(bytes.data(), bytes.size());
    check(invalid.kind == gt::ReportKind::Other, "non-finite sensor report is rejected");

    std::array<uint8_t, 65> with_report_id{};
    std::memcpy(with_report_id.data() + 1, valid_imu_report().data(), 64);
    const gt::Report prefixed = gt::decode_report(with_report_id.data(), with_report_id.size());
    check(prefixed.kind == gt::ReportKind::Imu, "optional leading HID report ID is accepted");

    check_raw_log_format();

    std::printf("protocol_selftest: %s (%d failures)\n", failures == 0 ? "PASS" : "FAIL",
                failures);
    return failures == 0 ? 0 : 1;
}
