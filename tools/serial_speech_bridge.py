#!/usr/bin/env python3
"""
Host-side speech bridge for WTDKP4C5-S1.

Flow:
  firmware SPEECH_EVENT
  -> prompt text from local rules / LLM provider
  -> common prompt WAV library if available
  -> cloud TTS provider for uncommon prompts
  -> Windows speaker playback during development

The source intentionally stays ASCII-only so PowerShell code page changes do not
corrupt Chinese prompts. Human-readable Chinese text is stored as Unicode escape
sequences and decoded by Python at runtime.
"""

from __future__ import annotations

import argparse
import base64
import hashlib
import json
import mimetypes
import os
import re
import subprocess
import sys
import time
import urllib.error
import urllib.request
from pathlib import Path
from typing import Any


EVENT_RE = re.compile(r"SPEECH_EVENT\s+({.*})")
SCRIPT_DIR = Path(__file__).resolve().parent
DEFAULT_WAV_LIBRARY_DIR = SCRIPT_DIR / "wav_library"
DEFAULT_TTS_CACHE_DIR = SCRIPT_DIR / ".tts_cache"


def zh(text: str) -> str:
    return text


TEXT_HELLO_WORLD = zh("\u4f60\u597d\uff0c\u4e16\u754c\u3002")
TEXT_NOTICE_NEW_SCENE = zh("\u68c0\u6d4b\u5230\u65b0\u7684\u73af\u5883\u53d8\u5316\u3002")

NOUN_MAP = {
    "pedestrian": zh("\u884c\u4eba"),
    "face": zh("\u4eba"),
    "vehicle": zh("\u8f66\u8f86"),
    "obstacle": zh("\u969c\u788d\u7269"),
    "traffic_light": zh("\u7ea2\u7eff\u706f"),
}

DIRECTION_MAP = {
    "left": zh("\u5de6\u524d\u65b9"),
    "center": zh("\u6b63\u524d\u65b9"),
    "right": zh("\u53f3\u524d\u65b9"),
    "unknown": zh("\u524d\u65b9"),
}

ADVICE_MAP = {
    "stop": zh("\u8bf7\u505c\u4e0b"),
    "slow_down": zh("\u8bf7\u51cf\u901f"),
    "turn_left": zh("\u5efa\u8bae\u5411\u5de6\u907f\u8ba9"),
    "turn_right": zh("\u5efa\u8bae\u5411\u53f3\u907f\u8ba9"),
    "continue": zh("\u53ef\u4ee5\u7ee7\u7eed\u524d\u8fdb"),
    "notice": zh("\u8bf7\u6ce8\u610f"),
}


def event_detail(event: dict[str, Any]) -> dict[str, Any]:
    detail = event.get("detail")
    return detail if isinstance(detail, dict) else {}


def common_phrase_key(event: dict[str, Any]) -> str | None:
    name = event.get("event", "")
    detail = event_detail(event)

    if name == "hello_world":
        return "hello_world"

    if name == "vision_detected":
        obj = str(detail.get("object") or "unknown")
        count = int(detail.get("count") or 0)
        left = int(detail.get("left") or 0)
        center = int(detail.get("center") or 0)
        right = int(detail.get("right") or 0)
        if center > 0:
            direction = "center"
        elif left >= right:
            direction = "left"
        else:
            direction = "right"
        count_key = "single" if count <= 1 else "multiple"
        return f"vision_{obj}_{direction}_{count_key}"

    if name == "scene_update":
        obj = str(detail.get("object") or "unknown")
        direction = str(detail.get("direction") or "unknown")
        risk = str(detail.get("risk") or "unknown")
        advice = str(detail.get("advice") or "notice")
        front_mm = int(detail.get("front_distance_mm") or -1)
        if obj == "obstacle" and front_mm > 0:
            distance_bucket = f"{round(front_mm / 1000.0, 1):.1f}m".replace(".", "p")
            return f"scene_{obj}_{direction}_{risk}_{advice}_{distance_bucket}"
        count = int(detail.get("count") or 0)
        count_key = "single" if count <= 1 else "multiple"
        return f"scene_{obj}_{direction}_{count_key}"

    return None


