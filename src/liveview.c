/*
 * liveview.c — the encoded H.264 stream dji_media_server already makes for the phone app,
 * read as a receiver of its media data channel (MDC). Adapted from
 * mods/screencast/bridge/liveview.c + mdc.c in the platform tree: same libraries, same
 * registration shapes (declared in device/sdk/tg_contract.h); the differences are a replay-
 * specific receiver name and our own queue type (rp_au instead of au_t).
 *
 * DJI's client libraries are loaded at run time from TG_PATH_DJI_LIB_DIR. Buffers arrive on
 * a binder thread through on_buffer(); the callback copies the access unit out and the
 * daemon's main loop pulls from a bounded queue. When the writer can't keep up we drop
 * everything and resume at the next IDR so the ring never holds half a GOP.
 *
 * SPDX-License-Identifier: AGPL-3.0-or-later
 */
#define _GNU_SOURCE
#include <dlfcn.h>
#include <errno.h>
#include <pthread.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>

#include "replay.h"
#include "tg_contract.h"

#define REPLAY_RECEIVER_NAME "tinkerglass_replay"

/* ---- MDC client library shape (private DJI ABI, no public header) ------------------------- */

typedef struct {
    int32_t type, pad;
    const char *name, *device;
    int32_t channel_id, pri, periodic, buffer_type;
    uint64_t buffer_size, buffer_size2, max_buffer_count;
    uint8_t async_receive, flags[7];
} chan_attr_t;
_Static_assert(sizeof(chan_attr_t) == 0x48, "mdc_channel_attr_t");

typedef struct {
    const char *name;
    void *channel;
    void (*on_buffer)(void *attr, void *buf, int flag, void *ctx);
    void *unused[2];
    void (*on_channel_changed)(void *attr, void *chan, void *ctx);
    void *ctx;
} recv_attr_t;
_Static_assert(sizeof(recv_attr_t) == 0x38, "mdc_receiver_attr_t");

static struct {
    int (*connect)(int, void (*)(int, void *), void *, void **);
    int (*disconnect)(void *);
    int (*get_channel)(void *, chan_attr_t *, void **);
    int (*create_receiver)(void *, recv_attr_t *, void **);
    int (*receiver_release)(void *);
    int (*buffer_get_sb)(void *, void **);
    int (*mem_map)(uint64_t, void **);
    int (*mem_unmap)(uint64_t);
} mdc;

/* duss_stream_buffer offsets the receiver reads */
#define SB_MEM_HANDLE  0x20     /* u64 */
#define SB_PAYLOAD_LEN 0x40     /* u32 */
#define SB_EXTRA_OFF   0x54     /* u32: SPS+PPS of an IDR frame, behind the payload */
#define SB_EXTRA_LEN   0x58     /* u32 */
#define EXTRA_MAX TG_LIMIT_LIVEVIEW_EXTRA_MAX

/* ---- bounded queue --------------------------------------------------------------------- */

typedef struct {
    uint8_t *nal;
    size_t   len;
    uint64_t pts_90k;
    int      key;
} slot;

static pthread_mutex_t g_mu = PTHREAD_MUTEX_INITIALIZER;
static pthread_cond_t  g_cv = PTHREAD_COND_INITIALIZER;
static slot    g_q[TG_LIMIT_LIVEVIEW_QUEUE_MAX];
static int     g_head, g_count;
static size_t  g_bytes;
static int     g_need_key = 1, g_open, g_dead;
static void   *g_svc, *g_rx;
static uint64_t g_t0_us;          /* first-callback timestamp, so pts_90k starts near zero */

static uint32_t rd32(const uint8_t *p) { uint32_t v; memcpy(&v, p, 4); return v; }
static uint64_t rd64(const uint8_t *p) { uint64_t v; memcpy(&v, p, 8); return v; }

static uint64_t now_us(void) {
    struct timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return (uint64_t)ts.tv_sec * 1000000ULL + (uint64_t)ts.tv_nsec / 1000ULL;
}

static void flush_locked(void) {
    for (; g_count; g_count--, g_head = (g_head + 1) % TG_LIMIT_LIVEVIEW_QUEUE_MAX)
        free(g_q[g_head].nal);
    g_bytes = 0;
}

