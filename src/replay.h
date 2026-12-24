/* SPDX-License-Identifier: AGPL-3.0-or-later */
#ifndef REPLAY_H
#define REPLAY_H

#include <stddef.h>
#include <stdint.h>

#include "tg_replay_contract.h"

/* short aliases over the generated TG_PATHS_* / TG_LIMITS_* */
#define TG_REPLAY_ROOT              TG_PATHS_ROOT
#define TG_REPLAY_BUFFER            TG_PATHS_BUFFER
#define TG_REPLAY_INDEX             TG_PATHS_INDEX
#define TG_REPLAY_WINDOW_S_MIN      TG_LIMITS_WINDOW_S_MIN
#define TG_REPLAY_WINDOW_S_MAX      TG_LIMITS_WINDOW_S_MAX
#define TG_REPLAY_WINDOW_S_DEFAULT  TG_LIMITS_WINDOW_S_DEFAULT
#define TG_REPLAY_BITRATE_BPS_CAP   TG_LIMITS_BITRATE_BPS_CAP
#define TG_REPLAY_AU_MAX            TG_LIMITS_AU_MAX

#define RP_PATH 256
#define RP_ERR  256

/* All of replay's output lives next to $TG_RUN_DIR; log(), log_warn() etc. write to replay.log. */
void rp_log(const char *level, const char *fmt, ...) __attribute__((format(printf, 2, 3)));
#define RP_INFO(fmt, ...)  rp_log("I", fmt, ##__VA_ARGS__)
#define RP_WARN(fmt, ...)  rp_log("W", fmt, ##__VA_ARGS__)
#define RP_ERROR(fmt, ...) rp_log("E", fmt, ##__VA_ARGS__)

/* An encoded access unit from the liveview tap: Annex-B NAL bytes and a 90 kHz stamp.
 * `nal` is owned by the caller when it comes out of rp_tap_next — free after rp_buf_write. */
typedef struct {
    uint8_t *nal;
    size_t   len;
    uint64_t pts_90k;
    int      is_key;   /* starts a GOP; saves begin at the previous one of these */
} rp_au;

/* buffer.c — a ring file on the SD card; one writer, one walker, mutexed through the lock file */
int  rp_buf_open(const char *dir, int window_s, char *err, size_t n);
void rp_buf_close(void);
int  rp_buf_write(const rp_au *au);
typedef int (*rp_walk_fn)(const rp_au *au, void *ctx);
int  rp_buf_walk(rp_walk_fn fn, void *ctx);

/* liveview.c — read H.264 access units from DJI's media data channel */
int  rp_tap_open(char *err, size_t n);
int  rp_tap_next(rp_au *out, int ms);   /* 0: no data in time, >0: got one, <0: tap down */
void rp_tap_close(void);

/* mux.c — walk the buffer and write a fragmented MP4 that stays playable if cut short */
int  rp_mux_save(const char *out_path, char *err, size_t n);

#endif
