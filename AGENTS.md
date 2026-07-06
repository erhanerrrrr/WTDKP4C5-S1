# Repository Guidelines

## Project Structure & Module Organization

This is an ESP-IDF firmware project for the WTDKP4C5-S1 board. The main application entry point is `main/main.cpp`; top-level build inputs include `CMakeLists.txt`, `sdkconfig.defaults`, and `partitions.csv`. Reusable firmware modules live in `components/`: `apps/` contains camera, calculator, 2048, and settings UI code; `wtdkp4c5_s1_board/` is the board support package; `human_face_detect/`, `pedestrian_detect/`, `imx219_sensor/`, and `yolo_vehicle_debug/` provide camera and vision features. Hardware references are in `docs/`, and merged firmware images are kept under `firmware/p4/` and `firmware/c5/`.

## Build, Test, and Development Commands

Use ESP-IDF v5.5 where possible.

- `. ${IDF_PATH}/export.sh`: load the ESP-IDF shell environment.
- `idf.py reconfigure`: resolve managed components and refresh CMake state.
- `idf.py menuconfig`: configure board, display, camera, LVGL, Wi-Fi remote, and app options.
- `idf.py build`: compile the ESP32-P4 application; treat this as the minimum validation.
- `idf.py flash`: flash the connected board.
- `idf.py monitor`: view serial logs and runtime diagnostics.
- `idf.py -p COMx flash monitor`: flash and monitor a specific Windows serial port.

For ESP32-C5 Wi-Fi/BLE coprocessor firmware, use the separate `esp-hosted-mcu/slave` project, run `idf.py set-target esp32c5`, then build and flash from that project.

## Coding Style & Naming Conventions

Follow the existing C/C++ style: four-space indentation, same-line braces, `snake_case` for C functions and file-local variables, and `PascalCase` for C++ app classes such as `Camera`, `Calculator`, and `Setting`. Keep public headers in component `include/` directories. Preserve Espressif SPDX headers, and prefer ESP-IDF APIs, FreeRTOS primitives, and BSP helpers over custom platform wrappers.

## Testing Guidelines

There is no dedicated unit-test tree. Run `idf.py build` for every change. For UI, camera, storage, network, or BSP changes, also flash hardware and verify behavior with `idf.py monitor`. Add focused test components only for logic that can run independently from hardware.

## Commit & Pull Request Guidelines

Recent commits use short imperative subjects with optional prefixes, such as `feat: add YOLO vehicle detection debug` and `fix: build bug`. Keep commits focused on one concern. Pull requests should include a summary, affected components, build and flash results, required `menuconfig` changes, linked issues, and screenshots or serial-log snippets for UI and hardware-facing changes.

## Security & Configuration Tips

Do not commit local `sdkconfig`, `build/`, `managed_components/`, or `dependencies.lock`; they are ignored. Put durable defaults in `sdkconfig.defaults`. Avoid hard-coding Wi-Fi credentials, tokens, or board-specific secrets in source, generated UI files, or binary assets.
