#pragma once

#include <condition_variable>
#include <cstddef>
#include <filesystem>
#include <fstream>
#include <functional>
#include <mutex>
#include <string>
#include <string_view>
#include <thread>
#include <vector>

namespace gt {

// One background thread for everything the engine has to do that can block and
// is not drawing: status and diagnostics files, display and layout polling.
// At 120 Hz a frame has 8.3 ms; on a clean Windows CI machine one status-file
// replacement alone took up to 3.8 ms (loop_bench), so none of it runs on the
// render thread. The render thread only ever takes a short, uncontended lock.
class Housekeeper {
public:
    Housekeeper() = default;
    ~Housekeeper() { stop(); }
    Housekeeper(const Housekeeper&) = delete;
    Housekeeper& operator=(const Housekeeper&) = delete;

    // Opens (appends to) the diagnostics file, writing header first when the
    // file is new. Call before start().
    bool open_log(const std::filesystem::path& path, std::string_view header);
    bool log_open() const { return log_.is_open(); }

    // periodic runs on the worker every period_s seconds.
    void start(std::function<void()> periodic, double period_s);
    // Runs everything already posted, writes the remaining rows and joins.
    void stop();

    // Runs job on the worker soon, in posting order.
    void post(std::function<void()> job);
    // Queues text for the diagnostics file; written and flushed at least
    // once per period.
    void append_log(std::string_view text);

private:
    void run();
    void write_rows(std::string& rows);

    std::mutex mutex_;
    std::condition_variable wake_;
    std::vector<std::function<void()>> jobs_;
    std::string rows_;
    bool stop_ = false;

    std::function<void()> periodic_;
    double period_s_ = 0.5;
    std::ofstream log_;
    std::thread thread_;
};

}  // namespace gt
