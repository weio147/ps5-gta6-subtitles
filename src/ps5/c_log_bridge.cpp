// The C capture code (avcap2_probe.c, sysmon.c, creds.c) logs through log_line(fmt, ...);
// in the payload that goes into the one GameSub log.
#include "log.hpp"

#include <cstdarg>
#include <cstdio>

extern "C" void log_line(const char* fmt, ...) {
    char buf[900];
    va_list ap;
    va_start(ap, fmt);
    std::vsnprintf(buf, sizeof buf, fmt, ap);
    va_end(ap);
    GS_LOGI("%s", buf);
}
