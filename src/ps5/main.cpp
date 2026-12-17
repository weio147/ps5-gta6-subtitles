// GameSub for PS5 - Chinese subtitles for GTA6 audio the game leaves uncaptioned
// (NPC chatter, radio, song lyrics).
//
// First on-console build: the system's Remote Play audio mix (libSceAvcap2, the game
// process is not touched) -> GameSub recognition engine -> subtitles in the log and as
// system notifications, plus a resource line every few seconds. Sending the ELF again
// stops a running instance.
//
// Kept light because it runs beside GTA6 and ps5-mvfg: mono input, one engine worker,
// a step every 500 ms, audio drained every 40 ms (the system keeps 200-400 ms), the
// fingerprint indexes mapped read-only.
//
// GPL-3.0-or-later. Engine: gtavi-radio-zh-android (port of Veyra-LocalizationPlus GameSub).
#include "config.hpp"
#include "font.hpp"
#include "hud.hpp"
#include "log.hpp"
#include "mapped_file.hpp"
#include "posix_map.hpp"
#include "recognition_session.hpp"
#include "subs_db.hpp"
#include "overlay.hpp"
#include "platform.hpp"

extern "C" {
#include "avcap2_probe.h"
#include "notify.h"
#include "sysmon.h"
}

#include <algorithm>
#include <atomic>
#include <chrono>
#include <cmath>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <memory>
#include <string>
#include <thread>
#include <vector>

#include <errno.h>
#include <sys/stat.h>
#include <unistd.h>

namespace gs = gamesub;

