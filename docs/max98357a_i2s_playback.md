# MAX98357A I2S Playback Wiring

The firmware already plays 16-bit PCM WAV through `components/speech`.
`CONFIG_SPEECH_PLAYER_ENABLE_BOOT_TEST=y` makes the board play
`components/speech/assets/hello_world.wav` once after boot.

Default ESP32-P4 pins:

| ESP32-P4 | MAX98357A |
| --- | --- |
| GPIO39 | BCLK / BCK |
| GPIO40 | LRC / LRCLK / WS |
| GPIO41 | DIN |
| 5V | VIN / VCC |
| GND | GND |

Speaker:

| MAX98357A | Speaker |
| --- | --- |
| + / OUT+ | Speaker + |
| - / OUT- | Speaker - |

Notes:

- Use a 4 ohm or 8 ohm passive speaker. Do not connect headphones directly to
  the speaker output.
- Keep board GND and MAX98357A GND connected.
- If the module has an `SD`, `SD_MODE`, or `EN` pin, connect it to `VIN` or
  `3V3` for the first test so the amplifier is enabled. Some breakout boards
  already pull this pin up.
- If the module has `GAIN`, leave it floating for the first test. Change gain
  only after basic playback works.
- If audio is noisy, keep I2S wires short. A small capacitor between BCLK and
  GND is shown in the reference material, but do not add it until simple wiring
  has been tested first.

Build:

```powershell
Set-ExecutionPolicy -Scope Process -ExecutionPolicy Bypass -Force
$env:IDF_TOOLS_PATH='C:\Espressif\tools'
$env:IDF_PYTHON_ENV_PATH='C:\Espressif\python_env\idf5.5_py3.11_env'
. C:\Espressif\frameworks\esp-idf-v5.5.4\export.ps1
idf.py build
```

Flash and monitor:

```powershell
idf.py -p COMx flash monitor
```

Expected monitor log:

```text
I (...) speech_player: I2S ready: port=1 bclk=39 ws=40 dout=41 ...
I (...) speech_player: played WAV, ... PCM bytes
```

If there is no sound:

- Confirm `VIN` is powered. Use 5V first if available.
- Confirm speaker is connected to `OUT+` and `OUT-`, not to GND.
- Confirm BCLK/LRC/DIN are not swapped.
- Confirm the module `SD` or `EN` pin is not low.
- Lower volume if the sound clips: `CONFIG_SPEECH_PLAYER_VOLUME_PERCENT=50`.
