# Voice Assistant

`voice_assistant` defines the firmware-side event protocol for future voice
question answering.

The current implementation does not require a microphone. It emits structured
serial events and provides C APIs for later wake-word, ASR, and photo-capture
integration.

Event examples:

```text
VOICE_QA_EVENT {"event":"assistant_ready","detail":{"wake_word":"nihao_shijie"}}
VOICE_QA_EVENT {"event":"wake_word_detected","detail":{"source":"mock"}}
VOICE_QA_EVENT {"event":"question_text","detail":{"text":"这是什么？"}}
VOICE_QA_EVENT {"event":"capture_photo_request","detail":{"question":"这是什么？"}}
```

The PC-side `tools/voice_qa_bridge.py` can be used before microphone hardware
arrives.
