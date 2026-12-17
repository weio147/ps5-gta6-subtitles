/* GameSub audio probe - can this console hand a payload the game's sound, and what
 * does that cost while the game runs?
 *
 * Opens the system's Remote Play audio mix (libSceAvcap2) from its own process,
 * reads it for N seconds while the game plays, then writes into /data/gamesub/probe/:
 *   capture.wav   48 kHz 16-bit stereo (first two channels), playable on a PC
 *   capture.raw   the bytes exactly as ReadAudio returned them (captures up to 60 s)
 *   report.txt    firmware, which open/read settings worked, format, levels,
 *                 CPU and memory: the probe's own cost and what the console has left
 *   probe.log     every step, plus one resource line per second
 * and shows the outcome as a system notification. The game process is not touched.
 *
 * Kept light on purpose (it runs beside the game and ps5-mvfg): one thread, ~100 KB of
 * buffers, ReadAudio polled every 10 ms only while the mix is empty, file writes batched
 * to 64 KB, the analysis yields the CPU as it goes.
 *
 * Capture length: 20 s, or the number in /data/gamesub/probe_seconds.txt (5..600).
 *
 * GPL-3.0-or-later. Capture code adapted from HearBridge-PS5 / SoundBridge-PS5. */
#include "avcap2_probe.h"
#include "log.h"
#include "notify.h"
#include "sysmon.h"
#include "util.h"

#include <ps5/kernel.h>

#include <errno.h>
#include <fcntl.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <unistd.h>

#define PROBE_VERSION "0.3.0"
#define GS_DIR        "/data/gamesub"
#define PROBE_DIR     GS_DIR "/probe"
#define LOG_PATH      PROBE_DIR "/probe.log"
#define RAW_PATH      PROBE_DIR "/capture.raw"
#define WAV_PATH      PROBE_DIR "/capture.wav"
#define REPORT_PATH   PROBE_DIR "/report.txt"
#define SECONDS_PATH  GS_DIR "/probe_seconds.txt"

#define SAMPLE_RATE    48000
#define MAX_READ       0x4000
#define MAX_CH         8
#define POLL_EMPTY_US  10000     /* the mix delivers 1024 frames per 21.3 ms: 10 ms loses nothing */
#define RAW_BATCH      0x10000   /* write the raw file in 64 KB pieces */
#define KEEP_RAW_MAX_S 60        /* longer captures keep only the WAV */
#define MB(x)          ((double)(x) / (1024.0 * 1024.0))

/* Read settings to try, in order. 0x2000 + flag 1 is what HearBridge/SoundBridge
 * use (13.60 refuses smaller reads); the others are for older firmware. */
struct read_cfg {
    size_t buflen;
    int flag;
};
static const struct read_cfg k_cfgs[] = {
    {0x2000, 1}, {0x2000, 0}, {0x4000, 1}, {0x1000, 1}, {0x1000, 0},
};
#define N_CFGS ((int)(sizeof k_cfgs / sizeof k_cfgs[0]))

/* how long the system keeps audio we have not read yet (backlog test after the capture) */
static const int k_backlog_ms[] = {50, 100, 150, 200, 250, 300, 350, 400, 600};
#define N_BACKLOG ((int)(sizeof k_backlog_ms / sizeof k_backlog_ms[0]))

static unsigned char g_read[MAX_READ] __attribute__((aligned(64)));
static unsigned char g_batch[RAW_BATCH] __attribute__((aligned(64)));
static size_t g_batch_len;

/* ---- numbers without libm (the import allow-list has no math functions) ---- */

static double ln_approx(double x)
{
    union { double d; uint64_t u; } v;
    double m, t, t2, s;
    int e;

    v.d = x;
    e = (int)((v.u >> 52) & 0x7ff) - 1023;
    v.u = (v.u & 0x000fffffffffffffULL) | 0x3ff0000000000000ULL; /* mantissa in [1, 2) */
    m = v.d;
    t = (m - 1.0) / (m + 1.0); /* ln(m) = 2 atanh(t), |t| <= 1/3 */
    t2 = t * t;
    s = t * (1.0 + t2 * (1.0 / 3 + t2 * (1.0 / 5 + t2 * (1.0 / 7 + t2 * (1.0 / 9 + t2 * (1.0 / 11 + t2 / 13))))));
    return 2.0 * s + (double)e * 0.69314718055994531;
}

/* 10*log10(power), floor -150 dB */
static double db_pow(double p)
{
    if (!(p > 1e-15)) return -150.0;
    return 10.0 * ln_approx(p) / 2.302585092994046;
}

/* 20*log10(amplitude) */
static double db_amp(double a)
{
    return db_pow(a * a);
}

/* ---- small helpers ---- */

static void hex16(const unsigned char *p, char *out, size_t cap)
{
    size_t i, w = 0;
    out[0] = 0;
    for (i = 0; i < 16 && w + 4 < cap; i++)
        w += (size_t)snprintf(out + w, cap - w, "%02x%s", p[i], i == 15 ? "" : " ");
}

static int read_seconds_setting(void)
{
    FILE *f = fopen(SECONDS_PATH, "r");
    char line[32];
    int s = 20;

    if (!f) return s;
    if (fgets(line, sizeof line, f)) {
        int v = atoi(line);
        if (v >= 5 && v <= 600) s = v;
    }
    fclose(f);
    return s;
}

static void put_le32(unsigned char *b, uint32_t v)
{
    b[0] = (unsigned char)v;
    b[1] = (unsigned char)(v >> 8);
    b[2] = (unsigned char)(v >> 16);
    b[3] = (unsigned char)(v >> 24);
}

