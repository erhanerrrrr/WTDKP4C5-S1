# Camera Preview Bring-up Notes

Date: 2026-06-20

Target board: WT01P4C5-S1 / WTDKP4C5-S1

Validated baseline:

- LCD panel: JD9365, 800x1280, MIPI DSI, 2 lanes.
- Camera sensor: IMX219 on MIPI CSI.
- Camera input: RAW10 640x480.
- ISP output: RGB565.
- Preview path: IMX219 RAW10 -> ESP ISP -> RGB565 -> PPA scale/rotate -> LCD.
- Display output: 800x1068 centered on the 800x1280 panel, rotated 90 degrees clockwise.
- Measured preview rate: about 29.6 fps on the current board.

Why this is the current baseline:

- 1280x960 can produce a stable color image, but the preview rate measured only about 11-12 fps.
- 640x480 keeps the preview smooth while preserving the verified camera, ISP, PPA, and LCD path.
- The current bottleneck at higher resolution is mainly the end-to-end image pipeline bandwidth, not the LCD resolution alone.

Build environment used:

- ESP-IDF: v5.5.4
- Target: esp32p4
- Flash size: 16 MB
- PSRAM: 32 MB detected at runtime

Build and flash:

```powershell
. 'D:\Espressif\v5.5.4\esp-idf\export.ps1'
idf.py build
idf.py -p COM8 flash
```

Generate merged P4 flash image:

```powershell
. 'D:\Espressif\v5.5.4\esp-idf\export.ps1'
idf.py merge-bin
Copy-Item build\merged-binary.bin firmware\p4\p4-merged-flash_0x0.bin -Force
```

Current firmware artifact:

- `firmware/p4/p4-merged-flash_0x0.bin`

Useful serial signs:

- `Camera active format: 640x480 fourcc=RGBP`
- `First camera frame: ... bytes=614400`
- `Camera preview PPA SRM enabled`
- `Camera preview frame drawn: ... copy_ms=32` to `copy_ms=33`
