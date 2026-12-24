/*
 * replay — rolling 5-min H.264 buffer on the SD card, remuxed to MP4 on save.
 *
 * Invocation (set up by mod.json "menu"):
 *   replay            daemon mode: open the buffer and feed it from the liveview tap until
 *                     SIGTERM; a session's start-of-mod runs this when `autorun` is on.
 *   replay save       talk to the running daemon over $TG_RUN_DIR/replay.sock and ask it to
 *                     mux the window to a dated MP4 under DCIM/Replay, print its path, exit.
 *   replay stop       SIGTERM the daemon (optional — the session stops it too).
 *
 * SPDX-License-Identifier: AGPL-3.0-or-later
 */
#define _GNU_SOURCE
#include <errno.h>
#include <fcntl.h>
#include <signal.h>
#include <stdarg.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/socket.h>
#include <sys/stat.h>
#include <sys/un.h>
#include <sys/select.h>
#include <sys/time.h>
#include <time.h>
#include <unistd.h>

#include "replay.h"

static volatile sig_atomic_t g_stop;
static FILE *g_log;
static char  g_run_dir[RP_PATH];

/* ---- logging to $TG_RUN_DIR/replay.log --------------------------------------------------- */

void rp_log(const char *level, const char *fmt, ...) {
    if (!g_log) return;
    char ts[32];
    struct timespec t; clock_gettime(CLOCK_REALTIME, &t);
    struct tm tm; localtime_r(&t.tv_sec, &tm);
    strftime(ts, sizeof ts, "%H:%M:%S", &tm);
    fprintf(g_log, "%s.%03ld %s replay[%d] ", ts, (long)(t.tv_nsec / 1000000),
            level, (int)getpid());
    va_list ap; va_start(ap, fmt); vfprintf(g_log, fmt, ap); va_end(ap);
    fputc('\n', g_log);
    fflush(g_log);
}

static int open_log(void) {
    char p[RP_PATH];
    if (snprintf(p, sizeof p, "%s/replay.log", g_run_dir) >= (int)sizeof p) return -1;
    g_log = fopen(p, "a");
    return g_log ? 0 : -1;
}

/* ---- control socket under $TG_RUN_DIR/replay.sock ---------------------------------------- */

static int sock_bind_server(char *err, size_t n) {
    char p[RP_PATH];
    if (snprintf(p, sizeof p, "%s/replay.sock", g_run_dir) >= (int)sizeof p) {
        snprintf(err, n, "path too long"); return -1;
    }
    unlink(p);
    int s = socket(AF_UNIX, SOCK_SEQPACKET | SOCK_CLOEXEC, 0);
    if (s < 0) { snprintf(err, n, "socket: %s", strerror(errno)); return -1; }
    struct sockaddr_un a = { .sun_family = AF_UNIX };
    snprintf(a.sun_path, sizeof a.sun_path, "%s", p);
    if (bind(s, (struct sockaddr *)&a, sizeof a) < 0 || listen(s, 4) < 0) {
        snprintf(err, n, "bind %s: %s", p, strerror(errno));
        close(s); return -1;
    }
    return s;
}

static int sock_ask(const char *req, char *reply, size_t n, char *err, size_t errn) {
    char p[RP_PATH];
    if (snprintf(p, sizeof p, "%s/replay.sock", g_run_dir) >= (int)sizeof p) {
        snprintf(err, errn, "path too long"); return -1;
    }
    int s = socket(AF_UNIX, SOCK_SEQPACKET | SOCK_CLOEXEC, 0);
    if (s < 0) { snprintf(err, errn, "socket: %s", strerror(errno)); return -1; }
    struct sockaddr_un a = { .sun_family = AF_UNIX };
    snprintf(a.sun_path, sizeof a.sun_path, "%s", p);
    if (connect(s, (struct sockaddr *)&a, sizeof a) < 0) {
        snprintf(err, errn, "no replay daemon: %s", strerror(errno));
        close(s); return -1;
    }
    if (send(s, req, strlen(req), 0) < 0) {
        snprintf(err, errn, "send: %s", strerror(errno)); close(s); return -1;
    }
    ssize_t r = recv(s, reply, n - 1, 0);
    close(s);
    if (r < 0) { snprintf(err, errn, "recv: %s", strerror(errno)); return -1; }
    reply[r] = 0;
    return 0;
}

/* ---- the "replay save" command -----------------------------------------------------------  */

static int clip_path(char *out, size_t n) {
    struct stat st;
    if (stat(TG_REPLAY_ROOT, &st) < 0 && mkdir(TG_REPLAY_ROOT, 0777) < 0 && errno != EEXIST)
        return -1;
    char stamp[32];
    time_t t = time(NULL);
    struct tm tm; localtime_r(&t, &tm);
    strftime(stamp, sizeof stamp, "%Y-%m-%d_%H-%M-%S", &tm);
    return snprintf(out, n, "%s/clip-%s.mp4", TG_REPLAY_ROOT, stamp) < (int)n ? 0 : -1;
}

