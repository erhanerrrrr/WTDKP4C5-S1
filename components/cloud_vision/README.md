# Cloud Vision

`cloud_vision` connects a user question with the latest camera frame.

Runtime flow:

```text
camera RGB565 frame
  -> cached as a throttled 320x240 snapshot
  -> voice_assistant capture_photo_request
  -> JPEG encode + base64
  -> vision model HTTP request
  -> answer_text event
  -> tts_request event
  -> cloud_audio TTS playback
```

The component subscribes to `voice_assistant` events. When code calls:

```c
voice_assistant_submit_text_question("这是什么？");
```

the assistant emits `capture_photo_request`, `cloud_vision` uploads the latest
camera snapshot with the question, and the answer is emitted as a `tts_request`.

Required local configuration:

- `CONFIG_EXAMPLE_WIFI_AUTO_CONNECT_SSID`
- `CONFIG_EXAMPLE_WIFI_AUTO_CONNECT_PASSWORD`
- `CONFIG_CLOUD_VISION_API_KEY`
- `CONFIG_CLOUD_AUDIO_TTS_API_KEY`

The default request body is compatible with OpenAI Responses-style vision
endpoints. `CONFIG_CLOUD_VISION_API_BASE_URL` and `CONFIG_CLOUD_VISION_MODEL`
can be changed for a compatible proxy or another provider.
