# Cloud Audio

`cloud_audio` connects board-side speech events to cloud audio services.

It covers two development paths:

- Text-to-speech playback: `tts_request` event -> cloud TTS -> WAV -> I2S speaker.
- Microphone upload: I2S microphone PCM -> WAV -> base64 JSON upload -> returned text.

## Text-to-speech playback

When another component emits the in-process `tts_request` event, serial output
is redacted and reports only the event name and detail byte count.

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

The response must be complete JSON with exactly one supported transcript field:
`choices[0].message.content`, root `text`, or root `transcript`. Ambiguous,
oversized, invalid UTF-8, or non-JSON responses are rejected; response bodies
are never logged or returned as fallback text.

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

Periodic cloud-ASR polling is disabled by default. It starts only when both
`CLOUD_AUDIO_ENABLE_AUTO_WAKE_LISTEN` and the explicit
`CLOUD_AUDIO_PROACTIVE_UPLOAD_CONSENT` privacy gate are enabled. This polling is
not a local wake-word engine; explicit button or serial-triggered recordings use
`cloud_audio_record_and_upload_async()` and do not require proactive consent.

## Bounded memory and cancellation

- ASR text and non-streaming TTS responses have separate configured limits.
- ASR admission is calculated from the actual sample count and the bounded PCM,
  WAV, Base64, JSON, and response buffers. TTS admission is calculated from the
  configured response limit instead of using a shared fixed cloud estimate.
- The shared HTTP gate preserves, in addition to each calculated request peak,
  2 MiB of free PSRAM, 1 MiB of largest-block PSRAM, 64 KiB of internal SRAM,
  and 32 KiB of TLS/HTTP headroom by default.
- Response `Content-Type` is validated. Large JSON TTS responses are parsed by
  removing the Base64 span from a bounded metadata skeleton, then decoding
  directly from the original spool so the encoded audio is not duplicated.
- SSE TTS is still a bounded, non-streaming compatibility path. Its worst PCM
  decode peak is about `3.5 * CLOUD_AUDIO_TTS_MAX_RESPONSE_BYTES` (about 1.75 MiB
  with the 512 KiB default), including response, joined Base64, PCM, and WAV.
- Microphone PCM uses one bounded PSRAM buffer, and cloud allocations do not
  fall back to internal SRAM when PSRAM is exhausted.
- Cloud jobs wait a finite time for the shared HTTP slot. Gate waits poll the
  request deadline and cancellation generation, so stale work exits before it
  acquires the slot; stale queued TTS items expire instead of playing after a
  long outage.
- `cloud_audio_cancel_recording()`, `cloud_audio_cancel_tts()`, and
  `cloud_audio_cancel_all()` allow a local critical alert to stop cloud work.

## Hardware bring-up order

1. Power the board from Type-C or the documented 12 V input.
2. Verify fixed WAV playback first with the I2S amplifier.
3. Configure cloud TTS and verify a `tts_request` plays on the board.
4. Switch `voice_input` from mock to I2S after the microphone module is wired.
5. Enable microphone boot test only after the upload URL is ready.
