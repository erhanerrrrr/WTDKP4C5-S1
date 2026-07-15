#!/usr/bin/env python3
"""
Host-side voice QA bridge for WTDKP4C5-S1.

Prototype flow:
  user question -> optional image -> multimodal answer -> spoken response

The source stays ASCII-only. Chinese runtime text is stored as Unicode escapes
to avoid PowerShell code page corruption.
"""

from __future__ import annotations

import argparse
import base64
import json
import mimetypes
import os
import subprocess
import sys
import urllib.error
import urllib.request
from pathlib import Path
from typing import Any


TEXT_DEFAULT_QUESTION = "\u8fd9\u662f\u4ec0\u4e48\uff1f"
TEXT_FALLBACK_WITH_IMAGE = (
    "\u6211\u5df2\u6536\u5230\u95ee\u9898\uff1a{question}\u3002"
    "\u5f53\u524d\u672a\u914d\u7f6e\u89c6\u89c9\u5927\u6a21\u578b\uff0c"
    "\u6240\u4ee5\u8fd8\u4e0d\u80fd\u53ef\u9760\u5206\u6790\u8fd9\u5f20\u56fe\u7247\u3002"
)
TEXT_FALLBACK_NO_IMAGE = (
    "\u6211\u5df2\u6536\u5230\u95ee\u9898\uff1a{question}\u3002"
    "\u8bf7\u63d0\u4f9b\u56fe\u7247\uff0c\u6216\u914d\u7f6e\u89c6\u89c9\u5927\u6a21\u578b\u63a5\u53e3\u3002"
)
TEXT_BRIEF_SYSTEM = (
    "\u4f60\u662f\u89c6\u969c\u51fa\u884c\u8f85\u52a9\u8bbe\u5907\u7684\u89c6\u89c9\u95ee\u7b54\u52a9\u624b\u3002"
    "\u8bf7\u7528\u7b80\u77ed\u4e2d\u6587\u56de\u7b54\u7528\u6237\u95ee\u9898\u3002"
    "\u4f18\u5148\u8bf4\u660e\u7269\u4f53\u3001\u4f4d\u7f6e\u3001\u98ce\u9669\u6216\u53ef\u884c\u52a8\u5efa\u8bae\u3002"
)
TEXT_DETAIL_SYSTEM = (
    "\u4f60\u662f\u89c6\u969c\u51fa\u884c\u8f85\u52a9\u8bbe\u5907\u7684\u89c6\u89c9\u95ee\u7b54\u52a9\u624b\u3002"
    "\u7528\u6e05\u6670\u3001\u6709\u6761\u7406\u7684\u4e2d\u6587\u56de\u7b54\u3002"
    "\u5148\u7ed9\u76f4\u63a5\u7ed3\u8bba\uff0c\u518d\u8865\u5145\u7528\u6237\u9700\u8981\u7684\u7ec6\u8282\u3002"
)
TEXT_MIMO_STYLE = "\u8bf7\u7528\u6e05\u6670\u3001\u5e73\u7a33\u3001\u9002\u5408\u89c6\u969c\u51fa\u884c\u63d0\u793a\u7684\u8bed\u6c14\u6717\u8bfb\u3002"


def answer_style_for_question(question: str, forced_style: str) -> str:
    if forced_style != "auto":
        return forced_style
    detail_keywords = (
        "\u8be6\u7ec6",
        "\u4ecb\u7ecd",
        "\u8bb2\u8bb2",
        "\u8bf4\u660e",
        "\u4e3a\u4ec0\u4e48",
        "\u600e\u4e48",
        "\u5982\u4f55",
        "\u5206\u6790",
    )
    return "detailed" if any(keyword in question for keyword in detail_keywords) else "brief"


def answer_instructions(question: str, args: argparse.Namespace) -> str:
    style = answer_style_for_question(question, args.answer_style)
    if style == "detailed":
        return (
            TEXT_DETAIL_SYSTEM
            + f"\u76ee\u6807\u957f\u5ea6\uff1a\u5927\u7ea6{args.detailed_max_chars}\u4e2a\u4e2d\u6587\u5b57\u4ee5\u5185\uff0c"
            + "\u53ea\u56de\u590d\u4e00\u6bb5\u8bdd\uff0c\u53ef\u4ee52\u52304\u53e5\uff0c\u4e0d\u8981\u5199Markdown\uff0c\u4e0d\u8981\u5217\u70b9\u3002"
            + "\u5982\u679c\u753b\u9762\u4e0d\u786e\u5b9a\uff0c\u8981\u660e\u786e\u8bf4\u4e0d\u786e\u5b9a\u3002"
        )
    return (
        TEXT_BRIEF_SYSTEM
        + f"\u76ee\u6807\u957f\u5ea6\uff1a\u5927\u7ea6{args.brief_max_chars}\u4e2a\u4e2d\u6587\u5b57\u4ee5\u5185\uff0c"
        + "\u53ea\u56de\u590d\u4e00\u6bb5\u8bdd\uff0c\u901a\u5e38\u4e00\u53e5\u5c31\u591f\uff0c\u4e0d\u8981\u89e3\u91ca\uff0c\u4e0d\u8981\u5217\u70b9\u3002"
    )


