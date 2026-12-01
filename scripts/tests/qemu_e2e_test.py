#!/usr/bin/env python3
"""End-to-end ESP32-S3 QEMU simulator test against a live Mock OpenAI + Mock ntfy server.

Runs inside a container or host with `qemu-system-xtensa` and a built `qemu-esp32-s3` flash image.
Exercises over real lwIP TCP/HTTP/WebSocket via QEMU OpenETH user networking:
  1. GET  /api/status        -> verifies firmware boots to idle
  2. POST /api/config        -> persists OpenAI config (pointing to mock server at 10.0.2.2)
  3. GET  /api/config        -> verifies NVS persistence and api_key_set=true
  4. POST /api/chat          -> triggers real ESP32-S3 -> Mock /v1/chat/completions -> Mock /v1/audio/speech (PCM)
  5. POST /api/speak         -> triggers real ESP32-S3 -> Mock /v1/audio/speech (PCM)
  6. POST /api/ntfy          -> subscribes ESP32-S3 over real WebSocket to Mock /alerts/ws,
                                pushes a mock ntfy JSON message, and verifies ESP32-S3 speaks it via Mock TTS!
"""

import argparse
import base64
import hashlib
import json
import socket
import struct
import subprocess
import sys
import threading
import time
import urllib.error
import urllib.request
from http.server import BaseHTTPRequestHandler, ThreadingHTTPServer


WS_GUID = "258EAFA5-E914-47DA-95CA-C5AB0DC85B11"


def ws_encode_text_frame(text: str) -> bytes:
    payload = text.encode("utf-8")
    header = bytearray([0x81])  # FIN + text opcode
    n = len(payload)
    if n < 126:
        header.append(n)
    elif n < 65536:
        header.append(126)
        header.extend(struct.pack("!H", n))
    else:
        header.append(127)
        header.extend(struct.pack("!Q", n))
    return bytes(header) + payload


class MockState:
    def __init__(self):
        self.lock = threading.Lock()
        self.chat_requests = []
        self.tts_requests = []
        self.ws_connections = []
        self.ws_connected_event = threading.Event()
        self.tts_event = threading.Event()


def make_handler(state: MockState):
    class MockOpenAiAndNtfyHandler(BaseHTTPRequestHandler):
        protocol_version = "HTTP/1.1"

        def log_message(self, fmt, *args):
            print(f"[MOCK] {self.address_string()} - {fmt % args}", flush=True)

        def do_GET(self):
            # WebSocket upgrade for ntfy (/alerts/ws)
            if self.path.endswith("/ws") and self.headers.get("Upgrade", "").lower() == "websocket":
                key = self.headers.get("Sec-WebSocket-Key", "")
                auth = self.headers.get("Authorization", "")
                accept = base64.b64encode(hashlib.sha1((key + WS_GUID).encode()).digest()).decode()
                resp = (
                    "HTTP/1.1 101 Switching Protocols\r\n"
                    "Upgrade: websocket\r\n"
                    "Connection: Upgrade\r\n"
                    f"Sec-WebSocket-Accept: {accept}\r\n\r\n"
                )
                self.connection.sendall(resp.encode("ascii"))
                with state.lock:
                    state.ws_connections.append({"path": self.path, "auth": auth})
                state.ws_connected_event.set()
                print(f"[MOCK-WS] Accepted ntfy WebSocket path={self.path} auth={auth}", flush=True)

                # Send ntfy 'open' event, then push a real 'message' event
                open_evt = json.dumps({"id": "open1", "time": int(time.time()), "event": "open", "topic": "alerts"})
                self.connection.sendall(ws_encode_text_frame(open_evt))
                time.sleep(0.5)
                msg_evt = json.dumps({
                    "id": "ntfy-msg-1",
                    "time": int(time.time()),
                    "event": "message",
                    "topic": "alerts",
                    "title": "Doorbell",
                    "message": "Package arrived",
                    "priority": 4,
                })
                self.connection.sendall(ws_encode_text_frame(msg_evt))
                print("[MOCK-WS] Pushed ntfy message event to ESP32-S3", flush=True)

                # Keep socket open until test finishes
                try:
                    self.connection.settimeout(15.0)
                    while True:
                        chunk = self.connection.recv(256)
                        if not chunk:
                            break
                except Exception:
                    pass
                return

            self.send_response(404)
            self.send_header("Content-Length", "0")
            self.end_headers()

        def do_POST(self):
            length = int(self.headers.get("Content-Length", "0"))
            raw = self.rfile.read(length) if length > 0 else b""
            auth = self.headers.get("Authorization", "")

            if self.path == "/v1/chat/completions":
                data = json.loads(raw.decode("utf-8"))
                with state.lock:
                    state.chat_requests.append({"auth": auth, "body": data})
                reply = {
                    "id": "chatcmpl-mock",
                    "object": "chat.completion",
                    "choices": [{
                        "index": 0,
                        "message": {"role": "assistant", "content": "Mock reply from OpenAI simulator"},
                        "finish_reason": "stop",
                    }],
                }
                body = json.dumps(reply).encode("utf-8")
                self.send_response(200)
                self.send_header("Content-Type", "application/json")
                self.send_header("Content-Length", str(len(body)))
                self.end_headers()
                self.wfile.write(body)
                return

            if self.path == "/v1/audio/speech":
                data = json.loads(raw.decode("utf-8"))
                with state.lock:
                    state.tts_requests.append({"auth": auth, "body": data})
                state.tts_event.set()
                # Return 200ms of 24kHz 16-bit LE mono silence PCM (9600 bytes)
                pcm_bytes = b"\x00\x00" * 4800
                self.send_response(200)
                self.send_header("Content-Type", "audio/pcm")
                self.send_header("Content-Length", str(len(pcm_bytes)))
                self.end_headers()
                self.wfile.write(pcm_bytes)
                return

            self.send_response(404)
            self.send_header("Content-Length", "0")
            self.end_headers()

    return MockOpenAiAndNtfyHandler


