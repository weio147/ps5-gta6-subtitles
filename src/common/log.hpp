#pragma once
// Tiny thread-safe logger: stdout + optional file + in-memory ring (served at /log).

#include <string>
#include <vector>

namespace gamesub {

void log_open_file(const std::string& path);
/** Also print to stdout (default on). A PS5 payload turns it off: its stdout may be the
 *  sender's socket, gone once the ELF is delivered. */
void log_set_console(bool on);
void log_line(const char* level, const char* fmt, ...)
#if defined(__GNUC__) || defined(__clang__)
    __attribute__((format(printf, 2, 3)))
#endif
    ;
std::vector<std::string> log_snapshot();

} // namespace gamesub

#define GS_LOGI(...) ::gamesub::log_line("I", __VA_ARGS__)
#define GS_LOGW(...) ::gamesub::log_line("W", __VA_ARGS__)
#define GS_LOGE(...) ::gamesub::log_line("E", __VA_ARGS__)
