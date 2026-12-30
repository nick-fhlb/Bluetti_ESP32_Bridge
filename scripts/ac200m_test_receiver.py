"""Loopback receiver for the AC200M HTTPS integration test."""

import argparse
import base64
from datetime import datetime, timezone
import hmac
from http.server import BaseHTTPRequestHandler, ThreadingHTTPServer
import json
from pathlib import Path
from threading import Lock


INGEST = "/api/v1/telemetry"
LATEST = f"{INGEST}/latest"
FIELDS = {
    "uptime_ms": 2**32 - 1,
    "soc_pct": 100,
    "ac_input_w": 65535,
    "dc_input_w": 65535,
    "ac_output_w": 65535,
    "dc_output_w": 65535,
    "pack_centivolts": 65535,
}
FLAGS = ("ac_on", "dc_on")

DASHBOARD = """<!doctype html>
<html lang="uk">
<meta charset="utf-8">
<meta name="viewport" content="width=device-width, initial-scale=1">
<title>BLUETTI AC200M</title>
<style>
body{background:#101723;color:#eff4fa;font:17px system-ui,sans-serif;margin:0}
main{max-width:520px;margin:auto;padding:28px 20px}
h1{margin:0 0 24px;font-size:26px}
section,dl{background:#192437;border-radius:16px;padding:18px 20px;margin:0 0 16px}
strong{font-size:48px;display:block;color:#88e4be;font-variant-numeric:tabular-nums}
dt,small{color:#b6c5d8} dd{margin:0;font-variant-numeric:tabular-nums}
dl{display:grid;grid-template-columns:1fr auto;gap:12px}
[hidden]{display:none}
</style>
<main>
  <h1>BLUETTI AC200M</h1>
  <section>
    <small>Заряд батареї</small>
    <strong id="soc">—</strong>
    <small id="status" role="status">Очікуємо телеметрію…</small>
  </section>
  <dl id="metrics" hidden>
    <dt>Напруга батареї</dt><dd id="voltage"></dd>
    <dt>Вхід AC / DC</dt><dd id="input"></dd>
    <dt>Вихід AC / DC</dt><dd id="output"></dd>
    <dt>Стан виходів AC / DC</dt><dd id="switches"></dd>
  </dl>
</main>
<script src="/dashboard.js" defer></script>
</html>
"""

SCRIPT = """
const display = (id, text) => { document.getElementById(id).textContent = text; };
const state = on => on ? "Увімкнено" : "Вимкнено";
async function refresh() {
  try {
    const response = await fetch("/api/v1/telemetry/latest", {cache: "no-store"});
    if (response.status === 204) {
      display("status", "Очікуємо телеметрію…");
      return;
    }
    if (!response.ok) throw new Error("Network response failed");
    const sample = await response.json();
    const received = new Date(sample.received_at);
    const stale = Date.now() - received.getTime() > 60000;
    display("soc", sample.soc_pct + "%");
    display("voltage", (sample.pack_centivolts / 100).toLocaleString("uk", {
      minimumFractionDigits: 2}) + " В");
    display("input", sample.ac_input_w + " / " + sample.dc_input_w + " Вт");
    display("output", sample.ac_output_w + " / " + sample.dc_output_w + " Вт");
    display("switches", state(sample.ac_on) + " / " + state(sample.dc_on));
    display("status", (stale ? "Дані застаріли · " : "Оновлено о ") +
      received.toLocaleTimeString("uk"));
    document.getElementById("metrics").hidden = false;
  } catch {
    display("status", "Зв’язок із сервером втрачено");
  } finally {
    setTimeout(refresh, 15000);
  }
}
refresh();
"""


class Receiver(ThreadingHTTPServer):
    def __init__(self, port, secrets):
        self.write_auth = f"Bearer {secrets['write_token']}".encode()
        read_key = base64.b64encode(f"viewer:{secrets['viewer_password']}".encode())
        self.read_auth = b"Basic " + read_key
        self.latest = None
        self.lock = Lock()
        super().__init__(("127.0.0.1", port), Handler)


class Handler(BaseHTTPRequestHandler):
    def setup(self):
        self.request.settimeout(5)
        super().setup()

    def log_message(self, *_):
        pass

    def authenticated(self, expected):
        return hmac.compare_digest(self.headers.get("Authorization", "").encode(), expected)

    def respond(self, status, data=b"", content_type="application/json", challenge=False):
        self.send_response(status)
        self.send_header("Content-Type", content_type)
        self.send_header("Content-Length", str(len(data)))
        self.send_header("Cache-Control", "no-store")
        self.send_header("Connection", "close")
        self.send_header("X-Content-Type-Options", "nosniff")
        self.send_header("Referrer-Policy", "no-referrer")
        self.send_header("Content-Security-Policy",
                         "default-src 'self'; style-src 'unsafe-inline'; frame-ancestors 'none'")
        if challenge:
            self.send_header("WWW-Authenticate", 'Basic realm="BLUETTI AC200M"')
        self.end_headers()
        if data:
            self.wfile.write(data)

    def do_GET(self):
        if self.path not in ("/", "/dashboard.js", LATEST):
            self.respond(404)
            return
        if not self.authenticated(self.server.read_auth):
            self.respond(401, challenge=True)
            return
        if self.path == "/":
            self.respond(200, DASHBOARD.encode(), "text/html; charset=utf-8")
        elif self.path == "/dashboard.js":
            self.respond(200, SCRIPT.encode(), "text/javascript; charset=utf-8")
        else:
            with self.server.lock:
                latest = self.server.latest
            if latest is None:
                self.respond(204)
            else:
                self.respond(200, json.dumps(latest).encode())

    def do_HEAD(self):
        if self.path != INGEST:
            self.respond(404)
        elif not self.authenticated(self.server.write_auth):
            self.respond(401)
        else:
            print("Authenticated HTTPS connectivity check", flush=True)
            self.respond(204)

    def do_POST(self):
        if self.path != INGEST:
            self.respond(404)
            return
        if not self.authenticated(self.server.write_auth):
            self.respond(401)
            return
        try:
            length = int(self.headers.get("Content-Length", "0"))
            if not 0 < length <= 1024 or self.headers.get_content_type() != "application/json":
                raise ValueError()
            payload = json.loads(self.rfile.read(length))
            if (not isinstance(payload, dict) or set(payload) != FIELDS.keys() | set(FLAGS)
                or any(type(payload[key]) is not int or not 0 <= payload[key] <= limit
                       for key, limit in FIELDS.items())
                or any(type(payload[key]) is not bool for key in FLAGS)):
                raise ValueError()
        except (ValueError, TimeoutError):
            self.respond(400)
            return

        payload["received_at"] = datetime.now(timezone.utc).isoformat()
        with self.server.lock:
            self.server.latest = payload
        print(json.dumps(payload, separators=(",", ":")), flush=True)
        self.respond(202)


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--port", type=int, default=8765)
    parser.add_argument("--secrets", required=True, type=Path)
    args = parser.parse_args()
    with args.secrets.open(encoding="utf-8") as file:
        secrets = json.load(file)
    if any(len(secrets[key]) < 16 for key in ("write_token", "viewer_password")):
        parser.error("Use separate high-entropy write and viewer credentials")
    if secrets["write_token"] == secrets["viewer_password"]:
        parser.error("Write and viewer credentials must differ")
    with Receiver(args.port, secrets) as server:
        print(f"Listening on 127.0.0.1:{server.server_port}", flush=True)
        server.serve_forever()


if __name__ == "__main__":
    main()
