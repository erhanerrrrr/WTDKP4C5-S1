# Speech Player

This component plays embedded PCM WAV prompts through an external I2S speaker
amplifier such as MAX98357A.

Default wiring:

| ESP32-P4 | MAX98357A |
| --- | --- |
| GPIO39 | BCLK |
| GPIO40 | LRC / LRCLK / WS |
| GPIO41 | DIN |
| 5V | VIN |
| GND | GND |

The pins are configurable in `idf.py menuconfig` under `Speech Player`.

Supported prompt format:

- RIFF/WAVE PCM
- 16-bit little-endian
- mono or stereo

The current boot-test asset is `assets/hello_world.wav`. Replace it with another
PCM WAV of the same name to change the startup prompt.

## Speech policy

`speech_policy` decides whether a semantic event should be spoken and adds
policy fields to `SPEECH_EVENT`:

- `priority`: `low`, `normal`, `high`, or `critical`
- `interrupt`: whether the prompt should interrupt lower-priority speech
- `route`: `local_wav` for common/urgent prompts, `cloud_tts` for open-ended text
- `speak_style`: `urgent_short`, `short_action`, `brief_context`, or `quiet`
- `state_hint`: `new` or `still_present`

Default modes:

- `safety`: only high/critical warnings
- `explore`: warnings plus useful scene context
- `qa`: keeps high/critical safety warnings while question answering is active

This keeps dangerous events short and interruptible while leaving richer
descriptions to the host/cloud TTS path.

## Observation lifetime

Vision and distance producers keep the existing `speech_semantics_submit_*`
API, but submissions are copied into the bounded `observation_bus`. One owner
task updates semantic state. Distance observations expire after 300 ms and
vision observations after 2 seconds unless the producer supplies a shorter
TTL. Explicit sensor clears and automatic expiry both remove the corresponding
hazard state.

The distance hazard state uses a single threshold definition in
`speech_semantics.c`. Entering a zone, changing zones, leaving the hysteresis
range, and losing fresh sensor data are distinct transitions. Critical
distance alerts always use the embedded obstacle WAV and never submit an HTTP
TTS request.

## Audio arbitration

Use `speech_player_submit_sample()` for requests that need an explicit
priority, TTL, deduplication key, request ID, or completion callback. The queue
is bounded. `speech_player_play_sample_async()` and
`speech_player_play_sample_priority_async()` remain compatibility wrappers.

Cloud audio registers a non-blocking callback with
`speech_player_register_preempt_handler()`. A critical local request cancels a
lower-priority WAV at the next I2S write boundary, removes lower-priority queued
samples, then asks the cloud audio owner to cancel recording and TTS work.
`speech_player_stop()` cancels all current and queued player requests.

## Board-side cloud TTS

The `cloud_audio` component can subscribe to `tts_request` events and play the
returned cloud TTS WAV through this I2S player. Keep using the PC serial bridge
while debugging, then configure `Cloud Audio` in `idf.py menuconfig` when the
I2S amplifier is connected.
