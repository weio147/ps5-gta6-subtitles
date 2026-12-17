/* sysmon.c - CPU and memory readings for the probe (see sysmon.h).
 *
 * System CPU per core, two ways, whichever this firmware allows:
 *   A  kern.cp_times (FreeBSD tick counters per core: user nice sys intr idle)
 *   B  sceKernelGetCpuUsage + each core's idle thread (SceIdleCpuN): busy = 1 - its share
 *      of wall time. The idle-thread method is the one PrefBar and ps5-mvfg use on PS5;
 *      written here from that description.
 * Own cost: clock_gettime(CLOCK_PROCESS/THREAD_CPUTIME_ID), getrusage.
 * Memory: sceKernelAvailableFlexibleMemorySize, vm.stats.vm.*, ru_maxrss. */
#include "sysmon.h"
#include "log.h"

#include <ps5/kernel.h>

#include <errno.h>
#include <stddef.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/resource.h>
#include <time.h>

typedef int (*fn_sysctlbyname)(const char *, void *, size_t *, const void *, size_t);
typedef int (*fn_getrusage)(int, struct rusage *);
typedef int (*fn_flex_avail)(size_t *);
typedef int (*fn_current_cpu)(void);
typedef int (*fn_getaffinity)(int, int, int64_t, size_t, void *);

typedef struct {
    int64_t sec, nsec;
} sm_ts;
typedef struct {
    int32_t lo_data;
    uint32_t tid;
    sm_ts user, sys;
} sm_thread;
_Static_assert(sizeof(sm_thread) == 0x28, "sceKernelGetCpuUsage entries are 0x28 bytes");
typedef int (*fn_cpu_usage)(sm_thread *, int32_t *);
typedef int (*fn_thread_name)(uint32_t, char *);

#define CPUSTATES 5
#define CP_IDLE 4
#define CP_MAX_CPU 64 /* buffer for kern.cp_times; only the first SYSMON_MAX_CPU are reported */
#define MAX_THREADS 3072

static fn_sysctlbyname f_sysctl;
static fn_getrusage f_getrusage;
static fn_flex_avail f_flex;
static fn_current_cpu f_curcpu;
static fn_getaffinity f_affinity;
static fn_cpu_usage f_cpu_usage;
static fn_thread_name f_thread_name;

static int g_methods;          /* SYSMON_A | SYSMON_B that returned data at init */
static sm_thread *g_threads;   /* method B buffer, allocated only when B is used */
static uint32_t g_idle_tid[SYSMON_MAX_CPU];
static unsigned g_idle_mask;
static int g_proc_clock_ok = 1, g_thread_clock_ok = 1;
/* Unit of the sub-second field in sceKernelGetCpuUsage entries. Read as nanoseconds, 11.60
 * gave idle times that only ever moved in whole seconds, so it is decided from the data:
 * across ~1000 threads a nanosecond field is almost surely >= 1e6 somewhere, a microsecond
 * field never is. */
static double g_frac_div;
static int64_t g_frac_max;

static void *sym(const char *name)
{
    static const char *const libs[] = {"libkernel_web.sprx", "libkernel.sprx", "libkernel_sys.sprx",
                                       "libSceLibcInternal.sprx"};
    size_t i;
    for (i = 0; i < sizeof libs / sizeof libs[0]; i++) {
        uint32_t h = 0;
        if (kernel_dynlib_handle(-1, libs[i], &h) == 0 && h) {
            intptr_t a = kernel_dynlib_dlsym(-1, h, name);
            if (a) return (void *)a;
        }
    }
    return NULL;
}

uint64_t sysmon_now_us(void)
{
    struct timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return (uint64_t)ts.tv_sec * 1000000u + (uint64_t)ts.tv_nsec / 1000u;
}

/* ---- method A: kern.cp_times ---- */

static int cp_read(int64_t *idle, int64_t *total, int *ncpu)
{
    static long buf[CP_MAX_CPU * CPUSTATES];
    size_t len = sizeof buf;
    int n, i, s;

    if (!f_sysctl || f_sysctl("kern.cp_times", buf, &len, NULL, 0) != 0) return -1;
    n = (int)(len / (sizeof(long) * CPUSTATES));
    if (n <= 0) return -1;
    if (n > SYSMON_MAX_CPU) n = SYSMON_MAX_CPU;
    for (i = 0; i < n; i++) {
        int64_t t = 0;
        for (s = 0; s < CPUSTATES; s++) t += buf[i * CPUSTATES + s];
        idle[i] = buf[i * CPUSTATES + CP_IDLE];
        total[i] = t;
    }
    *ncpu = n;
    return 0;
}