static void wav_header(unsigned char *h, uint32_t data_bytes)
{
    memcpy(h, "RIFF", 4);
    put_le32(h + 4, 36u + data_bytes);
    memcpy(h + 8, "WAVEfmt ", 8);
    put_le32(h + 16, 16);
    h[20] = 1; h[21] = 0;                 /* PCM */
    h[22] = 2; h[23] = 0;                 /* stereo */
    put_le32(h + 24, SAMPLE_RATE);
    put_le32(h + 28, SAMPLE_RATE * 4u);   /* byte rate */
    h[32] = 4; h[33] = 0;                 /* block align */
    h[34] = 16; h[35] = 0;                /* bits */
    memcpy(h + 36, "data", 4);
    put_le32(h + 40, data_bytes);
}

static int write_all(int fd, const void *p, size_t n)
{
    const unsigned char *b = (const unsigned char *)p;
    while (n) {
        ssize_t w = write(fd, b, n);
        if (w <= 0) return -1;
        b += w;
        n -= (size_t)w;
    }
    return 0;
}

static int batch_flush(int fd)
{
    int rc = g_batch_len ? write_all(fd, g_batch, g_batch_len) : 0;
    g_batch_len = 0;
    return rc;
}

static int batch_write(int fd, const void *p, size_t n)
{
    if (g_batch_len + n > sizeof g_batch && batch_flush(fd) != 0) return -1;
    if (n > sizeof g_batch) return write_all(fd, p, n);
    memcpy(g_batch + g_batch_len, p, n);
    g_batch_len += n;
    return 0;
}

static double pct(int64_t part, int64_t whole)
{
    return whole > 0 && part >= 0 ? (double)part * 100.0 / (double)whole : -1.0;
}

static int64_t diff_or_na(int64_t a, int64_t b)
{
    return a >= 0 && b >= 0 ? b - a : -1;
}

/* ---- resources: what the probe costs, and what the console has left ---- */

struct res {
    uint64_t t0, t_mon, t_open, t_find, t_cap, t_backlog, t_end;   /* wall, us */
    int64_t c0, c_mon, c_open, c_find, c_cap, c_backlog, c_end;    /* process CPU, us (-1 n/a) */
    int64_t mon_setup_us;      /* main thread CPU for sysmon_init (thread clock) */
    int64_t proc_prev;         /* getrusage at the previous once-a-second sample */
    int64_t cap_thread_us;     /* main thread CPU during the capture */
    int64_t mon_thread_us;     /* ... of which the once-a-second sampling */
    uint64_t read_calls, read_wall_us, read_wall_max_us;
    long rss_kb;
    int64_t flex0, flex_open, flex_end;
    int64_t sysfree0, sysfree_end, systotal;
    uint64_t affinity;
    unsigned core_hist[SYSMON_MAX_CPU];
    unsigned core_unknown;
    int primary;               /* SYSMON_A or SYSMON_B, 0 none */
    sysmon_mark cap_mark0;
    sysmon_cpu cap_a, cap_b;   /* whole capture, each method */
    int sec_samples, busiest_sec, quietest_sec;
};

static void res_mark(struct res *r, uint64_t *t, int64_t *c)
{
    (void)r;
    *t = sysmon_now_us();
    *c = sysmon_proc_cpu_us();
}

/* ---- capture ---- */

struct capture_stats {
    int cfg;                 /* index into k_cfgs, -1 none */
    unsigned last_bad_rv;
    uint64_t reads_ok, reads_empty, reads_overrun, reads_invalid, reads_other;
    int restarts;
    uint64_t bytes;
    int min_got, max_got;
    long t_first_ok, t_last_ok, max_gap_ms, max_block_ms;
    long wall_ms;
};

/* Try the read settings until one returns audio. Keeps the first chunk in the raw file. */
static int find_read_cfg(avcap *c, int fd_raw, struct capture_stats *cs)
{
    unsigned char meta[AVCAP2_META_SIZE];
    char hex[64];
    int i;

    for (i = 0; i < N_CFGS; i++) {
        const struct read_cfg *rc = &k_cfgs[i];
        long t0 = now_ms(), limit = 2500;
        int invalid = 0, logged = 0, waiting = 0;

        log_line("probe: trying read buflen=%#zx flag=%d", rc->buflen, rc->flag);
        while (now_ms() - t0 < limit) {
            int got = avcap_read(c, g_read, rc->buflen, meta, rc->flag);
            unsigned u = (unsigned)got;
            if (got > 0) {
                hex16(meta, hex, sizeof hex);
                log_line("probe: read ok with buflen=%#zx flag=%d: %d bytes, meta %s", rc->buflen,
                         rc->flag, got, hex);
                hex16(g_read, hex, sizeof hex);
                log_line("probe: first data %s", hex);
                if (got > (int)rc->buflen) got = (int)rc->buflen;
                (void)batch_write(fd_raw, g_read, (size_t)got);
                cs->cfg = i;
                cs->bytes += (uint64_t)got;
                cs->reads_ok++;
                cs->min_got = cs->max_got = got;
                cs->t_first_ok = cs->t_last_ok = now_ms();
                return 0;
            }
            cs->last_bad_rv = u;
            if (logged < 4) {
                log_line("probe: read rv=%#x", u);
                logged++;
            }
            if (u == AVCAP2_EMPTY || u == AVCAP2_OVERRUN) {
                /* accepted but no data yet: give this setting more time */
                if (!waiting) {
                    waiting = 1;
                    limit = 8000;
                }
                usleep(POLL_EMPTY_US);
                continue;
            }
            if (u == AVCAP2_INVALID && ++invalid >= 6) break;
            if (u == AVCAP2_ENDED) break;
            usleep(20000);
        }
        log_line("probe: buflen=%#zx flag=%d gave no audio (last rv %#x)", rc->buflen, rc->flag,
                 cs->last_bad_rv);
        if (avcap_restart(c) != 0) {
            log_line("probe: restart failed");
            return -1;
        }
        cs->restarts++;
    }
    return -1;
}