namespace {

constexpr const char* kVersion = "0.3.8";

std::atomic<bool> g_stop{false};

uint64_t now_us() {
    return static_cast<uint64_t>(std::chrono::duration_cast<std::chrono::microseconds>(
                                     std::chrono::steady_clock::now().time_since_epoch())
                                     .count());
}
double now_s() { return static_cast<double>(now_us()) / 1e6; }

bool exists(const std::string& p) {
    struct stat st {};
    return ::stat(p.c_str(), &st) == 0;
}

double db(double amp) { return amp > 1e-9 ? 20.0 * std::log10(amp) : -180.0; }

// ---------------------------------------------------------------------------------------------
// One instance at a time: sending the ELF again asks the running one to stop.

struct Paths {
    std::string root, packs, log, log_prev, ini, pid, stop;
    explicit Paths(const std::string& r)
        : root(r), packs(r + "/packs"), log(r + "/gamesub.log"), log_prev(r + "/gamesub.prev.log"),
          ini(r + "/gamesub.ini"), pid(r + "/gamesub.pid"), stop(r + "/stop") {}
};

int read_pid(const std::string& path) {
    FILE* f = std::fopen(path.c_str(), "r");
    if (!f) return 0;
    char buf[32] = {0};
    const int pid = std::fgets(buf, sizeof buf, f) ? std::atoi(buf) : 0;
    std::fclose(f);
    return pid;
}

void write_text(const std::string& path, const std::string& text) {
    FILE* f = std::fopen(path.c_str(), "w");
    if (!f) return;
    std::fputs(text.c_str(), f);
    std::fclose(f);
}

/** true: another instance was running and has stopped, so this one only turned it off. */
bool stop_running_instance(const Paths& p) {
    const int pid = read_pid(p.pid);
    if (pid <= 0 || pid == getpid()) return false;
    if (!plat::pid_alive(pid)) {
        std::remove(p.pid.c_str());
        return false;
    }
    write_text(p.stop, "stop\n");
    for (int i = 0; i < 80; ++i) { // it checks once a second; allow 8 s
        if (!exists(p.pid)) return true;
        usleep(100000);
    }
    // nobody answered: a stale pid file pointing at some other process
    std::remove(p.stop.c_str());
    std::remove(p.pid.c_str());
    return false;
}

// ---------------------------------------------------------------------------------------------
// Packs: packs/<kind>/fp_index.bin (GSFPIDX1) + subs.bin (GSSUB1) [+ npc/conversations.bin]

struct Pack {
    std::string kind;   // radio | music | npc | police (the police index lives in the session's PoliceMatcher)
    int role = 0;       // gs::LibDomainRole
    std::shared_ptr<gs::FpIndex> index;
    gs::SubsDb subs;
    uint64_t bytes = 0;
    uint64_t lines = 0; // captions shown
};

const char* kind_zh(const std::string& kind) {
    return kind == "npc" ? "路人" : kind == "music" ? "音乐" : kind == "police" ? "警情" : "电台";
}

std::vector<std::unique_ptr<Pack>> load_packs(const gs::Config& cfg, const Paths& p, std::string& conv_path) {
    struct K {
        const char* name;
        bool on;
        int role;
    };
    const K kinds[] = {{"radio", cfg.radio_enabled, 0}, {"music", cfg.music_enabled, 0}, {"npc", cfg.npc_enabled, 1}};
    std::vector<std::unique_ptr<Pack>> out;
    for (const K& k : kinds) {
        if (!k.on) continue;
        const std::string dir = p.packs + "/" + k.name;
        const std::string fp = dir + "/fp_index.bin", subs = dir + "/subs.bin";
        if (!exists(fp) || !exists(subs)) {
            GS_LOGW("pack %s: %s or %s missing, skipped", k.name, fp.c_str(), subs.c_str());
            continue;
        }
        auto pk = std::make_unique<Pack>();
        pk->kind = k.name;
        pk->role = k.role;
        std::string err;
        const uint64_t t0 = now_us();
        if (!pk->subs.open(subs, err)) {
            GS_LOGE("pack %s: %s", k.name, err.c_str());
            continue;
        }
        pk->index = std::make_shared<gs::FpIndex>();
        if (!pk->index->open(fp, err)) {
            GS_LOGE("pack %s: %s", k.name, err.c_str());
            continue;
        }
        pk->index->set_track_durations(pk->subs.durations());
        pk->bytes = gs::file_size(fp) + gs::file_size(subs);
        GS_LOGI("pack %s: %u tracks, %u cues, %.1f MB, opened in %.0f ms", k.name, pk->index->track_count(),
                pk->subs.cue_count(), static_cast<double>(pk->bytes) / 1048576.0,
                static_cast<double>(now_us() - t0) / 1000.0);
        if (k.role == 1 && exists(dir + "/conversations.bin")) conv_path = dir + "/conversations.bin";
        out.push_back(std::move(pk));
    }
    // police last: its lib index is the one after the indices the session matches itself
    if (cfg.police_enabled) {
        const std::string dir = p.packs + "/police";
        static const char* const files[] = {"fp_index.bin", "subs.bin", "dct.entries.bin", "dct.packets.bin",
                                            "spectral.entries.bin", "spectral.packets.bin"};
        std::string missing;
        uint64_t bytes = 0;
        for (const char* f : files) {
            if (!exists(dir + "/" + f))
                missing += std::string(missing.empty() ? "" : ", ") + f;
            else
                bytes += gs::file_size(dir + "/" + f);
        }
        auto pk = std::make_unique<Pack>();
        std::string err;
        if (!missing.empty()) {
            GS_LOGW("pack police: %s missing in %s, skipped", missing.c_str(), dir.c_str());
        } else if (!pk->subs.open(dir + "/subs.bin", err)) {
            GS_LOGE("pack police: %s", err.c_str());
        } else {
            pk->kind = "police";
            pk->role = 1;
            pk->bytes = bytes;
            out.push_back(std::move(pk));
        }
    }
    return out;
}

// ---------------------------------------------------------------------------------------------
// Audio sources

struct AudioStats {
    std::atomic<uint64_t> reads{0}, empty{0}, overruns{0}, errors{0}, restarts{0}, frames{0};
    std::atomic<int64_t> thread_cpu_us{0};
    std::atomic<float> peak{0.f}; // since the last stats line
    std::atomic<bool> ended{false};
};

/** 1 = int16 pairs, 0 = float32, -1 = not enough non-zero data yet (same test as the probe). */
int detect_s16(const void* p, int bytes) {
    const uint32_t* w = static_cast<const uint32_t*>(p);
    int nz = 0, bad = 0;
    for (int k = 0; k < bytes / 4; ++k) {
        const uint32_t e = (w[k] >> 23) & 0xFF;
        if (!w[k] || w[k] == 0x80000000u) continue;
        ++nz;
        if (e == 0xFF || e > 0x7F || e < 0x50) ++bad;
    }
    if (nz < 64) return -1;
    return bad * 4 > nz ? 1 : 0;
}

void note_peak(AudioStats* st, const float* x, size_t n) {
    float pk = 0.f;
    for (size_t i = 0; i < n; ++i) {
        const float a = std::fabs(x[i]);
        if (a > pk) pk = a;
    }
    float cur = st->peak.load(std::memory_order_relaxed);
    while (pk > cur && !st->peak.compare_exchange_weak(cur, pk)) {
    }
}

void avcap_thread(avcap* cap, gs::RecognitionSession* s, int poll_ms, AudioStats* st) {
    alignas(64) static float buf[0x2000 / sizeof(float)]; // one ReadAudio: 1024 stereo float frames
    static float mono[2048];
    unsigned char meta[AVCAP2_META_SIZE];
    int fmt = -1, checks = 0;
    uint64_t last_data = now_us(), last_restart = last_data, last_cpu = 0;

    while (!g_stop.load(std::memory_order_relaxed)) {
        const int got = avcap_read(cap, buf, sizeof buf, meta, 1);
        const uint64_t now = now_us();
        if (now - last_cpu > 1000000) {
            st->thread_cpu_us.store(sysmon_thread_cpu_us());
            last_cpu = now;
        }
        if (got > 0) {
            const int n = got > static_cast<int>(sizeof buf) ? static_cast<int>(sizeof buf) : got;
            if (fmt < 0 && checks++ < 64) {
                fmt = detect_s16(buf, n);
                if (fmt >= 0) GS_LOGI("audio: %s stereo, %d bytes per read", fmt ? "int16" : "float32", n);
            }
            size_t frames;
            if (fmt == 1) {
                const int16_t* si = reinterpret_cast<const int16_t*>(buf);
                frames = static_cast<size_t>(n) / 4;
                for (size_t i = 0; i < frames; ++i)
                    mono[i] = (static_cast<float>(si[2 * i]) + static_cast<float>(si[2 * i + 1])) * (0.5f / 32768.f);
            } else {
                frames = static_cast<size_t>(n) / 8;
                for (size_t i = 0; i < frames; ++i) mono[i] = 0.5f * (buf[2 * i] + buf[2 * i + 1]);
            }
            note_peak(st, mono, frames);
            s->push_float(mono, frames);
            st->reads++;
            st->frames += frames;
            last_data = now;
            continue; // drain: more may be waiting
        }
        const unsigned u = static_cast<unsigned>(got);
        if (u == AVCAP2_EMPTY) {
            st->empty++;
            if (now - last_data > 5000000 && now - last_restart > 15000000) {
                GS_LOGW("audio: no data for %.0f s, restarting capture", static_cast<double>(now - last_data) / 1e6);
                if (avcap_restart(cap) == 0) st->restarts++;
                last_restart = now_us();
            } else {
                usleep(static_cast<unsigned>(poll_ms) * 1000u);
            }
        } else if (u == AVCAP2_OVERRUN) {
            st->overruns++;
        } else {
            if (++st->errors <= 10) GS_LOGW("audio: ReadAudio rv=%#x", u);
            if ((u == AVCAP2_ENDED || now - last_data > 2000000) && now - last_restart > 3000000) {
                if (avcap_restart(cap) == 0) st->restarts++;
                last_restart = now_us();
            } else {
                usleep(50000);
            }
        }
    }
    st->thread_cpu_us.store(sysmon_thread_cpu_us());
}

struct Wav {
    FILE* f = nullptr;
    int rate = 0, channels = 0;
    uint64_t frames = 0;
};

uint32_t rd32(const unsigned char* b) { return b[0] | (b[1] << 8) | (b[2] << 16) | (static_cast<uint32_t>(b[3]) << 24); }
uint16_t rd16(const unsigned char* b) { return static_cast<uint16_t>(b[0] | (b[1] << 8)); }

bool wav_open(const std::string& path, Wav& w, std::string& err) {
    w.f = std::fopen(path.c_str(), "rb");
    if (!w.f) {
        err = "cannot open " + path;
        return false;
    }
    unsigned char h[12];
    if (std::fread(h, 1, 12, w.f) != 12 || std::memcmp(h, "RIFF", 4) != 0 || std::memcmp(h + 8, "WAVE", 4) != 0) {
        err = "not a RIFF/WAVE file";
        return false;
    }
    int bits = 0;
    for (;;) {
        unsigned char c[8];
        if (std::fread(c, 1, 8, w.f) != 8) {
            err = "no data chunk";
            return false;
        }
        const uint32_t size = rd32(c + 4);
        if (std::memcmp(c, "fmt ", 4) == 0) {
            unsigned char fm[40] = {0};
            const size_t n = size < sizeof fm ? size : sizeof fm;
            if (std::fread(fm, 1, n, w.f) != n) return false;
            if (size > n) std::fseek(w.f, static_cast<long>(size - n), SEEK_CUR);
            w.channels = rd16(fm + 2);
            w.rate = static_cast<int>(rd32(fm + 4));
            bits = rd16(fm + 14);
            if (rd16(fm) != 1 && rd16(fm) != 0xFFFE) {
                err = "WAV is not PCM";
                return false;
            }
        } else if (std::memcmp(c, "data", 4) == 0) {
            if (bits != 16 || w.channels < 1 || w.channels > 8 || w.rate < 8000) {
                err = "need 16-bit PCM, 1-8 channels";
                return false;
            }
            w.frames = size / (static_cast<uint64_t>(w.channels) * 2u);
            return true;
        } else {
            std::fseek(w.f, static_cast<long>(size + (size & 1)), SEEK_CUR);
        }
    }
}

void replay_thread(Wav w, gs::RecognitionSession* s, AudioStats* st) {
    const size_t chunk = static_cast<size_t>(w.rate / 50); // 20 ms
    std::vector<int16_t> in(chunk * static_cast<size_t>(w.channels));
    std::vector<float> mono(chunk);
    const uint64_t t0 = now_us();
    uint64_t fed = 0;
    while (!g_stop.load(std::memory_order_relaxed)) {
        const uint64_t due = (now_us() - t0) * static_cast<uint64_t>(w.rate) / 1000000u;
        while (fed < due) {
            const size_t n = std::fread(in.data(), static_cast<size_t>(w.channels) * 2u, chunk, w.f);
            if (n == 0) {
                st->ended = true;
                std::fclose(w.f);
                st->thread_cpu_us.store(sysmon_thread_cpu_us());
                return;
            }
            const float k = 1.0f / (32768.f * static_cast<float>(w.channels));
            for (size_t i = 0; i < n; ++i) {
                int sum = 0;
                for (int c = 0; c < w.channels; ++c) sum += in[i * static_cast<size_t>(w.channels) + static_cast<size_t>(c)];
                mono[i] = static_cast<float>(sum) * k;
            }
            note_peak(st, mono.data(), n);
            s->push_float(mono.data(), n);
            fed += n;
            st->frames += n;
            st->reads++;
        }
        st->thread_cpu_us.store(sysmon_thread_cpu_us());
        usleep(20000);
    }
    std::fclose(w.f);
}

// ---------------------------------------------------------------------------------------------
// Caption lines: background (radio / music) and foreground (NPC), as in Veyra's GameSub HUD.

struct Line {
    const char* name;
    int state = 0, lib = -1;
    uint32_t track = 0;
    double pos = 0, stamp = 0;
    int mono_lib = -1;
    uint32_t mono_track = 0;
    double mono_pos = 0;
    int shown_lib = -1, shown_cue = -1;
    uint32_t shown_track = 0;
    std::string shown_text; // zh of the last caption, to skip a repeated chorus line
    double shown_at = 0;
    double cue_end = 0; // wall time the caption on screen ends
    bool jump_pending = false;
    double jump_pos = 0, jump_at = 0;
    explicit Line(const char* n) : name(n) {}
};

constexpr int kLocked = 2;
constexpr double kJumpSec = 1.5;
uint64_t g_jumps_held = 0, g_jumps_taken = 0, g_repeats_skipped = 0;

/** Returns true when the line locked onto a different track. */
bool line_update(Line& L, int state, int lib, uint32_t track, double pos, double now) {
    const bool same = state == kLocked && L.state == kLocked && lib == L.lib && track == L.track;
    const bool moved = std::fabs(pos - L.pos) > 1e-4; // a new position from the engine
    if (same && moved && std::fabs(pos - (L.pos + (now - L.stamp))) > kJumpSec) {
        // Songs repeat their chorus and the engine sometimes re-locks for one step onto another
        // occurrence (seen on console: 85 s -> 11.9 s -> 86 s). Move only when the next new
        // position agrees with the jump.
        const bool confirmed = L.jump_pending && std::fabs(pos - (L.jump_pos + (now - L.jump_at))) < kJumpSec;
        if (!confirmed) {
            L.jump_pending = true;
            L.jump_pos = pos;
            L.jump_at = now;
            g_jumps_held++;
            return false;
        }
        g_jumps_taken++;
    }
    if (moved) L.jump_pending = false;
    if (!same || moved) L.stamp = now;
    const bool new_lock = state == kLocked && track && !(L.state == kLocked && lib == L.lib && track == L.track);
    L.state = state;
    L.lib = lib;
    L.track = track;
    L.pos = pos;
    return new_lock;
}

/** Position in the track now: last engine position + time since, kept from running backwards. hold_s > 0: once the
 *  engine has not given a fresh position for that long (the audio stopped; L.stamp only moves on a real match, not
 *  during the tracker's coast), the caption is stale - do not show it, so it clears instead of freezing on screen
 *  until the engine LOSTs its (longer) coast. */
bool line_position(Line& L, double now, double offset_s, double hold_s, double& out) {
    if (L.state != kLocked || !L.track || L.lib < 0) return false;
    if (hold_s > 0.0 && now - L.stamp > hold_s) return false;
    double p = L.pos + (now - L.stamp) + offset_s;
    if (L.lib == L.mono_lib && L.track == L.mono_track) {
        if (p < L.mono_pos && L.mono_pos - p < 1.5)
            p = L.mono_pos;
        else
            L.mono_pos = p;
    } else {
        L.mono_lib = L.lib;
        L.mono_track = L.track;
        L.mono_pos = p;
    }
    out = p;
    return true;
}

/** Cues with two speakers hold "\n"; the log keeps one line per caption. */
std::string one_line(const char* s) {
    std::string o;
    for (const char* p = s ? s : ""; *p; ++p) {
        if (*p == '\n')
            o += " / ";
        else if (*p != '\r')
            o += *p;
    }
    return o;
}

/** Veyra's police channel labels (PoliceChannelOverlay.qml captionLabel), by the pack's role code. */
const char* police_label(uint32_t role) {
    switch (role) {
    case 1: return "调度中心";
    case 2: return "警员";
    case 3: return "空中支援";
    case 4: return "军方";
    case 5: return "空中单位";
    default: return "警频";
    }
}

struct Output {
    const gs::Config& cfg;
    double last_notify = -1e9;
    std::string pending;
    double pending_until = 0;
    bool pending_npc = false; // NPC lines are what the game leaves uncaptioned: they wait first
    uint64_t notified = 0, suppressed = 0;
    const std::atomic<bool>* overlay_on = nullptr; // the TV overlay shows the captions: no toasts for them

