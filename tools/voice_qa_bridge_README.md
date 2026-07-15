# Voice QA Bridge

This PC-side tool prototypes the future voice wake-up question answering flow
before microphone hardware arrives.

Minimal local test:

```powershell
python tools\voice_qa_bridge.py --question "这是什么？" --no-speak
```

Use a local image with a multimodal provider:

```powershell
$env:OPENAI_API_KEY="your_api_key"
python tools\voice_qa_bridge.py --question "这是什么？" --image D:\path\scene.jpg --vision-provider openai
```

Use a custom OpenAI-compatible vision endpoint:

```powershell
$env:CUSTOM_VISION_URL="https://your-server.example.com/v1/chat/completions"
$env:CUSTOM_VISION_API_KEY="your_api_key"
$env:CUSTOM_VISION_MODEL="your_model"
python tools\voice_qa_bridge.py --question "前方有什么？" --image D:\path\scene.jpg --vision-provider custom
```

Speak the answer with MiMo TTS:

```powershell
$env:MIMO_API_KEY="your_mimo_api_key"
python tools\voice_qa_bridge.py --question "这是什么？" --tts-provider mimo --voice-id "冰糖"
```

Current limitation: firmware-side photo upload is only represented by the
`VOICE_QA_EVENT capture_photo_request` protocol. Until JPEG capture/upload is
implemented, pass a local image with `--image` to test the model and TTS flow.
