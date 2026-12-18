# Loud ESP32 speakers — ESPHome + Sendspin + Bluetooth A2DP

ESPHome firmware for the [Sonocotta Loud ESP32](https://sonocotta.com/loud-esp32/)
with **Sendspin** and **Bluetooth A2DP** sharing one stereo I2S output.

## Files

- `office-speaker.yaml` — Office speaker firmware.
- `kitchen-speaker.yaml` — Kitchen speaker firmware.
- `components/a2dp_sink/` — fork of `PxPert/a2dp_sink`.
- `components/sendspin/` — fork of ESPHome 2026.12.1 `sendspin`.
- `secrets.yaml.example` — credentials template; copy to `secrets.yaml`.

## Build and flash

```bash
python3 -m venv .venv
. .venv/bin/activate
pip install esphome
cp secrets.yaml.example secrets.yaml  # fill in Wi-Fi/API/OTA credentials

esphome run office-speaker.yaml --device /dev/ttyUSB0
esphome upload kitchen-speaker.yaml --device kitchen-speaker.local
```

## Behaviour

Bluetooth takes priority whenever A2DP audio is flowing. Sendspin plays when
Bluetooth is idle, and Bluetooth reclaims the output when audio resumes. A2DP
`STOP` leaves the Bluetooth link alive so it can take back over later.

When Bluetooth stops or disconnects, `sendspin.rejoin_group` sends at most one
`SWITCH` if this client actually left its Sendspin group. Start playback in
Music Assistant afterwards.

## Credits and local changes

Built from these upstream projects:

- [`PxPert/a2dp_sink`](https://github.com/PxPert/a2dp_sink) with
  [`PxPert/ESP32-A2DP`](https://github.com/PxPert/ESP32-A2DP) (Apache-2.0 fork
  of [`pschatzmann/ESP32-A2DP`](https://github.com/pschatzmann/ESP32-A2DP)).
- [@HeckyTwo's buffered A2DP bridge](https://github.com/sonocotta/esparagus-media-center/issues/95#issuecomment-5469923127)
  inspired the PSRAM queue + drain-task design. This fork uses a 64 KiB ring
  buffer and drain task, without the resampler or prefill from that comment.
- [ESPHome `sendspin`](https://github.com/esphome/esphome/tree/2026.12.1/esphome/components/sendspin)
  (GPLv3 C++ / MIT Python) and
  [`Sendspin/sendspin-cpp`](https://github.com/Sendspin/sendspin-cpp)
  (Apache-2.0).

Local `a2dp_sink` changes: non-blocking PCM queue and drain task, state resets
on stop/pause/disconnect, pipeline claim on playback start (not connect),
Bluetooth retry while audio flows, stale URI rejection, and no automatic AVRCP
`PLAY` on connect.

Local `sendspin` changes: `sendspin.rejoin_group` with left-group tracking,
`STOP` always releasing the pipeline, retrying a start request if a concurrent
A2DP request replaced it, and applying Sendspin's own volume locally so Bluetooth
uses the speaker volume independently.
