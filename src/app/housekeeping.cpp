#include "app/housekeeping.h"

#include <chrono>
#include <utility>

namespace gt {

bool Housekeeper::open_log(const std::filesystem::path& path, std::string_view header) {
    std::error_code error;
    const bool is_new = !std::filesystem::exists(path, error);
    log_.open(path, std::ios::out | std::ios::app);
    if (log_.is_open() && is_new) {
        log_.write(header.data(), static_cast<std::streamsize>(header.size()));
    }
    return log_.is_open();
}

void Housekeeper::start(std::function<void()> periodic, double period_s) {
    if (thread_.joinable()) return;
    periodic_ = std::move(periodic);
    period_s_ = period_s;
    stop_ = false;
    thread_ = std::thread(&Housekeeper::run, this);
}

void Housekeeper::stop() {
    if (thread_.joinable()) {
        {
            std::lock_guard<std::mutex> lock(mutex_);
            stop_ = true;
        }
        wake_.notify_all();
        thread_.join();
    }
    if (log_.is_open()) {
        write_rows(rows_);
        log_.close();
    }
}

void Housekeeper::post(std::function<void()> job) {
    {
        std::lock_guard<std::mutex> lock(mutex_);
        jobs_.push_back(std::move(job));
    }
    wake_.notify_one();
}

void Housekeeper::append_log(std::string_view text) {
    // No wake-up per row: the periodic pass picks the rows up.
    std::lock_guard<std::mutex> lock(mutex_);
    rows_.append(text);
}

void Housekeeper::write_rows(std::string& rows) {
    if (rows.empty()) return;
    if (log_.is_open()) {
        log_.write(rows.data(), static_cast<std::streamsize>(rows.size()));
        log_.flush();
    }
    rows.clear();  // keeps its capacity: the two buffers alternate for good
}

void Housekeeper::run() {
    using Clock = std::chrono::steady_clock;
    const auto period = std::chrono::duration_cast<Clock::duration>(
        std::chrono::duration<double>(period_s_));
    auto next = Clock::now() + period;
    std::vector<std::function<void()>> jobs;
    std::string rows;
    std::unique_lock<std::mutex> lock(mutex_);
    for (;;) {
        wake_.wait_until(lock, next, [this] { return stop_ || !jobs_.empty(); });
        const bool stopping = stop_;
        const bool tick = Clock::now() >= next;
        jobs.swap(jobs_);
        if (tick || stopping) rows.swap(rows_);
        lock.unlock();
        for (const auto& job : jobs) job();
        jobs.clear();
        write_rows(rows);
        if (tick && !stopping) {
            if (periodic_) periodic_();
            next = Clock::now() + period;
        }
        lock.lock();
        if (stopping && jobs_.empty()) return;
    }
}

}  // namespace gt
