"""HTTP front end for the matchbook CLI (standard library only).

GET  /        demo page
GET  /health  liveness check
POST /run     body: orders in the CLI's text format; returns JSON
              {"output": [lines], "errors": [lines], "ms": engine run time}

Every request runs the engine on a new, empty book. Nothing is shared or
stored, so any number of instances can serve requests.
"""
import json
import os
import signal
import subprocess
import threading
import time
from http.server import BaseHTTPRequestHandler, ThreadingHTTPServer
from pathlib import Path

ROOT = Path(__file__).resolve().parent
ENGINE = os.environ.get("MATCHBOOK_BIN", str(ROOT.parent / "build" / "matchbook"))
PAGE = (ROOT / "index.html").read_bytes()

MAX_BODY = 256 * 1024
MAX_ERRORS = 20
RUN_TIMEOUT = 5  # seconds
MAX_ORDERS = "65536"  # resting orders; a 256 KB body can't hold more
SLOTS = threading.BoundedSemaphore(4)  # engine processes at once


class Handler(BaseHTTPRequestHandler):
    timeout = 15  # drop clients that stall mid-request

    def reply(self, status, body, ctype="application/json"):
        if not isinstance(body, bytes):
            body = json.dumps(body).encode()
        self.send_response(status)
        self.send_header("Content-Type", ctype)
        self.send_header("Content-Length", str(len(body)))
        self.send_header("X-Content-Type-Options", "nosniff")
        self.end_headers()
        if self.command != "HEAD":
            self.wfile.write(body)

    def do_GET(self):
        path = self.path.split("?")[0]
        if path == "/":
            self.reply(200, PAGE, "text/html; charset=utf-8")
        elif path == "/health":
            self.reply(200, {"status": "ok"})
        else:
            self.reply(404, {"error": "not found"})

    do_HEAD = do_GET

    def do_POST(self):
        if self.path.split("?")[0] != "/run":
            return self.reply(404, {"error": "not found"})
        length = self.headers.get("Content-Length", "")
        if not (length.isascii() and length.isdigit()):
            return self.reply(411, {"error": "Content-Length required"})
        if len(length) > 9 or int(length) > MAX_BODY:
            return self.reply(413, {"error": f"body over {MAX_BODY} bytes"})
        orders = self.rfile.read(int(length))

        if not SLOTS.acquire(timeout=RUN_TIMEOUT):
            return self.reply(503, {"error": "busy, try again"})
        try:
            start = time.perf_counter()
            run = subprocess.run([ENGINE, "-n", MAX_ORDERS], input=orders,
                                 capture_output=True, timeout=RUN_TIMEOUT)
            ms = (time.perf_counter() - start) * 1000
        except subprocess.TimeoutExpired:
            return self.reply(422, {"error": f"run took over {RUN_TIMEOUT} seconds"})
        finally:
            SLOTS.release()
        if run.returncode != 0:
            self.log_error("engine exited with %d", run.returncode)
            return self.reply(500, {"error": "engine failed"})
        self.reply(200, {
            "output": run.stdout.decode("utf-8", "replace").splitlines(),
            "errors": run.stderr.decode("utf-8", "replace").splitlines()[:MAX_ERRORS],
            "ms": round(ms, 2),
        })


def main():
    if not os.access(ENGINE, os.X_OK):
        raise SystemExit(f"engine not found at {ENGINE}; run `make build/matchbook`")
    server = ThreadingHTTPServer(("0.0.0.0", int(os.environ.get("PORT", "8080"))), Handler)
    # As PID 1 in a container, SIGTERM is ignored unless handled. shutdown()
    # must run off the serving thread. server_close() waits for open requests.
    server.daemon_threads = False
    signal.signal(signal.SIGTERM, lambda *_: threading.Thread(target=server.shutdown).start())
    print(f"listening on port {server.server_port}", flush=True)
    try:
        server.serve_forever()
    except KeyboardInterrupt:
        pass
    server.server_close()


if __name__ == "__main__":
    main()
