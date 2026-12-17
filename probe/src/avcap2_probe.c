/* avcap2_probe.c - see avcap2_probe.h.
 *
 * NIDs, the OpenAudio parameter block (0x38 bytes, source 2 = Remote Play mix),
 * the 16-byte read meta and the auth-mode fallbacks are HearBridge-PS5's
 * (X-F1REBALL-X, GPL-3.0-or-later) as used by SoundBridge-PS5. */
#include "avcap2_probe.h"
#include "creds.h"
#include "log.h"

#include <ps5/kernel.h>

#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>

#define NID_LoadStartModule "wzvqT4UqKX8"

#define NID_Avcap2Initialize "svzPXluOz8U"
#define NID_Avcap2Terminate  "gojqghDU+1Y"
#define NID_Avcap2OpenAudio  "3nHpE7Dp5SE"
#define NID_Avcap2Close      "tR7gPe1i8hw"
#define NID_Avcap2Start      "8CGNCwBsItI"
#define NID_Avcap2Stop       "Z5dKK0xnQ8g"
#define NID_Avcap2ReadAudio  "WhsHggqdwcg"

#define OPEN_PARAM_SIZE 0x38

#define AUTHID_AVCAP2   0x4900000000000002ULL
#define AUTHID_FALLBACK 0x4801000000000013ULL

typedef int (*fn_LoadStart)(const char *, size_t, const void *, uint32_t, void *, int *);
typedef int (*fn_Init)(void);
typedef int (*fn_Term)(void);
typedef int (*fn_Open)(int64_t *outhandle, void *param, int flags);
typedef int (*fn_Close)(int64_t handle);
typedef int (*fn_Start)(int64_t handle);
typedef int (*fn_Stop)(int64_t handle);
typedef int (*fn_Read)(int64_t handle, void *buf, size_t buflen, void *out_meta, int flag);

struct avcap {
    fn_Init  Init;
    fn_Term  Term;
    fn_Open  Open;
    fn_Close Close;
    fn_Start Start;
    fn_Stop  Stop;
    fn_Read  Read;
    int64_t  handle;
    int      auth_mode;
};

static void set_stage(avcap_status *st, unsigned rv, const char *fmt, const char *arg)
{
    if (!st) return;
    st->rv = rv;
    snprintf(st->stage, sizeof st->stage, fmt, arg ? arg : "");
}

static int resolve_libkernel(uint32_t *out)
{
    static const char *names[] = {
        "libkernel_web.sprx", "libkernel.sprx", "libkernel_sys.sprx", NULL
    };
    int i;

    for (i = 0; names[i]; i++) {
        if (kernel_dynlib_handle(-1, names[i], out) == 0 && *out)
            return 0;
    }
    return -1;
}

static int load_sprx(fn_LoadStart LoadStart, const char *basename)
{
    static const char *roots[] = {
        "/system/common/lib/",
        "",
        "/system/priv/lib/",
        "/system_ex/common_ex/lib/",
        "/system_ex/priv_ex/lib/",
        NULL
    };
    uint32_t handle = 0;
    char path[256];
    int i, res = -1, rv = -1;

    if (kernel_dynlib_handle(-1, basename, &handle) == 0 && handle) {
        log_line("avcap2: %s already loaded (handle %#x)", basename, handle);
        return 0;
    }
    if (!LoadStart) {
        log_line("avcap2: no sceKernelLoadStartModule");
        return -1;
    }
    path[0] = 0;
    for (i = 0; roots[i]; i++) {
        if (roots[i][0])
            snprintf(path, sizeof path, "%s%s", roots[i], basename);
        else
            snprintf(path, sizeof path, "%s", basename);
        res = -1;
        rv = LoadStart(path, 0, 0, 0, 0, &res);
        log_line("avcap2: LoadStart %s -> rv=%#x res=%#x", path, (unsigned)rv, (unsigned)res);
        if (kernel_dynlib_handle(-1, basename, &handle) == 0 && handle) {
            log_line("avcap2: %s handle %#x", basename, handle);
            return 0;
        }
    }
    log_line("avcap2: failed to load %s (last: %s rv=%#x res=%#x)", basename, path,
             (unsigned)rv, (unsigned)res);
    return -1;
}

static void fill_open_param(unsigned char *p)
{
    memset(p, 0, OPEN_PARAM_SIZE);
    *(uint64_t *)(void *)(p + 0x00) = OPEN_PARAM_SIZE; /* 0x38 */
    *(uint64_t *)(void *)(p + 0x08) = 0x18;
    *(uint32_t *)(void *)(p + 0x14) = 2;               /* source = Remote Play mix */
    *(uint32_t *)(void *)(p + 0x1c) = 0xffffffffu;
}

