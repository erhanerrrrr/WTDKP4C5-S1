# VSCode Flash And Debug Notes

## Safe Flow

1. Connect the WTDKP4C5-S1 board and confirm the COM port in Windows Device Manager.
2. In VSCode, open this repository folder: `D:\qianrushi\WTDKP4C5-S1`.
3. Press `Ctrl+Shift+P` and run `Tasks: Run Task`.
4. Run `ESP-IDF: build` first.
5. Run `ESP-IDF: flash + monitor`, enter the board COM port, for example `COM3`.

The provided tasks do not run `erase_flash`. `flash` writes the bootloader, partition table, and app image only.

## Monitor Keys

- Exit monitor: `Ctrl+]`
- Reset board from monitor: `Ctrl+T`, then `Ctrl+R`
- Rebuild and flash again: stop the monitor terminal, then run `ESP-IDF: flash + monitor`

## Logs To Check

Successful camera preview startup should include logs like:

```text
Camera preview mode: initializing display before CSI
Camera preview display ready
Camera stream started; waiting for frames
First camera frame
Camera preview frame drawn
```

Successful YOLO vehicle debug startup should include:

```text
[YOLO] vehicle detector ready: model=YOLO11N_320_S8_V1
[YOLO] vehicle categories: bicycle, car, motorcycle, bus, train, truck
[YOLO] first inference may include lazy model load time
```

After inference starts, check lines like:

```text
[YOLO] frame=123 infer_ms=850 raw=3 vehicles=1
[YOLO] car conf=0.78 box=(120,80,360,300) dir=front area=52800
```

## Common Problems

- No serial output: check the COM port and cable, then run `ESP-IDF: monitor` only.
- Flash fails while connecting: hold the board boot/download button, run `ESP-IDF: flash`, release after connection starts.
- Camera has no first frame: check camera cable orientation, MIPI/CSI connector seating, and power.
- YOLO logs appear but `vehicles=0`: point the camera at a clear vehicle image or physical toy/model car, with good lighting.
- First inference is slow: this is expected because the model is lazy-loaded on first use.
- Preview stutters: this route runs inference synchronously for debug visibility; later versions should move inference to a separate task.