/* once a second during the capture: system CPU, the probe's share of a core, the read rate */
static void second_sample(struct res *r, sysmon_mark *prev, int64_t *thr_prev, int sec,
                          uint64_t calls, uint64_t ok, uint64_t empty, uint64_t overrun)
{
    int64_t m0 = sysmon_thread_cpu_us(), thr;
    sysmon_mark now;
    sysmon_cpu cpu;
    char sys[160], proc[24];
    int core;

    core = sysmon_current_cpu();
    if (core >= 0 && core < SYSMON_MAX_CPU)
        r->core_hist[core]++;
    else
        r->core_unknown++;

    snprintf(sys, sizeof sys, "n/a");
    if (r->primary && sysmon_mark_take(&now, r->primary)) {
        if (sysmon_cpu_between(prev, &now, r->primary, &cpu) == 0) {
            sysmon_format_cpu(&cpu, sys, sizeof sys);
            if (!r->sec_samples || cpu.avg_pct > r->busiest_sec) r->busiest_sec = cpu.avg_pct;
            if (!r->sec_samples || cpu.avg_pct < r->quietest_sec) r->quietest_sec = cpu.avg_pct;
            r->sec_samples++;
        }
        *prev = now;
    }
    thr = sysmon_thread_cpu_us();
    {
        const int64_t p = sysmon_proc_cpu_us();
        snprintf(proc, sizeof proc, "%.2f%%", p >= 0 && r->proc_prev >= 0 ? (double)(p - r->proc_prev) / 10000.0 : -1.0);
        r->proc_prev = p;
    }
    log_line("res %03ds: system %s | probe thread %.2f%% process %s of a core | reads %llu ok %llu empty %llu overrun %llu "
             "| core %d",
             sec, sys, *thr_prev >= 0 && m0 >= 0 ? (double)(m0 - *thr_prev) / 10000.0 : -1.0, proc,
             (unsigned long long)calls, (unsigned long long)ok, (unsigned long long)empty,
             (unsigned long long)overrun, core);
    if (m0 >= 0 && thr >= 0) r->mon_thread_us += thr - m0;
    *thr_prev = thr;
}

static void capture(avcap *c, int fd_raw, int seconds, struct capture_stats *cs, struct res *r)
{
    const struct read_cfg *rc = &k_cfgs[cs->cfg];
    unsigned char meta[AVCAP2_META_SIZE];
    char hex[64];
    long t_start = now_ms(), last_note = t_start, last_restart = 0, last_sec = t_start;
    const uint64_t end_us = sysmon_now_us() + (uint64_t)seconds * 1000000u;
    int metas_logged = 1, sec = 0;
    int64_t thr0 = sysmon_thread_cpu_us(), thr_prev = thr0, thr1;
    uint64_t calls_sec = 0, ok_sec = 0, empty_sec = 0, overrun_sec = 0;
    sysmon_mark prev = r->cap_mark0;

    r->proc_prev = sysmon_proc_cpu_us();

    for (;;) {
        const uint64_t u0 = sysmon_now_us(); /* two clock reads per call, no more */
        uint64_t u1;
        int got;
        unsigned u;
        long t1;

        if (u0 >= end_us) break;
        got = avcap_read(c, g_read, rc->buflen, meta, rc->flag);
        u = (unsigned)got;
        u1 = sysmon_now_us();
        t1 = (long)(u1 / 1000u); /* same clock as now_ms() */
        r->read_calls++;
        calls_sec++;
        r->read_wall_us += u1 - u0;
        if (u1 - u0 > r->read_wall_max_us) r->read_wall_max_us = u1 - u0;
        if ((long)((u1 - u0) / 1000) > cs->max_block_ms) cs->max_block_ms = (long)((u1 - u0) / 1000);

        if (t1 - last_sec >= 1000) {
            second_sample(r, &prev, &thr_prev, ++sec, calls_sec, ok_sec, empty_sec, overrun_sec);
            calls_sec = ok_sec = empty_sec = overrun_sec = 0;
            last_sec = t1;
        }

        if (got > 0) {
            if (got > (int)rc->buflen) got = (int)rc->buflen;
            if (batch_write(fd_raw, g_read, (size_t)got) != 0) {
                log_line("probe: write to %s failed (errno %d)", RAW_PATH, errno);
                break;
            }
            if (t1 - cs->t_last_ok > cs->max_gap_ms) cs->max_gap_ms = t1 - cs->t_last_ok;
            cs->t_last_ok = t1;
            cs->bytes += (uint64_t)got;
            cs->reads_ok++;
            ok_sec++;
            if (got < cs->min_got) cs->min_got = got;
            if (got > cs->max_got) cs->max_got = got;
            if (metas_logged < 4) {
                hex16(meta, hex, sizeof hex);
                log_line("probe: read #%llu %d bytes, meta %s", (unsigned long long)cs->reads_ok, got, hex);
                metas_logged++;
            }
            if (t1 - last_note >= 5000) {
                log_line("probe: %ld s, %llu bytes", (t1 - t_start) / 1000, (unsigned long long)cs->bytes);
                last_note = t1;
            }
            continue; /* drain: there may be more waiting */
        }
        if (u == AVCAP2_EMPTY) {
            cs->reads_empty++;
            empty_sec++;
            usleep(POLL_EMPTY_US);
            continue;
        }
        if (u == AVCAP2_OVERRUN) {
            cs->reads_overrun++;
            overrun_sec++;
            continue;
        }
        cs->last_bad_rv = u;
        if (u == AVCAP2_INVALID)
            cs->reads_invalid++;
        else
            cs->reads_other++;
        if (cs->reads_invalid + cs->reads_other <= 8)
            log_line("probe: read rv=%#x during capture", u);
        if ((u == AVCAP2_ENDED || (t1 - cs->t_last_ok > 1000 && t1 - last_restart > 1000)) &&
            cs->restarts < 6) {
            if (avcap_restart(c) != 0) {
                log_line("probe: restart failed, stopping");
                break;
            }
            cs->restarts++;
            last_restart = now_ms();
        } else {
            usleep(10000);
        }
    }
    if (batch_flush(fd_raw) != 0) log_line("probe: write to %s failed (errno %d)", RAW_PATH, errno);
    cs->wall_ms = now_ms() - t_start;
    thr1 = sysmon_thread_cpu_us();
    r->cap_thread_us = diff_or_na(thr0, thr1);
}

