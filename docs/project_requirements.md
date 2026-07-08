# Project Requirements

## Configuration Safety Requirements

### Credentials Must Not Be Modified by Agents

Coding agents must not modify user-owned credentials or network configuration.

Protected values include:

- WiFi SSID
- WiFi password
- DeepSeek API key
- MiMo TTS API key
- OpenAI-compatible API keys
- Any bearer token, access token, secret, or cloud service key

This rule applies to all project files, especially:

- `sdkconfig`
- `sdkconfig.defaults`
- generated build configuration files
- README or documentation examples
- scripts under `tools/`

### Allowed Handling

Agents may:

- Check whether a protected value is `SET` or `EMPTY`.
- Tell the user which `idf.py menuconfig` menu contains the field.
- Explain how the user should configure the value manually.
- Modify code that consumes the configured value without changing the value.

### Forbidden Handling

Agents must not:

- Replace a real credential with an empty value.
- Replace an empty credential with a guessed or placeholder value in local config.
- Rewrite `sdkconfig` or `sdkconfig.defaults` in a way that changes credentials.
- Print actual credentials in terminal output, documentation, summaries, or final responses.
- Run cleanup/reconfigure scripts that may reset user-entered credentials without warning and explicit permission.

If a change might affect credentials, stop and ask the user to perform the
configuration manually.

### Known-Good WiFi Configuration Must Be Preserved

The current WiFi configuration is known to work and must be treated as locked
unless the user explicitly asks to debug or change WiFi.

Preserve these non-secret settings:

- ESP-Hosted reset GPIO: `54`
- SDIO clock: `40000 kHz`
- SDIO receive optimization: streaming mode
- IP addressing: DHCP, not static IP
- WiFi station netif: use the standard `esp_netif_create_default_wifi_sta()`
  path and the default ESP-IDF WiFi netif handlers

Do not reintroduce a manual WiFi netif/RX-callback path, do not enable static
IP, and do not rewrite the SSID, password, or cloud API keys while changing
unrelated modules.

## Current Headless Hardware Requirement

The device is currently used without the LCD module. Firmware must default to
headless operation and must not initialize the LCD, touch panel, LVGL screen, or
Brookesia UI during boot.

Expected headless boot log:

```text
Headless mode: skipping LCD, touch, LVGL, and Brookesia UI init
```

The firmware should continue to support:

- I2S audio output
- WiFi via onboard ESP32-C5
- Cloud LLM requests after WiFi obtains an IP
- Cloud TTS playback when configured by the user
- Camera capture
- On-device vision recognition
- Vision-triggered semantic speech events
- ToF / distance sensor processing when the sensor component is present
- Distance-triggered semantic speech events

## Preservation of Core Assistive Functions

Removing or bypassing UI must never remove core assistive behavior.

The project goal is a blind travel assistant. The following functions are core
product behavior and must be preserved unless the user explicitly asks to remove
one of them:

- Camera sensing
- Vision recognition, including pedestrian / face / object detection paths that
  already exist in the project
- Distance sensing and ToF / laser ranging paths that already exist in the
  project or the active feature branch
- Semantic speech generation from vision and distance observations
- I2S audio output
- WiFi and cloud LLM/TTS integration when configured by the user

LCD, LVGL, touch, and Brookesia are presentation/UI layers. They may be disabled
for headless hardware, but disabling them must not disable the camera pipeline,
detector models, ToF pipeline, speech semantics, or audio output.

If an existing feature is coupled to a UI app, the correct fix is to split out a
headless service/task that preserves the feature. Do not simply disable the app
and accept the loss of the underlying sensing or recognition behavior.

## Required Change Discipline

Before making broad configuration or module changes, agents must identify and
state the functional impact in plain language:

- What will still run after the change.
- What will no longer run after the change.
- Whether any camera, detector, ToF, speech, WiFi, or cloud behavior is affected.
- Whether the change only removes UI/display code or also removes product logic.

If the user asks to remove one hardware dependency, such as the LCD, interpret
that narrowly. Do not infer permission to remove unrelated sensors, models,
speech routes, or application behavior.

When unsure whether a module is only UI or also owns real product behavior,
inspect the code path first. If the module contains camera acquisition,
detector invocation, distance processing, speech events, or cloud upload logic,
it has product value and must be preserved or replaced with a headless
equivalent before the UI path is disabled.

## Lesson From 2026-07-07 Headless LCD Mistake

A previous change disabled LCD/UI initialization but also effectively removed
the active vision-recognition path because the detector was coupled to the
Camera app. This was incorrect.

The correct engineering lesson is:

- "No LCD" means no screen initialization, not no vision.
- A smaller firmware image is not automatically good if it means core features
  were linked out.
- Compile success is not enough; the runtime feature list must match the project
  goal.
- Headless mode must preserve sensing and speech behavior by moving logic out of
  UI-dependent code when necessary.
- Do not treat a module as disposable until its role in camera, ToF, speech, and
  cloud behavior has been checked.
