/* sysmon - what the probe costs, and what the console has left while the game runs.
 *
 * Every call beyond the probe's static imports is looked up at run time with
 * kernel_dynlib_dlsym, so a function this firmware lacks reads as "n/a" instead of
 * stopping the payload from loading. Nothing here allocates more than ~120 KB, and
 * only when the idle-thread CPU method is the one that works. */
#ifndef GS_SYSMON_H
#define GS_SYSMON_H

#include <stdint.h>

#include <stddef.h>

#define SYSMON_MAX_CPU 16
#define SYSMON_A 1 /* kern.cp_times */
#define SYSMON_B 2 /* idle threads (sceKernelGetCpuUsage) */

typedef struct {
    int ncpu;                      /* cores with a reading, 0 = none */
    int busy_pct[SYSMON_MAX_CPU];  /* -1 = unknown */
    int avg_pct;                   /* mean over the cores read, -1 = unknown */
} sysmon_cpu;

/* A snapshot of the system CPU counters; two of them give the use in between. */
typedef struct {
    uint64_t t_us;
    int have;                       /* SYSMON_A | SYSMON_B */
    int ncpu_a;
    int64_t a_idle[SYSMON_MAX_CPU], a_total[SYSMON_MAX_CPU];
    unsigned b_mask;
    double b_idle[SYSMON_MAX_CPU];  /* seconds each core's idle thread has run */
} sysmon_mark;

void sysmon_init(void);
void sysmon_close(void);

int sysmon_methods(void);                       /* SYSMON_A | SYSMON_B that work here */
const char *sysmon_cpu_source(void);            /* the preferred one by name, or "n/a" */
int sysmon_mark_take(sysmon_mark *m, int which);/* returns the methods captured */
int sysmon_cpu_between(const sysmon_mark *a, const sysmon_mark *b, int method, sysmon_cpu *out);
int sysmon_format_cpu(const sysmon_cpu *c, char *out, size_t cap); /* "63% [12 90 ...]" */

uint64_t sysmon_now_us(void);           /* monotonic */
int64_t sysmon_proc_cpu_us(void);       /* this process, all threads (getrusage), -1 = n/a */
int64_t sysmon_proc_clock_us(void);     /* CLOCK_PROCESS_CPUTIME_ID: logged only, ran like a wall clock on 11.60 */
void sysmon_log_idle_raw(const char *tag); /* the idle threads' raw time fields, for the log */
int64_t sysmon_thread_cpu_us(void);     /* the calling thread's CPU time, -1 = n/a */
long sysmon_maxrss_kb(void);            /* peak resident size of this process, -1 = n/a */
int64_t sysmon_flex_avail(void);        /* flexible memory this process can still map, -1 = n/a */
int64_t sysmon_sys_free(int64_t *total);/* free physical memory (bytes), -1 = n/a */
int sysmon_current_cpu(void);           /* core the calling thread runs on, -1 = n/a */
uint64_t sysmon_affinity(void);         /* cores this process may use (bit per core), 0 = n/a */

#endif