/* ---- backlog test: how long does the system keep audio we have not read? ---- */

struct backlog {
    int delay_ms;
    int reads, overruns;
    uint64_t bytes;
    long span_ms;
    double ratio;            /* bytes got / bytes the mix produced in that time */
    int ok;                  /* nothing lost, allowing for one block of phase */
};

static int drain(avcap *c, const struct read_cfg *rc, uint64_t *bytes, int *overruns)
{
    unsigned char meta[AVCAP2_META_SIZE];
    int reads = 0, i;

    for (i = 0; i < 400; i++) {
        int got = avcap_read(c, g_read, rc->buflen, meta, rc->flag);
        if (got > 0) {
            reads++;
            if (bytes) *bytes += (uint64_t)got;
            continue;
        }
        if ((unsigned)got == AVCAP2_OVERRUN) {
            if (overruns) (*overruns)++;
            continue;
        }
        break; /* empty, or an error */
    }
    return reads;
}

static int backlog_test(avcap *c, const struct capture_stats *cs, struct backlog *out)
{
    const struct read_cfg *rc = &k_cfgs[cs->cfg];
    const double span = (double)(cs->t_last_ok - cs->t_first_ok) + 21.3;
    const double bytes_per_ms = span > 500 ? (double)cs->bytes / span : 0.0;
    int i, held = 0;

    if (bytes_per_ms <= 0) return 0;
    for (i = 0; i < N_BACKLOG; i++) {
        struct backlog *b = &out[i];
        long t0;
        memset(b, 0, sizeof *b);
        b->delay_ms = k_backlog_ms[i];
        (void)drain(c, rc, NULL, NULL);
        t0 = now_ms();
        usleep((useconds_t)b->delay_ms * 1000u);
        b->reads = drain(c, rc, &b->bytes, &b->overruns);
        b->span_ms = now_ms() - t0;
        b->ratio = (double)b->bytes / (bytes_per_ms * (double)b->span_ms);
        log_line("backlog: after %d ms unread: %d reads, %llu bytes in %ld ms = %.2f of the stream, "
                 "overrun %d",
                 b->delay_ms, b->reads, (unsigned long long)b->bytes, b->span_ms, b->ratio, b->overruns);
        /* blocks come every 21.3 ms, so a wait can end just before one: allow one block */
        b->ok = !b->overruns && (double)(b->bytes + rc->buflen) >= 0.95 * bytes_per_ms * (double)b->span_ms;
        /* count only an unbroken run from the shortest wait up */
        if (b->ok && (i == 0 || held == k_backlog_ms[i - 1])) held = b->delay_ms;
    }
    return held;
}

/* ---- analysis: format, channel count, levels, and the WAV ---- */

struct analysis {
    int fmt_s16;           /* 1 = int16 samples, 0 = float32 */
    int nonzero_words, implausible_words;
    double rate_ratio;     /* measured bytes/s over one channel's bytes/s */
    int channels;
    uint64_t frames;
    double seconds;
    double peak[MAX_CH];
    double rms_db[MAX_CH];
    double rms_db_all, peak_db_all;
    int silent_seconds, loud_seconds;
    uint64_t nonfinite, clipped;
    int wav_ok;
};

static void detect_format(struct analysis *a)
{
    FILE *f = fopen(RAW_PATH, "rb");
    size_t n, k;
    int chunks = 0;

    a->fmt_s16 = 0;
    if (!f) return;
    /* the first ~2 s are plenty to tell float from int16 */
    while (chunks++ < 48 && (n = fread(g_read, 1, MAX_READ, f)) >= 4) {
        const uint32_t *w = (const uint32_t *)(void *)g_read;
        for (k = 0; k < n / 4; k++) {
            uint32_t e = (w[k] >> 23) & 0xFF;
            if (!w[k] || w[k] == 0x80000000u) continue;
            a->nonzero_words++;
            if (e == 0xFF || e > 0x7F || e < 0x50) a->implausible_words++;
        }
    }
    fclose(f);
    /* float32 audio in [-1, 1] almost never looks implausible; int16 pairs mostly do */
    a->fmt_s16 = a->nonzero_words >= 64 && a->implausible_words * 4 > a->nonzero_words;
}

static void detect_channels(struct analysis *a, const struct capture_stats *cs)
{
    double ms, per, bps;
    int ch;
    double dev;

    /* the span between the first and the last good read, plus one read's worth */
    ms = (double)(cs->t_last_ok - cs->t_first_ok) + 21.3;
    per = (double)SAMPLE_RATE * (a->fmt_s16 ? 2.0 : 4.0);
    bps = ms > 500 ? (double)cs->bytes * 1000.0 / ms : 0.0;
    a->rate_ratio = per > 0 ? bps / per : 0.0;
    ch = (int)(a->rate_ratio + 0.5);
    dev = a->rate_ratio - (double)ch;
    if ((ch == 1 || ch == 2 || ch == 4 || ch == 6 || ch == 8) && dev < 0.15 && dev > -0.15)
        a->channels = ch;
    else
        a->channels = 2; /* what HearBridge/SoundBridge see on 13.60 */
}

