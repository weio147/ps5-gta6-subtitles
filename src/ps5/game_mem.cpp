// The game's memory on the PS5, on the eboot.bin process that carries a ps5-mvfg overlay block. Only the small overlay
// block is written into the game; nothing of the game itself, and (version 3) not the picture buffers either.
//
// Pictures: the payload does NOT write ps5-mvfg's picture buffers cross-process - version 2 tried both the debugger
// service (it STOPS the whole game on every call: a 15 MiB picture stutters it and deadlocks with the present thread -
// 2026-12-13 it hung the overlay thread and took the console down) and the kernel direct map (it panicked on a buffer
// page). Instead the payload writes each picture to a file (publish_picture -> GS_DIR/pic-<buf>.bin) and ps5-mvfg
// reads it into its own buffers in its own process. The only thing written into the game is the small block.
//
// The block goes through the kernel's direct map (DMAP), exactly as GTA6-FM writes into the game: walk the game's page
// tables for each page (v2p) and read/write the physical memory through the direct map. This does not stop the game.
// It is used only after a self-check: the block is read through the DMAP and must match what the debugger service
// reads there (a wrong walk is refused, not written). The block is in the game's static .bss, where this is safe
// (proven 2026-12-13: the block's DMAP reads/writes worked; only writing an aligned_alloc buffer page panicked).
//
// kernel_get_proc / kernel_getlong / kernel_copyin / kernel_copyout and the pmap walk are GTA6-FM's approach
// (mastersword64/GTA6-FM, GPL-3.0). Every kernel call here holds g_kmu (the primitive is one for the whole process).
#ifndef GAMESUB_HOST
#include "overlay.hpp"

#include "gs_bridge.h"
#include "log.hpp"

#include <chrono>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <mutex>
#include <string>
#include <vector>

#include <fcntl.h>
#include <sys/types.h>
#include <sys/sysctl.h>
#include <sys/user.h>
#include <unistd.h>

extern "C" {
#include <ps5/kernel.h>
}

