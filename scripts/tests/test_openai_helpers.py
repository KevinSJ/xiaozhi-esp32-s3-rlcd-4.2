import os
import subprocess
import tempfile
import unittest
from pathlib import Path

REPO_ROOT = Path(__file__).resolve().parents[2]


class OpenAiHelpersTests(unittest.TestCase):
    def test_helpers_compile_and_pass(self):
        # Find cJSON headers/sources or provide a minimal host build using system/bundled cJSON.
        # Check if libcjson-dev is installed; if not, test pure non-cJSON helpers or compile with mock.
        cpp_src = r'''
#include <cassert>
#include <cstdint>
#include <cstring>
#include <iostream>
#include <string>
#include <vector>

#include "openai_helpers.h"

int main() {
    // 1. URL normalization & endpoint joining
    assert(openai::NormalizeBaseUrl("  https://api.openai.com/v1///  ") == "https://api.openai.com/v1");
    assert(openai::BuildEndpointUrl("https://api.openai.com/v1/", "/chat/completions") ==
           "https://api.openai.com/v1/chat/completions");
    assert(openai::BuildEndpointUrl("http://192.168.1.10:11434/v1", "audio/speech") ==
           "http://192.168.1.10:11434/v1/audio/speech");
    assert(openai::BuildEndpointUrl("", "/audio/speech").empty());

    // 2. WAV header validation (16kHz, 16-bit mono, 32000 bytes = 1 second)
    auto hdr = openai::BuildWavHeader(32000, 16000, 1, 16);
    assert(hdr.size() == 44);
    assert(std::memcmp(hdr.data(), "RIFF", 4) == 0);
    assert(std::memcmp(hdr.data() + 8, "WAVEfmt ", 8) == 0);
    assert(std::memcmp(hdr.data() + 36, "data", 4) == 0);
    uint32_t data_len = hdr[40] | (hdr[41] << 8) | (hdr[42] << 16) | (hdr[43] << 24);
    assert(data_len == 32000);
    uint32_t chunk_len = hdr[4] | (hdr[5] << 8) | (hdr[6] << 16) | (hdr[7] << 24);
    assert(chunk_len == 32036);

    // 3. TTS format sanitization
    assert(openai::SanitizeTtsFormat("PCM") == "pcm");
    assert(openai::SanitizeTtsFormat("opus") == "opus");
    assert(openai::SanitizeTtsFormat("Mp3") == "mp3");
    assert(openai::SanitizeTtsFormat("flac") == "pcm");

    // 4. Chat request JSON serialization
    std::vector<openai::ChatMessage> hist = {{"user", "hi"}, {"assistant", "hello"}};
    std::string chat_req = openai::BuildChatRequestJson("gpt-4o-mini", "Be concise.", hist, "time?");
    assert(chat_req.find("\"model\":\"gpt-4o-mini\"") != std::string::npos);
    assert(chat_req.find("\"role\":\"system\"") != std::string::npos);
    assert(chat_req.find("\"content\":\"time?\"") != std::string::npos);

    // 5. TTS request JSON serialization
    std::string tts_req = openai::BuildTtsRequestJson("tts-1", "Hello world", "alloy", "pcm");
    assert(tts_req.find("\"model\":\"tts-1\"") != std::string::npos);
    assert(tts_req.find("\"voice\":\"alloy\"") != std::string::npos);
    assert(tts_req.find("\"response_format\":\"pcm\"") != std::string::npos);

    // 6. STT response parsing
    std::string text, err;
    assert(openai::ParseTranscriptionResponse("{\"text\":\"hello there\"}", text, err));
    assert(text == "hello there");
    assert(!openai::ParseTranscriptionResponse("{\"error\":{\"message\":\"bad key\"}}", text, err));
    assert(err == "bad key");

    // 7. Chat completion response parsing
    std::string reply;
    assert(openai::ParseChatCompletionResponse(
        "{\"choices\":[{\"message\":{\"role\":\"assistant\",\"content\":\"It is noon.\"}}]}",
        reply, err));
    assert(reply == "It is noon.");
    assert(!openai::ParseChatCompletionResponse("{\"choices\":[]}", reply, err));

    std::cout << "ALL_OPENAI_HELPER_TESTS_PASSED\n";
    return 0;
}
'''
        with tempfile.TemporaryDirectory() as tmp:
            src_path = Path(tmp) / "test_openai_helpers.cc"
            bin_path = Path(tmp) / "test_openai_helpers"
            src_path.write_text(cpp_src, encoding="utf-8")

            # Locate cJSON on host or skip only if unavailable
            cjson_include = None
            cjson_lib = None
            for inc in ["/usr/include/cjson", "/usr/include"]:
                if (Path(inc) / "cJSON.h").exists():
                    cjson_include = inc
                    cjson_lib = "-lcjson"
                    break

            if cjson_include is None:
                self.skipTest("libcjson-dev not installed on host")

            cmd = [
                "c++", "-std=c++17", "-Wall", "-Wextra", "-Werror",
                "-I", str(REPO_ROOT / "main" / "openai"),
                "-I", cjson_include,
                str(src_path), "-o", str(bin_path), cjson_lib,
            ]
            res = subprocess.run(cmd, capture_output=True, text=True)
            self.assertEqual(res.returncode, 0, msg=res.stdout + res.stderr)

            run = subprocess.run([str(bin_path)], capture_output=True, text=True)
            self.assertEqual(run.returncode, 0, msg=run.stdout + run.stderr)
            self.assertIn("ALL_OPENAI_HELPER_TESTS_PASSED", run.stdout)


if __name__ == "__main__":
    unittest.main()