static void analyse_and_write_wav(struct analysis *a)
{
    static int16_t out[MAX_READ / 2];
    const int nch = a->channels, bps = a->fmt_s16 ? 2 : 4, fb = nch * bps;
    double sec_sq[MAX_CH] = {0}, tot_sq[MAX_CH] = {0};
    double sec_peak = 0, all_sq = 0;
    uint64_t sec_frames = 0;
    int sec_index = 0;
    unsigned chunks = 0;
    unsigned char hdr[44];
    size_t carry = 0;
    FILE *f;
    int fd, c;

    f = fopen(RAW_PATH, "rb");
    fd = open(WAV_PATH, O_WRONLY | O_CREAT | O_TRUNC, 0644);
    if (!f || fd < 0) {
        log_line("probe: cannot open raw/wav (errno %d)", errno);
        if (f) fclose(f);
        if (fd >= 0) close(fd);
        return;
    }
    wav_header(hdr, 0);
    (void)write_all(fd, hdr, sizeof hdr);

    for (;;) {
        size_t n = fread(g_read + carry, 1, (MAX_READ / (size_t)fb) * (size_t)fb - carry, f);
        size_t have = carry + n, frames, i;
        if (have < (size_t)fb) break;
        frames = have / (size_t)fb;
        if (frames > sizeof out / sizeof out[0] / 2) frames = sizeof out / sizeof out[0] / 2;
        for (i = 0; i < frames; i++) {
            const unsigned char *fr = g_read + i * (size_t)fb;
            float v[MAX_CH];
            for (c = 0; c < nch; c++) {
                float x;
                if (bps == 2) {
                    int16_t s;
                    memcpy(&s, fr + c * 2, 2);
                    x = (float)s / 32768.f;
                } else {
                    memcpy(&x, fr + c * 4, 4);
                }
                if (!(x == x) || x > 1e30f || x < -1e30f) {
                    a->nonfinite++;
                    x = 0.f;
                }
                if (x > 1.f) { x = 1.f; a->clipped++; }
                if (x < -1.f) { x = -1.f; a->clipped++; }
                v[c] = x;
                {
                    double ax = x < 0 ? -(double)x : (double)x;
                    if (ax > a->peak[c]) a->peak[c] = ax;
                    if (ax > sec_peak) sec_peak = ax;
                    sec_sq[c] += (double)x * x;
                    tot_sq[c] += (double)x * x;
                    all_sq += (double)x * x;
                }
            }
            out[i * 2] = (int16_t)(v[0] * 32767.f);
            out[i * 2 + 1] = (int16_t)((nch > 1 ? v[1] : v[0]) * 32767.f);
            sec_frames++;
            a->frames++;
            if (sec_frames == SAMPLE_RATE) {
                double ms_all = 0;
                char line[256];
                int w = snprintf(line, sizeof line, "sec %03d:", sec_index);
                for (c = 0; c < nch && w < (int)sizeof line - 24; c++) {
                    w += snprintf(line + w, sizeof line - (size_t)w, " ch%d %.1f", c,
                                  db_pow(sec_sq[c] / SAMPLE_RATE));
                    ms_all += sec_sq[c];
                }
                snprintf(line + w, sizeof line - (size_t)w, " dBFS | peak %.1f", db_amp(sec_peak));
                log_line("probe: %s", line);
                ms_all /= (double)SAMPLE_RATE * nch;
                if (db_pow(ms_all) < -70.0) a->silent_seconds++;
                if (db_pow(ms_all) > -40.0) a->loud_seconds++;
                memset(sec_sq, 0, sizeof sec_sq);
                sec_peak = 0;
                sec_frames = 0;
                sec_index++;
            }
        }
        if (write_all(fd, out, frames * 4) != 0) {
            log_line("probe: wav write failed (errno %d)", errno);
            break;
        }
        carry = have - frames * (size_t)fb;
        if (carry) memmove(g_read, g_read + frames * (size_t)fb, carry);
        if (n == 0 && carry < (size_t)fb) break;
        if (++chunks % 32 == 0) usleep(1000); /* ~1.4 s of audio per pause: leave the core to others */
    }
    fclose(f);

    a->seconds = (double)a->frames / SAMPLE_RATE;
    for (c = 0; c < nch; c++)
        a->rms_db[c] = a->frames ? db_pow(tot_sq[c] / (double)a->frames) : -150.0;
    a->rms_db_all = a->frames ? db_pow(all_sq / ((double)a->frames * nch)) : -150.0;
    {
        double pk = 0;
        for (c = 0; c < nch; c++)
            if (a->peak[c] > pk) pk = a->peak[c];
        a->peak_db_all = db_amp(pk);
    }

    wav_header(hdr, (uint32_t)(a->frames * 4u));
    if (lseek(fd, 0, SEEK_SET) == 0 && write_all(fd, hdr, sizeof hdr) == 0)
        a->wav_ok = 1;
    close(fd);
}

/* ---- report ---- */

static void fprint_mb(FILE *f, const char *label, int64_t v)
{
    if (v >= 0)
        fprintf(f, "%s %.1f MB", label, MB(v));
    else
        fprintf(f, "%s n/a", label);
}