namespace gamesub {
namespace {

std::mutex g_kmu; // the kernel primitives: one call at a time
constexpr uint64_t kPtAddr = 0x000ffffffffff000ull; // x86-64 page-table entry: the physical-address bits
constexpr double kGuardClearS = 180.0;              // the crash guard goes after this long of pictures without trouble

double mono_s() {
    return std::chrono::duration<double>(std::chrono::steady_clock::now().time_since_epoch()).count();
}

// ---- the crash guard file (see overlay.hpp); its state under g_kmu
std::string g_guard_path, g_guard_dir, g_guard_ver;

void sync_dir() {
    if (g_guard_dir.empty()) return;
    const int d = open(g_guard_dir.c_str(), O_RDONLY);
    if (d >= 0) {
        fsync(d);
        close(d);
    }
}

bool guard_make(pid_t pid) {
    if (g_guard_path.empty()) return false;
    const int fd = open(g_guard_path.c_str(), O_WRONLY | O_CREAT | O_TRUNC, 0666);
    if (fd < 0) return false;
    char b[96];
    const int n = std::snprintf(b, sizeof b, "%s\ngame pid %d\n", g_guard_ver.c_str(), static_cast<int>(pid));
    const bool ok = n > 0 && write(fd, b, static_cast<size_t>(n)) == n && fsync(fd) == 0;
    close(fd);
    sync_dir(); // the file's name in the folder too: on the disk before the first picture
    return ok;
}

void guard_remove() {
    if (g_guard_path.empty()) return;
    unlink(g_guard_path.c_str());
    sync_dir();
}

class ProcMem : public hud::GameMem {
public:
    explicit ProcMem(pid_t pid) : pid_(pid) {}
    ~ProcMem() override {
        std::lock_guard<std::mutex> lk(g_kmu);
        if (guard_on_) guard_remove(); // let go cleanly without the console having gone down
    }
    bool read(uint64_t addr, void* dst, size_t n) override {
        std::lock_guard<std::mutex> lk(g_kmu);
        return dmap_ok_ ? prw(addr, dst, n, false) : kernel_proc_copyout(pid_, static_cast<intptr_t>(addr), dst, n) == 0;
    }
    bool write(uint64_t addr, const void* src, size_t n) override {
        std::lock_guard<std::mutex> lk(g_kmu);
        if (dmap_ok_) return prw(addr, const_cast<void*>(src), n, true);
        return kernel_proc_copyin(pid_, src, static_cast<intptr_t>(addr), n) == 0; // discovery only
    }
    bool prepare_pixels(uint64_t block_va, uint64_t buf0, uint64_t buf1, std::string& why) override;
    // FM slot only (GTA6-FM's mechanism): write pixels into the slot's buffers through the direct map.
    bool write_pixels(uint64_t addr, const void* src, size_t n) override {
        std::lock_guard<std::mutex> lk(g_kmu);
        if (!dmap_ok_) return false;
        return prw(addr, const_cast<void*>(src), n, true);
    }
    // GS layer (version 3): write this picture to GS_DIR/pic-<buf>.bin. ps5-mvfg reads it into its own buffers; the
    // payload never writes those buffers cross-process. The crash guard is armed here, before present_gs writes the
    // block's seq, so if anything from here on takes the console down the next run of this build skips the layer.
    bool publish_picture(int buf, const void* data, size_t n) override {
        if (buf < 0 || buf > 1 || !data || !n) return false;
        {
            std::lock_guard<std::mutex> lk(g_kmu);
            if (!guard_on_ && !guard_done_) { // on the disk before the first picture of this game
                guard_on_ = true;
                guard_t_ = mono_s();
                if (!guard_make(pid_))
                    GS_LOGW("game memory: the guard file %s could not be made", g_guard_path.c_str());
            }
        }
        char path[64];
        std::snprintf(path, sizeof path, "%s/pic-%d.bin", GS_DIR, buf);
        const bool trace = px_calls_ < 20;
        if (trace) GS_LOGI("game memory: picture #%llu -> %s, %zu bytes ...", (unsigned long long)px_calls_, path, n);
        const int fd = open(path, O_WRONLY | O_CREAT | O_TRUNC, 0666);
        if (fd < 0) {
            GS_LOGW("game memory: can not write %s", path);
            return false;
        }
        const auto* p = static_cast<const uint8_t*>(data);
        size_t left = n;
        bool ok = true;
        while (left) {
            const ssize_t w = ::write(fd, p, left);
            if (w <= 0) {
                ok = false;
                break;
            }
            p += w;
            left -= static_cast<size_t>(w);
        }
        close(fd);
        if (!ok) {
            GS_LOGW("game memory: short write to %s", path);
            return false;
        }
        if (trace) GS_LOGI("game memory: picture #%llu ok", (unsigned long long)px_calls_);
        px_calls_++;
        px_bytes_ += n;
        std::lock_guard<std::mutex> lk(g_kmu);
        if (guard_on_ && mono_s() - guard_t_ > kGuardClearS) {
            guard_remove();
            guard_on_ = false;
            guard_done_ = true;
            GS_LOGI("game memory: pictures shown for %.0f s without trouble (%.1f MB written) - crash guard removed",
                    kGuardClearS, static_cast<double>(px_bytes_) / 1048576.0);
        }
        return true;
    }
    pid_t pid() const { return pid_; }

private:
    // the game's physical address of va, and the end of its page; (uint64_t)-1 if not mapped (GTA6-FM's v2p)
    uint64_t v2p(uint64_t va, uint64_t& end) {
        uint64_t e = cr3_ & kPtAddr;
        for (int sh = 39; sh >= 12; sh -= 9) {
            e = kernel_getlong(static_cast<intptr_t>(dmap_ + e + ((va >> sh) & 0x1ffu) * 8u));
            if (!(e & 1u)) return ~0ull;
            if ((e & 0x80u) || sh == 12) {
                const uint64_t size = 1ull << sh;
                e &= (((1ull << 52) - 1) & ~(size - 1));
                e |= va & (size - 1);
                end = (e | (size - 1)) + 1;
                return e;
            }
            e &= kPtAddr;
        }
        return ~0ull;
    }
    // read (w=false) or write (w=true) len bytes at the game va, through the direct map, page by page (GTA6-FM's prw)
    bool prw(uint64_t va, void* buf, size_t len, bool w) {
        auto* p = static_cast<uint8_t*>(buf);
        while (len) {
            uint64_t end = 0;
            const uint64_t pa = v2p(va, end);
            if (pa == ~0ull || end <= pa) return false;
            size_t c = static_cast<size_t>(end - pa);
            if (c > len) c = len;
            const int rc = w ? kernel_copyin(p, static_cast<intptr_t>(dmap_ + pa), c)
                             : kernel_copyout(static_cast<intptr_t>(dmap_ + pa), p, c);
            if (rc) return false;
            va += c;
            p += c;
            len -= c;
        }
        return true;
    }
    // the direct map reads the same bytes at va as the debugger service does: the walk is right for this memory
    bool same_both_ways(uint64_t va) {
        uint8_t via_dbg[64], via_map[64];
        if (kernel_proc_copyout(pid_, static_cast<intptr_t>(va), via_dbg, sizeof via_dbg) != 0) return false;
        if (!prw(va, via_map, sizeof via_map, false)) return false;
        return std::memcmp(via_dbg, via_map, sizeof via_dbg) == 0;
    }

