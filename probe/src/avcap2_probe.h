/* avcap2_probe.h - the system's Remote Play audio mix through libSceAvcap2,
 * opened by a normal payload (the game process is not touched).
 *
 * Adapted from SoundBridge-PS5 src/avcap2.c, which takes it from HearBridge-PS5
 * (Copyright (c) 2026 X-F1REBALL-X, GPL-3.0-or-later). The read path is left to
 * the caller so the probe can try read sizes and flags and keep the raw bytes. */
#ifndef GAMESUB_AVCAP2_PROBE_H
#define GAMESUB_AVCAP2_PROBE_H

#include <stddef.h>
#include <stdint.h>

/* Avcap2 status codes (facility 0x8195). */
#define AVCAP2_INVALID 0x81950001u
#define AVCAP2_EMPTY   0x81950002u
#define AVCAP2_OVERRUN 0x81950004u
#define AVCAP2_ENDED   0x81950008u

#define AVCAP2_META_SIZE 0x10

typedef struct {
    int      libs_loaded;   /* libSceIpmi + libSceAvcap2 loaded */
    int      nids_missing;  /* Avcap2 functions that did not resolve */
    int      auth_mode;     /* 0 = own authid, 1 = Avcap2 authid, 2 = ShellCore; -1 = none opened */
    unsigned rv;            /* return value of the step that failed (0 if none) */
    char     stage[96];     /* where it stopped, for the report and the notification */
} avcap_status;

typedef struct avcap avcap;

/* Load the libraries, resolve the functions, Initialize + OpenAudio + Start.
 * Tries the three auth modes in turn. NULL on failure (see st). */
avcap *avcap_open(avcap_status *st);

/* One ReadAudio call. Returns bytes read (> 0) or the raw status code
 * (compare (unsigned)rv with AVCAP2_*). meta receives AVCAP2_META_SIZE bytes. */
int avcap_read(avcap *c, void *buf, size_t buflen, unsigned char *meta, int flag);

/* Stop/Close/Terminate, then open again with the same auth mode. 0 = ok. */
int avcap_restart(avcap *c);

void avcap_close(avcap *c);

#endif
