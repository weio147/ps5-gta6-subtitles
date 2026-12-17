#include "log.hpp"

#include <chrono>
#include <cstdarg>
#include <cstdio>
#include <deque>
#include <mutex>

#ifndef GAMESUB_HOST
#include <unistd.h> // fsync: force each line to storage, so a console panic does not lose the last lines (diagnostic)
#endif

namespace gamesub {
namespace {
std::mutex g_mu;
std::deque<std::string> g_ring;
FILE* g_file = nullptr;
bool g_console = true;
constexpr size_t kRingLines = 400;
const auto g_t0 = std::chrono::steady_clock::now();
} // namespace

void log_set_console(bool on) {
    std::lock_guard<std::mutex> lk(g_mu);
    g_console = on;
}

void log_open_file(const std::string& path) {
    std::lock_guard<std::mutex> lk(g_mu);
    if (g_file) std::fclose(g_file);
    g_file = std::fopen(path.c_str(), "a");
}

void log_line(const char* level, const char* fmt, ...) {
    char body[1024];
    va_list ap;
    va_start(ap, fmt);
    std::vsnprintf(body, sizeof(body), fmt, ap);
    va_end(ap);
    const double t = std::chrono::duration<double>(std::chrono::steady_clock::now() - g_t0).count();
    char line[1100];
    std::snprintf(line, sizeof(line), "[%9.3f] %s %s", t, level, body);

    std::lock_guard<std::mutex> lk(g_mu);
    if (g_console) {
        std::printf("[gamesub] %s\n", line);
        std::fflush(stdout);
    }
    if (g_file) {
        std::fprintf(g_file, "%s\n", line);
        std::fflush(g_file);
#ifndef GAMESUB_HOST
        fsync(fileno(g_file)); // to storage, not just the OS cache: survive a console panic (diagnostic 0.3.4)
#endif
    }
    g_ring.emplace_back(line);
    while (g_ring.size() > kRingLines) g_ring.pop_front();
}

std::vector<std::string> log_snapshot() {
    std::lock_guard<std::mutex> lk(g_mu);
    return {g_ring.begin(), g_ring.end()};
}

} // namespace gamesub