def fallback_prompt(event: dict[str, Any]) -> str:
    name = event.get("event", "")
    detail = event_detail(event)

    if name == "hello_world":
        return str(detail.get("text") or TEXT_HELLO_WORLD)

    if name in {"tts_request", "cloud_scene_answer"}:
        text = detail.get("text")
        if isinstance(text, str) and text.strip():
            return text.strip()
        return TEXT_NOTICE_NEW_SCENE

    if name == "scene_update":
        obj = str(detail.get("object") or "unknown")
        direction = str(detail.get("direction") or "unknown")
        count = int(detail.get("count") or 0)
        front_mm = int(detail.get("front_distance_mm") or -1)
        risk = str(detail.get("risk") or "unknown")
        advice = str(detail.get("advice") or "notice")

        noun = NOUN_MAP.get(obj, zh("\u7269\u4f53"))
        where = DIRECTION_MAP.get(direction, zh("\u524d\u65b9"))
        advice_text = ADVICE_MAP.get(advice, zh("\u8bf7\u6ce8\u610f"))

        if front_mm > 0 and risk in {"critical", "warning", "caution"}:
            meters = front_mm / 1000.0
            if count > 0 and obj != "obstacle":
                return f"{where}\u6709{noun}\uff0c\u8ddd\u79bb\u7ea6{meters:.1f}\u7c73\uff0c{advice_text}\u3002"
            return f"\u524d\u65b9\u969c\u788d\u8ddd\u79bb\u7ea6{meters:.1f}\u7c73\uff0c{advice_text}\u3002"

        if count > 1:
            return f"{where}\u6709\u591a\u4e2a{noun}\uff0c\u8bf7\u6ce8\u610f\u3002"
        if count == 1:
            return f"{where}\u6709{noun}\uff0c\u8bf7\u6ce8\u610f\u3002"
        return advice_text

    if name == "vision_detected":
        obj = str(detail.get("object") or "unknown")
        count = int(detail.get("count") or 0)
        left = int(detail.get("left") or 0)
        center = int(detail.get("center") or 0)
        right = int(detail.get("right") or 0)

        noun = zh("\u884c\u4eba") if obj == "pedestrian" else zh("\u4eba\u8138")
        if center > 0:
            direction = zh("\u6b63\u524d\u65b9")
        elif left >= right:
            direction = zh("\u5de6\u524d\u65b9")
        else:
            direction = zh("\u53f3\u524d\u65b9")

        if count <= 1:
            return f"{direction}\u68c0\u6d4b\u5230{noun}\u3002"
        return f"{direction}\u68c0\u6d4b\u5230\u591a\u4e2a{noun}\uff0c\u8bf7\u6ce8\u610f\u3002"

    return TEXT_NOTICE_NEW_SCENE


def extract_response_text(payload: dict[str, Any]) -> str:
    if isinstance(payload.get("output_text"), str):
        return payload["output_text"].strip()

    choices = payload.get("choices")
    if isinstance(choices, list) and choices:
        message = choices[0].get("message") if isinstance(choices[0], dict) else None
        if isinstance(message, dict) and isinstance(message.get("content"), str):
            return message["content"].strip()
        if isinstance(choices[0].get("text"), str):
            return choices[0]["text"].strip()

    parts: list[str] = []
    for item in payload.get("output", []) or []:
        for content in item.get("content", []) or []:
            text = content.get("text")
            if isinstance(text, str):
                parts.append(text)
    return "".join(parts).strip()


def prompt_instructions() -> str:
    return (
        "\u4f60\u662f\u89c6\u969c\u51fa\u884c\u8f85\u52a9\u8bbe\u5907\u7684\u8bed\u97f3\u63d0\u793a\u751f\u6210\u5668\u3002"
        "\u6839\u636e\u7ed3\u6784\u5316\u89c6\u89c9\u548c\u8ddd\u79bb\u4e8b\u4ef6\uff0c\u751f\u6210\u4e00\u53e5\u4e2d\u6587\u8bed\u97f3\u63d0\u793a\u3002"
        "\u8981\u6c42\uff1a\u77ed\u3001\u660e\u786e\u3001\u53ef\u884c\u52a8\uff1b"
        "\u4f18\u5148\u8bf4\u660e\u65b9\u5411\u3001\u7269\u4f53\u3001\u8ddd\u79bb\u548c\u907f\u8ba9\u5efa\u8bae\uff1b"
        "\u4e0d\u8981\u89e3\u91ca\uff1b\u4e0d\u8981\u8f93\u51fa\u591a\u4f59\u5185\u5bb9\u3002"
        "\u5982\u679c\u4fe1\u606f\u4e0d\u786e\u5b9a\uff0c\u4f7f\u7528\u4fdd\u5b88\u8868\u8fbe\u3002"
    )


