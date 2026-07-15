# Serial Speech Bridge

This host-side debug tool lets the PC speak firmware semantic events before the
I2S amplifier arrives.

Firmware emits lines like:

```text
SPEECH_EVENT {"event":"vision_detected","detail":{"object":"pedestrian","count":1,"center":1}}
```

The bridge reads those lines from the serial port, turns them into a short
Chinese prompt, and plays the prompt on the Windows PC speaker.

## Install

```powershell
python -m pip install pyserial
```

Optional large-model wording:

```powershell
$env:OPENAI_API_KEY="your_api_key"
$env:OPENAI_MODEL="gpt-4.1-mini"
```

Without `OPENAI_API_KEY`, the bridge uses local rule-based prompts.

## Voice consistency strategy

Use one `voice_profile` for both common WAV prompts and cloud TTS. The common
WAV files should be generated with the same voice or cloned voice that the cloud
TTS endpoint uses. That keeps frequent local prompts and uncommon cloud prompts
close enough to sound like the same speaker.

Default lookup order:

1. Generate prompt text from local rules, OpenAI, or a custom LLM endpoint.
2. If the event matches a common phrase and the WAV exists, play local WAV.
3. Otherwise call the configured cloud TTS endpoint.
4. If cloud TTS is unavailable, fall back to Windows TTS during development.

Common WAV path:

```text
tools/wav_library/<voice_profile>/<phrase_key>.wav
```

Examples:

```text
tools/wav_library/default/hello_world.wav
tools/wav_library/default/vision_pedestrian_center_single.wav
tools/wav_library/default/vision_pedestrian_left_multiple.wav
tools/wav_library/default/scene_obstacle_center_warning_turn_left_0p8m.wav
```

## Run

```powershell
python tools\serial_speech_bridge.py --port COM8 --baud 115200
```

Demo without a board:

```powershell
python tools\serial_speech_bridge.py --demo
```

Print only, no PC speech:

```powershell
python tools\serial_speech_bridge.py --port COM8 --no-speak
```

## LLM providers

Local rules only:

```powershell
python tools\serial_speech_bridge.py --demo --llm-provider none
```

OpenAI prompt generation:

```powershell
$env:OPENAI_API_KEY="your_api_key"
python tools\serial_speech_bridge.py --demo --llm-provider openai --model gpt-4.1-mini
```

Custom OpenAI-compatible chat endpoint:

```powershell
$env:CUSTOM_LLM_URL="https://your-server.example.com/v1/chat/completions"
$env:CUSTOM_LLM_API_KEY="your_api_key"
$env:CUSTOM_LLM_MODEL="your_model"
python tools\serial_speech_bridge.py --demo --llm-provider custom
```

The custom LLM endpoint receives:

```json
{
  "model": "your_model",
  "messages": [
    {"role": "system", "content": "..."},
    {"role": "user", "content": "..."}
  ],
  "temperature": 0.2
}
```

The bridge accepts OpenAI-compatible responses such as
`choices[0].message.content`, or a direct `output_text` field.

## TTS providers

Windows TTS during local debugging:

```powershell
python tools\serial_speech_bridge.py --demo --tts-provider windows
```

Custom cloud TTS:

```powershell
$env:CUSTOM_TTS_URL="https://your-server.example.com/tts"
$env:CUSTOM_TTS_API_KEY="your_api_key"
$env:VOICE_PROFILE="demo_voice"
$env:TTS_VOICE_ID="demo_voice"
python tools\serial_speech_bridge.py --demo --tts-provider custom
```

The custom TTS endpoint receives:

```json
{
  "text": "前方障碍距离约0.8米，建议向左避让。",
  "voice": "demo_voice",
  "voice_profile": "demo_voice",
  "format": "wav",
  "sample_rate": 16000
}
```

It should return a RIFF/WAVE file. The bridge caches generated WAV files under:

```text
tools/.tts_cache/<voice_profile>/
```

Xiaomi MiMo TTS:

```powershell
$env:MIMO_API_KEY="your_mimo_api_key"

python tools\serial_speech_bridge.py --demo `
  --tts-provider mimo `
  --voice-profile mimo_bingtang `
  --voice-id "冰糖"
```

The bridge calls:

```text
https://api.xiaomimimo.com/v1/chat/completions
```

with the `api-key` header and extracts WAV audio from
`choices[0].message.audio.data`.

MiMo reference-audio voice cloning test:

```powershell
$env:MIMO_API_KEY="your_mimo_api_key"

python tools\serial_speech_bridge.py --demo `
  --tts-provider mimo `
  --voice-profile my_reference_voice `
  --voice-id "my_reference_voice" `
  --mimo-reference-audio D:\path\to\reference.wav
```

Useful optional MiMo settings:

```powershell
$env:MIMO_TTS_MODEL="mimo-v2.5-tts"
$env:MIMO_TTS_STYLE="请用清晰、平稳、适合视障出行提示的语气朗读。"
```

When `--mimo-reference-audio` is set and `MIMO_TTS_MODEL` is not overridden, the
bridge switches to `mimo-v2.5-tts-voiceclone`.

For final device deployment, convert the most common cached/cloud WAV files into
the firmware WAV library so they can play locally through the I2S amplifier.
