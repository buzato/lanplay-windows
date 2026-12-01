"""LANPlay crash/log receiver (runs on Coolify).

POST /v1/log            body: the log text (<= 2 MB), header Authorization: Bearer $UPLOAD_TOKEN
                        query: kind=crash|manual, build=<n>
GET  /v1/logs           list (newest first), header Authorization: Bearer $READ_TOKEN
GET  /v1/logs/<name>    one log, same header
GET  /health            "ok"

Logs are stored in $DATA_DIR (a persistent volume); only the newest 500 are kept. A short summary
of each upload is printed, so it also shows in the container logs.
"""
import hmac
import json
import os
import re
import socket
import time
from collections import defaultdict, deque
from http.server import BaseHTTPRequestHandler, ThreadingHTTPServer

DATA = os.environ.get("DATA_DIR", "/data")
UPLOAD = os.environ.get("UPLOAD_TOKEN", "")
READ = os.environ.get("READ_TOKEN", "")
MAX_BYTES = 2 * 1024 * 1024
KEEP = 500
PER_HOUR = 30      # per client
ALL_PER_HOUR = 300 # everyone together: the upload token ships inside the public app
os.makedirs(DATA, exist_ok=True)
recent = defaultdict(deque)
everyone = deque()


def authorized(header, token):
    return bool(token) and hmac.compare_digest(header or "", "Bearer " + token)


class Handler(BaseHTTPRequestHandler):
    server_version = "lanplay-logs"

    def reply(self, code, body, kind="text/plain; charset=utf-8"):
        data = body.encode() if isinstance(body, str) else body
        self.send_response(code)
        self.send_header("Content-Type", kind)
        self.send_header("Content-Length", str(len(data)))
        self.end_headers()
        self.wfile.write(data)

    def client(self):
        # The proxy (Traefik) appends the address it saw: the last entry; the first ones are whatever
        # the client sent.
        return (self.headers.get("X-Forwarded-For") or self.client_address[0]).split(",")[-1].strip()

    def do_GET(self):
        if self.path == "/health":
            return self.reply(200, "ok")
        if not authorized(self.headers.get("Authorization"), READ):
            return self.reply(401, "não autorizado")
        if self.path == "/v1/logs":
            names = sorted(os.listdir(DATA), reverse=True)
            items = [{"name": n, "bytes": os.path.getsize(os.path.join(DATA, n))} for n in names]
            return self.reply(200, json.dumps(items, ensure_ascii=False), "application/json")
        m = re.fullmatch(r"/v1/logs/([\w.-]+)", self.path)
        if m and os.path.isfile(os.path.join(DATA, m.group(1))):
            with open(os.path.join(DATA, m.group(1)), "rb") as f:
                return self.reply(200, f.read())
        return self.reply(404, "não encontrado")

    def do_POST(self):
        path, _, query = self.path.partition("?")
        if path != "/v1/log":
            return self.reply(404, "não encontrado")
        if not authorized(self.headers.get("Authorization"), UPLOAD):
            return self.reply(401, "não autorizado")
        who, now = self.client(), time.time()
        hits = recent[who]
        while hits and now - hits[0] > 3600:
            hits.popleft()
        while everyone and now - everyone[0] > 3600:
            everyone.popleft()
        if len(hits) >= PER_HOUR or len(everyone) >= ALL_PER_HOUR:
            return self.reply(429, "muitos envios")
        size = int(self.headers.get("Content-Length") or 0)
        if size <= 0 or size > MAX_BYTES:
            return self.reply(413, "tamanho inválido")
        body = self.rfile.read(size)
        hits.append(now)
        everyone.append(now)
        params = dict(p.split("=", 1) for p in query.split("&") if "=" in p)
        kind = re.sub(r"\W", "", params.get("kind", "manual"))[:16] or "manual"
        build = re.sub(r"\D", "", params.get("build", ""))[:6] or "0"
        name = time.strftime("%Y%m%d-%H%M%S", time.gmtime(now)) + f"-b{build}-{kind}-{int(now * 1000) % 1000:03d}.log"
        with open(os.path.join(DATA, name), "wb") as f:
            f.write(body)
        for old in sorted(os.listdir(DATA))[:-KEEP]:
            os.remove(os.path.join(DATA, old))
        crash = b"LANPlay travou" in body
        print(f"log recebido: {name} ({len(body)} bytes){' CRASH' if crash else ''}", flush=True)
        return self.reply(200, name)

    def log_message(self, fmt, *args):
        pass  # no access log: uploads are summarized above


class DualStack(ThreadingHTTPServer):
    """IPv6 and IPv4 on one socket (the healthcheck's "localhost" is ::1 on Alpine)."""
    address_family = socket.AF_INET6

    def server_bind(self):
        self.socket.setsockopt(socket.IPPROTO_IPV6, socket.IPV6_V6ONLY, 0)
        super().server_bind()


if __name__ == "__main__":
    DualStack(("::", 8080), Handler).serve_forever()
