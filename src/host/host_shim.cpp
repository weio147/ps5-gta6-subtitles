// PC test build (Windows, llvm-mingw): stand-ins for the PS5-only C parts (sysmon.c,
// notify.c, avcap2_probe.c) so the payload's main loop and engine run on a recorded WAV.
// CPU and memory figures come from the Windows API, so a replay also gives a rough cost.
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <windows.h>
#include <psapi.h>

#include "log.hpp"

#include <chrono>
#include <cstdarg>
#include <cstdio>
#include <cstring>

extern "C" {
#include "avcap2_probe.h"
#include "notify.h"
#include "sysmon.h"
}

namespace {
int64_t ft_us(const FILETIME& a, const FILETIME& b) {
    ULARGE_INTEGER x, y;
    x.LowPart = a.dwLowDateTime;
    x.HighPart = a.dwHighDateTime;
    y.LowPart = b.dwLowDateTime;
    y.HighPart = b.dwHighDateTime;
    return static_cast<int64_t>((x.QuadPart + y.QuadPart) / 10u); // 100 ns units
}
} // namespace

extern "C" {

void log_line(const char* fmt, ...) {
    char buf[900];
    va_list ap;
    va_start(ap, fmt);
    std::vsnprintf(buf, sizeof buf, fmt, ap);
    va_end(ap);
    GS_LOGI("%s", buf);
}

void notify(const char* fmt, ...) {
    char buf[1024];
    va_list ap;
    va_start(ap, fmt);
    std::vsnprintf(buf, sizeof buf, fmt, ap);
    va_end(ap);
    for (char* p = buf; *p; ++p)
        if (*p == '\n') *p = '|';
    GS_LOGI("NOTIFY %s", buf);
}

void sysmon_init(void) {}
void sysmon_close(void) {
    // working set = heap + the index pages read so far; private commit = the engine's own memory
    PROCESS_MEMORY_COUNTERS_EX pmc{};
    if (GetProcessMemoryInfo(GetCurrentProcess(), reinterpret_cast<PROCESS_MEMORY_COUNTERS*>(&pmc), sizeof pmc))
        GS_LOGI("PC memory: peak working set %.1f MB, private commit now %.1f MB, peak %.1f MB",
                pmc.PeakWorkingSetSize / 1048576.0, pmc.PrivateUsage / 1048576.0, pmc.PeakPagefileUsage / 1048576.0);
}
int sysmon_methods(void) { return 0; }
const char* sysmon_cpu_source(void) { return "n/a"; }
int sysmon_mark_take(sysmon_mark* m, int) {
    std::memset(m, 0, sizeof *m);
    return 0;
}
int sysmon_cpu_between(const sysmon_mark*, const sysmon_mark*, int, sysmon_cpu*) { return -1; }
int sysmon_format_cpu(const sysmon_cpu*, char* out, size_t cap) { return std::snprintf(out, cap, "n/a"); }
uint64_t sysmon_now_us(void) {
    return static_cast<uint64_t>(std::chrono::duration_cast<std::chrono::microseconds>(
                                     std::chrono::steady_clock::now().time_since_epoch())
                                     .count());
}
int64_t sysmon_proc_cpu_us(void) {
    FILETIME c, e, k, u;
    if (!GetProcessTimes(GetCurrentProcess(), &c, &e, &k, &u)) return -1;
    return ft_us(k, u);
}
int64_t sysmon_proc_clock_us(void) { return -1; }
void sysmon_log_idle_raw(const char*) {}
int64_t sysmon_thread_cpu_us(void) {
    FILETIME c, e, k, u;
    if (!GetThreadTimes(GetCurrentThread(), &c, &e, &k, &u)) return -1;
    return ft_us(k, u);
}
long sysmon_maxrss_kb(void) {
    PROCESS_MEMORY_COUNTERS pmc{};
    if (!GetProcessMemoryInfo(GetCurrentProcess(), &pmc, sizeof pmc)) return -1;
    return static_cast<long>(pmc.PeakWorkingSetSize / 1024u);
}
int64_t sysmon_flex_avail(void) { return -1; }
int64_t sysmon_sys_free(int64_t* total) {
    if (total) *total = -1;
    return -1;
}
int sysmon_current_cpu(void) { return static_cast<int>(GetCurrentProcessorNumber()); }
uint64_t sysmon_affinity(void) { return 0; }

avcap* avcap_open(avcap_status* st) {
    std::memset(st, 0, sizeof *st);
    st->auth_mode = -1;
    std::snprintf(st->stage, sizeof st->stage, "PC build: set audio_source=replay");
    return nullptr;
}
int avcap_read(avcap*, void*, size_t, unsigned char*, int) { return static_cast<int>(AVCAP2_ENDED); }
int avcap_restart(avcap*) { return -1; }
void avcap_close(avcap*) {}

} // extern "C"