def llm_user_input(event: dict[str, Any]) -> dict[str, Any]:
    return {
        "event": event,
        "task": "\u751f\u6210\u9002\u5408\u5b9e\u65f6\u64ad\u62a5\u7684\u4e00\u53e5\u8bdd",
        "examples": [
            {"event": "vision_detected pedestrian center", "prompt": "\u524d\u65b9\u6709\u4eba\uff0c\u8bf7\u6ce8\u610f"},
            {"event": "vision_detected pedestrian left", "prompt": "\u5de6\u524d\u65b9\u6709\u4eba"},
            {"event": "scene_update obstacle 0.8m turn_left", "prompt": "\u524d\u65b9\u969c\u788d\u7ea60.8\u7c73\uff0c\u5411\u5de6\u907f\u8ba9"},
        ],
    }


def post_json(url: str, payload: dict[str, Any], api_key: str | None = None, timeout: int = 12) -> bytes:
    body = json.dumps(payload, ensure_ascii=False).encode("utf-8")
    headers = {"Content-Type": "application/json"}
    if api_key:
        headers["Authorization"] = f"Bearer {api_key}"
    req = urllib.request.Request(url, data=body, headers=headers, method="POST")
    with urllib.request.urlopen(req, timeout=timeout) as resp:
        return resp.read()


def post_json_headers(url: str, payload: dict[str, Any], headers: dict[str, str], timeout: int = 12) -> bytes:
    body = json.dumps(payload, ensure_ascii=False).encode("utf-8")
    request_headers = {"Content-Type": "application/json"}
    request_headers.update(headers)
    req = urllib.request.Request(url, data=body, headers=request_headers, method="POST")
    with urllib.request.urlopen(req, timeout=timeout) as resp:
        return resp.read()


def format_http_error(exc: BaseException) -> str:
    if isinstance(exc, urllib.error.HTTPError):
        try:
            body = exc.read().decode("utf-8", errors="replace")
        except Exception:
            body = ""
        return f"HTTP {exc.code}: {body[:500]}"
    return str(exc)


def openai_prompt(event: dict[str, Any], model: str) -> str:
    api_key = os.environ.get("OPENAI_API_KEY")
    if not api_key:
        return fallback_prompt(event)

    payload = {
        "model": model,
        "instructions": prompt_instructions(),
        "input": json.dumps(llm_user_input(event), ensure_ascii=False),
    }
    try:
        data = post_json("https://api.openai.com/v1/responses", payload, api_key)
        text = extract_response_text(json.loads(data.decode("utf-8")))
        return text or fallback_prompt(event)
    except (urllib.error.URLError, urllib.error.HTTPError, TimeoutError, json.JSONDecodeError) as exc:
        print(f"[bridge] OpenAI LLM failed, fallback used: {exc}", file=sys.stderr, flush=True)
        return fallback_prompt(event)


def custom_prompt(event: dict[str, Any], model: str) -> str:
    url = os.environ.get("CUSTOM_LLM_URL")
    if not url:
        return fallback_prompt(event)

    payload = {
        "model": os.environ.get("CUSTOM_LLM_MODEL", model),
        "messages": [
            {"role": "system", "content": prompt_instructions()},
            {"role": "user", "content": json.dumps(llm_user_input(event), ensure_ascii=False)},
        ],
        "temperature": 0.2,
    }
    try:
        data = post_json(url, payload, os.environ.get("CUSTOM_LLM_API_KEY"))
        text = extract_response_text(json.loads(data.decode("utf-8")))
        return text or fallback_prompt(event)
    except (urllib.error.URLError, urllib.error.HTTPError, TimeoutError, json.JSONDecodeError) as exc:
        print(f"[bridge] custom LLM failed, fallback used: {exc}", file=sys.stderr, flush=True)
        return fallback_prompt(event)