def image_to_data_url(path: Path) -> str:
    mime = mimetypes.guess_type(path.name)[0] or "image/jpeg"
    encoded = base64.b64encode(path.read_bytes()).decode("ascii")
    return f"data:{mime};base64,{encoded}"


def post_json(url: str, payload: dict[str, Any], headers: dict[str, str], timeout: int = 45) -> bytes:
    body = json.dumps(payload, ensure_ascii=False).encode("utf-8")
    req = urllib.request.Request(url, data=body, headers={"Content-Type": "application/json", **headers}, method="POST")
    with urllib.request.urlopen(req, timeout=timeout) as resp:
        return resp.read()


def extract_text(payload: dict[str, Any]) -> str:
    if isinstance(payload.get("output_text"), str):
        return payload["output_text"].strip()
    choices = payload.get("choices")
    if isinstance(choices, list) and choices:
        first = choices[0]
        if isinstance(first, dict):
            message = first.get("message")
            if isinstance(message, dict) and isinstance(message.get("content"), str):
                return message["content"].strip()
            if isinstance(first.get("text"), str):
                return first["text"].strip()
    parts: list[str] = []
    for item in payload.get("output", []) or []:
        if not isinstance(item, dict):
            continue
        for content in item.get("content", []) or []:
            if isinstance(content, dict) and isinstance(content.get("text"), str):
                parts.append(content["text"])
    return "".join(parts).strip()


def fallback_answer(question: str, image: Path | None) -> str:
    template = TEXT_FALLBACK_WITH_IMAGE if image else TEXT_FALLBACK_NO_IMAGE
    return template.format(question=question)


def openai_vision_answer(question: str, image: Path | None, args: argparse.Namespace) -> str:
    api_key = os.environ.get("OPENAI_API_KEY")
    if not api_key:
        return fallback_answer(question, image)
    content: list[dict[str, Any]] = [{"type": "input_text", "text": question}]
    if image:
        content.append({"type": "input_image", "image_url": image_to_data_url(image)})
    payload = {
        "model": args.vision_model,
        "instructions": answer_instructions(question, args),
        "input": [{"role": "user", "content": content}],
    }
    try:
        raw = post_json("https://api.openai.com/v1/responses", payload, {"Authorization": f"Bearer {api_key}"})
        return extract_text(json.loads(raw.decode("utf-8"))) or fallback_answer(question, image)
    except (urllib.error.URLError, urllib.error.HTTPError, TimeoutError, json.JSONDecodeError) as exc:
        print(f"[qa] OpenAI vision failed, fallback used: {exc}", file=sys.stderr, flush=True)
        return fallback_answer(question, image)


def custom_vision_answer(question: str, image: Path | None, args: argparse.Namespace) -> str:
    url = os.environ.get("CUSTOM_VISION_URL")
    if not url:
        return fallback_answer(question, image)
    user_content: list[dict[str, Any]] = [{"type": "text", "text": question}]
    if image:
        user_content.append({"type": "image_url", "image_url": {"url": image_to_data_url(image)}})
    payload = {
        "model": os.environ.get("CUSTOM_VISION_MODEL", args.vision_model),
        "messages": [
            {"role": "system", "content": answer_instructions(question, args)},
            {"role": "user", "content": user_content},
        ],
        "temperature": 0.2,
    }
    headers = {}
    api_key = os.environ.get("CUSTOM_VISION_API_KEY")
    if api_key:
        headers["Authorization"] = f"Bearer {api_key}"
    try:
        raw = post_json(url, payload, headers)
        return extract_text(json.loads(raw.decode("utf-8"))) or fallback_answer(question, image)
    except (urllib.error.URLError, urllib.error.HTTPError, TimeoutError, json.JSONDecodeError) as exc:
        print(f"[qa] custom vision failed, fallback used: {exc}", file=sys.stderr, flush=True)
        return fallback_answer(question, image)


def make_answer(question: str, image: Path | None, args: argparse.Namespace) -> str:
    if args.vision_provider == "openai":
        return openai_vision_answer(question, image, args)
    if args.vision_provider == "custom":
        return custom_vision_answer(question, image, args)
    return fallback_answer(question, image)


def speak_windows(text: str, voice: str | None = None) -> None:
    escaped = text.replace("'", "''")
    voice_cmd = ""
    if voice:
        voice_cmd = f"$s.SelectVoice('{voice.replace("'", "''")}'); "
    ps = (
        "Add-Type -AssemblyName System.Speech; "
        "$s=New-Object System.Speech.Synthesis.SpeechSynthesizer; "
        f"{voice_cmd}"
        "$s.Rate=0; $s.Volume=100; "
        f"$s.Speak('{escaped}')"
    )
    subprocess.run(["powershell", "-NoProfile", "-ExecutionPolicy", "Bypass", "-Command", ps],
                   check=False, stdout=subprocess.DEVNULL, stderr=subprocess.DEVNULL)