    explicit Output(const gs::Config& c) : cfg(c) {}

    static std::string prefix(const Pack& pk, const gs::SubsTrack* t, const gs::CueView& cue) {
        if (pk.kind == "npc") return "路人：";
        if (pk.kind == "police") return std::string(police_label(cue.role)) + "：";
        if (pk.kind == "music") return "♪ ";
        const char* cat = t ? pk.subs.str(t->category_off) : "";
        return std::strcmp(cat, "podcast") == 0 ? "播客：" : "电台：";
    }

    std::string body(const gs::CueView& c) const {
        const std::string zh = c.zh ? c.zh : "", src = c.src ? c.src : "";
        if (cfg.display_mode == 1) return !src.empty() ? src : zh;
        if (cfg.display_mode == 2) {
            if (zh.empty()) return src;
            if (src.empty()) return zh;
            return zh + "\n" + src;
        }
        return !zh.empty() ? zh : src;
    }

    void caption(Pack& pk, uint32_t track, const gs::CueView& cue, double pos, bool hide, double now) {
        const gs::SubsTrack* t = pk.subs.track(track);
        const char* title = t ? pk.subs.str(t->title_off) : "";
        pk.lines++;
        GS_LOGI("SUB %s #%u '%s' @%.1fs [%.1f-%.1f]%s %s | %s", pk.kind.c_str(), track, title, pos, cue.start_sec,
                cue.end_sec, hide ? " (hidden: radio/lyrics on)" : "", one_line(cue.zh).c_str(),
                one_line(cue.src).c_str());
        if (overlay_on && overlay_on->load() && !cfg.notify_with_overlay) return;
        if (!cfg.notify_enabled || hide) {
            if (hide) suppressed++;
            return;
        }
        std::string text = prefix(pk, t, cue) + body(cue);
        if (text.size() > 600) text.resize(600); // notify() bounds it too
        const double until = now + std::max(0.5, cue.end_sec - pos);
        const bool npc = pk.kind == "npc" || pk.kind == "police";
        if (now - last_notify >= cfg.notify_min_interval_ms / 1000.0) {
            send(text, now);
        } else if (npc || !pending_npc || now >= pending_until) {
            pending = text; // shown when the rate limit allows, if still current
            pending_until = until;
            pending_npc = npc;
        }
    }