static void lost(void) {
    pthread_mutex_lock(&g_mu);
    if (g_open) g_need_key = 1;
    pthread_mutex_unlock(&g_mu);
}

static void on_buffer(void *attr, void *buf, int flag, void *ctx) {
    (void)attr; (void)flag; (void)ctx;
    uint8_t *sb = NULL;
    if (mdc.buffer_get_sb(buf, (void **)&sb) != 0 || !sb) return;
    uint64_t mh  = rd64(sb + SB_MEM_HANDLE);
    uint32_t len = rd32(sb + SB_PAYLOAD_LEN), eo = rd32(sb + SB_EXTRA_OFF), es = rd32(sb + SB_EXTRA_LEN);
    if (!len || len > TG_LIMIT_LIVEVIEW_AU_MAX) { lost(); return; }
    if (es && (es > EXTRA_MAX || eo < len || eo - len > EXTRA_MAX)) es = 0;
    uint8_t *va = NULL;
    if (mdc.mem_map(mh, (void **)&va) != 0 || !va) { lost(); return; }
    uint8_t *au = malloc((size_t)es + len);
    if (au) {
        if (es) memcpy(au, va + eo, es);
        memcpy(au + es, va, len);
    }
    mdc.mem_unmap(mh);
    if (!au) { lost(); return; }
    int key = es > 4 && (au[4] & 31) == 7;    /* SPS NAL unit type 7 ahead of the IDR slice */
    size_t n = (size_t)es + len;

    uint64_t t = now_us();
    pthread_mutex_lock(&g_mu);
    int keep = g_open;
    if (keep && (g_count == TG_LIMIT_LIVEVIEW_QUEUE_MAX || g_bytes + n > TG_LIMIT_LIVEVIEW_QUEUE_BYTES)) {
        flush_locked();
        g_need_key = 1;
    }
    if (keep && g_need_key && !key) keep = 0;
    if (!keep) {
        pthread_mutex_unlock(&g_mu);
        free(au);
        return;
    }
    if (!g_t0_us) g_t0_us = t;
    g_need_key = 0;
    /* 90 kHz: (us - t0) * 9 / 100 */
    uint64_t pts_90k = (t - g_t0_us) * 9ULL / 100ULL;
    g_q[(g_head + g_count++) % TG_LIMIT_LIVEVIEW_QUEUE_MAX] = (slot){ au, n, pts_90k, key };
    g_bytes += n;
    pthread_cond_signal(&g_cv);
    pthread_mutex_unlock(&g_mu);
}

static void on_channel_changed(void *a, void *c, void *x) { (void)a; (void)c; (void)x; }

static void on_status(int status, void *user) {
    (void)user;
    if (status != 1) return;            /* 1: the service died */
    pthread_mutex_lock(&g_mu);
    g_dead = 1;
    pthread_cond_broadcast(&g_cv);
    pthread_mutex_unlock(&g_mu);
}

/* ---- library loader (same symbols screencast uses) --------------------------------------- */

static void *sym_rt(const char *name, char *why, size_t n) {
    void *p = dlsym(RTLD_DEFAULT, name);
    if (!p) snprintf(why, n, "%s is missing from the DJI libraries", name);
    return p;
}

static int mdc_load(char *why, size_t n) {
    static const char *const libs[] = TG_LIVEVIEW_LIBS;
    for (int i = 0; i < TG_LIVEVIEW_LIBS_COUNT; i++) {
        char path[200];
        snprintf(path, sizeof path, "%s/%s", TG_PATH_DJI_LIB_DIR, libs[i]);
        if (!dlopen(path, RTLD_NOW | RTLD_GLOBAL)) {
            snprintf(why, n, "cannot load %s: %s", path, dlerror());
            return -1;
        }
    }
    return (mdc.connect         = sym_rt("mdc_connect", why, n)) &&
           (mdc.disconnect      = sym_rt("mdc_service_disconnect", why, n)) &&
           (mdc.get_channel     = sym_rt("mdc_service_get_channel", why, n)) &&
           (mdc.create_receiver = sym_rt("mdc_service_create_receiver", why, n)) &&
           (mdc.receiver_release = sym_rt("mdc_receiver_release", why, n)) &&
           (mdc.buffer_get_sb   = sym_rt("mdc_buffer_get_dusssb", why, n)) &&
           (mdc.mem_map         = sym_rt("duss_hal_mem_map", why, n)) &&
           (mdc.mem_unmap       = sym_rt("duss_hal_mem_unmap", why, n)) ? 0 : -1;
}

