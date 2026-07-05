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