static void write_resources(FILE *f, const struct res *r, const struct capture_stats *cs,
                            const struct backlog *bl, int nbl, int held_ms)
{
    const int64_t wall = (int64_t)(r->t_end - r->t0), cpu = diff_or_na(r->c0, r->c_end);
    const double cap_s = cs && cs->wall_ms > 0 ? (double)cs->wall_ms / 1000.0 : 0.0;
    char buf[160];
    int i;

    fprintf(f, "\n[probe process]\n");
    fprintf(f, "cpu_total: %.0f ms over %.1f s (%.2f%% of one core on average)\n",
            cpu >= 0 ? (double)cpu / 1000.0 : -1.0, (double)wall / 1e6, pct(cpu, wall));
    fprintf(f, "cpu_by_phase_ms: monitor setup %.1f, open %.1f, find read setting %.1f, capture %.1f, "
               "backlog test %.1f, analysis + wav %.1f\n",
            (double)r->mon_setup_us / 1000.0 + (double)diff_or_na(r->c0, r->c_mon) / 1000.0, (double)diff_or_na(r->c_mon, r->c_open) / 1000.0,
            (double)diff_or_na(r->c_open, r->c_find) / 1000.0, (double)diff_or_na(r->c_find, r->c_cap) / 1000.0,
            (double)diff_or_na(r->c_cap, r->c_backlog) / 1000.0,
            (double)diff_or_na(r->c_backlog, r->c_end) / 1000.0);
    if (cs && cap_s > 0) {
        const int64_t cap_cpu = diff_or_na(r->c_find, r->c_cap);
        fprintf(f, "capture_cpu: process %.2f%% of one core, main thread %.2f%% (of which sampling %.2f%%)\n",
                pct(cap_cpu, cs->wall_ms * 1000), pct(r->cap_thread_us, cs->wall_ms * 1000),
                pct(r->mon_thread_us, cs->wall_ms * 1000));
        fprintf(f, "read_calls: %.1f/s (data %.1f/s, empty %.1f/s), wall per call mean %.0f us max %.0f us",
                (double)r->read_calls / cap_s, (double)cs->reads_ok / cap_s, (double)cs->reads_empty / cap_s,
                r->read_calls ? (double)r->read_wall_us / (double)r->read_calls : 0.0,
                (double)r->read_wall_max_us);
        if (r->cap_thread_us >= 0 && r->read_calls)
            fprintf(f, ", main-thread CPU per call <= %.0f us",
                    (double)(r->cap_thread_us - r->mon_thread_us) / (double)r->read_calls);
        fprintf(f, "\n");
    }
    if (r->rss_kb >= 0)
        fprintf(f, "memory_peak_rss: %.1f MB\n", (double)r->rss_kb / 1024.0);
    else
        fprintf(f, "memory_peak_rss: n/a\n");
    fprint_mb(f, "flexible_memory_available: start", r->flex0);
    fprint_mb(f, ", after open", r->flex_open);
    fprint_mb(f, ", end", r->flex_end);
    fprintf(f, "\n");
    fprintf(f, "affinity: %#llx | ran on core:", (unsigned long long)r->affinity);
    for (i = 0; i < SYSMON_MAX_CPU; i++)
        if (r->core_hist[i]) fprintf(f, " c%d x%u", i, r->core_hist[i]);
    if (r->core_unknown) fprintf(f, " unknown x%u", r->core_unknown);
    fprintf(f, "\n");

    fprintf(f, "\n[console while the game ran]\n");
    fprintf(f, "cpu_source: %s\n", sysmon_cpu_source());
    sysmon_format_cpu(&r->cap_a, buf, sizeof buf);
    fprintf(f, "cpu_capture_mean (kern.cp_times): %s\n", buf);
    sysmon_format_cpu(&r->cap_b, buf, sizeof buf);
    fprintf(f, "cpu_capture_mean (idle threads):  %s\n", buf);
    if (r->sec_samples)
        fprintf(f, "cpu_per_second: busiest %d%%, quietest %d%% (%d samples)\n", r->busiest_sec,
                r->quietest_sec, r->sec_samples);
    fprint_mb(f, "free_memory: start", r->sysfree0);
    fprint_mb(f, ", end", r->sysfree_end);
    fprint_mb(f, ", total", r->systotal);
    fprintf(f, "\n");

    if (nbl > 0) {
        fprintf(f, "\n[Avcap2 backlog: audio kept while unread]\n");
        for (i = 0; i < nbl; i++)
            fprintf(f, "after %4d ms: %2d reads, %.2f of the stream, overrun %d -> %s\n", bl[i].delay_ms, bl[i].reads,
                    bl[i].ratio, bl[i].overruns, bl[i].ok ? "kept" : "LOST");
        if (held_ms > 0)
            fprintf(f, "holds: >= %d ms -> a reader may sleep ~%d ms between drains\n", held_ms, held_ms / 2);
        else
            fprintf(f, "holds: < %d ms -> keep polling every %d ms\n", bl[0].delay_ms, POLL_EMPTY_US / 1000);
    }
}

