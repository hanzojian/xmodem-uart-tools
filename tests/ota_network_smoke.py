"""Isolated OTA metadata/download smoke test. Never runs the installer or writes to an install tree.

Usage: python tests/ota_network_smoke.py <path-to-uart-tool-cpp.exe> [qt-bin]
"""
from __future__ import annotations

import hashlib
import http.server
import json
import os
import pathlib
import subprocess
import sys
import tempfile
import threading
import zipfile

EXE = pathlib.Path(sys.argv[1]).resolve()
QT_BIN = pathlib.Path(sys.argv[2]).resolve() if len(sys.argv) > 2 else None
PACKAGE = pathlib.Path(tempfile.gettempdir()) / ("ota-smoke-" + next(tempfile._get_candidate_names()) + ".zip")
with zipfile.ZipFile(PACKAGE, "w", zipfile.ZIP_DEFLATED) as archive:
    archive.writestr("payload.txt", "isolated OTA download fixture\n")
PAYLOAD = PACKAGE.read_bytes()
DIGEST = hashlib.sha256(PAYLOAD).hexdigest()
STATE = {"mode": "good"}

class Handler(http.server.BaseHTTPRequestHandler):
    def log_message(self, *_args):
        pass

    def send(self, status, body, content_type="application/json"):
        self.send_response(status)
        self.send_header("Content-Type", content_type)
        self.send_header("Content-Length", str(len(body)))
        self.end_headers()
        self.wfile.write(body)

    def do_GET(self):
        if self.path == "/repos/test/project/releases/latest":
            port = self.server.server_address[1]
            asset_url = f"http://127.0.0.1:{port}/asset.zip"
            digest = ("0" * 64) if STATE["mode"] == "bad-hash" else DIGEST
            body = json.dumps({
                "tag_name": "v1.0.1", "draft": False, "prerelease": False,
                "body": "local fixture", "assets": [{
                    "name": "uart-tool-cpp-v1.0.1.zip", "state": "uploaded",
                    "size": len(PAYLOAD), "digest": "sha256:" + digest,
                    "browser_download_url": asset_url,
                }],
            }).encode()
            self.send(200, body)
        elif self.path == "/asset.zip":
            if STATE["mode"] == "host-redirect":
                self.send_response(302)
                self.send_header("Location", f"http://localhost:{self.server.server_address[1]}/asset.zip")
                self.send_header("Content-Length", "0")
                self.end_headers()
                return
            if STATE["mode"] == "wrong-size":
                self.send(200, PAYLOAD + b"extra", "application/octet-stream")
            else:
                self.send(200, PAYLOAD, "application/octet-stream")
        else:
            self.send(404, b"not found", "text/plain")

server = http.server.ThreadingHTTPServer(("127.0.0.1", 0), Handler)
thread = threading.Thread(target=server.serve_forever, daemon=True)
thread.start()
origin = f"http://127.0.0.1:{server.server_address[1]}"
env = os.environ.copy()
if QT_BIN:
    env["PATH"] = str(QT_BIN) + os.pathsep + env.get("PATH", "")

def invoke(label, expected, should_exist):
    with tempfile.TemporaryDirectory(prefix="ota-net-smoke-") as temp:
        target = pathlib.Path(temp) / "download.zip"
        result = subprocess.run([
            str(EXE), "--update-download-test", "test/project", origin, str(target), "1.0.0"
        ], env=env, stdout=subprocess.PIPE, stderr=subprocess.STDOUT, text=True, timeout=90)
        good = result.returncode == expected and target.exists() == should_exist
        if should_exist and target.exists():
            good = good and hashlib.sha256(target.read_bytes()).hexdigest() == DIGEST
        print(f"{label}: exit={result.returncode}, file={target.exists()}, PASS={good}")
        if not good:
            print(result.stdout)
            raise SystemExit(1)

try:
    STATE["mode"] = "good"
    invoke("valid metadata + digest", 0, True)
    STATE["mode"] = "bad-hash"
    invoke("digest mismatch rejected", 4, False)
    STATE["mode"] = "wrong-size"
    invoke("excess bytes rejected", 4, False)
    STATE["mode"] = "host-redirect"
    invoke("loopback host change rejected", 4, False)
finally:
    server.shutdown()
    server.server_close()
    thread.join(timeout=2)
    PACKAGE.unlink(missing_ok=True)