    pid_t pid_;
    bool dmap_ok_ = false;
    int state_ = 0; // 0 not checked, 1 ok, -1 not usable
    std::string why_;
    uint64_t dmap_ = 0, cr3_ = 0;
    bool guard_on_ = false, guard_done_ = false;
    double guard_t_ = 0;
    uint64_t px_bytes_ = 0, px_calls_ = 0;
};

// a game whose pictures turned out not writable safely: not tried again (until another game process)
pid_t g_bad_pid = -1;
std::string g_bad_why;

bool ProcMem::prepare_pixels(uint64_t block_va, uint64_t buf0, uint64_t buf1, std::string& why) {
    std::lock_guard<std::mutex> lk(g_kmu);
    if (pid_ == g_bad_pid) state_ = -1, why_ = g_bad_why;
    if (state_) {
        why = why_;
        return state_ > 0;
    }
    state_ = -1;
    const intptr_t proc = kernel_get_proc(pid_);
    uint64_t vms = 0, pm[2] = {0, 0};
    if (!proc) {
        why_ = "the game's process not found in the kernel";
    } else if (!KERNEL_OFFSET_PROC_P_VMSPACE || !KERNEL_OFFSET_VMSPACE_VM_PMAP) {
        why_ = "no kernel offsets for this firmware";
    } else if (!(vms = kernel_getlong(proc + KERNEL_OFFSET_PROC_P_VMSPACE))) {
        why_ = "the game's address space not found";
    } else if (kernel_copyout(static_cast<intptr_t>(vms + KERNEL_OFFSET_VMSPACE_VM_PMAP + 0x20u), pm, sizeof pm) != 0 ||
               !pm[0] || !pm[1] || pm[0] < pm[1]) {
        why_ = "the game's page tables not found";
    } else {
        dmap_ = pm[0] - pm[1]; // the direct map's base (pml4's direct-map VA minus its physical address)
        cr3_ = pm[1];
        // the walk must agree with the debugger service for the block. Version 3 writes only the block cross-process,
        // not the picture buffers (ps5-mvfg reads those from files); the block is in the game's static .bss, where the
        // direct-map write is safe - proven 2026-12-13, when only an aligned_alloc buffer page panicked.
        (void)buf0;
        (void)buf1;
        if (!same_both_ways(block_va)) {
            why_ = "the direct map does not match the block";
        } else {
            state_ = 1;
            dmap_ok_ = true;
        }
    }
    if (state_ > 0) {
        GS_LOGI("game memory: the block goes through the kernel's direct map (dmap 0x%llx, cr3 0x%llx), checked "
                "against the debugger service; pictures go to files ps5-mvfg reads",
                static_cast<unsigned long long>(dmap_), static_cast<unsigned long long>(cr3_));
    } else {
        GS_LOGW("game memory: pictures can not be written safely: %s - notifications this session", why_.c_str());
        g_bad_pid = pid_;
        g_bad_why = why_;
    }
    why = why_;
    return state_ > 0;
}

std::vector<pid_t> game_pids() {
    std::vector<pid_t> out;
    int mib[4] = {CTL_KERN, KERN_PROC, KERN_PROC_PROC, 0};
    size_t sz = 0;
    if (sysctl(mib, 4, nullptr, &sz, nullptr, 0) != 0 || !sz) return out;
    sz += 16 * sizeof(struct kinfo_proc);
    std::vector<uint8_t> buf(sz);
    if (sysctl(mib, 4, buf.data(), &sz, nullptr, 0) != 0) return out;
    for (size_t off = 0; off + sizeof(int) <= sz;) {
        const auto* ki = reinterpret_cast<const struct kinfo_proc*>(buf.data() + off);
        if (ki->ki_structsize <= 0) break;
        off += static_cast<size_t>(ki->ki_structsize);
        if (ki->ki_pid > 0 && std::strncmp(ki->ki_comm, "eboot.bin", 9) == 0) out.push_back(ki->ki_pid);
    }
    return out;
}

} // namespace

bool layer_guard_check(const std::string& root, const char* version, std::string& info) {
    std::lock_guard<std::mutex> lk(g_kmu);
    g_guard_dir = root;
    g_guard_path = root + "/layer-guard.txt";
    g_guard_ver = version;
    FILE* f = std::fopen(g_guard_path.c_str(), "r");
    if (!f) return true;
    char line[160] = {}, line2[160] = {};
    if (!std::fgets(line, sizeof line, f)) line[0] = 0;
    if (!std::fgets(line2, sizeof line2, f)) line2[0] = 0;
    std::fclose(f);
    line[std::strcspn(line, "\r\n")] = 0;
    line2[std::strcspn(line2, "\r\n")] = 0;
    if (g_guard_ver == line) {
        info = "the last session of this build (" + g_guard_ver + ", " + line2 + ") ended while it was showing " +
               "pictures on the TV (the console went down?) - no on-TV layer this run; another build tries " +
               "again, or delete " + g_guard_path;
        return false;
    }
    guard_remove();
    info = std::string("an earlier build's guard (") + line + ") removed";
    return true;
}

std::unique_ptr<hud::GameMem> open_game_memory(std::string& info) {
    const std::vector<pid_t> pids = game_pids();
    if (pids.empty()) {
        info = "no game running";
        return nullptr;
    }
    // the game with one of the blocks: GTA6 under ps5-mvfg
    for (pid_t pid : pids) {
        auto m = std::make_unique<ProcMem>(pid);
        uint64_t gs = 0, fm = 0;
        const bool r1 = m->read(GS_GAME_BASE + GS_BRIDGE_RVA, &gs, sizeof gs);
        const bool r2 = m->read(GS_GAME_BASE + GS_FM_BRIDGE_RVA, &fm, sizeof fm);
        if ((r1 && gs == GS_BRIDGE_MAGIC) || (r2 && fm == GS_FM_BRIDGE_MAGIC)) {
            char b[64];
            std::snprintf(b, sizeof b, "game pid %d", static_cast<int>(pid));
            info = b;
            return m;
        }
    }
    char b[160];
    std::snprintf(b, sizeof b,
                  "game running (pid %d) but no ps5-mvfg overlay block in it (ps5-mvfg not loaded, or neither "
                  "/data/gamesub nor /data/gta6-fm existed when the game started)",
                  static_cast<int>(pids.front()));
    info = b;
    return nullptr;
}

} // namespace gamesub
#endif
