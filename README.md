# Loud Esparagus speakers — ESPHome + Sendspin + Bluetooth A2DP

ESPHome firmware for the Sonocotta **Loud Esparagus** (ESP32-WROVER-N8R8,
dual MAX98357) with:

- **Sendspin** multi-room audio over Wi-Fi (Music Assistant / Home Assistant).
- **Bluetooth A2DP** from a phone/tablet/laptop, using a local fork of
  [`PxPert/a2dp_sink`](https://github.com/PxPert/a2dp_sink) with the PSRAM
  queue/drain task and playback-start arbitration.

Both sources feed the same stereo I2S output.

## Hardware

| Item | Value |
|---|---|
| Board | Loud Esparagus (ESP32-WROVER-N8R8) |
| Flash | 8 MB |
| PSRAM | 8 MB module, ~4 MB usable on ESP32 |
| DAC/amp | dual MAX98357 (I2S) |
| I2S LRCLK / BCLK / DOUT | GPIO25 / GPIO26 / GPIO22 |
| Amp enable | GPIO13 (active high) |
| RGB LED | GPIO33 (WS2812) |

ESP32 classic Bluetooth is required for A2DP. This firmware will not work on
ESP32-S2/S3/C3/C6/H2.

## Files

- `office-speaker.yaml` — Office speaker firmware.
- `kitchen-speaker.yaml` — Kitchen speaker (Loud Esparagus hardware) firmware
  (same hardware and fixes; separate API/OTA credentials).
- `components/a2dp_sink/` — local fork of `PxPert/a2dp_sink` commit
  `4e6ab3864f7c08d8f931170a116d43c22d49767e`.
- `components/sendspin/` — local fork of ESPHome 2026.12.1's `sendspin`
  component with small local patches.
- `secrets.yaml` — Wi-Fi/API/OTA credentials for both speakers; gitignored,
  keep private.
- `secrets.yaml.example` — template for `secrets.yaml`.

## Build and flash

```bash
python3 -m venv .venv
. .venv/bin/activate
pip install esphome
esphome run office-speaker.yaml --device /dev/ttyUSB0
# later, over the network:
esphome upload office-speaker.yaml --device office-speaker.local
```

## Source arbitration

Bluetooth has **absolute priority**. Whenever A2DP audio is flowing, the A2DP
source requests the pipeline and retries every 2 s until it owns the output,
even if Sendspin is playing. Sendspin is best-effort: it may preempt briefly
while starting, but Bluetooth reclaims within ~2 s if PC/phone audio is still
flowing.

| Event | Result |
|---|---|
| Phone connects/reconnects | No switch and no AVRCP `PLAY` command sent to the phone |
| Phone/PC starts audio | A2DP claims; Sendspin source calls `client/leave` while its group is playing |
| Sendspin starts while BT audio flows | Sendspin may preempt briefly; A2DP reclaims in ~2 s |
| Sendspin starts while BT is idle | Sendspin plays |
| BT audio stops/disconnects | A2DP goes IDLE; `sendspin.rejoin_group` sends at most one `SWITCH` if this client had left its group |
| Sendspin stops | BT reclaims immediately if BT audio is flowing, otherwise idle |

To listen to Sendspin, stop or pause the PC/phone output so A2DP has no data,
then start playback in MA. When Bluetooth audio resumes, it takes back within
~2 s. A2DP `STOP` never pauses or disconnects the source; the stream stays alive
so the reclaim works.

The silent `sendspin.rejoin_group` on BT `STOPPED`/`DISCONNECTED`/audio
`STOPPED` rejoins the previous group without sending play. It is a no-op unless
this client actually sent `client/leave` when A2DP took over, so the three
triggers cannot cycle the speaker into an unrelated group. Start playback in MA
afterwards.

Diagnostics: the `A2DP diag` text sensor reports `af` (audio flowing), `ps`
(pipeline started), `oa` (output active), `rq` (request pending), and the
cumulative dropped-byte counter.

## A2DP fork

Stock behavior writes decoded PCM straight from the Bluetooth callback into the
ESPHome pipeline. On the original ESP32 this blocks the BT stack when the
pipeline is back-pressured (choppy audio) and claims the pipeline as soon as a
phone connects (interrupting Sendspin).

The local fork changes only the media-source bridge:

- 64 KiB PCM ring buffer in PSRAM between the A2DP callback and ESPHome.
- Dedicated `a2dp_pcm_drain` task; the BT callback never blocks.
- The drain task always empties the queue and discards audio when another
  source owns the pipeline.
- Buffer reset on stop, pause, disconnect, and sample-rate change.
- Pipeline claimed on AVRCP/audio playback start, not on connect.
- No AVRCP `PLAY` is sent on connect/reconnect; connecting a phone does not start playback.
- `audio_flowing`/`audio_playing` clear on pause, stop, and disconnect, and a stale queued URI cannot claim an idle pipeline.
- Stopping A2DP clears `pipeline_started`, so the next Bluetooth stream requests the pipeline again after Sendspin has played.
- `STOP` leaves the Bluetooth link and stream alive (no AVRCP pause), so the
  Bluetooth-default arbitration can reclaim immediately when Sendspin stops.
- State changes are marshalled to the ESPHome main loop with `defer()`.
- Bluetooth-priority arbitration: whenever A2DP audio is flowing, the source
  retries the pipeline every 2 s until it owns the output, even if Sendspin is
  playing. This also clears a stuck request flag.

SBC decoding, AVRCP metadata, volume, RSSI, and the hub are unchanged upstream.
A2DP runs at its native rate (typically 44.1 kHz); the I2S speaker reconfigures
between 44.1 and 48 kHz for Sendspin.

## Provenance and local patches

This project vendors and modifies two upstream components. The upstream sources
and their licenses are:

- [`PxPert/a2dp_sink`](https://github.com/PxPert/a2dp_sink) at commit
  [`4e6ab3864f7c08d8f931170a116d43c22d49767e`](https://github.com/PxPert/a2dp_sink/commit/4e6ab3864f7c08d8f931170a116d43c22d49767e)
  — base for `components/a2dp_sink/`. The repository currently has no
  `LICENSE` file; all rights remain with its author. Its `ESP32-A2DP`
  dependency is fetched from [`PxPert/ESP32-A2DP`](https://github.com/PxPert/ESP32-A2DP),
  an Apache-2.0 fork of [`pschatzmann/ESP32-A2DP`](https://github.com/pschatzmann/ESP32-A2DP).
- Earlier buffered A2DP bridge work by @HeckyTwo in
  [`sonocotta/esparagus-media-center#95 (comment)`](https://github.com/sonocotta/esparagus-media-center/issues/95#issuecomment-5469923127)
  — inspiration for the PSRAM queue + dedicated drain-task design. This fork
  uses a 64 KiB PSRAM ring buffer and drain task, but does **not** include that
  comment's 44.1→48 kHz resampler or 12 KiB prefill; instead the I2S speaker
  reconfigures to the source rate.
- [`esphome/esphome` `sendspin` component, tag `2026.12.1`](https://github.com/esphome/esphome/tree/2026.12.1/esphome/components/sendspin)
  — base for `components/sendspin/`. ESPHome's C++ code is GPLv3 and its Python
  code is MIT; see [`LICENSE`](https://github.com/esphome/esphome/blob/2026.12.1/LICENSE).
  It pulls [`Sendspin/sendspin-cpp`](https://github.com/Sendspin/sendspin-cpp)
  `0.10.0` (Apache-2.0).

Local `a2dp_sink` patches relative to PxPert's component:

- Non-blocking BT callback feeding a 64 KiB PSRAM ring buffer, drained by the
  `a2dp_pcm_drain` task; queued PCM is discarded when another source owns the
  pipeline.
- Buffer reset on stop, pause, disconnect, and sample-rate change; reset also
  works when the drain task could not be created.
- Pipeline claimed on playback start/audio flowing, not on connect; Bluetooth
  retries the pipeline every 2 s while audio is flowing; stale queued URIs are
  rejected when no A2DP audio is active.
- `STOP` leaves the Bluetooth link/stream alive so Bluetooth can reclaim later;
  pause/stop/disconnect clear `audio_playing`, `audio_flowing`, and
  `pipeline_started`; AVRCP `PLAY` is not sent automatically on connect.

Local `sendspin` patches relative to ESPHome 2026.12.1:

- `sendspin.rejoin_group` action; the hub records whether `client/leave` was
  actually sent and sends at most one `SWITCH` command to rejoin the previous
  group.
- `STOP` always releases the media pipeline (`on_stream_end()`), including when
  the group is already idle/paused or Sendspin is disabled.
- Stream-start tracking retries a start request if a concurrent A2DP request
  replaced it in the orchestrator queue, and clears pending state on stream end.

## Sendspin notes

- Requires a Sendspin 1.0.0-rc1 server (Music Assistant 2.11.0b4 or newer).
- mDNS and TCP port 8928 must be reachable; do not disable ESPHome mDNS.
- 48 kHz stereo, `flac` + `pcm`, `decode_memory: internal`.
- `buffer_size: 1000000` (1 MB jitter buffer).
- `static_delay_adjustable: true` so Music Assistant can trim the per-player
  delay at runtime.
- A2DP and Sendspin cannot be sample-synchronized. Chromecast/AirPlay outputs
  add their own 0.5–2 s buffer; use a native Sendspin client (e.g. the Android
  TV SendSpin Player app) for tight group sync.

## Volume

- Player volume (`Office speaker` media player) is saved to flash and restored
  on boot. `volume_initial: 100%` is only the first-boot default.
- A2DP absolute volume comes from the phone over AVRCP; raise the phone's media
  volume if Bluetooth is quiet.
- MAX98357 gain is set by hardware jumpers (default +9 dB).

## Not included

TFT/OLED, IR receiver, SD card, rotary encoder, battery monitoring.
