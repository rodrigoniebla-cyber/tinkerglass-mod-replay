/*
 * o4.c — O4 Air Unit (drone) full-res recording side.
 *
 * Intent (from the design):
 *   - On takeoff, start the drone's onboard recording at full res.
 *   - On a save event, mark the current drone-side segment as "keep".
 *   - On landing, delete any drone-side recordings that nobody marked (the SD card is not
 *     filled up with unused footage).
 *
 * Status: unimplemented. The platform tree has no DUML messages for drone-side record
 * start/stop or drone-SD file list/delete, and core.hub does not yet expose a flight-state
 * topic (TG_HUB_TOPIC_IMU is the only one declared). Landing this needs, roughly:
 *
 *   1. contract/tinkerglass-control.proto: add DroneRecordStart/Stop and DroneFileList/Delete
 *      RPCs. Regenerate nanopb/ts-proto with `tg dev proto`.
 *   2. device/runtime/tgd or a new helper: translate those RPCs to DUML v1 camera commands
 *      (dji_camera service, cmd_set 0x02). The commands can be sniffed from the DJI Fly app
 *      talking to an O4.
 *   3. device/core/hub: add TG_HUB_TOPIC_FLIGHT, sampled from DJI's OSD stream, so we can
 *      watch takeoff/landing without polling.
 *   4. This file: subscribe to TG_HUB_TOPIC_FLIGHT, call the new RPCs through core.link, and
 *      track which drone files our saves asked to keep across a flight.
 *
 * Until (1)-(3) land this translation unit is empty; the replay MVP is a goggles-side-only
 * ring (what the pilot sees, OSD burned in). That's a usable product on its own.
 *
 * SPDX-License-Identifier: AGPL-3.0-or-later
 */