def http_json(url: str, method: str = "GET", payload=None, timeout: float = 10.0):
    data = json.dumps(payload).encode("utf-8") if payload is not None else None
    headers = {"Content-Type": "application/json"} if data is not None else {}
    req = urllib.request.Request(url, data=data, headers=headers, method=method)
    with urllib.request.urlopen(req, timeout=timeout) as resp:
        return resp.status, json.loads(resp.read().decode("utf-8"))


def wait_for_idle(base_url: str, timeout_s: float = 30.0):
    deadline = time.time() + timeout_s
    last_err = None
    while time.time() < deadline:
        try:
            code, data = http_json(f"{base_url}/api/status", timeout=3.0)
            if code == 200 and data.get("state") == "idle":
                return data
        except Exception as e:
            last_err = e
        time.sleep(0.5)
    raise RuntimeError(f"ESP32-S3 simulator never reached idle state: {last_err}")


def main():
    parser = argparse.ArgumentParser()
    parser.add_argument("--flash", required=True, help="Path to 16MB merged qemu flash image")
    parser.add_argument("--efuse", required=True, help="Path to qemu efuse image")
    parser.add_argument("--mock-port", type=int, default=18000)
    parser.add_argument("--device-port", type=int, default=18081)
    parser.add_argument("--test-ntfy", action="store_true", help="Also run ntfy WebSocket E2E test")
    args = parser.parse_args()

    state = MockState()
    server = ThreadingHTTPServer(("0.0.0.0", args.mock_port), make_handler(state))
    srv_thread = threading.Thread(target=server.serve_forever, daemon=True)
    srv_thread.start()
    print(f"[TEST] Mock OpenAI + ntfy server listening on 0.0.0.0:{args.mock_port}", flush=True)

    qemu_cmd = [
        "qemu-system-xtensa",
        "-M", "esp32s3",
        "-drive", f"file={args.flash},if=mtd,format=raw",
        "-drive", f"file={args.efuse},if=none,format=raw,id=efuse",
        "-global", "driver=nvram.esp32s3.efuse,property=drive,value=efuse",
        "-global", "driver=timer.esp32s3.timg,property=wdt_disable,value=true",
        "-nic", f"user,model=open_eth,hostfwd=tcp:127.0.0.1:{args.device_port}-:8081",
        "-nographic",
        "-no-reboot",
    ]
    print(f"[TEST] Launching QEMU: {' '.join(qemu_cmd)}", flush=True)
    proc = subprocess.Popen(qemu_cmd, stdout=subprocess.PIPE, stderr=subprocess.STDOUT, text=True, bufsize=1)

    def pump_logs():
        assert proc.stdout is not None
        for line in proc.stdout:
            print(f"[QEMU] {line}", end="", flush=True)

    log_thread = threading.Thread(target=pump_logs, daemon=True)
    log_thread.start()

    device_url = f"http://127.0.0.1:{args.device_port}"
    try:
        # 1. Wait for boot + DHCP + ConfigWebServer ready
        status = wait_for_idle(device_url, timeout_s=35.0)
        print(f"[PASS] 1. Firmware booted in QEMU to idle: {status}", flush=True)

        # 2. Configure OpenAI endpoint pointing at host mock (10.0.2.2 in QEMU user net)
        code, resp = http_json(f"{device_url}/api/config", "POST", {
            "base_url": f"http://10.0.2.2:{args.mock_port}/v1",
            "api_key": "sk-mock-qemu-key",
            "llm_model": "mock-gpt-4o-mini",
            "stt_model": "mock-whisper-1",
            "tts_model": "mock-tts-1",
            "tts_voice": "alloy",
            "tts_format": "pcm",
            "system_prompt": "You are a simulator test assistant.",
        })
        assert code == 200 and resp.get("ok") is True, f"Config POST failed: {code} {resp}"
        code, cfg = http_json(f"{device_url}/api/config")
        assert code == 200 and cfg["api_key_set"] is True and cfg["llm_model"] == "mock-gpt-4o-mini", cfg
        print(f"[PASS] 2. OpenAI NVS config saved & verified: {cfg['base_url']}", flush=True)

        # 3. Trigger LLM + TTS via /api/chat
        state.tts_event.clear()
        code, resp = http_json(f"{device_url}/api/chat", "POST", {"text": "Hello from QEMU E2E"})
        assert code == 200 and resp.get("ok") is True
        assert state.tts_event.wait(timeout=15.0), "Timed out waiting for OpenAI TTS call after /api/chat"
        wait_for_idle(device_url, timeout_s=15.0)
        with state.lock:
            assert len(state.chat_requests) == 1, state.chat_requests
            assert state.chat_requests[0]["auth"] == "Bearer sk-mock-qemu-key"
            assert state.chat_requests[0]["body"]["model"] == "mock-gpt-4o-mini"
            assert len(state.tts_requests) == 1, state.tts_requests
            assert state.tts_requests[0]["body"]["input"] == "Mock reply from OpenAI simulator"
            assert state.tts_requests[0]["body"]["response_format"] == "pcm"
        print("[PASS] 3. End-to-end LLM (/v1/chat/completions) -> TTS (/v1/audio/speech) verified!", flush=True)

        # 4. Trigger direct TTS via /api/speak
        state.tts_event.clear()
        code, resp = http_json(f"{device_url}/api/speak", "POST", {"title": "Alert", "text": "Direct TTS works"})
        assert code == 200 and resp.get("ok") is True
        assert state.tts_event.wait(timeout=15.0), "Timed out waiting for direct TTS call"
        wait_for_idle(device_url, timeout_s=15.0)
        with state.lock:
            assert len(state.tts_requests) == 2
            assert state.tts_requests[1]["body"]["input"] == "Alert. Direct TTS works"
        print("[PASS] 4. Direct OpenAI TTS (/api/speak -> /v1/audio/speech) verified!", flush=True)

        # 5. Test ntfy WebSocket subscription -> OpenAI TTS playback
        if args.test_ntfy:
            state.tts_event.clear()
            code, resp = http_json(f"{device_url}/api/ntfy", "POST", {
                "enabled": True,
                "server_url": f"http://10.0.2.2:{args.mock_port}",
                "topic": "alerts",
                "auth_token": "tk_mock_ntfy",
                "min_priority": 2,
            })
            assert code == 200 and resp.get("ok") is True
            assert state.ws_connected_event.wait(timeout=15.0), "Timed out waiting for ntfy WebSocket connect"
            assert state.tts_event.wait(timeout=15.0), "Timed out waiting for OpenAI TTS triggered by ntfy message"
            wait_for_idle(device_url, timeout_s=15.0)
            with state.lock:
                assert len(state.ws_connections) >= 1
                assert state.ws_connections[0]["path"] == "/alerts/ws"
                assert state.ws_connections[0]["auth"] == "Bearer tk_mock_ntfy"
                assert state.tts_requests[-1]["body"]["input"] == "Doorbell. Package arrived"
            print("[PASS] 5. ntfy WebSocket (/alerts/ws) -> OpenAI TTS ('Doorbell. Package arrived') verified!", flush=True)

        print("ALL_QEMU_E2E_SIMULATOR_TESTS_PASSED", flush=True)
        return 0
    finally:
        proc.terminate()
        try:
            proc.wait(timeout=5)
        except subprocess.TimeoutExpired:
            proc.kill()
        server.shutdown()


if __name__ == "__main__":
    sys.exit(main())