static void write_report(uint32_t fw, const avcap_status *st, const struct capture_stats *cs,
                         const struct analysis *a, const char *verdict, const struct res *r,
                         const struct backlog *bl, int nbl, int held_ms, int raw_kept)
{
    FILE *f = fopen(REPORT_PATH, "w");
    int c;

    if (!f) return;
    fprintf(f, "GameSub audio probe %s\n", PROBE_VERSION);
    fprintf(f, "verdict: %s\n", verdict);
    fprintf(f, "kernel_fw: %#x\n", (unsigned)fw);
    fprintf(f, "libs_loaded: %d\n", st->libs_loaded);
    fprintf(f, "avcap2_functions_missing: %d\n", st->nids_missing);
    fprintf(f, "auth_mode: %d (0 own, 1 avcap2, 2 shellcore)\n", st->auth_mode);
    if (st->stage[0]) fprintf(f, "failed_at: %s rv=%#x\n", st->stage, st->rv);
    if (cs) {
        if (cs->cfg >= 0)
            fprintf(f, "read_setting: buflen=%#zx flag=%d\n", k_cfgs[cs->cfg].buflen, k_cfgs[cs->cfg].flag);
        else
            fprintf(f, "read_setting: none worked (last rv %#x)\n", cs->last_bad_rv);
        fprintf(f, "reads: ok=%llu empty=%llu overrun=%llu invalid=%llu other=%llu restarts=%d\n",
                (unsigned long long)cs->reads_ok, (unsigned long long)cs->reads_empty,
                (unsigned long long)cs->reads_overrun, (unsigned long long)cs->reads_invalid,
                (unsigned long long)cs->reads_other, cs->restarts);
        fprintf(f, "bytes: %llu (per read %d..%d)\n", (unsigned long long)cs->bytes, cs->min_got, cs->max_got);
        fprintf(f, "timing: wall %ld ms, longest gap between reads %ld ms, longest blocking read %ld ms\n",
                cs->wall_ms, cs->max_gap_ms, cs->max_block_ms);
    }
    if (a) {
        fprintf(f, "format: %s (%d of %d non-zero words implausible as float)\n",
                a->fmt_s16 ? "int16" : "float32", a->implausible_words, a->nonzero_words);
        fprintf(f, "channels: %d (measured rate = %.2f x one channel at 48 kHz)\n", a->channels, a->rate_ratio);
        fprintf(f, "captured: %.1f s, %llu frames\n", a->seconds, (unsigned long long)a->frames);
        fprintf(f, "level: rms %.1f dBFS, peak %.1f dBFS\n", a->rms_db_all, a->peak_db_all);
        for (c = 0; c < a->channels; c++)
            fprintf(f, "  ch%d: rms %.1f dBFS, peak %.1f dBFS\n", c, a->rms_db[c], db_amp(a->peak[c]));
        fprintf(f, "seconds: silent(<-70dB)=%d loud(>-40dB)=%d\n", a->silent_seconds, a->loud_seconds);
        fprintf(f, "nonfinite=%llu clipped=%llu wav=%s raw=%s\n", (unsigned long long)a->nonfinite,
                (unsigned long long)a->clipped, a->wav_ok ? WAV_PATH : "not written",
                raw_kept ? RAW_PATH : "removed (capture longer than 60 s)");
    }
    if (r) write_resources(f, r, cs, bl, nbl, held_ms);
    fclose(f);
}

static void res_finish(struct res *r)
{
    res_mark(r, &r->t_end, &r->c_end);
    r->rss_kb = sysmon_maxrss_kb();
    r->flex_end = sysmon_flex_avail();
    r->sysfree_end = sysmon_sys_free(NULL);
    log_line("res: process cpu (getrusage) %lld us over %llu us, peak rss %ld KB, flexible memory available %lld",
             (long long)diff_or_na(r->c0, r->c_end), (unsigned long long)(r->t_end - r->t0), r->rss_kb,
             (long long)r->flex_end);
    log_line("res: CLOCK_PROCESS_CPUTIME_ID reads %lld us, main thread clock %lld us (logged only)",
             (long long)sysmon_proc_clock_us(), (long long)sysmon_thread_cpu_us());
}

