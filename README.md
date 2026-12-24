# replay

Rolling 5-minute buffer of the goggles' H.264 liveview, on the SD card, remuxed to MP4 on command.

You keep flying normally. If a moment is worth saving you open **Replay** from the menu; the mod walks the ring back to the last key frame inside the window and writes a playable MP4 under `DCIM/Replay/clip-<timestamp>.mp4` without transcoding. If you never save, nothing lands in the long-term store — the buffer just overwrites itself.

## What's in it

- **`src/liveview.c`** — subscribes to DJI's MDC liveview channel (`TG_LIVEVIEW_*` in the SDK), the same source `mods/screencast/bridge/liveview.c` uses. DJI's media data libraries are `dlopen`'d from `/system/lib64` at runtime; nothing proprietary is shipped. A bounded callback queue drops when the writer can't keep up and waits for the next IDR so a half-GOP never reaches the ring.
- **`src/buffer.c`** — the SD-backed ring (`DCIM/Replay/buffer.h264` + `buffer.idx`). One 16-byte index record per access unit (offset, length, pts, key-bit). Walker starts at the IDR nearest `now - window_s`.
- **`src/mux.c`** — two-pass fragmented-MP4 writer: first pass gathers SPS/PPS and sizes, second pass writes `ftyp` + `moov` + one `mdat` with length-prefixed (AVCC) NAL units. Minimal SPS parse (profile/level + MBs + cropping) keeps `tkhd` and `stsd` honest; timestamps come from the ring's own 90 kHz stamps. `.mp4` plays in VLC, QuickTime and the web app with no re-wrap.
- **`src/replay.c`** — the daemon loop + the `replay save` client that talks to it over `$TG_RUN_DIR/replay.sock`.
- **`src/preload.c`** — a tiny `dji_glasses` preload that forks the daemon at session start (default on; disable with `autorun=0`).
- **`src/o4.c`** — placeholder for the full-res drone-side recording; see "To do" below.

## Build and try

From the platform checkout:

```
TG_PLATFORM=zv902 node bin/tg.js dev pack --dir ../tinkerglass-mod-replay
```

Hot-push to the goggles (RAM install):

```
node bin/tg.js dev push replay
```

Then open **Replay** in the goggles menu — the first press of OK writes a clip. The daemon writes `replay.log` to its run dir; `tg logs --mod=replay` tails it.

## Settings (edit in the web app)

- **`window_s`** (default 300): how many seconds back a saved clip reaches. Clamped to 30–600 by the contract.
- **`autorun`** (default on): start the daemon as soon as the session loads. Off means the daemon starts only when you open the menu entry.

## To do

- **Full-res drone recording.** The design is "while the drone is in the air, the O4 Air Unit is recording at full res; a save event tags the current segment to keep; on landing, un-tagged segments are deleted from the drone SD so it doesn't fill up." `src/o4.c` has the step-by-step plan — new DUML camera RPCs in `contract/tinkerglass-control.proto`, a new `TG_HUB_TOPIC_FLIGHT` in `device/core/hub`, and glue here. Ships as a follow-up PR on the core.
- **Takeoff auto-start.** Right now the daemon runs whenever the session is up and sleeps when the tap is silent. Once there's a flight-state topic, the daemon can wake on takeoff and park on landing — same hub subscription the drone-side work needs.
- **Audio.** DJI's mic is an MDC channel too; port the AAC packets into a second `mp4` track with the shared `moov`.
- **Receiver-name collision with screencast.** Both mods subscribe to `zv900_app_liveview_chn`; replay uses `tinkerglass_replay` as the receiver name, screencast uses `tinkerglass_screencast`. In practice DJI's MDC supports multiple receivers per channel; if that turns out to be false, one of us has to stop while the other runs.

## Install

Public catalog repo: https://github.com/rodrigoniebla-cyber/tinkerglass-mod-replay

The marketplace mod picks this up via a `tinkerglass-org/tinkerglass-mod-replay` mirror once an org owner creates it (today the account token is pull-only on the org).