def make_prompt(event: dict[str, Any], args: argparse.Namespace) -> str:
    if args.llm_provider == "openai":
        return openai_prompt(event, args.model)
    if args.llm_provider == "custom":
        return custom_prompt(event, args.model)
    return fallback_prompt(event)


def speech_wav_path(library_dir: Path, voice_profile: str, key: str) -> Path:
    return library_dir / voice_profile / f"{key}.wav"


def cache_wav_path(cache_dir: Path, voice_profile: str, text: str) -> Path:
    digest = hashlib.sha256(f"{voice_profile}\n{text}".encode("utf-8")).hexdigest()[:24]
    return cache_dir / voice_profile / f"{digest}.wav"


def play_wav_windows(path: Path) -> None:
    ps_path = str(path).replace("'", "''")
    ps = (
        "Add-Type -AssemblyName System; "
        f"$p='{ps_path}'; "
        "$player=New-Object System.Media.SoundPlayer $p; "
        "$player.PlaySync()"
    )
    subprocess.run(
        ["powershell", "-NoProfile", "-ExecutionPolicy", "Bypass", "-Command", ps],
        check=False,
        stdout=subprocess.DEVNULL,
        stderr=subprocess.DEVNULL,
    )


def speak_windows_tts(text: str, voice: str | None = None) -> None:
    escaped = text.replace("'", "''")
    voice_cmd = ""
    if voice:
        escaped_voice = voice.replace("'", "''")
        voice_cmd = f"$s.SelectVoice('{escaped_voice}'); "
    ps = (
        "Add-Type -AssemblyName System.Speech; "
        "$s=New-Object System.Speech.Synthesis.SpeechSynthesizer; "
        f"{voice_cmd}"
        "$s.Rate=0; $s.Volume=100; "
        f"$s.Speak('{escaped}')"
    )
    subprocess.run(
        ["powershell", "-NoProfile", "-ExecutionPolicy", "Bypass", "-Command", ps],
        check=False,
        stdout=subprocess.DEVNULL,
        stderr=subprocess.DEVNULL,
    )


def synthesize_custom_tts(text: str, args: argparse.Namespace) -> Path | None:
    url = os.environ.get("CUSTOM_TTS_URL")
    if not url:
        print("[bridge] CUSTOM_TTS_URL not set, using Windows TTS", file=sys.stderr, flush=True)
        return None

    cache_path = cache_wav_path(args.tts_cache_dir, args.voice_profile, text)
    if cache_path.exists():
        return cache_path

    payload = {
        "text": text,
        "voice": args.voice_id,
        "voice_profile": args.voice_profile,
        "format": "wav",
        "sample_rate": args.tts_sample_rate,
    }
    try:
        audio = post_json(url, payload, os.environ.get("CUSTOM_TTS_API_KEY"), timeout=30)
    except (urllib.error.URLError, urllib.error.HTTPError, TimeoutError) as exc:
        print(f"[bridge] custom TTS failed, using Windows TTS: {exc}", file=sys.stderr, flush=True)
        return None

    if len(audio) < 44 or not audio.startswith(b"RIFF"):
        print("[bridge] custom TTS did not return WAV audio, using Windows TTS", file=sys.stderr, flush=True)
        return None

    cache_path.parent.mkdir(parents=True, exist_ok=True)
    cache_path.write_bytes(audio)
    return cache_path


def audio_file_to_data_uri(path: Path) -> str:
    mime = mimetypes.guess_type(path.name)[0] or "audio/wav"
    encoded = base64.b64encode(path.read_bytes()).decode("ascii")
    return f"data:{mime};base64,{encoded}"


def extract_mimo_audio(payload: dict[str, Any]) -> bytes | None:
    choices = payload.get("choices")
    if not isinstance(choices, list) or not choices:
        return None
    first = choices[0]
    if not isinstance(first, dict):
        return None
    message = first.get("message")
    if not isinstance(message, dict):
        return None
    audio = message.get("audio")
    if not isinstance(audio, dict):
        return None
    data = audio.get("data")
    if not isinstance(data, str) or not data:
        return None
    try:
        return base64.b64decode(data)
    except ValueError:
        return None