    void tick(double now) {
        if (!pending.empty() && now - last_notify >= cfg.notify_min_interval_ms / 1000.0) {
            if (now < pending_until) send(pending, now);
            pending.clear();
            pending_npc = false;
        }
    }

    void send(const std::string& text, double now) {
        notify("%s", text.c_str());
        last_notify = now;
        notified++;
    }
};

/** The cue on at pos. Police lines are one short cue each and a lock often comes near their end (two agreeing steps
 *  over a 2-3 s line): the line still shows for kPoliceGrace seconds past it. */
constexpr double kPoliceGrace = 2.0;
gs::CueView cue_now(const Pack& pk, uint32_t track, double pos) {
    if (pk.kind == "police") {
        const gs::CueView v = pk.subs.cue_by_index(track, pk.subs.find_cue_index(track, pos));
        if (v.index >= 0 && pos < v.end_sec + kPoliceGrace) return v;
        return gs::CueView{};
    }
    return pk.subs.cue_at(track, pos);
}

void show_line(Line& L, std::vector<std::unique_ptr<Pack>>& packs, Output& out, const gs::Config& cfg, bool hide,
               double now) {
    double pos;
    if (!line_position(L, now, cfg.offset_ms / 1000.0, cfg.caption_hold_ms / 1000.0, pos)) return;
    if (L.lib >= static_cast<int>(packs.size())) return;
    Pack& pk = *packs[static_cast<size_t>(L.lib)];
    const gs::CueView cue = cue_now(pk, L.track, pos);
    if (cue.index < 0) return; // between lines
    if (L.shown_lib == L.lib && L.shown_track == L.track && L.shown_cue == cue.index) return;
    const bool same_track = L.shown_lib == L.lib && L.shown_track == L.track;
    const char* zh = cue.zh ? cue.zh : "";
    L.shown_lib = L.lib;
    L.shown_track = L.track;
    L.shown_cue = cue.index;
    L.cue_end = now + std::max(0.0, cue.end_sec - pos);
    if (same_track && now - L.shown_at < 15.0 && L.shown_text == zh) {
        g_repeats_skipped++; // the same words again (chorus): already on screen / notified
        return;
    }
    L.shown_text = zh;
    L.shown_at = now;
    out.caption(pk, L.track, cue, pos, hide, now);
}

void log_lock(const char* line, const Pack& pk, uint32_t track, double pos, const gs::StepSnapshot& s) {
    const gs::SubsTrack* t = pk.subs.track(track);
    const char* title = t ? pk.subs.str(t->title_off) : "";
    const char* station = t ? pk.subs.str(t->station_zh_off) : "";
    if (pk.kind == "police") { // police tracks have no title: the channel instead
        title = police_label(pk.subs.cue_by_index(track, 0).role);
        station = "";
    }
    GS_LOGI("LOCK %s %s #%u '%s' %s @%.1fs votes %d conf %.2f", line, pk.kind.c_str(), track, title, station, pos,
            s.votes, s.confidence);
}

// ---------------------------------------------------------------------------------------------
// The TV overlay's content (Veyra HUD regions): the caption on now for each line, the song's lyric wheel.

struct HoldCaption {
    gs::hud::FeedCaption cap;
    double until = 0;
};

/** Dialogue / NPC: the active cue, held 0.6 s past its end so short gaps between lines do not blink. */
void feed_caption(Line& L, std::vector<std::unique_ptr<Pack>>& packs, const gs::Config& cfg, double now,
                  HoldCaption& hold, gs::hud::FeedCaption& out) {
    double pos;
    if (line_position(L, now, cfg.offset_ms / 1000.0, cfg.caption_hold_ms / 1000.0, pos) && L.lib >= 0 && L.lib < static_cast<int>(packs.size())) {
        Pack& pk = *packs[static_cast<size_t>(L.lib)];
        if (pk.kind != "music" && pk.kind != "police") {
            const gs::CueView cue = pk.subs.cue_at(L.track, pos);
            if (cue.index >= 0) {
                const gs::SubsTrack* t = pk.subs.track(L.track);
                const char* cat = t ? pk.subs.str(t->category_off) : "";
                hold.cap.on = true;
                hold.cap.source = pk.kind == "npc" ? 2 : std::strcmp(cat, "podcast") == 0 ? 1 : 0;
                hold.cap.key = (static_cast<uint64_t>(L.lib) << 48) ^ (static_cast<uint64_t>(L.track) << 20) ^
                               static_cast<uint64_t>(cue.index);
                hold.cap.zh = cue.zh ? cue.zh : "";
                hold.cap.src = cue.src ? cue.src : "";
                hold.until = now + 0.6;
            }
        }
    }
    if (hold.cap.on && now > hold.until) hold.cap = gs::hud::FeedCaption{};
    out = hold.cap;
}

gs::hud::FeedCue feed_cue(const Pack& pk, uint32_t track, int index) {
    gs::hud::FeedCue c;
    if (index < 0) return c;
    const gs::CueView v = pk.subs.cue_by_index(track, index);
    if (v.index < 0) return c;
    c.index = v.index;
    c.zh = v.zh ? v.zh : "";
    c.src = v.src ? v.src : "";
    return c;
}

/** Song: title, station and the current lyric with its neighbours (between lines: the one before and after). */
void feed_song(Line& L, std::vector<std::unique_ptr<Pack>>& packs, const gs::Config& cfg, double now,
               gs::hud::FeedSong& out) {
    out = gs::hud::FeedSong{};
    double pos;
    if (!line_position(L, now, cfg.offset_ms / 1000.0, cfg.caption_hold_ms / 1000.0, pos) || L.lib < 0 || L.lib >= static_cast<int>(packs.size()))
        return;
    const Pack& pk = *packs[static_cast<size_t>(L.lib)];
    if (pk.kind != "music") return;
    const gs::SubsTrack* t = pk.subs.track(L.track);
    if (!t || !t->cue_count) return;
    out.on = true;
    out.track = (static_cast<uint64_t>(L.lib) << 32) | L.track;
    out.title = pk.subs.str(t->title_off);
    out.station = pk.subs.str(t->station_zh_off);
    const int idx = pk.subs.find_cue_index(L.track, pos);
    const gs::CueView c = idx >= 0 ? pk.subs.cue_by_index(L.track, idx) : gs::CueView{};
    if (idx >= 0 && c.index >= 0 && pos < c.end_sec) {
        out.current = idx;
        out.cur = feed_cue(pk, L.track, idx);
        out.prev = feed_cue(pk, L.track, idx - 1);
        out.next = feed_cue(pk, L.track, idx + 1);
        const gs::CueView n = pk.subs.cue_by_index(L.track, idx + 1);
        const double end = n.index >= 0 && n.start_sec > c.start_sec ? std::min(c.end_sec, n.start_sec) : c.end_sec;
        out.span = end - c.start_sec;
    } else {
        out.prev = feed_cue(pk, L.track, idx);
        out.next = feed_cue(pk, L.track, idx + 1);
    }
}

/** The police channel: the lines heard lately, each kept a few seconds past its end (Veyra shows up to three). */
struct PoliceHistory {
    struct Item {
        gs::hud::FeedPoliceLine line;
        double until = 0;
    };
    std::vector<Item> items; // oldest first
};

void feed_police(Line& L, std::vector<std::unique_ptr<Pack>>& packs, const gs::Config& cfg, double now,
                 PoliceHistory& h, gs::hud::FeedPolice& out) {
    double pos;
    if (line_position(L, now, cfg.offset_ms / 1000.0, cfg.caption_hold_ms / 1000.0, pos) && L.lib >= 0 && L.lib < static_cast<int>(packs.size()) &&
        packs[static_cast<size_t>(L.lib)]->kind == "police") {
        const Pack& pk = *packs[static_cast<size_t>(L.lib)];
        const gs::CueView cue = cue_now(pk, L.track, pos);
        if (cue.index >= 0 && cue.zh && *cue.zh) {
            const double until = now + std::max(0.0, cue.end_sec - pos) + 4.0;
            // the same words again (another take of the line, or a repeat): keep the one on screen
            auto it = std::find_if(h.items.begin(), h.items.end(),
                                   [&](const PoliceHistory::Item& i) { return i.line.zh == cue.zh; });
            if (it != h.items.end()) {
                it->until = std::max(it->until, until);
            } else {
                PoliceHistory::Item i;
                i.line.key = (static_cast<uint64_t>(L.track) << 8) ^ static_cast<uint64_t>(cue.index);
                i.line.speaker = static_cast<int>(cue.role);
                i.line.label = police_label(cue.role);
                i.line.zh = cue.zh;
                i.line.src = cue.src ? cue.src : "";
                i.until = until;
                h.items.push_back(std::move(i));
                if (h.items.size() > 3) h.items.erase(h.items.begin());
            }
        }
    }
    h.items.erase(std::remove_if(h.items.begin(), h.items.end(),
                                 [&](const PoliceHistory::Item& i) { return now > i.until; }),
                  h.items.end());
    out.lines.clear();
    for (const auto& i : h.items) out.lines.push_back(i.line);
}

// ---------------------------------------------------------------------------------------------

struct Totals {
    uint64_t steps = 0;
    double step_ms_sum = 0, step_ms_max = 0, step_cpu_ms_sum = 0;
    void clear() { *this = Totals{}; }
};

std::string mb(int64_t bytes) {
    char b[32];
    if (bytes < 0) return "n/a";
    std::snprintf(b, sizeof b, "%.0f MB", static_cast<double>(bytes) / 1048576.0);
    return b;
}

} // namespace