/* ---- method B: idle threads ---- */

static int idle_core(const char *name)
{
    int core;
    if (strncmp(name, "SceIdleCpu", 10) != 0) return -1;
    if (name[10] < '0' || name[10] > '9') return -1;
    core = name[10] - '0';
    if (name[11] >= '0' && name[11] <= '9') {
        if (name[12]) return -1;
        core = core * 10 + (name[11] - '0');
    } else if (name[11]) {
        return -1;
    }
    return core < SYSMON_MAX_CPU ? core : -1;
}

static int idle_read(double *idle_s, unsigned *mask)
{
    int32_t n = MAX_THREADS;
    unsigned seen = 0;
    int i, core;

    if (!f_cpu_usage || !g_threads) return -1;
    if (f_cpu_usage(g_threads, &n) != 0 || n <= 0) return -1;
    if (n > MAX_THREADS) n = MAX_THREADS;
    if (g_frac_div == 0) {
        for (i = 0; i < n; i++) {
            if (g_threads[i].user.nsec > g_frac_max) g_frac_max = g_threads[i].user.nsec;
            if (g_threads[i].sys.nsec > g_frac_max) g_frac_max = g_threads[i].sys.nsec;
        }
        g_frac_div = g_frac_max < 1000000 ? 1e6 : 1e9;
        log_line("sysmon: cpu usage: %d threads, largest sub-second field %lld -> %s", (int)n,
                 (long long)g_frac_max, g_frac_div == 1e6 ? "microseconds" : "nanoseconds");
    }
    if (!g_idle_mask && f_thread_name) { /* first time, or after a core's idle thread vanished */
        for (i = 0; i < n; i++) {
            char name[0x40];
            memset(name, 0, sizeof name);
            if (f_thread_name(g_threads[i].tid, name) != 0) continue;
            core = idle_core(name);
            if (core >= 0 && !(g_idle_mask & (1u << core))) {
                g_idle_tid[core] = g_threads[i].tid;
                g_idle_mask |= 1u << core;
            }
        }
    }
    for (core = 0; core < SYSMON_MAX_CPU; core++) {
        if (!(g_idle_mask & (1u << core))) continue;
        for (i = 0; i < n; i++)
            if (g_threads[i].tid == g_idle_tid[core]) {
                const sm_thread *t = &g_threads[i];
                idle_s[core] = (double)(t->user.sec + t->sys.sec) + (double)(t->user.nsec + t->sys.nsec) / g_frac_div;
                seen |= 1u << core;
                break;
            }
    }
    if (seen != g_idle_mask) g_idle_mask = 0; /* look the names up again next time */
    *mask = seen;
    return seen ? 0 : -1;
}

/* ---- marks ---- */

int sysmon_mark_take(sysmon_mark *m, int which)
{
    memset(m, 0, sizeof *m);
    m->t_us = sysmon_now_us();
    which &= g_methods;
    if ((which & SYSMON_A) && cp_read(m->a_idle, m->a_total, &m->ncpu_a) == 0) m->have |= SYSMON_A;
    if ((which & SYSMON_B) && idle_read(m->b_idle, &m->b_mask) == 0) m->have |= SYSMON_B;
    return m->have;
}

int sysmon_cpu_between(const sysmon_mark *a, const sysmon_mark *b, int method, sysmon_cpu *out)
{
    int i, n = 0, sum = 0;

    memset(out, 0, sizeof *out);
    out->avg_pct = -1;
    for (i = 0; i < SYSMON_MAX_CPU; i++) out->busy_pct[i] = -1;
    if (!(a->have & b->have & method)) return -1;

    if (method == SYSMON_A) {
        int nc = a->ncpu_a < b->ncpu_a ? a->ncpu_a : b->ncpu_a;
        for (i = 0; i < nc; i++) {
            int64_t dt = b->a_total[i] - a->a_total[i], di = b->a_idle[i] - a->a_idle[i];
            if (dt <= 0 || di < 0) continue;
            out->busy_pct[i] = (int)(100 - (di * 100 + dt / 2) / dt);
            if (out->busy_pct[i] < 0) out->busy_pct[i] = 0;
            out->ncpu = i + 1;
            sum += out->busy_pct[i];
            n++;
        }
    } else if (method == SYSMON_B) {
        double wall = (double)(b->t_us - a->t_us) / 1e6;
        if (wall < 0.2) return -1;
        for (i = 0; i < SYSMON_MAX_CPU; i++) {
            double f;
            if (!(a->b_mask & b->b_mask & (1u << i))) continue;
            f = (b->b_idle[i] - a->b_idle[i]) / wall;
            f = f < 0 ? 0 : f > 1 ? 1 : f;
            out->busy_pct[i] = (int)((1.0 - f) * 100.0 + 0.5);
            out->ncpu = i + 1;
            sum += out->busy_pct[i];
            n++;
        }
    }
    if (!n) return -1;
    out->avg_pct = (sum + n / 2) / n;
    return 0;
}

