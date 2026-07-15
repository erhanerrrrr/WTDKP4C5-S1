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

## Board-side cloud TTS

The `cloud_audio` component can subscribe to `tts_request` events and play the
returned cloud TTS WAV through this I2S player. Keep using the PC serial bridge
while debugging, then configure `Cloud Audio` in `idf.py menuconfig` when the
I2S amplifier is connected.
