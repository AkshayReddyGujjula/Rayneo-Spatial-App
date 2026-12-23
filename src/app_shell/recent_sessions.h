#pragma once

// The text logs of the last few sessions, whatever their length and however
// they ended: logs/recent/<start time>_<ending>/ with engine.log (middle cut
// out when it is long), the final engine-status.txt and how-it-ended.txt. No
// sensor recordings; those are only in the archives of session_logs.h, which
// work as before. At most kRecentSessionsKeep folders of at most
// kRecentLogHeadBytes + kRecentLogTailBytes each: under 4 MB in all.
//
// While a session runs, logs/session-open.txt says so. A session that ends
// under the controller's eyes removes it; when the engine and the controller
// were both killed it is still there, and the next controller start (or, at the
// latest, the next engine start, before the logs are cleared) files the session
// as "vanished".

#include <cstddef>
#include <cstdint>
#include <ctime>
#include <filesystem>
#include <string>
#include <vector>

namespace gt {

inline constexpr std::size_t kRecentSessionsKeep = 5;
inline constexpr std::uint64_t kRecentLogHeadBytes = 256u << 10;
inline constexpr std::uint64_t kRecentLogTailBytes = 512u << 10;
inline constexpr const char* kSessionOpenMarker = "session-open.txt";
inline constexpr const char* kHowItEndedFile = "how-it-ended.txt";

enum class SessionEnding {
    Normal,
    Failed,
    Vanished,      // no goodbye: neither the engine nor the controller recorded an end
    WindowsEnded,  // Windows was signing out or shutting down
};
const char* session_ending_name(SessionEnding ending);  // "normal", "failed", "vanished", "windows-ended"

struct OpenSession {
    std::time_t started = 0;
    unsigned long engine_pid = 0;
    std::string mode;
    bool windows_ending = false;
    int taskbar = -1;  // the taskbar state before the session (ABM_GETSTATE), -1 = unknown
};

std::filesystem::path recent_sessions_dir(const std::filesystem::path& log_dir);

// The marker of a running session.
bool write_open_session(const std::filesystem::path& log_dir, const OpenSession& session);
bool read_open_session(const std::filesystem::path& log_dir, OpenSession& session);
// Adds "Windows is ending" to the marker, if there is one.
void note_windows_ending(const std::filesystem::path& log_dir);

// Copies the session's text logs into logs/recent, removes the marker and all
// but the newest kRecentSessionsKeep. detail: the reason, if one is known.
// name receives the folder's name.
bool save_recent_session(const std::filesystem::path& log_dir, const OpenSession& session, SessionEnding ending,
                         const std::string& detail, std::string& name, std::string& error);

// How a session ended that nobody saw end, from the engine's last status.
SessionEnding ending_from_disk(const std::filesystem::path& log_dir, const OpenSession& session,
                               std::string& detail);

// The taskbar state to hand back after a session that nobody was left to clean
// up, or -1: only when auto-hide was on before it, is off now, and the session
// ended less than a day ago (later it may well be the user's own choice). A last
// sign from the future proves nothing.
int taskbar_state_left_behind(SessionEnding ending, int before, int live, std::time_t last_sign, std::time_t now);
// The same for the session whose marker is in log_dir, once its engine is gone.
// Independent of saving its logs. The marker forgets the setting, so it is
// handed back once.
int take_taskbar_state_left_behind(const std::filesystem::path& log_dir, bool (*engine_runs)(unsigned long pid),
                                   int live, std::time_t now);

// Files a session whose marker is still there although it no longer runs.
// False when there is none, its engine still runs, or it could not be saved
// (then error says why).
bool file_unfinished_session(const std::filesystem::path& log_dir, bool (*engine_runs)(unsigned long pid),
                             SessionEnding& ending, std::string& name, std::string& error);

// True while pid is a running spatial_desk.exe.
bool engine_process_runs(unsigned long pid);

// "2026-12-23_11-43-10_vanished": only these are ever pruned.
bool is_recent_session_name(const std::string& name);
std::vector<std::string> recent_sessions_to_prune(std::vector<std::string> names, std::size_t keep);

// The text with its middle replaced by one line when it is longer than
// head + tail; cut at line ends.
std::string shorten_log(const std::string& head, const std::string& tail, std::uint64_t cut_bytes);

}  // namespace gt
