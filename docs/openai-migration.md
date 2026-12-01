# Xiaozhi Removal & OpenAI-Compatible API Migration

This document summarizes all architectural, protocol, configuration, and firmware changes made to completely remove Xiaozhi cloud/protocol functionality and replace it with an OpenAI-compatible API pipeline for **STT** (`/v1/audio/transcriptions`), **LLM** (`/v1/chat/completions`), and **TTS** (`/v1/audio/speech`).

---

## 1. Removed Xiaozhi Functionality

### Removed Files
- `main/protocols/protocol.h` & `main/protocols/protocol.cc` — Xiaozhi transport base class (`hello`, `listen`, `tts`, `stt`, `mcp` framing and client capability handshake).
- `main/protocols/websocket_protocol.h` & `main/protocols/websocket_protocol.cc` — Xiaozhi WebSocket transport and binary audio framing (`BinaryProtocol2`/`BinaryProtocol3`).
- `main/protocols/mqtt_protocol.h` & `main/protocols/mqtt_protocol.cc` — Xiaozhi MQTT control channel and AES-CTR UDP audio transport.
- `main/protocols/udp_probe.h` — Xiaozhi UDP keepalive/probe helper.
- `main/protocols/text_glyph_payload.h` & `main/protocols/text_glyph_payload.cc` — Xiaozhi server-pushed bitmap glyph payload parser.

### Removed Cloud Provisioning & Activation Logic
- **`main/ota.h` & `main/ota.cc`**: Stripped Xiaozhi OTA check (`CheckVersion`), device activation challenge/code (`Activate`, `GetActivationPayload`), eFuse serial activation headers, and MQTT/WebSocket server provisioning. Retained only standalone generic HTTP firmware flashing (`Ota::Upgrade`) and rollback validation (`Ota::MarkCurrentVersionValid`).
- **`main/application.h` & `main/application.cc`**:
  - Removed `ActivationTask`, `CheckNewVersion`, `InitializeProtocol`, `ShowActivationCode`, `AudioChannelTask`, `StartAudioChannelOpen`, `MAIN_EVENT_ACTIVATION_DONE`, `MAIN_EVENT_SEND_AUDIO`, `MAIN_EVENT_PROTOCOL_PENDING`, and server-side AEC (`kAecOnServerSide`).
  - On `NetworkEvent::Connected`, the device now skips Xiaozhi activation completely, marks the running firmware partition valid, initializes `OpenAiClient` and `ConfigWebServer`, and enters `kDeviceStateIdle`.
- **Kconfig & Board Defaults**:
  - `main/Kconfig.projbuild`: Renamed root menu from `"Xiaozhi Assistant"` to `"OpenAI Voice Assistant"`; removed `CONFIG_OTA_URL`, `CONFIG_USE_SERVER_AEC`, `CONFIG_SEND_WAKE_WORD_DATA`, and `CONFIG_RECEIVE_CUSTOM_MESSAGE`.
  - `main/boards/waveshare/esp32-s3-rlcd-4.2/config.json`: Removed `CONFIG_OTA_URL="https://xiaozhiweb.hqgg.top:59826/xiaozhi/ota/"`.
  - `main/boards/common/wifi_board.cc`: Changed Wi-Fi AP/DHCP prefix from `"Xiaozhi"` to `"OpenAI-Voice"` and set `show_ota_config = false`.
- **`main/audio/audio_service.cc`**: Removed `#if CONFIG_USE_SERVER_AEC` timestamp tracking.

---

## 2. New OpenAI-Compatible Architecture

