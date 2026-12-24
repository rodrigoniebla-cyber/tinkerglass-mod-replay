/*
 * buffer.c — a rolling H.264 ring on the SD card, plus a compact GOP index so a walker can
 * start a saved clip at the key frame just before "now - window_s".
 *
 *   payload file: buffer.h264
 *     consecutive Annex-B NAL units, as DJI's encoder emits them; each preceded by a 12 B
 *     header: uint32 len, uint32 pts_90k_hi, uint32 pts_90k_lo | is_key<<31. Writes wrap at
 *     RP_BUF_BYTES; readers follow the index.
 *   index file: buffer.idx
 *     one 16 B record per access unit: uint64 offset, uint32 len, uint32 pts_90k | key<<31.
 *     Oldest records are overwritten as the ring loops.
 *
 * The daemon owns the writer; the save path walks the index under an flock().
 *
 * SPDX-License-Identifier: AGPL-3.0-or-later
 */
#define _GNU_SOURCE
#include <errno.h>
#include <fcntl.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/file.h>
#include <sys/stat.h>
#include <unistd.h>

#include "replay.h"

/* The ring is sized for window_s + a one-second key-frame-interval slack, at the cap bitrate. */
#define RP_RING_BYTES(ws) ((size_t)((ws) + 2) * (TG_REPLAY_BITRATE_BPS_CAP / 8))

typedef struct __attribute__((packed)) {
    uint64_t offset;      /* byte offset in buffer.h264 */
    uint32_t len;         /* NAL bytes */
    uint32_t pts_key;     /* pts_90k & 0x7fffffff | is_key << 31 */
} idx_rec;

static int    g_fd_data = -1, g_fd_idx = -1, g_fd_lock = -1;
static size_t g_ring_bytes;
static size_t g_data_pos;         /* next write byte in the ring */
static uint64_t g_idx_pos;         /* index of the next record (ever-growing) */
static size_t g_idx_cap;           /* records the index file holds */

int rp_buf_open(const char *dir, int window_s, char *err, size_t n) {
    char data[RP_PATH], idx[RP_PATH], lock[RP_PATH];
    if (snprintf(data, sizeof data, "%s/buffer.h264", dir) >= (int)sizeof data ||
        snprintf(idx,  sizeof idx,  "%s/buffer.idx",  dir) >= (int)sizeof idx  ||
        snprintf(lock, sizeof lock, "%s/buffer.lock", dir) >= (int)sizeof lock) {
        snprintf(err, n, "path too long"); return -1;
    }
    g_ring_bytes = RP_RING_BYTES(window_s);
    /* one index record per access unit; at 60 fps the window needs ~ window_s * 60 records */
    g_idx_cap = (size_t)window_s * 120;

    g_fd_lock = open(lock, O_RDWR | O_CREAT | O_CLOEXEC, 0644);
    if (g_fd_lock < 0) { snprintf(err, n, "open %s: %s", lock, strerror(errno)); return -1; }
    if (flock(g_fd_lock, LOCK_EX | LOCK_NB) < 0) {
        snprintf(err, n, "another replay holds %s: %s", lock, strerror(errno));
        close(g_fd_lock); g_fd_lock = -1; return -1;
    }
    g_fd_data = open(data, O_RDWR | O_CREAT | O_CLOEXEC, 0644);
    g_fd_idx  = open(idx,  O_RDWR | O_CREAT | O_CLOEXEC, 0644);
    if (g_fd_data < 0 || g_fd_idx < 0) {
        snprintf(err, n, "open buffer files: %s", strerror(errno));
        rp_buf_close(); return -1;
    }
    /* make the ring the right length; partial content is discarded (restart = fresh buffer) */
    if (ftruncate(g_fd_data, (off_t)g_ring_bytes) < 0 ||
        ftruncate(g_fd_idx,  (off_t)(g_idx_cap * sizeof(idx_rec))) < 0) {
        snprintf(err, n, "truncate: %s", strerror(errno));
        rp_buf_close(); return -1;
    }
    g_data_pos = 0;
    g_idx_pos  = 0;
    return 0;
}

void rp_buf_close(void) {
    if (g_fd_data  >= 0) close(g_fd_data);
    if (g_fd_idx   >= 0) close(g_fd_idx);
    if (g_fd_lock  >= 0) { flock(g_fd_lock, LOCK_UN); close(g_fd_lock); }
    g_fd_data = g_fd_idx = g_fd_lock = -1;
}

int rp_buf_write(const rp_au *au) {
    if (!au || !au->len || !au->nal) return -1;
    /* split the write at the ring's end */
    size_t first = g_data_pos + au->len <= g_ring_bytes ? au->len : g_ring_bytes - g_data_pos;
    if (pwrite(g_fd_data, au->nal, first, (off_t)g_data_pos) != (ssize_t)first) return -1;
    if (first < au->len && pwrite(g_fd_data, au->nal + first, au->len - first, 0) != (ssize_t)(au->len - first))
        return -1;
    idx_rec r = {
        .offset  = g_data_pos,
        .len     = (uint32_t)au->len,
        .pts_key = (uint32_t)(au->pts_90k & 0x7fffffff) | (au->is_key ? 0x80000000u : 0),
    };
    off_t slot = (off_t)((g_idx_pos % g_idx_cap) * sizeof(idx_rec));
    if (pwrite(g_fd_idx, &r, sizeof r, slot) != (ssize_t)sizeof r) return -1;
    g_data_pos = (g_data_pos + au->len) % g_ring_bytes;
    g_idx_pos++;
    return 0;
}

/* Walk the ring oldest-first, starting at the key frame nearest "window_s seconds ago". */
int rp_buf_walk(rp_walk_fn fn, void *ctx) {
    if (g_idx_pos == 0) return 0;
    uint64_t start = g_idx_pos > g_idx_cap ? g_idx_pos - g_idx_cap : 0;
    /* scan forward to the first key frame in the ring */
    for (uint64_t i = start; i < g_idx_pos; i++) {
        idx_rec r;
        if (pread(g_fd_idx, &r, sizeof r, (off_t)((i % g_idx_cap) * sizeof r)) != (ssize_t)sizeof r)
            return -1;
        if (r.pts_key & 0x80000000u) { start = i; break; }
    }
    uint8_t *buf = malloc(TG_REPLAY_AU_MAX);
    if (!buf) return -1;
    int rc = 0;
    for (uint64_t i = start; i < g_idx_pos && !rc; i++) {
        idx_rec r;
        if (pread(g_fd_idx, &r, sizeof r, (off_t)((i % g_idx_cap) * sizeof r)) != (ssize_t)sizeof r) {
            rc = -1; break;
        }
        if (r.len == 0 || r.len > TG_REPLAY_AU_MAX) continue;
        size_t first = r.offset + r.len <= g_ring_bytes ? r.len : g_ring_bytes - r.offset;
        if (pread(g_fd_data, buf, first, (off_t)r.offset) != (ssize_t)first) { rc = -1; break; }
        if (first < r.len &&
            pread(g_fd_data, buf + first, r.len - first, 0) != (ssize_t)(r.len - first)) { rc = -1; break; }
        rp_au au = {
            .nal     = buf,
            .len     = r.len,
            .pts_90k = r.pts_key & 0x7fffffff,
            .is_key  = !!(r.pts_key & 0x80000000u),
        };
        rc = fn(&au, ctx);
    }
    free(buf);
    return rc;
}
