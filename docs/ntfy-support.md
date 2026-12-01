# ntfy Subscription Support (`ntfy-support` branch)

This branch builds on `openai-api` to add real-time **ntfy** notification subscription. Incoming messages are displayed on the device screen and spoken aloud via the configured OpenAI-compatible TTS API.

## Transport Choice: WebSocket (`/<topic>/ws`)

WebSocket was chosen over HTTP NDJSON streaming (`/<topic>/json`) because:
1. The board network abstraction (`Board::GetInstance().GetNetwork()->CreateWebSocket`) already supports TLS (`wss://`), plain (`ws://`), custom `Authorization: Bearer <token>` headers, and works identically across Wi-Fi, Ethernet, and cellular boards.
2. Each ntfy event arrives as a complete discrete JSON text frame (`OnData`), avoiding chunked transfer-encoding and partial-line buffering overhead.
3. Disconnect and error callbacks (`OnDisconnected`, `OnError`) integrate cleanly with an exponential-backoff reconnect loop (3 s to 30 s).

## Added Modules (`main/ntfy/`)
- `main/ntfy/ntfy_helpers.h` — Pure C++ `BuildWebSocketUrl` (`https://` -> `wss://`, `http://` -> `ws://`) and `ParseNtfyEventJson` parser.
- `main/ntfy/ntfy_config.h/.cc` — `NtfyConfig` with Kconfig defaults and NVS persistence (`ntfy` namespace).
- `main/ntfy/ntfy_client.h/.cc` — Background `ntfy_ws` FreeRTOS task with Bearer token auth, message ID deduplication, minimum priority filtering (`1`–`5`), and automatic reconnect.

## Configuration
- **Kconfig** (`OpenAI Voice Assistant -> ntfy Push Notification Subscription`):
  - `CONFIG_NTFY_ENABLED` (default `n`)
  - `CONFIG_NTFY_SERVER_URL` (default `https://ntfy.sh`)
  - `CONFIG_NTFY_TOPIC` (default `""`)
  - `CONFIG_NTFY_AUTH_TOKEN` (default `""`)
  - `CONFIG_NTFY_MIN_PRIORITY` (default `1`, range `1`–`5`)
- **Runtime Web UI / REST API** (`http://<device-ip>:8081/`):
  - `GET /api/ntfy` — Returns current ntfy settings and live `connected` boolean.
  - `POST /api/ntfy` — Persists updated settings to NVS and immediately reconnects/restarts `NtfyClient`.
  - `GET /api/status` — Includes `ntfy_connected`.

## Message Handling
When an event with `"event": "message"` and `priority >= min_priority` arrives:
1. Deduplicates against `last_message_id_`.
2. Calls `Application::SpeakText(msg.title, msg.message)`:
   - Shows the notification banner and chat message on the display.
   - Streams spoken audio (`"<title>. <message>"` or `"<message>"`) through `OpenAiClient::StreamSpeech`.