def speak_answer(answer: str, args: argparse.Namespace) -> None:
    if args.no_speak or args.tts_provider == "none":
        return
    if args.tts_provider == "windows":
        speak_windows(answer, args.windows_voice)
        return
    if args.tts_provider in {"mimo", "custom"}:
        try:
            import serial_speech_bridge as speech_bridge  # type: ignore
        except ImportError:
            print("[qa] serial_speech_bridge import failed, using Windows TTS", file=sys.stderr, flush=True)
            speak_windows(answer, args.windows_voice)
            return
        speech_args = argparse.Namespace(
            tts_provider=args.tts_provider,
            tts_cache_dir=Path(args.tts_cache_dir),
            voice_profile=args.voice_profile,
            voice_id=args.voice_id,
            tts_sample_rate=args.tts_sample_rate,
            mimo_url=args.mimo_url,
            mimo_model=args.mimo_model,
            mimo_style=args.mimo_style,
            mimo_reference_audio=args.mimo_reference_audio,
        )
        wav = speech_bridge.synthesize_mimo_tts(answer, speech_args) if args.tts_provider == "mimo" else speech_bridge.synthesize_custom_tts(answer, speech_args)
        if wav:
            speech_bridge.play_wav_windows(wav)
            return
    speak_windows(answer, args.windows_voice)


def run_once(question: str, image: Path | None, args: argparse.Namespace) -> None:
    style = answer_style_for_question(question, args.answer_style)
    print(f"[qa] question: {question}", flush=True)
    print(f"[qa] answer_style={style}", flush=True)
    if image:
        print(f"[qa] image: {image}", flush=True)
    answer = make_answer(question, image, args)
    print(f"[qa] answer: {answer}", flush=True)
    speak_answer(answer, args)


def parse_args() -> argparse.Namespace:
    parser = argparse.ArgumentParser(description="PC-side voice QA bridge")
    parser.add_argument("--question", help="Question text, for example: zhe shi shenme")
    parser.add_argument("--image", type=Path, help="Optional local image to analyze")
    parser.add_argument("--interactive", action="store_true", help="Ask repeated questions from stdin")
    parser.add_argument("--vision-provider", choices=("none", "openai", "custom"), default=os.environ.get("VISION_PROVIDER", "none"))
    parser.add_argument("--vision-model", default=os.environ.get("VISION_MODEL", "gpt-4.1-mini"))
    parser.add_argument("--answer-style", choices=("auto", "brief", "detailed"), default=os.environ.get("ANSWER_STYLE", "auto"))
    parser.add_argument("--brief-max-chars", type=int, default=int(os.environ.get("BRIEF_MAX_CHARS", "28")), help="Soft target for brief answers")
    parser.add_argument("--detailed-max-chars", type=int, default=int(os.environ.get("DETAILED_MAX_CHARS", "160")), help="Soft target for detailed answers")
    parser.add_argument("--tts-provider", choices=("windows", "mimo", "custom", "none"), default=os.environ.get("TTS_PROVIDER", "windows"))
    parser.add_argument("--windows-voice", default=os.environ.get("WINDOWS_TTS_VOICE"))
    parser.add_argument("--voice-profile", default=os.environ.get("VOICE_PROFILE", "default"))
    parser.add_argument("--voice-id", default=os.environ.get("TTS_VOICE_ID", os.environ.get("VOICE_PROFILE", "default")))
    parser.add_argument("--tts-sample-rate", type=int, default=int(os.environ.get("TTS_SAMPLE_RATE", "16000")))
    parser.add_argument("--tts-cache-dir", default=str(Path(__file__).resolve().parent / ".tts_cache"))
    parser.add_argument("--mimo-url", default=os.environ.get("MIMO_TTS_URL", "https://api.xiaomimimo.com/v1/chat/completions"))
    parser.add_argument("--mimo-model", default=os.environ.get("MIMO_TTS_MODEL", "mimo-v2.5-tts"))
    parser.add_argument("--mimo-style", default=os.environ.get("MIMO_TTS_STYLE", TEXT_MIMO_STYLE))
    parser.add_argument("--mimo-reference-audio", type=Path, default=os.environ.get("MIMO_REFERENCE_AUDIO"))
    parser.add_argument("--no-speak", action="store_true")
    return parser.parse_args()


def main() -> int:
    args = parse_args()
    if args.image and not args.image.exists():
        print(f"[qa] image not found: {args.image}", file=sys.stderr, flush=True)
        return 2
    if args.interactive:
        print("[qa] interactive mode. Press Ctrl+C to stop.", flush=True)
        while True:
            question = input("question> ").strip()
            if question:
                run_once(question, args.image, args)
        return 0
    run_once(args.question or TEXT_DEFAULT_QUESTION, args.image, args)
    return 0


if __name__ == "__main__":
    raise SystemExit(main())
