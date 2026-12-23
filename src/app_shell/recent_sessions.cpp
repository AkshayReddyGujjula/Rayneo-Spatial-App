#include "app_shell/recent_sessions.h"

#include "app/engine_protocol.h"
#include "app_shell/engine_commands.h"
#include "util/utf8_path.h"

#include <windows.h>

#include <algorithm>
#include <cctype>
#include <cstdio>
#include <cstdlib>
#include <fstream>
#include <iterator>
#include <system_error>

namespace gt {
namespace {

constexpr const char* kPartialPrefix = ".partial-";
constexpr SessionEnding kEndings[] = {SessionEnding::Normal, SessionEnding::Failed, SessionEnding::Vanished,
                                      SessionEnding::WindowsEnded};

std::string local_time_text(std::time_t when, const char* format) {
    std::tm local{};
    char text[64] = {};
    if (when <= 0 || localtime_s(&local, &when) != 0 || std::strftime(text, sizeof(text), format, &local) == 0) {
        return "unknown";
    }
    return text;
}

std::string one_line(std::string text) {
    std::replace(text.begin(), text.end(), '\r', ' ');
    std::replace(text.begin(), text.end(), '\n', ' ');
    return text;
}

bool write_file(const std::filesystem::path& path, const std::string& text) {
    std::ofstream out(path, std::ios::out | std::ios::trunc | std::ios::binary);
    out.write(text.data(), static_cast<std::streamsize>(text.size()));
    out.close();
    return static_cast<bool>(out);
}

std::string read_range(std::ifstream& in, std::uint64_t from, std::uint64_t bytes) {
    std::string text(static_cast<size_t>(bytes), '\0');
    in.clear();
    in.seekg(static_cast<std::streamoff>(from), std::ios::beg);
    in.read(text.data(), static_cast<std::streamsize>(text.size()));
    text.resize(static_cast<size_t>(in.gcount()));
    return text;
}

// The whole file up to head + tail bytes, else its two ends. Never reads more
// than that, however long the session was.
std::string read_shortened(const std::filesystem::path& path) {
    std::error_code size_error;
    const std::uint64_t size = std::filesystem::file_size(path, size_error);
    std::ifstream in(path, std::ios::in | std::ios::binary);
    if (size_error || !in) return {};
    constexpr std::uint64_t kLimit = kRecentLogHeadBytes + kRecentLogTailBytes;
    if (size <= kLimit) return read_range(in, 0, size);
    const std::string head = read_range(in, 0, kRecentLogHeadBytes);
    return shorten_log(head, read_range(in, size - kRecentLogTailBytes, kRecentLogTailBytes), size - kLimit);
}

bool read_status(const std::filesystem::path& log_dir, EngineStatusFile& status) {
    std::string error;
    return parse_engine_status(read_shortened(log_dir / "engine-status.txt"), status, error);
}

const char* ending_sentence(SessionEnding ending) {
    switch (ending) {
        case SessionEnding::Normal:
            return "normal (the engine stopped and restored the displays)";
        case SessionEnding::Failed:
            return "failed";
        case SessionEnding::WindowsEnded:
            return "Windows signed out or shut down while it ran";
        case SessionEnding::Vanished:
        default:
            return "stopped unexpectedly (the engine and the app both stopped at once: force-closed, "
                   "a Windows crash or a power cut)";
    }
}

}  // namespace

const char* session_ending_name(SessionEnding ending) {
    switch (ending) {
        case SessionEnding::Normal:
            return "normal";
        case SessionEnding::Failed:
            return "failed";
        case SessionEnding::WindowsEnded:
            return "windows-ended";
        case SessionEnding::Vanished:
        default:
            return "vanished";
    }
}

std::filesystem::path recent_sessions_dir(const std::filesystem::path& log_dir) {
    return log_dir / "recent";
}

bool write_open_session(const std::filesystem::path& log_dir, const OpenSession& session) {
    return write_file(log_dir / kSessionOpenMarker,
                      "started_unix=" + std::to_string(static_cast<long long>(session.started)) +
                          "\nengine_pid=" + std::to_string(session.engine_pid) + "\nmode=" + one_line(session.mode) +
                          "\nwindows_ending=" + (session.windows_ending ? "1" : "0") +
                          "\ntaskbar=" + std::to_string(session.taskbar) + "\n");
}

bool read_open_session(const std::filesystem::path& log_dir, OpenSession& session) {
    std::ifstream in(log_dir / kSessionOpenMarker);
    if (!in) return false;
    OpenSession read;
    std::string line;
    while (std::getline(in, line)) {
        const size_t separator = line.find('=');
        if (separator == std::string::npos) continue;
        const std::string key = line.substr(0, separator);
        std::string value = line.substr(separator + 1);
        if (!value.empty() && value.back() == '\r') value.pop_back();
        if (key == "started_unix") {
            read.started = static_cast<std::time_t>(std::strtoll(value.c_str(), nullptr, 10));
        } else if (key == "engine_pid") {
            read.engine_pid = std::strtoul(value.c_str(), nullptr, 10);
        } else if (key == "mode") {
            read.mode = value;
        } else if (key == "windows_ending") {
            read.windows_ending = value == "1";
        } else if (key == "taskbar") {
            // One digit: auto-hide (1) and always on top (2). Anything else is
            // a damaged file, not a setting.
            if (value.size() == 1 && value[0] >= '0' && value[0] <= '3') read.taskbar = value[0] - '0';
        }
    }
    session = read;
    return true;
}

void note_windows_ending(const std::filesystem::path& log_dir) {
    OpenSession session;
    if (read_open_session(log_dir, session)) {
        session.windows_ending = true;
        write_open_session(log_dir, session);
    }
}

bool is_recent_session_name(const std::string& name) {
    static const std::string stamp = "0000-00-00_00-00-00_";
    if (name.size() <= stamp.size()) return false;
    for (size_t i = 0; i < stamp.size(); ++i) {
        const bool digit = std::isdigit(static_cast<unsigned char>(name[i])) != 0;
        if (stamp[i] == '0' ? !digit : name[i] != stamp[i]) return false;
    }
    return std::any_of(std::begin(kEndings), std::end(kEndings), [&](SessionEnding ending) {
        return name.compare(stamp.size(), std::string::npos, session_ending_name(ending)) == 0;
    });
}

std::vector<std::string> recent_sessions_to_prune(std::vector<std::string> names, std::size_t keep) {
    names.erase(std::remove_if(names.begin(), names.end(),
                               [](const std::string& name) { return !is_recent_session_name(name); }),
                names.end());
    std::sort(names.begin(), names.end());
    names.resize(names.size() > keep ? names.size() - keep : 0);
    return names;
}

std::string shorten_log(const std::string& head, const std::string& tail, std::uint64_t cut_bytes) {
    const size_t head_end = head.rfind('\n');
    const size_t tail_start = tail.find('\n');
    return head.substr(0, head_end == std::string::npos ? head.size() : head_end + 1) + "\n[... about " +
           std::to_string((cut_bytes + 1023) / 1024) + " KB in the middle of this log were left out ...]\n\n" +
           tail.substr(tail_start == std::string::npos ? 0 : tail_start + 1);
}

bool save_recent_session(const std::filesystem::path& log_dir, const OpenSession& session, SessionEnding ending,
                         const std::string& detail, std::string& name, std::string& error) {
    error.clear();
    EngineStatusFile status;
    const bool has_status = read_status(log_dir, status);
    const std::time_t last_sign = has_status ? static_cast<std::time_t>(status.updated_unix) : 0;
    std::time_t started = session.started > 0 ? session.started : last_sign;
    const auto folder_name = [&] {
        return local_time_text(started, "%Y-%m-%d_%H-%M-%S") + "_" + session_ending_name(ending);
    };
    // A damaged start time has no folder name of ours, and what has such a name
    // is replaced further down.
    if (!is_recent_session_name(folder_name())) started = std::time(nullptr);
    name = folder_name();

    std::string story = "How it ended:       " + std::string(ending_sentence(ending)) + "\n";
    if (!detail.empty()) story += "What is known:      " + one_line(detail) + "\n";
    story += "Started:            " + local_time_text(started, "%Y-%m-%d %H:%M:%S") + "\n";
    story += "Last sign of life:  " + local_time_text(last_sign, "%Y-%m-%d %H:%M:%S") + "\n";
    if (last_sign >= started) {
        story += "Ran for about:      " + std::to_string((last_sign - started) / 60) + " min " +
                 std::to_string((last_sign - started) % 60) + " s\n";
    }
    if (!session.mode.empty()) story += "Mode:               " + session.mode + "\n";

    const std::filesystem::path recent = recent_sessions_dir(log_dir);
    const std::filesystem::path partial = recent / path_from_utf8(kPartialPrefix + name);
    const std::filesystem::path target = recent / path_from_utf8(name);
    std::error_code fs_error;
    std::filesystem::remove_all(partial, fs_error);
    std::filesystem::create_directories(partial, fs_error);
    bool ok = !fs_error && write_file(partial / kHowItEndedFile, story);
    for (const char* file : {"engine.log", "engine-status.txt"}) {
        std::error_code missing;
        if (ok && std::filesystem::exists(log_dir / file, missing)) {
            ok = write_file(partial / file, read_shortened(log_dir / file));
        }
    }
    if (ok) {
        std::filesystem::remove_all(target, fs_error);
        std::filesystem::rename(partial, target, fs_error);
        ok = !fs_error;
    }
    if (!ok) {
        error = "could not write " + utf8_from_path(target);
        std::filesystem::remove_all(partial, fs_error);
        return false;  // the marker stays: the next start tries again
    }
    std::filesystem::remove(log_dir / kSessionOpenMarker, fs_error);

    std::vector<std::string> names;
    std::vector<std::string> doomed;
    std::filesystem::directory_iterator it(recent, fs_error);
    if (!fs_error) {
        for (const auto& entry : it) {
            std::error_code type_error;
            if (!entry.is_directory(type_error)) continue;
            names.push_back(utf8_from_path(entry.path().filename()));
            const std::string& found = names.back();
            const std::string prefix = kPartialPrefix;
            if (found.rfind(prefix, 0) == 0 && is_recent_session_name(found.substr(prefix.size()))) {
                doomed.push_back(found);  // a save cut short
            }
        }
    }
    const std::vector<std::string> old = recent_sessions_to_prune(names, kRecentSessionsKeep);
    doomed.insert(doomed.end(), old.begin(), old.end());
    for (const std::string& entry_name : doomed) {
        std::filesystem::remove_all(recent / path_from_utf8(entry_name), fs_error);
    }
    return true;
}

int taskbar_state_left_behind(SessionEnding ending, int before, int live, std::time_t last_sign, std::time_t now) {
    constexpr int kAutoHide = 1;
    constexpr std::time_t kDay = 24 * 60 * 60;
    constexpr std::time_t kClockStep = 5 * 60;  // Windows corrects its clock now and then
    if (ending != SessionEnding::Vanished && ending != SessionEnding::WindowsEnded) return -1;
    if (before < 0 || (before & kAutoHide) == 0 || (live & kAutoHide) != 0 || now - last_sign > kDay ||
        last_sign - now > kClockStep) {
        return -1;
    }
    return before;
}

int take_taskbar_state_left_behind(const std::filesystem::path& log_dir, bool (*engine_runs)(unsigned long pid),
                                   int live, std::time_t now) {
    OpenSession session;
    if (!read_open_session(log_dir, session) || engine_runs(session.engine_pid)) return -1;
    std::string detail;
    const SessionEnding ending = ending_from_disk(log_dir, session, detail);
    EngineStatusFile status;
    const std::time_t reported = read_status(log_dir, status) ? static_cast<std::time_t>(status.updated_unix) : 0;
    const int state =
        taskbar_state_left_behind(ending, session.taskbar, live, std::max(session.started, reported), now);
    if (state >= 0) {
        session.taskbar = -1;
        write_open_session(log_dir, session);
    }
    return state;
}

SessionEnding ending_from_disk(const std::filesystem::path& log_dir, const OpenSession& session,
                               std::string& detail) {
    detail.clear();
    EngineStatusFile status;
    if (read_status(log_dir, status)) {
        if (status.state == kStatusStopped) {
            detail = "the app was no longer running when the engine stopped";
            return SessionEnding::Normal;
        }
        if (status.state == kStatusFailed) {
            detail = status.error;
            return SessionEnding::Failed;
        }
        if (!status.phase.empty()) detail = "the engine's last report was \"" + status.phase + "\"";
    } else {
        detail = "the engine never reported anything";
    }
    return session.windows_ending ? SessionEnding::WindowsEnded : SessionEnding::Vanished;
}

bool file_unfinished_session(const std::filesystem::path& log_dir, bool (*engine_runs)(unsigned long pid),
                             SessionEnding& ending, std::string& name, std::string& error) {
    error.clear();
    OpenSession session;
    if (!read_open_session(log_dir, session) || engine_runs(session.engine_pid)) return false;
    std::string detail;
    ending = ending_from_disk(log_dir, session, detail);
    return save_recent_session(log_dir, session, ending, detail, name, error);
}

bool engine_process_runs(unsigned long pid) {
    if (pid == 0) return false;
    HANDLE process = OpenProcess(PROCESS_QUERY_LIMITED_INFORMATION | SYNCHRONIZE, FALSE, pid);
    if (process == nullptr) return false;
    wchar_t path[1024];
    DWORD size = static_cast<DWORD>(std::size(path));
    const bool alive = WaitForSingleObject(process, 0) == WAIT_TIMEOUT;
    const bool named = QueryFullProcessImageNameW(process, 0, path, &size) != FALSE;
    CloseHandle(process);
    // The number may belong to another program by now.
    return alive && named && _wcsicmp(std::filesystem::path(path).filename().c_str(), kEngineExecutableName) == 0;
}

}  // namespace gt
