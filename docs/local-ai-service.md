# AI providers

`components/local_ai_service` talks directly to two OpenAI-compatible APIs, each with
its own URL, model and API key:

| Role | Request | Example |
| --- | --- | --- |
| Transcription | `POST <url>` multipart: `model`, `response_format=json`, optional `language`, `file=recording.wav` (16-bit mono PCM, streamed from PSRAM) → `{ "text": "..." }` | `https://api.groq.com/openai/v1/audio/transcriptions`, `whisper-large-v3-turbo`, `es` |
| Text (notes and summaries) | `POST <base>/chat/completions` with an optional system message → `choices[0].message.content` | `https://api.deeprelay.ai/v1`, any `/chat/completions` provider (Groq, OpenAI, OpenRouter, Ollama's OpenAI endpoint…) |

The transcription URL must end in `/v1/audio/transcriptions`; the LLM URL is the base
without `/chat/completions`.

## Setup

Join the device's `Followup-XXXXXX` network (or open its home IP while Settings → Access
Point is on) and fill the **AI (OpenAI-compatible)** card:

| Field | NVS key (`local_ai`) | Build default (Kconfig) |
| --- | --- | --- |
| Transcription endpoint | `stt_url` | `FOLLOWUP_TRANSCRIPTION_URL` |
| Transcription model | `stt_model` | `FOLLOWUP_TRANSCRIPTION_MODEL` |
| Language (ISO 639-1, blank = auto) | `stt_lang` | `FOLLOWUP_TRANSCRIPTION_LANGUAGE` |
| Transcription API key | `stt_key` | `FOLLOWUP_TRANSCRIPTION_API_KEY` |
| LLM base URL | `llm_url` | `FOLLOWUP_LLM_URL` |
| LLM model | `llm_model` | `FOLLOWUP_LLM_MODEL` |
| LLM API key | `llm_key` | `FOLLOWUP_LLM_API_KEY` |

Keys are write-only: the portal never returns them. A blank key field keeps the saved
key; **Clear keys** removes both. NVS values override build defaults. Keep keys out of
`sdkconfig.defaults`; put non-secret defaults in an untracked `sdkconfig.notas`
(see `sdkconfig.notas.example`).

`FOLLOWUP_LLM_SYSTEM_PROMPT` is sent as the system message for on-device summaries
(for example, to get them in Spanish). The note prompt lives in `note_service`.

## Readiness

When Wi-Fi connects (or on **Check servers** / `ai-check`), the device calls
`GET <transcription base>/v1/models` with the transcription key and
`GET <llm base>/models` with the LLM key. A provider that answers but does not list the
configured model is still considered ready.

HTTPS uses ESP-IDF's full certificate bundle; requests wait for SNTP on a cold boot.
Redirects are disabled so keys are never forwarded. Responses are capped at 64 KiB and
requests time out after 180 s.

## Memory

With Wi-Fi up, internal RAM has no free 8 KB block left, so the transcription, summary,
readiness, notes and re-transcribe workers are created with PSRAM stacks
(`xTaskCreatePinnedToCoreWithCaps`), and mbedTLS uses software AES
(`CONFIG_MBEDTLS_HARDWARE_AES` off). None of these tasks writes to flash. The approach
comes from renjith100/folloup-sticky (`54f8022`, `73ca44d`).

## USB console

`help`, `status` (Wi-Fi, SD, AI readiness, internal and PSRAM heap), `ai-check`,
`ai-test` (short LLM request), `capture-test`, `wifi-join "SSID" "password"`,
`notas [todas]`, `sd-format ERASE`, `log TAG LEVEL`. Opening the USB console resets the
board.
