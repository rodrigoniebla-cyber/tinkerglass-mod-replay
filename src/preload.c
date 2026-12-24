/*
 * preload.c — a tiny .so loaded into dji_glasses, so we can start the replay daemon
 * at session load. The daemon itself runs as a separate process (see mod.json "bins").
 *
 * tg_mod_init:
 *   - reads config "autorun" (default on),
 *   - fork+exec's $TG_FILES_DIR/bin/replay with no args (daemon mode),
 *   - exits once the child is running: the host supervisor owns the child from there.
 *
 * SPDX-License-Identifier: AGPL-3.0-or-later
 */
#define _GNU_SOURCE
#include <errno.h>
#include <fcntl.h>
#include <signal.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/wait.h>
#include <unistd.h>

#include "tg.h"

TG_MOD("replay");

static const tg_host *H;

static int spawn_daemon(const char *bin) {
    pid_t pid = fork();
    if (pid < 0) return -1;
    if (pid == 0) {
        /* detach from the dji_glasses controlling terminal; keep log/stderr to help diagnosis */
        setsid();
        char *const argv[] = { (char *)bin, NULL };
        execv(bin, argv);
        _exit(127);
    }
    /* reap on SIGCHLD */
    signal(SIGCHLD, SIG_IGN);
    return 0;
}

__attribute__((visibility("default"))) int tg_mod_init(const tg_host *host) {
    H = host;
    char v[8];
    int autorun = 1;
    if (H->cfg_get(NULL, "autorun", v, sizeof v) > 0 && v[0] == '0') autorun = 0;
    if (!autorun) { TG_LOG(H, TG_INFO, "autorun off; open Replay in the menu to buffer"); return 0; }

    char bin[256];
    if (H->path(TG_PATH_KIND_FILES, "bin/replay", bin, sizeof bin) <= 0) {
        TG_LOG(H, TG_ERROR, "cannot resolve path to bin/replay");
        return -1;
    }
    if (spawn_daemon(bin) < 0) {
        TG_LOG(H, TG_ERROR, "fork: %s", strerror(errno));
        return -1;
    }
    TG_LOG(H, TG_INFO, "replay daemon started (%s)", bin);
    return 0;
}
