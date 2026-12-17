#pragma once
// The few calls that differ between the PS5 payload and the PC test build (GAMESUB_HOST:
// Windows, llvm-mingw), so main.cpp keeps a single code path. The PC build runs the same
// engine and main loop on a recorded WAV (audio_source=replay).
#include <cerrno>
#include <cstdint>
#include <sys/stat.h>
#include <unistd.h>

#ifdef GAMESUB_HOST
#include <direct.h>
#include <process.h>
#else
#include <signal.h>
extern "C" {
#include <ps5/kernel.h>
}
#endif

namespace plat {

inline void ignore_sigpipe() {
#ifndef GAMESUB_HOST
    signal(SIGPIPE, SIG_IGN);
#endif
}

inline void make_dir(const char* path) {
#ifdef GAMESUB_HOST
    _mkdir(path);
#else
    ::mkdir(path, 0755);
#endif
}

/** false only when the process is known to be gone. */
inline bool pid_alive(int pid) {
#ifdef GAMESUB_HOST
    (void)pid;
    return false; // the PC build never runs twice at once
#else
    return !(::kill(pid, 0) != 0 && errno == ESRCH);
#endif
}

inline unsigned fw_version() {
#ifdef GAMESUB_HOST
    return 0;
#else
    return static_cast<unsigned>(kernel_get_fw_version());
#endif
}

/** A data folder given on the command line (PS5: absolute paths only). */
inline bool root_arg_ok(const char* a) {
#ifdef GAMESUB_HOST
    return a && a[0];
#else
    return a && a[0] == '/' && a[1];
#endif
}

inline const char* default_root() {
#ifdef GAMESUB_HOST
    return "gamesub-root"; // or argv[1]
#else
    return "/data/gamesub";
#endif
}

} // namespace plat
