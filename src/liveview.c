/*
 * liveview.c — tap into DJI's H.264 liveview channel for the ring buffer.
 *
 * MVP: stubbed out (returns "no data" so the daemon runs and the rest of the pipe is
 * exercisable). The real implementation reads from the MDC channel declared in
 * contract/device.json (TG_LIVEVIEW_* in device/sdk/tg_contract.h), the same source
 * mods/screencast/bridge/liveview.c uses — port that in next, keeping its lv_counters_t
 * so we can share the test suite.
 *
 * SPDX-License-Identifier: AGPL-3.0-or-later
 */
#include <errno.h>
#include <string.h>
#include <sys/select.h>
#include <sys/time.h>
#include <time.h>
#include <unistd.h>

#include "replay.h"

int rp_tap_open(char *err, size_t n) {
    RP_WARN("liveview tap is stubbed; port mods/screencast/bridge/liveview.c in next");
    (void)err; (void)n;
    return 0;
}

int rp_tap_next(rp_au *out, int ms) {
    (void)out;
    /* sleep the poll interval so the daemon doesn't hot-loop while the real tap is absent */
    struct timespec t = { ms / 1000, (ms % 1000) * 1000000L };
    nanosleep(&t, NULL);
    return 0;
}

void rp_tap_close(void) {}