def mimo_voice_content(args: argparse.Namespace) -> str:
    if args.mimo_reference_audio:
        return audio_file_to_data_uri(args.mimo_reference_audio)
    return args.voice_id


def synthesize_mimo_tts(text: str, args: argparse.Namespace) -> Path | None:
    api_key = os.environ.get("MIMO_API_KEY")
    if not api_key:
        print("[bridge] MIMO_API_KEY not set, using Windows TTS", file=sys.stderr, flush=True)
        return None

    cache_path = cache_wav_path(args.tts_cache_dir, args.voice_profile, text)
    if cache_path.exists():
        return cache_path

    model = args.mimo_model
    if args.mimo_reference_audio and model == "mimo-v2.5-tts":
        model = "mimo-v2.5-tts-voiceclone"

    payload = {
        "model": model,
        "messages": [
            {
                "role": "user",
                "content": args.mimo_style,
            },
            {
                "role": "assistant",
                "content": text,
            },
        ],
        "audio": {
            "format": "wav",
            "voice": mimo_voice_content(args),
        },
    }

    try:
        raw = post_json_headers(
            args.mimo_url,
            payload,
            {"api-key": api_key},
            timeout=45,
        )
        audio = extract_mimo_audio(json.loads(raw.decode("utf-8")))
    except (urllib.error.HTTPError, urllib.error.URLError, TimeoutError, json.JSONDecodeError, OSError) as exc:
        print(f"[bridge] MiMo TTS failed, using Windows TTS: {format_http_error(exc)}", file=sys.stderr, flush=True)
        return None

    if not audio or len(audio) < 44 or not audio.startswith(b"RIFF"):
        print("[bridge] MiMo TTS did not return WAV audio, using Windows TTS", file=sys.stderr, flush=True)
        return None

    cache_path.parent.mkdir(parents=True, exist_ok=True)
    cache_path.write_bytes(audio)
    return cache_path


def speak_event(event: dict[str, Any], text: str, args: argparse.Namespace) -> None:
    if args.no_speak:
        return

    detail = event_detail(event)
    route = str(detail.get("route") or "")
    if args.use_wav_library:
        key = common_phrase_key(event)
        if key and route != "cloud_tts":
            wav = speech_wav_path(args.wav_library_dir, args.voice_profile, key)
            if wav.exists():
                print(f"[bridge] WAV library hit: {wav}", flush=True)
                play_wav_windows(wav)
                return
        elif route == "cloud_tts":
            print("[bridge] policy route=cloud_tts, skipping WAV library", flush=True)

    if args.tts_provider == "custom":
        wav = synthesize_custom_tts(text, args)
        if wav:
            print(f"[bridge] cloud TTS cached: {wav}", flush=True)
            play_wav_windows(wav)
            return

    if args.tts_provider == "mimo":
        wav = synthesize_mimo_tts(text, args)
        if wav:
            print(f"[bridge] MiMo TTS cached: {wav}", flush=True)
            play_wav_windows(wav)
            return

    if args.tts_provider == "none":
        return

    speak_windows_tts(text, args.windows_voice)


def open_serial(port: str, baud: int):
    try:
        import serial  # type: ignore
    except ImportError:
        print("pyserial is required: python -m pip install pyserial", file=sys.stderr, flush=True)
        raise SystemExit(2)

    return serial.Serial(port=port, baudrate=baud, timeout=1)


def iter_lines(args: argparse.Namespace):
    if args.demo:
        samples = [
            'SPEECH_EVENT {"event":"hello_world","detail":{"text":"\\u4f60\\u597d\\uff0c\\u4e16\\u754c\\u3002"}}',
            'SPEECH_EVENT {"event":"vision_detected","detail":{"object":"pedestrian","count":1,"left":0,"center":1,"right":0}}',
            'SPEECH_EVENT {"event":"vision_detected","detail":{"object":"pedestrian","count":2,"left":1,"center":0,"right":1}}',
            'SPEECH_EVENT {"event":"scene_update","detail":{"object":"obstacle","direction":"center","count":0,"front_distance_mm":800,"risk":"warning","advice":"turn_left"}}',
            'SPEECH_EVENT {"event":"tts_request","detail":{"text":"\\u524d\\u65b9\\u6709\\u884c\\u4eba\\uff0c\\u8bf7\\u51cf\\u901f","source":"cloud_llm","route":"cloud_tts","priority":"normal"}}',
        ]
        while True:
            for line in samples:
                yield line
                time.sleep(4)

    with open_serial(args.port, args.baud) as ser:
        while True:
            raw = ser.readline()
            if not raw:
                continue
            yield raw.decode("utf-8", errors="replace").strip()