int main(void)
{
    static struct res r;
    static struct backlog bl[N_BACKLOG];
    avcap_status st;
    struct capture_stats cs;
    struct analysis an;
    avcap *c;
    uint32_t fw;
    int seconds, fd_raw, held_ms = 0, nbl = 0, raw_kept = 1;
    char sysline[160];

    if (mkdir(GS_DIR, 0755) != 0 && errno != EEXIST) {
        notify("GameSub 音频探测：无法创建 %s (errno %d)", GS_DIR, errno);
        return 1;
    }
    if (mkdir(PROBE_DIR, 0755) != 0 && errno != EEXIST) {
        notify("GameSub 音频探测：无法创建 %s (errno %d)", PROBE_DIR, errno);
        return 1;
    }
    (void)remove(LOG_PATH);
    log_open(LOG_PATH);

    memset(&r, 0, sizeof r);
    {
        const int64_t th0 = sysmon_thread_cpu_us();
        sysmon_init(); /* first: res_mark needs its getrusage */
        r.mon_setup_us = diff_or_na(th0, sysmon_thread_cpu_us());
    }
    res_mark(&r, &r.t0, &r.c0);
    r.proc_prev = r.c0;
    fw = kernel_get_fw_version();
    seconds = read_seconds_setting();
    log_line("GameSub audio probe %s (built %s %s), kernel fw %#x, authid %#llx, %d s", PROBE_VERSION,
             __DATE__, __TIME__, (unsigned)fw, (unsigned long long)kernel_get_ucred_authid(-1), seconds);
    notify("GameSub 音频探测开始\n请让游戏持续出声，约 %d 秒", seconds);

    r.primary = (sysmon_methods() & SYSMON_A) ? SYSMON_A : (sysmon_methods() & SYSMON_B) ? SYSMON_B : 0;
    r.flex0 = sysmon_flex_avail();
    r.sysfree0 = sysmon_sys_free(&r.systotal);
    r.affinity = sysmon_affinity();
    log_line("res: start: flexible memory available %lld, system free %lld of %lld, affinity %#llx",
             (long long)r.flex0, (long long)r.sysfree0, (long long)r.systotal, (unsigned long long)r.affinity);
    res_mark(&r, &r.t_mon, &r.c_mon);

    memset(&cs, 0, sizeof cs);
    memset(&an, 0, sizeof an);
    cs.cfg = -1;

    c = avcap_open(&st);
    res_mark(&r, &r.t_open, &r.c_open);
    r.flex_open = sysmon_flex_avail();
    if (!c) {
        log_line("probe: open failed at '%s' rv=%#x", st.stage, st.rv);
        r.t_find = r.t_cap = r.t_backlog = r.t_open;
        r.c_find = r.c_cap = r.c_backlog = r.c_open;
        res_finish(&r);
        write_report(fw, &st, NULL, NULL, "FAIL: could not open the Remote Play audio mix", &r, NULL, 0, 0, 0);
        notify("GameSub 音频探测：失败\n卡在：%s (rv %#x)\n日志：%s", st.stage, st.rv, LOG_PATH);
        sysmon_close();
        log_close();
        return 1;
    }
    log_line("probe: Avcap2 open, auth mode %d", st.auth_mode);

    fd_raw = open(RAW_PATH, O_WRONLY | O_CREAT | O_TRUNC, 0644);
    if (fd_raw < 0) {
        log_line("probe: cannot create %s (errno %d)", RAW_PATH, errno);
        avcap_close(c);
        notify("GameSub 音频探测：无法写入 %s", RAW_PATH);
        sysmon_close();
        log_close();
        return 1;
    }

    if (find_read_cfg(c, fd_raw, &cs) != 0) {
        (void)batch_flush(fd_raw);
        close(fd_raw);
        avcap_close(c);
        res_mark(&r, &r.t_find, &r.c_find);
        r.t_cap = r.t_backlog = r.t_find;
        r.c_cap = r.c_backlog = r.c_find;
        res_finish(&r);
        snprintf(st.stage, sizeof st.stage, "sceAvcap2ReadAudio (every read setting)");
        st.rv = cs.last_bad_rv;
        write_report(fw, &st, &cs, NULL, "FAIL: opened, but no read setting returned audio", &r, NULL, 0, 0, 0);
        notify("GameSub 音频探测：已打开但读不到数据\nrv %#x\n日志：%s", cs.last_bad_rv, LOG_PATH);
        sysmon_close();
        log_close();
        return 1;
    }
    res_mark(&r, &r.t_find, &r.c_find);

    log_line("res: after first read: flexible memory available %lld", (long long)sysmon_flex_avail());
    sysmon_log_idle_raw("capture start");
    (void)sysmon_mark_take(&r.cap_mark0, SYSMON_A | SYSMON_B);
    capture(c, fd_raw, seconds, &cs, &r);
    {
        sysmon_mark end;
        (void)sysmon_mark_take(&end, SYSMON_A | SYSMON_B);
        (void)sysmon_cpu_between(&r.cap_mark0, &end, SYSMON_A, &r.cap_a);
        (void)sysmon_cpu_between(&r.cap_mark0, &end, SYSMON_B, &r.cap_b);
    }
    close(fd_raw);
    res_mark(&r, &r.t_cap, &r.c_cap);
    sysmon_log_idle_raw("capture end");
    log_line("res: after capture: flexible memory available %lld", (long long)sysmon_flex_avail());
    log_line("probe: capture done: %llu bytes in %ld ms", (unsigned long long)cs.bytes, cs.wall_ms);

    held_ms = backlog_test(c, &cs, bl);
    nbl = N_BACKLOG;
    avcap_close(c);
    res_mark(&r, &r.t_backlog, &r.c_backlog);
    log_line("res: after close: flexible memory available %lld", (long long)sysmon_flex_avail());

    detect_format(&an);
    detect_channels(&an, &cs);
    log_line("probe: format %s, %d channel(s) (rate ratio %.2f)", an.fmt_s16 ? "int16" : "float32",
             an.channels, an.rate_ratio);
    analyse_and_write_wav(&an);
    if (seconds > KEEP_RAW_MAX_S && an.wav_ok) {
        (void)remove(RAW_PATH);
        raw_kept = 0;
    }
    res_finish(&r);

    sysmon_format_cpu(r.cap_a.avg_pct >= 0 ? &r.cap_a : &r.cap_b, sysline, sizeof sysline);
    if (an.frames == 0) {
        write_report(fw, &st, &cs, &an, "FAIL: no audio frames", &r, bl, nbl, held_ms, raw_kept);
        notify("GameSub 音频探测：没有采到音频帧\n日志：%s", LOG_PATH);
    } else if (an.peak_db_all < -80.0) {
        write_report(fw, &st, &cs, &an, "OPEN OK, BUT SILENT: the mix was all zeros", &r, bl, nbl, held_ms,
                     raw_kept);
        notify("GameSub 音频探测：能打开，但全是静音\n请确认游戏正在出声后重试\n%.1f 秒", an.seconds);
    } else {
        write_report(fw, &st, &cs, &an, "OK: game audio captured", &r, bl, nbl, held_ms, raw_kept);
        notify("GameSub 音频探测：成功\n%.1f 秒 %s %d声道 平均 %.1f dBFS\n系统CPU %s\n本程序CPU %.2f%% 内存 %.1f MB",
               an.seconds, an.fmt_s16 ? "int16" : "float32", an.channels, an.rms_db_all,
               r.cap_a.avg_pct >= 0 || r.cap_b.avg_pct >= 0 ? sysline : "n/a",
               pct(diff_or_na(r.c_find, r.c_cap), cs.wall_ms * 1000),
               r.rss_kb >= 0 ? (double)r.rss_kb / 1024.0 : -1.0);
    }
    log_line("probe: finished");
    sysmon_close();
    log_close();
    return 0;
}