/* ---- the public tap API from replay.h ---------------------------------------------------- */

int rp_tap_open(char *err, size_t n) {
    if (mdc_load(err, n) < 0) return -1;
    pthread_mutex_lock(&g_mu);
    g_head = g_count = 0;
    g_bytes = g_t0_us = 0;
    g_need_key = 1;
    g_dead = 0;
    g_open = 1;
    pthread_mutex_unlock(&g_mu);
    if (mdc.connect(0, on_status, NULL, &g_svc) != 0) {
        snprintf(err, n, "cannot reach the media data service");
        goto fail;
    }
    chan_attr_t ca;
    memset(&ca, 0, sizeof ca);
    ca.name = TG_LIVEVIEW_CHANNEL;
    ca.device = TG_LIVEVIEW_DEVICE;
    ca.channel_id = TG_LIVEVIEW_CHANNEL_ID;
    ca.pri = TG_LIVEVIEW_PRI;
    ca.periodic = TG_LIVEVIEW_PERIODIC;
    ca.buffer_type = TG_LIVEVIEW_BUFFER_TYPE;
    ca.buffer_size = TG_LIVEVIEW_BUFFER_SIZE;
    ca.buffer_size2 = TG_LIVEVIEW_BUFFER_SIZE2;
    ca.max_buffer_count = TG_LIVEVIEW_MAX_BUFFER_COUNT;
    ca.async_receive = TG_LIVEVIEW_ASYNC_RECEIVE;
    void *chan = NULL;
    if (mdc.get_channel(g_svc, &ca, &chan) != 0 || !chan) {
        snprintf(err, n, "channel %s unavailable", TG_LIVEVIEW_CHANNEL);
        goto fail;
    }
    recv_attr_t ra;
    memset(&ra, 0, sizeof ra);
    ra.name = REPLAY_RECEIVER_NAME;
    ra.channel = chan;
    ra.on_buffer = on_buffer;
    ra.on_channel_changed = on_channel_changed;
    if (mdc.create_receiver(g_svc, &ra, &g_rx) != 0) {
        snprintf(err, n, "cannot subscribe to %s", TG_LIVEVIEW_CHANNEL);
        goto fail;
    }
    return 0;
fail:
    rp_tap_close();
    return -1;
}

int rp_tap_next(rp_au *out, int ms) {
    struct timespec ts; clock_gettime(CLOCK_REALTIME, &ts);
    ts.tv_sec  += ms / 1000;
    ts.tv_nsec += (long)(ms % 1000) * 1000000L;
    if (ts.tv_nsec >= 1000000000L) { ts.tv_nsec -= 1000000000L; ts.tv_sec++; }
    pthread_mutex_lock(&g_mu);
    while (!g_count && !g_dead) if (pthread_cond_timedwait(&g_cv, &g_mu, &ts) == ETIMEDOUT) break;
    int r;
    if (g_count) {
        slot s = g_q[g_head];
        g_head = (g_head + 1) % TG_LIMIT_LIVEVIEW_QUEUE_MAX;
        g_count--;
        g_bytes -= s.len;
        /* hand the pointer out; the caller writes it to the ring and then we free */
        pthread_mutex_unlock(&g_mu);
        out->nal     = s.nal;
        out->len     = s.len;
        out->pts_90k = s.pts_90k;
        out->is_key  = s.key;
        return 1;
    } else {
        r = g_dead ? -1 : 0;
    }
    pthread_mutex_unlock(&g_mu);
    return r;
}

void rp_tap_close(void) {
    pthread_mutex_lock(&g_mu);
    g_open = 0;
    pthread_mutex_unlock(&g_mu);
    if (g_rx)  mdc.receiver_release(g_rx);
    if (g_svc) mdc.disconnect(g_svc);
    g_rx = g_svc = NULL;
    pthread_mutex_lock(&g_mu);
    flush_locked();
    pthread_mutex_unlock(&g_mu);
}