int main(int argc, char** argv) {
    plat::ignore_sigpipe();
    gs::log_set_console(false);

    const Paths paths(argc > 1 && plat::root_arg_ok(argv[1]) ? argv[1] : plat::default_root());
    plat::make_dir(paths.root.c_str());
    if (stop_running_instance(paths)) {
        // the running instance has said "GameSub 字幕已停止" itself
        return 0;
    }
    std::remove(paths.stop.c_str());
    if (exists(paths.log)) {
        std::remove(paths.log_prev.c_str()); // Windows rename does not replace
        std::rename(paths.log.c_str(), paths.log_prev.c_str());
    }
    gs::log_open_file(paths.log);
    write_text(paths.pid, gs::int_str(getpid()) + "\n");

    gs::Config cfg;
    {
        std::string err;
        const bool loaded = cfg.load(paths.ini, err);
        GS_LOGI("GameSub %s (built %s %s), kernel fw %#x, pid %d, config %s%s", kVersion, __DATE__, __TIME__,
                plat::fw_version(), getpid(), loaded ? paths.ini.c_str() : "defaults",
                err.empty() ? "" : (" | " + err).c_str());
    }
    GS_LOGI("config: source %s, sensitivity %d, workers %d, step %d ms, poll %d ms, radio %d music %d npc %d, "
            "display %d, offset %d ms, notify %d (min %d ms), run %d s",
            cfg.audio_source.c_str(), cfg.sensitivity, cfg.worker_threads, cfg.step_interval_ms, cfg.poll_ms,
            cfg.radio_enabled, cfg.music_enabled, cfg.npc_enabled, cfg.display_mode, cfg.offset_ms,
            cfg.notify_enabled, cfg.notify_min_interval_ms, cfg.run_seconds);

    sysmon_init();
    const int64_t flex0 = sysmon_flex_avail();

    // ---- packs
    std::string conv_path;
    const uint64_t t_load = now_us();
    std::vector<std::unique_ptr<Pack>> packs = load_packs(cfg, paths, conv_path);
    if (packs.empty()) {
        GS_LOGE("no packs under %s", paths.packs.c_str());
        notify("GameSub：找不到字幕数据\n请把 packs 文件夹上传到 %s", paths.packs.c_str());
        std::remove(paths.pid.c_str());
        return 1;
    }
    uint64_t pack_bytes = 0;
    std::string names;
    for (auto& p : packs) {
        pack_bytes += p->bytes;
        names += (names.empty() ? "" : " ") + std::string(kind_zh(p->kind));
    }
    GS_LOGI("packs: %zu opened in %.0f ms, %.0f MB on disk; files read into memory instead of mapped: %d "
            "(last mmap errno %d); flexible memory %s -> %s, peak rss %ld KB",
            packs.size(), static_cast<double>(now_us() - t_load) / 1000.0, static_cast<double>(pack_bytes) / 1048576.0,
            gs::g_map_fallbacks.load(), gs::g_map_last_errno.load(), mb(flex0).c_str(), mb(sysmon_flex_avail()).c_str(),
            sysmon_maxrss_kb());

    // ---- audio source (first: it decides the session's input rate)
    AudioStats ast;
    avcap* cap = nullptr;
    Wav wav;
    int rate = 48000;
    if (cfg.audio_source == "replay") {
        std::string err;
        if (cfg.replay_wav.empty() || !wav_open(cfg.replay_wav, wav, err)) {
            GS_LOGE("replay: %s", cfg.replay_wav.empty() ? "replay_wav not set" : err.c_str());
            notify("GameSub：无法读取回放文件\n%s", cfg.replay_wav.c_str());
            std::remove(paths.pid.c_str());
            return 1;
        }
        rate = wav.rate;
        GS_LOGI("replay: %s, %d Hz, %d ch, %.1f s", cfg.replay_wav.c_str(), wav.rate, wav.channels,
                static_cast<double>(wav.frames) / wav.rate);
    } else {
        avcap_status st{};
        cap = avcap_open(&st);
        if (!cap) {
            GS_LOGE("audio: open failed at '%s' rv=%#x", st.stage, st.rv);
            notify("GameSub：无法读取游戏声音\n卡在：%s (rv %#x)", st.stage, st.rv);
            std::remove(paths.pid.c_str());
            return 1;
        }
        GS_LOGI("audio: Remote Play mix open (auth mode %d), polling every %d ms", st.auth_mode, cfg.poll_ms);
    }

    // ---- engine
    gs::RecognitionSession::set_worker_thread_override(cfg.worker_threads);
    std::vector<std::shared_ptr<gs::FpIndex>> indices;
    std::vector<int> roles;
    for (auto& p : packs) {
        if (!p->index) continue; // police: matched by the session's PoliceMatcher
        indices.push_back(p->index);
        roles.push_back(p->role);
    }
    auto session = std::make_unique<gs::RecognitionSession>(indices, rate, 1, roles);
    session->configure(cfg.silence_db, 9, 1.55, cfg.input_gain);
    session->configure_advanced(cfg.sensitivity, 3 /* SAFE_MONO: input is already one channel */);
    if (!conv_path.empty()) {
        std::string err;
        const bool ok = session->attach_npc_conversations(conv_path, err);
        GS_LOGI("npc conversations: %s%s", ok ? "attached" : "failed: ", ok ? "" : err.c_str());
    }
    bool police_on = false;
    if (!packs.empty() && packs.back()->kind == "police") {
        // its lib index: the one after the session's own indices (the police pack is the last of packs)
        const uint32_t lib = static_cast<uint32_t>(indices.size());
        const std::string dir = paths.packs + "/police";
        std::string err;
        const uint64_t t0 = now_us();
        const int64_t flex_before = sysmon_flex_avail();
        if (session->attach_police(dir + "/fp_index.bin", dir, packs.back()->subs.durations(), lib, err)) {
            session->set_police_enabled(true);
            session->set_police_phases(cfg.police_phases);
            police_on = true;
            GS_LOGI("police: attached in %.0f ms (%u tracks, %u lines, %.0f MB on disk), flexible memory %s -> %s",
                    static_cast<double>(now_us() - t0) / 1000.0, packs.back()->subs.track_slots() - 1,
                    packs.back()->subs.cue_count(), static_cast<double>(packs.back()->bytes) / 1048576.0,
                    mb(flex_before).c_str(), mb(sysmon_flex_avail()).c_str());
        } else {
            GS_LOGE("police: %s - police off", err.c_str());
            packs.pop_back();
        }
    }

    // ---- the TV overlay (through ps5-mvfg): fonts, HUD, its thread
    gs::hud::FontSet fonts;
    std::unique_ptr<gs::hud::Hud> hud;
    std::unique_ptr<gs::OverlayRunner> overlay;
    std::atomic<bool> overlay_on{false};
    std::string overlay_note = "画面字幕：已在 ini 里关闭，用系统通知"; // the start notification's last line
    bool made_fm_dir = false;
    if (cfg.overlay_enabled) {
        std::string err;
        const uint64_t t0 = now_us();
        bool guard_ok = true;
#ifndef GAMESUB_HOST
        {
            std::string guard_info;
            guard_ok = gs::layer_guard_check(paths.root, kVersion, guard_info);
            if (!guard_ok)
                GS_LOGW("overlay: off - %s", guard_info.c_str());
            else if (!guard_info.empty())
                GS_LOGI("overlay: %s", guard_info.c_str());
        }
#endif
        if (!guard_ok) {
            overlay_note = "画面字幕：上次这个版本写画面时主机崩溃了，这次只用系统通知\n换新版本会自动再试";
        } else if (!fonts.load(paths.root + "/fonts", err)) {
            GS_LOGW("overlay: off - fonts: %s (upload the fonts folder to %s/fonts)", err.c_str(), paths.root.c_str());
            overlay_note = "画面字幕：未开启，缺少字体\n请上传 fonts 文件夹到 " + paths.root + "/fonts";
        } else {
            gs::hud::HudConfig hc;
            hc.size = cfg.size;
            hc.display_mode = cfg.display_mode;
            hc.motion = cfg.overlay_motion;
            hc.veil = cfg.overlay_veil;
            hc.fps = cfg.overlay_fps;
            hc.delta = cfg.overlay_delta;
            hc.compact_tx = cfg.overlay_fm_tx;
            hc.compact_ty = cfg.overlay_fm_ty;
            hc.dialogue_y = static_cast<float>(cfg.overlay_dialogue_y);
            hc.npc_y = static_cast<float>(cfg.overlay_npc_y);
            hc.lyrics_x = static_cast<float>(cfg.overlay_lyrics_x);
            hc.lyrics_y = static_cast<float>(cfg.overlay_lyrics_y);
            hc.police_radio_x = static_cast<float>(cfg.overlay_police_x);
            hc.police_radio_y = static_cast<float>(cfg.overlay_police_y);
            hud = std::make_unique<gs::hud::Hud>(fonts, hc);
            const auto prefer = cfg.overlay_target == "gs"   ? gs::hud::OverlayBridge::kGs
                                : cfg.overlay_target == "fm" ? gs::hud::OverlayBridge::kFm
                                                             : gs::hud::OverlayBridge::kNone;
            overlay = std::make_unique<gs::OverlayRunner>(*hud, prefer, gs::open_game_memory);
            overlay->start();
#ifndef GAMESUB_HOST
            // ps5-mvfg sets its blocks up at the game's start only for folders that exist then: /data/gamesub (the
            // GameSub fork's layer) is ours already; /data/gta6-fm gives the stock build's FM slot.
            if (cfg.overlay_target != "gs" && !exists("/data/gta6-fm")) {
                plat::make_dir("/data/gta6-fm");
                made_fm_dir = true;
                GS_LOGI("overlay: made /data/gta6-fm - stock ps5-mvfg sets up its FM slot the next time the game starts");
            }
#endif
            overlay_note = "画面字幕：正在连接 ps5-mvfg";
            GS_LOGI("overlay: on (target %s, fonts loaded in %.0f ms, motion %d, veil %d, %d fps cap)",
                    cfg.overlay_target.c_str(), static_cast<double>(now_us() - t0) / 1000.0, cfg.overlay_motion,
                    cfg.overlay_veil, cfg.overlay_fps);
        }
    }

    std::thread audio = cfg.audio_source == "replay" ? std::thread(replay_thread, wav, session.get(), &ast)
                                                     : std::thread(avcap_thread, cap, session.get(), cfg.poll_ms, &ast);

    notify("GameSub 字幕 %s 已启动\n已加载：%s（%.0f MB）\n%s\n再次发送此 ELF 即可关闭", kVersion, names.c_str(),
           static_cast<double>(pack_bytes) / 1048576.0, overlay_note.c_str());
    // the overlay's outcome, once: on the TV, or why not (the details are in the log)
    const double overlay_t0 = now_s();
    bool overlay_said = false, overlay_was = false; // said: the 20-s verdict given; was: attached last pass
    int overlay_ask_said = 0;

    // ---- main loop: a step every step_interval_ms, captions every 100 ms
    Output out(cfg);
    out.overlay_on = &overlay_on;
    Line bg("bg"), fg("fg");
    HoldCaption hold_dialogue, hold_npc;
    PoliceHistory police_hist;
    Totals tot;
    const double t_start = now_s();
    // police lines are short: with police on, steps come every police_step_ms (Veyra's police engine: 0.25 s); every
    // second one only matches police when that keeps the rest at about step_interval_ms
    const bool interleave = police_on && cfg.police_step_ms * 2 <= cfg.step_interval_ms + 50;
    const double interval = (police_on ? std::min(cfg.step_interval_ms, cfg.police_step_ms) : cfg.step_interval_ms) / 1000.0;
    session->set_police_interleave(interleave);
    if (police_on)
        GS_LOGI("police: steps every %.0f ms%s", interval * 1000.0,
                interleave ? " (every second one police only: radio / music / NPC every other step)" : "");
    double next_step = t_start + interval, next_second = t_start + 1, last_stats = t_start;
    double replay_end = 0;
    int64_t proc_prev = sysmon_proc_cpu_us(), main_prev = sysmon_thread_cpu_us(), audio_prev = 0;
    uint64_t reads_prev = 0, empty_prev = 0;
    sysmon_mark mark_prev;
    const int cpu_method = (sysmon_methods() & SYSMON_B) ? SYSMON_B : (sysmon_methods() & SYSMON_A) ? SYSMON_A : 0;
    if (cpu_method) sysmon_mark_take(&mark_prev, cpu_method);
    gs::StepSnapshot snap;

    while (!g_stop.load()) {
        const double now = now_s();
        if (now >= next_step) {
            const int64_t c0 = sysmon_thread_cpu_us();
            const uint64_t w0 = now_us();
            snap = session->step(now);
            const double ms = static_cast<double>(now_us() - w0) / 1000.0;
            const int64_t c1 = sysmon_thread_cpu_us();
            tot.steps++;
            tot.step_ms_sum += ms;
            if (ms > tot.step_ms_max) tot.step_ms_max = ms;
            if (c0 >= 0 && c1 >= 0) tot.step_cpu_ms_sum += static_cast<double>(c1 - c0) / 1000.0;
            if (cfg.log_steps)
                GS_LOGI("step st=%d dom=%s lib=%u trk=%u pos=%.2f votes=%d conf=%.2f lvl=%.1f stage=%d ms=%.1f | bg "
                        "st=%d lib=%u trk=%u pos=%.2f",
                        snap.state, snap.active_domain ? "FG" : "BG", snap.lib_index, snap.track_n, snap.pos_sec,
                        snap.votes, snap.confidence, snap.level_db, snap.match_stage, ms, snap.bg_state,
                        snap.bg_lib_index, snap.bg_track_n, snap.bg_pos_sec);

            const int bg_lib = snap.bg_track_n ? static_cast<int>(snap.bg_lib_index) : -1;
            const bool bg_was = bg.state == kLocked;
            if (line_update(bg, snap.bg_state, bg_lib, snap.bg_track_n, snap.bg_pos_sec, now) && bg_lib >= 0 &&
                bg_lib < static_cast<int>(packs.size()))
                log_lock("bg", *packs[static_cast<size_t>(bg_lib)], snap.bg_track_n, snap.bg_pos_sec, snap);
            else if (bg_was && bg.state != kLocked)
                GS_LOGI("LOST bg (state %d)", bg.state);

            const bool fg_on = snap.active_domain == 1;
            const int fg_lib = fg_on && snap.track_n ? static_cast<int>(snap.lib_index) : -1;
            const bool fg_was = fg.state == kLocked;
            if (line_update(fg, fg_on ? snap.state : 0, fg_lib, fg_on ? snap.track_n : 0, fg_on ? snap.pos_sec : 0.0,
                            now) &&
                fg_lib >= 0 && fg_lib < static_cast<int>(packs.size()))
                log_lock("fg", *packs[static_cast<size_t>(fg_lib)], snap.track_n, snap.pos_sec, snap);
            else if (fg_was && fg.state != kLocked)
                GS_LOGI("LOST fg (state %d)", fg.state);

            next_step += interval;
            if (next_step <= now) next_step = now + interval;
        }

        // Veyra: NPC lines are hidden while a radio caption or a song lyric is on screen
        show_line(bg, packs, out, cfg, false, now);
        const bool bg_caption_on = bg.state == kLocked && bg.cue_end > now;
        const bool fg_npc = fg.lib >= 0 && fg.lib < static_cast<int>(packs.size()) &&
                            packs[static_cast<size_t>(fg.lib)]->kind == "npc";
        show_line(fg, packs, out, cfg, fg_npc && !cfg.npc_over_radio && bg_caption_on, now);
        if (overlay) {
            overlay_on = overlay->attached();
            const int ask = overlay->asking();
            if (overlay_on && !overlay_was) { // also later, after a notification said it was not there yet
                overlay_said = true;
                notify(overlay->lean() ? "画面字幕已显示在电视上（ps5-mvfg 内存紧：动画已关，字幕优先）\n%s"
                                       : "画面字幕已显示在电视上\n%s",
                       overlay->layer_name());
            } else if (!overlay_on && ask == 3 && overlay_ask_said != 3) {
                overlay_said = true;
                notify("画面字幕：写入 ps5-mvfg 画面的安全自检没通过，这局游戏先用系统通知\n详情见 gamesub.log 的 game memory 行");
            } else if (!overlay_on && ask == 2 && overlay_ask_said != 2) {
                overlay_said = true;
                notify("画面字幕：ps5-mvfg 无法为字幕分配内存，这局游戏先用系统通知\n详情见 gamesub.log 的 overlay 行");
            } else if (!overlay_said && !overlay_on && now - overlay_t0 > 20.0) {
                overlay_said = true;
                if (ask == 1)
                    notify("画面字幕：等 ps5-mvfg 开启插帧后显示，先用系统通知");
                else
                    notify(made_fm_dir ? "画面字幕：没找到 ps5-mvfg 的显示位置，先用系统通知\n已建 /data/gta6-fm：重启一次游戏后生效"
                                       : "画面字幕：没找到 ps5-mvfg 的显示位置，先用系统通知\n需要 ps5-mvfg；详情见 gamesub.log 的 overlay 行");
            }
            overlay_was = overlay_on;
            overlay_ask_said = overlay_on ? 0 : ask;
            gs::hud::Feed f;
            feed_caption(bg, packs, cfg, now, hold_dialogue, f.dialogue);
            feed_song(bg, packs, cfg, now, f.song);
            feed_caption(fg, packs, cfg, now, hold_npc, f.npc);
            feed_police(fg, packs, cfg, now, police_hist, f.police);
            if (!cfg.npc_over_radio && (f.dialogue.on || f.song.on)) f.npc = gs::hud::FeedCaption{};
            if (hud->feed(f)) overlay->poke();
        }
        out.tick(now);

        if (now >= next_second) {
            next_second += 1.0;
            if (exists(paths.stop)) {
                GS_LOGI("stop requested");
                break;
            }
            if (cfg.run_seconds > 0 && now - t_start >= cfg.run_seconds) {
                GS_LOGI("run_seconds reached");
                break;
            }
            if (ast.ended.load()) {
                if (replay_end == 0) replay_end = now;
                if (now - replay_end > 3.0) {
                    GS_LOGI("replay finished");
                    break;
                }
            }
        }

        if (now - last_stats >= cfg.stats_interval_s) {
            const double wall_us = (now - last_stats) * 1e6;
            const int64_t proc = sysmon_proc_cpu_us(), main_cpu = sysmon_thread_cpu_us();
            const int64_t audio_cpu = ast.thread_cpu_us.load();
            const double p_proc = proc >= 0 && proc_prev >= 0 ? (proc - proc_prev) * 100.0 / wall_us : -1;
            const double p_main = main_cpu >= 0 && main_prev >= 0 ? (main_cpu - main_prev) * 100.0 / wall_us : -1;
            const double p_audio = (audio_cpu - audio_prev) * 100.0 / wall_us;
            const uint64_t reads = ast.reads.load(), empty = ast.empty.load();
            char sys[160] = "n/a";
            if (cpu_method) {
                sysmon_mark m;
                sysmon_cpu c;
                if (sysmon_mark_take(&m, cpu_method) && sysmon_cpu_between(&mark_prev, &m, cpu_method, &c) == 0)
                    sysmon_format_cpu(&c, sys, sizeof sys);
                mark_prev = m;
            }
            std::string lines;
            for (auto& p : packs) lines += " " + p->kind + " " + gs::int_str(p->lines);
            GS_LOGI("stats %4.0fs | cpu: process %.1f%% of a core (steps %.1f%%, audio %.1f%%, rest %.1f%%) | steps %llu "
                    "avg %.1f ms max %.1f ms (cpu %.1f ms), engine ema %.1f ms throttle %d workers %d | audio %.0f "
                    "reads/s %.0f empty/s overrun %llu err %llu restart %llu peak %.1f dBFS | rss %.1f MB, flex %s | "
                    "system %s | captions%s, notified %llu",
                    now - t_start, p_proc, p_main, p_audio, p_proc - p_main - p_audio,
                    static_cast<unsigned long long>(tot.steps), tot.steps ? tot.step_ms_sum / tot.steps : 0.0,
                    tot.step_ms_max, tot.steps ? tot.step_cpu_ms_sum / tot.steps : 0.0, snap.step_ema_ms,
                    snap.throttle_level, snap.worker_threads, (reads - reads_prev) * 1e6 / wall_us,
                    (empty - empty_prev) * 1e6 / wall_us, static_cast<unsigned long long>(ast.overruns.load()),
                    static_cast<unsigned long long>(ast.errors.load()),
                    static_cast<unsigned long long>(ast.restarts.load()), db(ast.peak.exchange(0.f)),
                    sysmon_maxrss_kb() / 1024.0, mb(sysmon_flex_avail()).c_str(), sys, lines.c_str(),
                    static_cast<unsigned long long>(out.notified));
            if (overlay) GS_LOGI("%s", overlay->stats_line().c_str());
            // the engine's own event lines (LOCKED ..., CFG ...)
            const std::string rep = session->drain_debug_report();
            const size_t at = rep.find("---LOG_START---\n");
            if (at != std::string::npos) {
                size_t i = at + 16;
                while (i < rep.size()) {
                    const size_t e = rep.find('\n', i);
                    const std::string l = rep.substr(i, e == std::string::npos ? std::string::npos : e - i);
                    if (!l.empty()) GS_LOGI("engine: %s", l.c_str());
                    if (e == std::string::npos) break;
                    i = e + 1;
                }
            }
            proc_prev = proc;
            main_prev = main_cpu;
            audio_prev = audio_cpu;
            reads_prev = reads;
            empty_prev = empty;
            last_stats = now;
            tot.clear();
        }

        // sleep: 100 ms while captions may change, otherwise until the next step
        double wait = next_step - now_s();
        if (bg.state == kLocked || fg.state == kLocked || !out.pending.empty()) wait = std::min(wait, 0.1);
        wait = std::max(0.01, std::min(wait, 0.5));
        usleep(static_cast<unsigned>(wait * 1e6));
    }

    // ---- shutdown
    g_stop = true;
    if (overlay) overlay->stop(); // switches the layer off
    audio.join();
    if (cap) avcap_close(cap);
    std::string summary;
    for (auto& p : packs) summary += (summary.empty() ? "" : " / ") + std::string(kind_zh(p->kind)) + " " + gs::int_str(p->lines);
    GS_LOGI("stopped after %.0f s: captions %s, notifications %llu (NPC hidden under radio %llu), position jumps "
            "held %llu / taken %llu, repeated lines skipped %llu, peak rss %ld KB",
            now_s() - t_start, summary.c_str(), static_cast<unsigned long long>(out.notified),
            static_cast<unsigned long long>(out.suppressed), static_cast<unsigned long long>(g_jumps_held),
            static_cast<unsigned long long>(g_jumps_taken), static_cast<unsigned long long>(g_repeats_skipped),
            sysmon_maxrss_kb());
    session.reset();
    sysmon_close();
    notify("GameSub 字幕已停止\n本次字幕：%s", summary.c_str());
    std::remove(paths.stop.c_str());
    std::remove(paths.pid.c_str());
    return 0;
}