int sysmon_methods(void)
{
    return g_methods;
}

int sysmon_format_cpu(const sysmon_cpu *c, char *out, size_t cap)
{
    int w, i;
    if (c->avg_pct < 0) return snprintf(out, cap, "n/a");
    w = snprintf(out, cap, "%d%% [", c->avg_pct);
    for (i = 0; i < c->ncpu && w > 0 && (size_t)w + 6 < cap; i++)
        w += snprintf(out + w, cap - (size_t)w, i ? " %d" : "%d", c->busy_pct[i]);
    if (w > 0 && (size_t)w + 2 < cap) w += snprintf(out + w, cap - (size_t)w, "]");
    return w;
}

/* ---- own cost and memory ---- */

static int64_t clock_us(int id, int *ok)
{
    struct timespec ts;
    if (!*ok) return -1;
    if (clock_gettime(id, &ts) != 0) {
        *ok = 0;
        return -1;
    }
    return (int64_t)ts.tv_sec * 1000000 + ts.tv_nsec / 1000;
}

/* this process, all threads: getrusage user + system time. */
int64_t sysmon_proc_cpu_us(void)
{
    struct rusage ru;
    if (!f_getrusage) return -1;
    memset(&ru, 0, sizeof ru);
    if (f_getrusage(RUSAGE_SELF, &ru) != 0) return -1;
    return (int64_t)(ru.ru_utime.tv_sec + ru.ru_stime.tv_sec) * 1000000 + ru.ru_utime.tv_usec + ru.ru_stime.tv_usec;
}

/* CLOCK_PROCESS_CPUTIME_ID. On 11.60 it advanced exactly with the wall clock (22422718 us of
 * "CPU" in 22422717 us, sleeps included), so it is only logged, never used for a figure. */
int64_t sysmon_proc_clock_us(void)
{
    return clock_us(CLOCK_PROCESS_CPUTIME_ID, &g_proc_clock_ok);
}

void sysmon_log_idle_raw(const char *tag)
{
    int32_t n = MAX_THREADS;
    int i, core, w = 0;
    char line[600];

    if (!f_cpu_usage || !g_threads || !g_idle_mask) return;
    if (f_cpu_usage(g_threads, &n) != 0 || n <= 0) return;
    if (n > MAX_THREADS) n = MAX_THREADS;
    line[0] = 0;
    for (core = 0; core < SYSMON_MAX_CPU && w < (int)sizeof line - 40; core++) {
        if (!(g_idle_mask & (1u << core))) continue;
        for (i = 0; i < n; i++)
            if (g_threads[i].tid == g_idle_tid[core]) {
                const sm_thread *t = &g_threads[i];
                w += snprintf(line + w, sizeof line - (size_t)w, " c%d %lld.%lld/%lld.%lld", core,
                              (long long)t->user.sec, (long long)t->user.nsec, (long long)t->sys.sec,
                              (long long)t->sys.nsec);
                break;
            }
    }
    log_line("sysmon: idle raw %s (user sec.frac / sys sec.frac):%s", tag, line);
}

int64_t sysmon_thread_cpu_us(void)
{
    return clock_us(CLOCK_THREAD_CPUTIME_ID, &g_thread_clock_ok);
}

long sysmon_maxrss_kb(void)
{
    struct rusage ru;
    if (!f_getrusage) return -1;
    memset(&ru, 0, sizeof ru);
    if (f_getrusage(RUSAGE_SELF, &ru) != 0) return -1;
    return ru.ru_maxrss;
}

int64_t sysmon_flex_avail(void)
{
    size_t sz = 0;
    if (!f_flex || f_flex(&sz) != 0) return -1;
    return (int64_t)sz;
}

