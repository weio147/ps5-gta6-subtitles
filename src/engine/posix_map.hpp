#pragma once
// PS5 port: map a whole file read-only; if the system refuses the mapping, read the file
// into memory instead so the engine still runs (the errno is kept for the log).
// Used by FpIndex, ConversationCatalog and MappedFile on POSIX targets.
#include <atomic>
#include <cstddef>
#include <cstdio>
#include <string>

namespace gamesub {

inline std::atomic<int> g_map_fallbacks{0};   // files read into memory instead of mapped
inline std::atomic<int> g_map_last_errno{0};  // errno of the last refused mmap

// std::to_string lives in libc++ string.o, which also drags in the wide-char libc imports.
inline std::string int_str(long long v) {
    char b[24];
    std::snprintf(b, sizeof b, "%lld", v);
    return b;
}

} // namespace gamesub

#ifndef _WIN32

#include <cerrno>
#include <cstdlib>
#include <sys/mman.h>
#include <unistd.h>

namespace gamesub {

inline void* map_whole_file(int fd, size_t size, bool& on_heap) {
    on_heap = false;
    void* p = ::mmap(nullptr, size, PROT_READ, MAP_PRIVATE, fd, 0);
    if (p != MAP_FAILED) return p;
    g_map_last_errno.store(errno);
    // Never read a big file into memory beside the game (the police index is ~700 MB, its subtitles ~190 MB): the
    // caller reports the failure instead.
    constexpr size_t kMaxHeapCopy = 128u << 20;
    if (size > kMaxHeapCopy) return nullptr;
    char* h = static_cast<char*>(std::malloc(size ? size : 1));
    if (!h) return nullptr;
    if (::lseek(fd, 0, SEEK_SET) != 0) {
        std::free(h);
        return nullptr;
    }
    size_t got = 0;
    while (got < size) {
        const ssize_t r = ::read(fd, h + got, size - got);
        if (r <= 0) {
            std::free(h);
            return nullptr;
        }
        got += static_cast<size_t>(r);
    }
    on_heap = true;
    g_map_fallbacks.fetch_add(1);
    return h;
}

inline void unmap_whole_file(void* p, size_t size, bool on_heap) {
    if (!p) return;
    if (on_heap)
        std::free(p);
    else
        ::munmap(p, size);
}

} // namespace gamesub

#endif
