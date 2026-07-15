# Cloud Audio

`cloud_audio` connects board-side speech events to cloud audio services.

It covers two development paths:

- Text-to-speech playback: `tts_request` event -> cloud TTS -> WAV -> I2S speaker.
- Microphone upload: I2S microphone PCM -> WAV -> base64 JSON upload -> returned text.

## Text-to-speech playback

When another component emits:

```text
SPEECH_EVENT {"event":"tts_request","detail":{"text":"..."}}
```

`cloud_audio` registers a local event handler with `speech_player`, calls the
configured TTS endpoint, decodes the returned WAV, and plays it through the I2S
speaker path.

Configure locally with `idf.py menuconfig`:

```text
Cloud Audio
  CLOUD_AUDIO_TTS_API_KEY
  CLOUD_AUDIO_TTS_URL
  CLOUD_AUDIO_TTS_MODEL
  CLOUD_AUDIO_TTS_VOICE

Speech Player
  SPEECH_PLAYER_I2S_BCLK_GPIO
  SPEECH_PLAYER_I2S_WS_GPIO
  SPEECH_PLAYER_I2S_DOUT_GPIO
```

The default provider mode expects a MiMo-style response where audio is returned
as base64 WAV in `choices[0].message.audio.data`. A custom endpoint can instead
return raw WAV by selecting `CLOUD_AUDIO_TTS_PROVIDER_RAW_WAV`.

Do not commit generated `sdkconfig` files containing real API keys.

## Microphone upload

`cloud_audio_record_and_upload_async()` records from `voice_input`, wraps the PCM
as a mono 16-bit WAV file, base64 encodes it, and POSTs JSON:

```json
{
  "format": "wav",
  "sample_rate": 16000,
  "channels": 1,
  "audio": "..."
}
```

The response is expected to contain `text` or `transcript`. If neither exists,
the raw response body is returned to the callback.

Configure locally:

```text
Voice Input
  VOICE_INPUT_BACKEND_I2S
  VOICE_INPUT_I2S_BCLK_GPIO
  VOICE_INPUT_I2S_WS_GPIO
  VOICE_INPUT_I2S_DIN_GPIO

Cloud Audio
  CLOUD_AUDIO_MIC_UPLOAD_URL
  CLOUD_AUDIO_MIC_UPLOAD_API_KEY
  CLOUD_AUDIO_MIC_RECORD_MS
```

For bring-up, enable `CLOUD_AUDIO_ENABLE_MIC_BOOT_TEST` to record and upload once
after boot. Keep it disabled for normal use.

## Hardware bring-up order

1. Power the board from Type-C or the documented 12 V input.
2. Verify fixed WAV playback first with the I2S amplifier.
3. Configure cloud TTS and verify a `tts_request` plays on the board.
4. Switch `voice_input` from mock to I2S after the microphone module is wired.
5. Enable microphone boot test only after the upload URL is ready.