/* Initialize + OpenAudio + Start. auth_mode: 0 = keep authid, 1 = Avcap2, 2 = ShellCore. */
static int open_and_start(avcap *c, int auth_mode, avcap_status *st)
{
    unsigned char open_param[OPEN_PARAM_SIZE];
    int64_t handle = 0;
    int rv;

    if (auth_mode == 1)
        (void)creds_elevate(AUTHID_AVCAP2, NULL, "avcap2");
    else if (auth_mode == 2)
        (void)creds_elevate(AUTHID_FALLBACK, NULL, "avcap2");
    else
        log_line("avcap2: auth mode 0, authid %#llx",
                 (unsigned long long)kernel_get_ucred_authid(-1));

    rv = c->Init();
    log_line("avcap2: Initialize -> %#x", (unsigned)rv);
    if (rv != 0) {
        if (c->Term)
            log_line("avcap2: Terminate (clear) -> %#x", (unsigned)c->Term());
        rv = c->Init();
        log_line("avcap2: Initialize (retry) -> %#x", (unsigned)rv);
        if (rv != 0) {
            set_stage(st, (unsigned)rv, "sceAvcap2Initialize%s", NULL);
            return -1;
        }
    }

    fill_open_param(open_param);
    rv = c->Open(&handle, open_param, 0);
    log_line("avcap2: OpenAudio -> rv=%#x handle=%#llx", (unsigned)rv,
             (unsigned long long)handle);
    if (rv != 0 || handle == 0) {
        set_stage(st, (unsigned)rv, "sceAvcap2OpenAudio%s", NULL);
        if (c->Term)
            log_line("avcap2: Terminate (open failed) -> %#x", (unsigned)c->Term());
        return -1;
    }

    rv = c->Start(handle);
    log_line("avcap2: Start -> %#x", (unsigned)rv);
    if (rv != 0) {
        set_stage(st, (unsigned)rv, "sceAvcap2Start%s", NULL);
        c->Close(handle);
        if (c->Term)
            log_line("avcap2: Terminate (start failed) -> %#x", (unsigned)c->Term());
        return -1;
    }
    c->handle = handle;
    c->auth_mode = auth_mode;
    return 0;
}

avcap *avcap_open(avcap_status *st)
{
    static const char *const nid_names[] = {
        "Initialize", "Terminate", "OpenAudio", "Close", "Start", "Stop", "ReadAudio",
    };
    avcap *c;
    uint32_t kh = 0, ah = 0;
    fn_LoadStart LoadStart;
    void *fns[7];
    int i, mode;

    memset(st, 0, sizeof *st);
    st->auth_mode = -1;

    if (resolve_libkernel(&kh) != 0) {
        set_stage(st, 0, "libkernel handle not found%s", NULL);
        return NULL;
    }
    LoadStart = (fn_LoadStart)kernel_dynlib_resolve(-1, kh, NID_LoadStartModule);
    if (load_sprx(LoadStart, "libSceIpmi.sprx") != 0) {
        set_stage(st, 0, "load %s", "libSceIpmi.sprx");
        return NULL;
    }
    if (load_sprx(LoadStart, "libSceAvcap2.sprx") != 0 ||
        kernel_dynlib_handle(-1, "libSceAvcap2.sprx", &ah) != 0 || !ah) {
        set_stage(st, 0, "load %s", "libSceAvcap2.sprx");
        return NULL;
    }
    st->libs_loaded = 1;

    fns[0] = (void *)kernel_dynlib_resolve(-1, ah, NID_Avcap2Initialize);
    fns[1] = (void *)kernel_dynlib_resolve(-1, ah, NID_Avcap2Terminate);
    fns[2] = (void *)kernel_dynlib_resolve(-1, ah, NID_Avcap2OpenAudio);
    fns[3] = (void *)kernel_dynlib_resolve(-1, ah, NID_Avcap2Close);
    fns[4] = (void *)kernel_dynlib_resolve(-1, ah, NID_Avcap2Start);
    fns[5] = (void *)kernel_dynlib_resolve(-1, ah, NID_Avcap2Stop);
    fns[6] = (void *)kernel_dynlib_resolve(-1, ah, NID_Avcap2ReadAudio);
    for (i = 0; i < 7; i++) {
        log_line("avcap2: sceAvcap2%s -> %p", nid_names[i], fns[i]);
        if (!fns[i]) st->nids_missing++;
    }
    /* Terminate is optional; everything else is required. */
    if (!fns[0] || !fns[2] || !fns[3] || !fns[4] || !fns[5] || !fns[6]) {
        set_stage(st, 0, "resolve sceAvcap2 functions%s", NULL);
        return NULL;
    }

    c = calloc(1, sizeof *c);
    if (!c) {
        set_stage(st, 0, "out of memory%s", NULL);
        return NULL;
    }
    c->Init = (fn_Init)fns[0];
    c->Term = (fn_Term)fns[1];
    c->Open = (fn_Open)fns[2];
    c->Close = (fn_Close)fns[3];
    c->Start = (fn_Start)fns[4];
    c->Stop = (fn_Stop)fns[5];
    c->Read = (fn_Read)fns[6];

    for (mode = 0; mode <= 2; mode++) {
        if (open_and_start(c, mode, st) == 0) {
            st->auth_mode = mode;
            st->rv = 0;
            st->stage[0] = 0;
            usleep(100000);
            return c;
        }
    }
    free(c);
    return NULL;
}

int avcap_read(avcap *c, void *buf, size_t buflen, unsigned char *meta, int flag)
{
    memset(meta, 0, AVCAP2_META_SIZE);
    *(uint32_t *)(void *)meta = AVCAP2_META_SIZE;
    return c->Read(c->handle, buf, buflen, meta, flag);
}

int avcap_restart(avcap *c)
{
    log_line("avcap2: restart (auth mode %d)", c->auth_mode);
    if (c->handle) {
        c->Stop(c->handle);
        c->Close(c->handle);
        c->handle = 0;
    }
    if (c->Term)
        log_line("avcap2: Terminate (restart) -> %#x", (unsigned)c->Term());
    if (open_and_start(c, c->auth_mode, NULL) != 0)
        return -1;
    usleep(100000);
    return 0;
}

void avcap_close(avcap *c)
{
    if (!c) return;
    if (c->handle) {
        c->Stop(c->handle);
        c->Close(c->handle);
        c->handle = 0;
    }
    if (c->Term) c->Term();
    free(c);
}
