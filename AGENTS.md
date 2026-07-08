# Project Rules for Coding Agents

## Hard Privacy and Configuration Rule

Do not modify, overwrite, clear, normalize, regenerate, or reconfigure any user
network credentials or API keys.

This includes, but is not limited to:

- WiFi SSID
- WiFi password
- DeepSeek API key
- MiMo TTS API key
- OpenAI-compatible API keys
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