### Core Modules (`main/openai/`)
| File | Responsibility |
| --- | --- |
| `main/audio/audio_types.h` | Standalone `AudioStreamPacket`, `AbortReason`, and `ListeningMode` types decoupled from removed `protocol.h`. |
| `main/openai/openai_helpers.h` | Pure C++ utilities for base URL normalization, endpoint URL construction, 16-bit PCM RIFF/WAVE header generation, OpenAI JSON request serialization, and response parsing. |
| `main/openai/openai_config.h/.cc` | `OpenAiConfig` loader/saver reading runtime overrides from NVS namespace `"openai"` with Kconfig compile-time fallbacks. |
| `main/openai/openai_client.h/.cc` | Cancellable, board-network-agnostic (`Board::GetNetwork()->CreateHttp`) OpenAI-compatible client implementing STT, Chat Completions with bounded multi-turn history, and streaming TTS (`pcm`, `opus`, `mp3`). |
| `main/openai/config_web_server.h/.cc` | Lightweight `esp_http_server` (default port `8081`) serving an HTML configuration page and JSON REST endpoints (`/api/config`, `/api/chat`, `/api/speak`, `/api/clear_history`, `/api/status`). |

### End-to-End Voice Pipeline
1. **Wake / Trigger**: Local wake-word detection (AFE/WakeNet) or button press (`ToggleChatState` / `StartListening`) starts recording in `kDeviceStateListening`.
2. **Audio Capture (`AudioService::on_pcm_input`)**: 16 kHz 16-bit mono PCM frames from the audio engine are appended directly into a bounded capture buffer (no unnecessary Opus encode/decode round-trip).
3. **Auto-Stop / Manual-Stop**: In auto-stop mode, local VAD triggers a configurable silence timer (`vad_silence_ms`) after speech ends (or stops at `max_record_ms`). In manual mode, `StopListening` finalizes capture.
4. **STT (`POST <base_url>/audio/transcriptions`)**: A 44-byte WAV header is prepended to the captured PCM and uploaded as `multipart/form-data`. The returned `text` is displayed on screen as the user message.
5. **LLM (`POST <base_url>/chat/completions`)**: Sends `system_prompt`, bounded conversation history (`max_history_turns`), and the user transcript. The returned `choices[0].message.content` is displayed on screen as the assistant message and appended to history.
6. **TTS (`POST <base_url>/audio/speech`)**: Streams audio back in the configured `tts_format`:
   - `pcm` (default): 24 kHz 16-bit signed little-endian mono PCM pushed directly to `AudioService::PushPcmToPlaybackQueue` (with automatic resampling to the board's codec output rate).
   - `opus`: OGG/Opus demuxed via `OggDemuxer` into `AudioService::PushPacketToDecodeQueue`.
   - `mp3`: Decoded via `esp_audio_simple_dec` into `AudioService::PushPcmToPlaybackQueue`.
7. **Interruption**: Pressing the button or saying the wake word during `Connecting`/`Speaking`/`Notifying` immediately cancels in-flight HTTP streaming (`OpenAiClient::Cancel()`) and flushes audio playback (`AudioService::ResetDecoder()`).

---

## 3. Configuration Options

All settings have compile-time Kconfig defaults under **OpenAI Voice Assistant -> OpenAI Compatible API Configuration** and can be overridden at runtime via NVS (`openai` namespace) or the Web UI at `http://<device-ip>:8081/`:

| Kconfig Symbol | NVS Key | Default | Description |
| --- | --- | --- | --- |
| `CONFIG_OPENAI_BASE_URL` | `base_url` | `https://api.openai.com/v1` | OpenAI-compatible API base URL (OpenAI, Ollama, vLLM, LiteLLM, LocalAI, etc.) |
| `CONFIG_OPENAI_API_KEY` | `api_key` | `""` | Bearer token (optional for local endpoints) |
| `CONFIG_OPENAI_LLM_MODEL` | `llm_model` | `gpt-4o-mini` | Chat Completions model |
| `CONFIG_OPENAI_STT_MODEL` | `stt_model` | `whisper-1` | Audio Transcriptions model |
| `CONFIG_OPENAI_TTS_MODEL` | `tts_model` | `tts-1` | Speech synthesis model |
| `CONFIG_OPENAI_TTS_VOICE` | `tts_voice` | `alloy` | TTS voice ID |
| `CONFIG_OPENAI_TTS_FORMAT` | `tts_format` | `pcm` | `pcm`, `opus`, or `mp3` |
| `CONFIG_OPENAI_SYSTEM_PROMPT` | `sys_prompt` | `You are a helpful, concise voice assistant.` | System instruction |
| `CONFIG_OPENAI_MAX_HISTORY_TURNS` | `max_hist` | `6` | Retained user/assistant turn pairs (0–20) |
| `CONFIG_OPENAI_VAD_SILENCE_MS` | `vad_sil_ms` | `1200` | Silence duration after speech to end turn (ms) |
| `CONFIG_OPENAI_MAX_RECORD_MS` | `max_rec_ms` | `12000` | Max single-turn capture duration (ms) |
| `CONFIG_OPENAI_HTTP_TIMEOUT_MS` | `timeout_ms` | `30000` | HTTP request timeout (ms) |
| `CONFIG_CONFIG_WEB_SERVER_PORT` | — | `8081` | Runtime config & test Web UI port |

### REST Endpoints on `ConfigWebServer`
- `GET /` — Browser configuration & test UI.
- `GET /api/config` — Read active config (`api_key_set` boolean; secret key is not echoed).
- `POST /api/config` — Persist updated JSON config to NVS and hot-reload `OpenAiClient`.
- `POST /api/chat` — `{"text": "..."}` triggers LLM + TTS directly.
- `POST /api/speak` — `{"title": "...", "text": "..."}` displays and speaks text via OpenAI TTS.
- `POST /api/clear_history` — Clears in-memory LLM conversation history.
- `GET /api/status` — Returns current device state, free heap, and firmware version.

---

## 4. Validation Summary

### Automated Host Tests
- `python3 -m unittest scripts/tests/test_openai_helpers.py -v` — **PASSED** (compiled with `c++ -std=c++17 -Wall -Wextra -Werror`, verifying base URL normalization, endpoint construction, 44-byte RIFF/WAVE header generation, TTS format sanitization, Chat/TTS JSON serialization, and STT/Chat response/error parsing).

### ESP-IDF v6.0.2 Firmware Build (`waveshare/esp32-s3-rlcd-4.2`)
- Built cleanly inside `espressif/idf:v6.0.2` for target `esp32s3`:
  - `xiaozhi.bin` size: `0x405100` bytes (`0xeaf00` bytes / 19% free in `0x4f0000` app partition).
  - Bootloader size: `0x4120` bytes (49% free).
- ELF symbol & string audit (`xtensa-esp32s3-elf-nm` / `strings` on `build/xiaozhi.elf`):
  - **Zero** Xiaozhi protocol/activation symbols (`MqttProtocol`, `WebsocketProtocol`, `ShowActivationCode`, `CheckNewVersion`, `ActivationTask`, `TextGlyphPayload`) and **zero** Xiaozhi server URLs (`tenclass.net`, `xiaozhiweb.hqgg.top`).
  - Verified presence of `OpenAiClient::TranscribePcm`, `OpenAiClient::ChatCompletion`, `OpenAiClient::StreamSpeech`, `OpenAiConfig::Load`, `OpenAiConfig::Save`, `ConfigWebServer::Start`, and `/audio/transcriptions`, `/chat/completions`, `/audio/speech`.

### ESP32-S3 QEMU Simulator Validation
- Merged 16 MB flash image (`bootloader.bin` @ `0x0`, `partition-table.bin` @ `0x8000`, `ota_data_initial.bin` @ `0xd000`, `xiaozhi.bin` @ `0x20000`, `generated_assets.bin` @ `0xa00000`) and booted under Espressif's `qemu-system-xtensa` (`-machine esp32s3 -m 8M -global driver=ssi_psram,property=is_octal,value=true`):
  - ROM bootloader, 8 MB Octal PSRAM (`esp_psram: Found 8MB PSRAM device`), 16 MB SPI flash, multicore FreeRTOS startup (`cpu_start`), `app_init`, and heap initialization all succeeded with zero panics or aborts.
- **Requires Physical Hardware**: Real Wi-Fi STA/AP networking, I2S microphone/speaker codec (ES8311/ES7210), AFE wake-word detection, RLCD SPI panel rendering, and live TLS calls to an OpenAI-compatible API endpoint cannot be emulated by QEMU and should be smoke-tested on the physical `ESP32-S3-RLCD-4.2` board.