static int sysctl_u32(const char *name, uint32_t *v)
{
    size_t len = sizeof *v;
    *v = 0;
    return f_sysctl && f_sysctl(name, v, &len, NULL, 0) == 0 && len == sizeof *v ? 0 : -1;
}

int64_t sysmon_sys_free(int64_t *total)
{
    uint32_t page = 0, freec = 0, pages = 0;
    if (total) *total = -1;
    if (sysctl_u32("vm.stats.vm.v_page_size", &page) != 0 || !page) page = 0x4000;
    if (sysctl_u32("vm.stats.vm.v_free_count", &freec) != 0) {
        static int logged;
        if (!logged++) {
            const int e = errno;
            uint64_t pm = 0;
            size_t len = sizeof pm;
            const int rc = f_sysctl ? f_sysctl("hw.physmem", &pm, &len, NULL, 0) : -1;
            log_line("sysmon: vm.stats.vm.v_free_count unavailable (errno %d); hw.physmem rc %d = %llu", e, rc,
                     (unsigned long long)pm);
        }
        return -1;
    }
    if (total && sysctl_u32("vm.stats.vm.v_page_count", &pages) == 0) *total = (int64_t)pages * page;
    return (int64_t)freec * page;
}

int sysmon_current_cpu(void)
{
    return f_curcpu ? f_curcpu() : -1;
}

uint64_t sysmon_affinity(void)
{
    static const size_t sizes[] = {16, 8, 32, 64, 128};
    unsigned char mask[128];
    size_t i;
    if (!f_affinity) return 0;
    for (i = 0; i < sizeof sizes / sizeof sizes[0]; i++) {
        uint64_t m = 0;
        memset(mask, 0, sizeof mask);
        /* CPU_LEVEL_WHICH, CPU_WHICH_PID, -1 = this process */
        if (f_affinity(3, 2, -1, sizes[i], mask) == 0) {
            memcpy(&m, mask, sizeof m);
            return m;
        }
    }
    return 0;
}

/* ---- setup ---- */

void sysmon_init(void)
{
    int64_t idle[SYSMON_MAX_CPU], tot[SYSMON_MAX_CPU];
    int ncpu = 0;

    f_sysctl = (fn_sysctlbyname)sym("sysctlbyname");
    f_getrusage = (fn_getrusage)sym("getrusage");
    f_flex = (fn_flex_avail)sym("sceKernelAvailableFlexibleMemorySize");
    f_curcpu = (fn_current_cpu)sym("sceKernelGetCurrentCpu");
    f_affinity = (fn_getaffinity)sym("cpuset_getaffinity");
    f_cpu_usage = (fn_cpu_usage)sym("sceKernelGetCpuUsage");
    f_thread_name = (fn_thread_name)sym("sceKernelGetThreadName");

    g_methods = 0;
    if (cp_read(idle, tot, &ncpu) == 0) g_methods |= SYSMON_A;
    if (f_cpu_usage && f_thread_name) {
        g_threads = (sm_thread *)calloc(MAX_THREADS, sizeof *g_threads);
        if (g_threads) {
            double is[SYSMON_MAX_CPU];
            unsigned mask = 0;
            if (idle_read(is, &mask) == 0) {
                g_methods |= SYSMON_B;
            } else {
                free(g_threads);
                g_threads = NULL;
            }
        }
    }
    log_line("sysmon: sysctlbyname %s, getrusage %s, flexmem %s, curcpu %s, affinity %s, cpuusage %s, "
             "threadname %s",
             f_sysctl ? "yes" : "no", f_getrusage ? "yes" : "no", f_flex ? "yes" : "no",
             f_curcpu ? "yes" : "no", f_affinity ? "yes" : "no", f_cpu_usage ? "yes" : "no",
             f_thread_name ? "yes" : "no");
    log_line("sysmon: system CPU via %s%s%s (cp_times cores %d, idle threads mask %#x)",
             (g_methods & SYSMON_A) ? "kern.cp_times" : "",
             (g_methods == (SYSMON_A | SYSMON_B)) ? " + " : "",
             (g_methods & SYSMON_B) ? "idle threads" : (g_methods ? "" : "n/a"), ncpu, g_idle_mask);
}

const char *sysmon_cpu_source(void)
{
    if (g_methods & SYSMON_A) return "kern.cp_times";
    if (g_methods & SYSMON_B) return "idle threads";
    return "n/a";
}

void sysmon_close(void)
{
    free(g_threads);
    g_threads = NULL;
    g_methods = 0;
}