def parse_args() -> argparse.Namespace:
    parser = argparse.ArgumentParser(description="Serial to PC speech bridge")
    parser.add_argument("--port", default="COM8", help="Serial port, for example COM8")
    parser.add_argument("--baud", type=int, default=115200, help="Serial baud rate")
    parser.add_argument("--model", default=os.environ.get("OPENAI_MODEL", "gpt-4.1-mini"))
    parser.add_argument("--llm-provider", choices=("none", "openai", "custom"), default=os.environ.get("LLM_PROVIDER", "none"))
    parser.add_argument("--tts-provider", choices=("windows", "custom", "mimo", "none"), default=os.environ.get("TTS_PROVIDER", "windows"))
    parser.add_argument("--voice-profile", default=os.environ.get("VOICE_PROFILE", "default"))
    parser.add_argument("--voice-id", default=os.environ.get("TTS_VOICE_ID", os.environ.get("VOICE_PROFILE", "default")))
    parser.add_argument("--windows-voice", default=os.environ.get("WINDOWS_TTS_VOICE"))
    parser.add_argument("--tts-sample-rate", type=int, default=int(os.environ.get("TTS_SAMPLE_RATE", "16000")))
    parser.add_argument("--mimo-url", default=os.environ.get("MIMO_TTS_URL", "https://api.xiaomimimo.com/v1/chat/completions"))
    parser.add_argument("--mimo-model", default=os.environ.get("MIMO_TTS_MODEL", "mimo-v2.5-tts"))
    parser.add_argument("--mimo-style", default=os.environ.get("MIMO_TTS_STYLE", "请用清晰、平稳、适合视障出行提示的语气朗读。"))
    parser.add_argument("--mimo-reference-audio", type=Path, default=os.environ.get("MIMO_REFERENCE_AUDIO"))
    parser.add_argument("--wav-library-dir", type=Path, default=DEFAULT_WAV_LIBRARY_DIR)
    parser.add_argument("--tts-cache-dir", type=Path, default=DEFAULT_TTS_CACHE_DIR)
    parser.add_argument("--no-wav-library", dest="use_wav_library", action="store_false")
    parser.set_defaults(use_wav_library=True)
    parser.add_argument("--demo", action="store_true", help="Run without a board using sample events")
    parser.add_argument("--no-speak", action="store_true", help="Print prompts without speaking")
    return parser.parse_args()


def main() -> int:
    args = parse_args()

    print("[bridge] listening for SPEECH_EVENT lines", flush=True)
    print(f"[bridge] LLM provider={args.llm_provider}", flush=True)
    print(f"[bridge] TTS provider={args.tts_provider}, voice_profile={args.voice_profile}", flush=True)
    if args.use_wav_library:
        print(f"[bridge] WAV library={args.wav_library_dir}", flush=True)

    last_text = ""
    last_spoken_at = 0.0
    for line in iter_lines(args):
        match = EVENT_RE.search(line)
        if not match:
            continue

        try:
            event = json.loads(match.group(1))
        except json.JSONDecodeError:
            print(f"[bridge] bad event line: {line}", file=sys.stderr, flush=True)
            continue

        text = make_prompt(event, args)
        now = time.monotonic()
        if text == last_text and now - last_spoken_at < 3:
            continue

        key = common_phrase_key(event)
        detail = event_detail(event)
        policy_bits = []
        for field in ("priority", "interrupt", "route", "speak_style", "state_hint"):
            if field in detail:
                policy_bits.append(f"{field}={detail[field]}")
        policy = " ".join(policy_bits)
        print(f"[speech] key={key or '-'} {policy} text={text}", flush=True)
        speak_event(event, text, args)
        last_text = text
        last_spoken_at = now

    return 0


if __name__ == "__main__":
    raise SystemExit(main())
