/*
 * mux.c — save the current buffer window to a file.
 *
 * MVP: writes the walked Annex-B NAL units as a raw .h264 stream (VLC and ffmpeg both play
 * that happily). A follow-up will add a fragmented-MP4 muxer so phones and the web app play
 * it with no re-wrap step.
 *
 * SPDX-License-Identifier: AGPL-3.0-or-later
 */
#include <errno.h>
#include <fcntl.h>
#include <stdio.h>
#include <string.h>
#include <sys/stat.h>
#include <unistd.h>

#include "replay.h"

typedef struct { int fd; size_t bytes; int err; } sink;

static int write_au(const rp_au *au, void *ctx) {
    sink *s = ctx;
    if (write(s->fd, au->nal, au->len) != (ssize_t)au->len) { s->err = errno ? errno : -1; return -1; }
    s->bytes += au->len;
    return 0;
}

int rp_mux_save(const char *out_path, char *err, size_t n) {
    /* for the MVP we write Annex-B; a later version will fragment-MP4 the same NAL units. */
    char raw_path[RP_PATH];
    const char *dot = strrchr(out_path, '.');
    size_t head = dot ? (size_t)(dot - out_path) : strlen(out_path);
    if (head >= sizeof raw_path - 6) { snprintf(err, n, "path too long"); return -1; }
    memcpy(raw_path, out_path, head);
    memcpy(raw_path + head, ".h264", 6);

    sink s = { .fd = open(raw_path, O_WRONLY | O_CREAT | O_TRUNC | O_CLOEXEC, 0644) };
    if (s.fd < 0) { snprintf(err, n, "open %s: %s", raw_path, strerror(errno)); return -1; }
    int rc = rp_buf_walk(write_au, &s);
    close(s.fd);
    if (rc < 0 || s.err) {
        snprintf(err, n, "write %s: %s", raw_path, s.err ? strerror(s.err) : "walk failed");
        return -1;
    }
    if (s.bytes == 0) { snprintf(err, n, "the buffer is empty"); return -1; }
    RP_INFO("wrote %s (%zu B)", raw_path, s.bytes);
    return 0;
}
