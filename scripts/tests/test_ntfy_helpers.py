import subprocess
import tempfile
import unittest
from pathlib import Path

REPO_ROOT = Path(__file__).resolve().parents[2]


class NtfyHelpersTests(unittest.TestCase):
    def test_ntfy_helpers_compile_and_pass(self):
        cpp_src = r'''
#include <cassert>
#include <iostream>
#include <string>

#include "ntfy_helpers.h"

int main() {
    // 1. WebSocket URL building
    assert(ntfy::BuildWebSocketUrl("https://ntfy.sh", "home-alerts") ==
           "wss://ntfy.sh/home-alerts/ws");
    assert(ntfy::BuildWebSocketUrl("https://ntfy.sh///", "/home-alerts/") ==
           "wss://ntfy.sh/home-alerts/ws");
    assert(ntfy::BuildWebSocketUrl("http://192.168.1.50:8080", "doorbell") ==
           "ws://192.168.1.50:8080/doorbell/ws");
    assert(ntfy::BuildWebSocketUrl("wss://ntfy.example.com", "ops") ==
           "wss://ntfy.example.com/ops/ws");
    assert(ntfy::BuildWebSocketUrl("ntfy.sh", "alerts") ==
           "wss://ntfy.sh/alerts/ws");
    assert(ntfy::BuildWebSocketUrl("", "alerts").empty());
    assert(ntfy::BuildWebSocketUrl("https://ntfy.sh", "").empty());

    // 2. Parsing message event
    ntfy::NtfyMessage msg;
    assert(ntfy::ParseNtfyEventJson(
        "{\"id\":\"abc123\",\"time\":1700000000,\"event\":\"message\",\"topic\":\"home\","
        "\"title\":\"Front Door\",\"message\":\"Motion detected\",\"priority\":4}",
        msg));
    assert(msg.id == "abc123");
    assert(msg.event == "message");
    assert(msg.topic == "home");
    assert(msg.title == "Front Door");
    assert(msg.message == "Motion detected");
    assert(msg.priority == 4);

    // 3. Parsing keepalive / open events (default priority 3)
    assert(ntfy::ParseNtfyEventJson("{\"id\":\"k1\",\"event\":\"keepalive\"}", msg));
    assert(msg.event == "keepalive");
    assert(msg.priority == 3);
    assert(msg.message.empty());

    // 4. Rejecting invalid JSON or missing event
    assert(!ntfy::ParseNtfyEventJson("not json", msg));
    assert(!ntfy::ParseNtfyEventJson("{\"title\":\"no event\"}", msg));

    std::cout << "ALL_NTFY_HELPER_TESTS_PASSED\n";
    return 0;
}
'''
        with tempfile.TemporaryDirectory() as tmp:
            src_path = Path(tmp) / "test_ntfy_helpers.cc"
            bin_path = Path(tmp) / "test_ntfy_helpers"
            src_path.write_text(cpp_src, encoding="utf-8")

            cjson_include = None
            for inc in ["/usr/include/cjson", "/usr/include"]:
                if (Path(inc) / "cJSON.h").exists():
                    cjson_include = inc
                    break
            if cjson_include is None:
                self.skipTest("libcjson-dev not installed on host")

            cmd = [
                "c++", "-std=c++17", "-Wall", "-Wextra", "-Werror",
                "-I", str(REPO_ROOT / "main" / "ntfy"),
                "-I", cjson_include,
                str(src_path), "-o", str(bin_path), "-lcjson",
            ]
            res = subprocess.run(cmd, capture_output=True, text=True)
            self.assertEqual(res.returncode, 0, msg=res.stdout + res.stderr)

            run = subprocess.run([str(bin_path)], capture_output=True, text=True)
            self.assertEqual(run.returncode, 0, msg=run.stdout + run.stderr)
            self.assertIn("ALL_NTFY_HELPER_TESTS_PASSED", run.stdout)


if __name__ == "__main__":
    unittest.main()
