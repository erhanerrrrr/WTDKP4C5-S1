# Cloud LLM component

This component is the first on-device cloud LLM client for the P4+C5 board.
It waits for `IP_EVENT_STA_GOT_IP` and can then send an HTTPS text request to a
configurable LLM endpoint.

## Network path

The board uses the onboard ESP32-C5 as the Wi-Fi co-processor. The P4 firmware
uses:

- `espressif/esp_wifi_remote`
- `espressif/esp_hosted`
- SDIO slot 1
- CLK GPIO18, CMD GPIO19, D0 GPIO14, D1 GPIO15, D2 GPIO16, D3 GPIO17
- C5 reset GPIO13 (historical WTDKP4C5-S1 runtime evidence; verify the exact board/C5 firmware before confirming transport)

The product build is headless. Wi-Fi credentials and cloud configuration are
user-owned values configured manually with `idf.py menuconfig`.

## Local configuration

Do not commit real API keys. Configure these locally with `idf.py menuconfig`:

```text
Component config -> Cloud LLM
```

Useful options:

- `CLOUD_LLM_API_BASE_URL`: HTTPS endpoint. Default is OpenAI Responses style.
- `CLOUD_LLM_API_FORMAT`: request JSON format. Use Chat Completions for DeepSeek.
- `CLOUD_LLM_MODEL`: model name.
- `CLOUD_LLM_SYSTEM_PROMPT`: one-paragraph voice assistant instruction.
- `CLOUD_LLM_MAX_TOKENS`: maximum response length.
- `CLOUD_LLM_CHAT_THINKING_TYPE`: optional Chat Completions thinking mode. For
  DeepSeek voice prompts, `disabled` usually gives lower latency; leave empty
  for generic providers.
- `CLOUD_LLM_API_KEY`: bearer token for the endpoint.
- `CLOUD_LLM_ENABLE_BOOT_TEST`: when enabled, calls the LLM once after Wi-Fi gets an IP.
- `CLOUD_LLM_BOOT_TEST_PROMPT`: prompt used by the boot test.

## DeepSeek example

Configure the board client as an OpenAI-compatible Chat Completions client:

```text
Component config -> Cloud LLM
  LLM API base URL = https://api.deepseek.com/chat/completions
  LLM API request format = OpenAI-compatible Chat Completions API
  LLM model name = deepseek-v4-pro
  LLM API key = your DeepSeek API key
  Chat Completions thinking type = disabled
```

If the selected DeepSeek model or account does not support the `thinking`
parameter, leave `Chat Completions thinking type` empty and rebuild.

## Expected log flow

After flashing the P4 firmware and connecting Wi-Fi from Settings:

```text
I (...) transport: Identified slave [esp32c5]
I (...) EUI_Setting: wifi_init done
I (...) cloud_llm: network is ready for cloud LLM requests
I (...) cloud_llm: calling LLM endpoint: ...
I (...) cloud_llm: LLM answer: ...
```

If `CLOUD_LLM_API_KEY` is empty, the component logs a warning and skips the HTTP
request.