static int cmd_save(void) {
    char path[RP_PATH], req[RP_PATH + 16], reply[RP_PATH + 32], err[RP_ERR];
    if (clip_path(path, sizeof path) < 0) {
        fprintf(stderr, "replay: cannot build clip path\n"); return 1;
    }
    if (snprintf(req, sizeof req, "SAVE %s", path) >= (int)sizeof req) return 1;
    if (sock_ask(req, reply, sizeof reply, err, sizeof err) < 0) {
        fprintf(stderr, "replay: %s\n", err); return 1;
    }
    fprintf(stdout, "%s\n", reply);
    return strncmp(reply, "OK ", 3) == 0 ? 0 : 1;
}

/* ---- the daemon --------------------------------------------------------------------------- */

static void on_signal(int sig) { (void)sig; g_stop = 1; }

static void handle_request(int fd) {
    char req[RP_PATH + 16] = "", err[RP_ERR];
    ssize_t r = recv(fd, req, sizeof req - 1, 0);
    if (r <= 0) { close(fd); return; }
    req[r] = 0;
    if (strncmp(req, "SAVE ", 5) == 0) {
        const char *out = req + 5;
        char reply[RP_PATH + 32];
        if (rp_mux_save(out, err, sizeof err) < 0) {
            snprintf(reply, sizeof reply, "ERR %s", err);
            RP_WARN("save failed: %s", err);
        } else {
            snprintf(reply, sizeof reply, "OK %s", out);
            RP_INFO("saved %s", out);
        }
        send(fd, reply, strlen(reply), 0);
    } else if (strncmp(req, "STOP", 4) == 0) {
        send(fd, "OK stopping", 11, 0);
        g_stop = 1;
    } else {
        send(fd, "ERR unknown", 11, 0);
    }
    close(fd);
}

static int daemon_main(int window_s) {
    char err[RP_ERR];
    mkdir(TG_REPLAY_ROOT, 0777);
    if (rp_buf_open(TG_REPLAY_ROOT, window_s, err, sizeof err) < 0) {
        RP_ERROR("buffer: %s", err); return 1;
    }
    if (rp_tap_open(err, sizeof err) < 0) {
        RP_ERROR("liveview tap: %s", err);
        rp_buf_close(); return 1;
    }
    int srv = sock_bind_server(err, sizeof err);
    if (srv < 0) {
        RP_ERROR("control socket: %s", err);
        rp_tap_close(); rp_buf_close(); return 1;
    }
    signal(SIGTERM, on_signal);
    signal(SIGINT,  on_signal);
    RP_INFO("buffering; window_s=%d", window_s);

    while (!g_stop) {
        fd_set rfds; FD_ZERO(&rfds); FD_SET(srv, &rfds);
        struct timeval tv = { 0, 0 };
        if (select(srv + 1, &rfds, NULL, NULL, &tv) > 0) {
            int c = accept(srv, NULL, NULL);
            if (c >= 0) handle_request(c);
        }
        rp_au au = {0};
        int r = rp_tap_next(&au, 100);
        if (r > 0 && au.nal && au.len) {
            rp_buf_write(&au);
            free(au.nal);
        } else if (r < 0 && !g_stop) {
            /* the media data service died: back off and retry rather than tight-loop */
            sleep(1);
        }
    }
    close(srv);
    rp_tap_close();
    rp_buf_close();
    RP_INFO("stopped");
    return 0;
}

/* ---- entry -------------------------------------------------------------------------------- */

int main(int argc, char **argv) {
    const char *run = getenv("TG_RUN_DIR");
    snprintf(g_run_dir, sizeof g_run_dir, "%s", run && *run ? run : "/tmp");
    open_log();

    /* "replay save" asks the running daemon */
    if (argc >= 2 && strcmp(argv[1], "save") == 0) return cmd_save();
    if (argc >= 2 && strcmp(argv[1], "stop") == 0) {
        char reply[64], err[RP_ERR];
        if (sock_ask("STOP", reply, sizeof reply, err, sizeof err) < 0) {
            fprintf(stderr, "replay: %s\n", err); return 1;
        }
        fprintf(stdout, "%s\n", reply);
        return 0;
    }

    /* Daemon mode. Read window_s from $TG_CONFIG_FILE (key=value); fall back to the default. */
    int window_s = TG_REPLAY_WINDOW_S_DEFAULT;
    const char *cf = getenv("TG_CONFIG_FILE");
    FILE *f = cf ? fopen(cf, "r") : NULL;
    if (f) {
        char line[128];
        while (fgets(line, sizeof line, f)) {
            if (strncmp(line, "window_s=", 9) == 0) {
                int w = atoi(line + 9);
                if (w >= TG_REPLAY_WINDOW_S_MIN && w <= TG_REPLAY_WINDOW_S_MAX) window_s = w;
            }
        }
        fclose(f);
    }
    return daemon_main(window_s);
}
