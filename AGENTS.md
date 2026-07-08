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

## Hard Privacy and Configuration Rule

Do not modify, overwrite, clear, normalize, regenerate, or reconfigure any user
network credentials or API keys.

All API keys are user-owned immutable configuration. Future coding agents must
not edit API key values for any reason, even when changing providers, models,
request formats, defaults, build settings, or generated configuration files.
If a key is missing or belongs to the wrong provider, leave the value untouched
and give the user manual `idf.py menuconfig` instructions instead.

This includes, but is not limited to:

- WiFi SSID
- WiFi password
- DeepSeek API key
- MiMo TTS API key
- MiMo ASR API key
- MiMo vision API key
- OpenAI-compatible API keys
- Cloud vision API key
- Any other cloud service token, bearer token, secret, or credential

Allowed actions:

- Read whether a value is set or empty.
- Report only `SET` or `EMPTY`.
- Tell the user where to configure the value manually in `idf.py menuconfig`.
- Change non-sensitive runtime code or defaults only when the user explicitly
  asks for that behavior.

Forbidden actions:

- Do not edit credential values in `sdkconfig`.
- Do not edit credential values in `sdkconfig.defaults`.
- Do not bulk-rewrite `sdkconfig` or `sdkconfig.defaults` in a way that could
  replace, remove, normalize, or migrate API key values.
- Do not run commands or scripts that rewrite, erase, or replace credentials.
- Do not print credential values in logs, summaries, diffs, or final answers.

If a task requires WiFi or API keys, stop at instructions and let the user enter
the values manually.

## Preserve Core Assistive Functions

This project is a blind travel assistant. Do not remove or disable core
assistive behavior unless the user explicitly asks for that exact feature to be
removed.

Core behavior includes:

- Camera capture
- Vision recognition / detection
- ToF or laser distance sensing when the component exists in the active branch
- Semantic speech events from vision and distance observations
- I2S audio output
- WiFi/cloud LLM/TTS paths when configured by the user

LCD, touch, LVGL, and Brookesia are UI/presentation layers. Disabling the LCD
must only disable screen initialization and screen UI. It must not disable
camera capture, detector invocation, distance sensing, speech semantics, or
audio output.

Before making broad configuration or module changes, state the impact:

- What still runs.
- What stops running.
- Whether camera, detector, ToF, speech, WiFi, or cloud behavior is affected.

If a feature is coupled to a UI app, split or preserve the underlying headless
service instead of deleting or disabling the feature. A smaller firmware image
is not success if it means camera, distance sensing, or speech behavior was
linked out.
