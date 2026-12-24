# replay

Rolling 5-minute H.264 buffer on the goggles SD card, remuxed on command to a dated clip under `DCIM/Replay/`. If you never save, nothing is written to the long-term store — the buffer just overwrites itself.

## Status

- **Scaffold** — builds, runs, writes `replay.log`.
- **Buffer** — SD-backed ring with a GOP index that walks oldest-first from the last key frame inside the window.
- **Save** — writes raw Annex-B H.264 under `DCIM/Replay/clip-<ts>.h264` (VLC and ffmpeg play this). MP4 muxing is the next task.
- **Liveview tap** — stubbed. Port in from `mods/screencast/bridge/liveview.c` (same MDC channel, `TG_LIVEVIEW_*`).

## Build

From the platform checkout:

```
TG_PLATFORM=zv902 node bin/tg.js dev pack --dir ../tinkerglass-mod-replay
```

## Use

- Opens as `Replay` in the menu; selecting it runs `replay save`, which talks to the daemon over `$TG_RUN_DIR/replay.sock`.
- Daemon logs to `$TG_RUN_DIR/replay.log`.
