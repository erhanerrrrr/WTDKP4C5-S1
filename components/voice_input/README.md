# Voice Input

`voice_input` is a small microphone abstraction used by the voice QA pipeline.

Current backends:

- `mock`: returns silent PCM so the firmware can compile and the higher-level
  event pipeline can be tested before microphone hardware arrives.
- `i2s`: reserved for INMP441/SPH0645 style digital microphones.

Recommended first microphone module:

| INMP441 | ESP32-P4 |
| --- | --- |
| VCC | 3.3V |
| GND | GND |
| SCK/BCLK | `VOICE_INPUT_I2S_BCLK_GPIO` |
| WS/LRCLK | `VOICE_INPUT_I2S_WS_GPIO` |
| SD/DOUT | `VOICE_INPUT_I2S_DIN_GPIO` |
| L/R | GND or 3.3V |

Configure pins with `idf.py menuconfig` under `Voice Input`.
