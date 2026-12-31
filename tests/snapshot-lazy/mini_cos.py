#!/usr/bin/env python3
"""Minimal local S3/COS-compatible HTTP Range server for VMIA lazy-restore tests.

Zero external dependencies (Python 3 stdlib only). Supports:
  - PUT /<key>               upload/overwrite object (ETag = quoted SHA-256 prefix)
  - HEAD /<key>              Content-Length, ETag, Accept-Ranges: bytes
  - GET /<key>               full object or RFC 9110 Range: bytes=START-END (206)
                             enforces If-Match: <etag> -> 412 Precondition Failed
  - GET /_stats              JSON telemetry (requests, range_requests, bytes_served, 412s, retries)
  - POST /_fault?fail_next=N inject N transient 503 responses on subsequent GETs
"""

import argparse
import hashlib
import http.server
import json
import socketserver
import sys
import threading
import time
import urllib.parse


class MiniCosStore:
    def __init__(self):
        self.lock = threading.Lock()
        self.objects = {}  # key -> (bytes, etag)
        self.fail_next = 0
        self.stats = {
            "put_requests": 0,
            "head_requests": 0,
            "get_requests": 0,
            "range_requests": 0,
            "bytes_served": 0,
            "precondition_failed": 0,
            "injected_503": 0,
        }

    def put(self, key: str, data: bytes) -> str:
        etag = f'"{hashlib.sha256(data).hexdigest()[:32]}"'
        with self.lock:
            self.objects[key] = (data, etag)
            self.stats["put_requests"] += 1
        return etag

    def get(self, key: str):
        with self.lock:
            return self.objects.get(key)


def make_handler(store: MiniCosStore, delay: float = 0):
    class Handler(http.server.BaseHTTPRequestHandler):
        protocol_version = "HTTP/1.1"

        def log_message(self, fmt, *args):
            # Quiet by default unless --verbose is passed (kept clean for test output).
            pass

        def _send_json(self, code: int, obj: dict):
            body = json.dumps(obj).encode("utf-8")
            self.send_response(code)
            self.send_header("Content-Type", "application/json")
            self.send_header("Content-Length", str(len(body)))
            self.send_header("Connection", "close")
            self.end_headers()
            self.wfile.write(body)

        def _send_empty(self, code: int, extra_headers=None):
            self.send_response(code)
            if extra_headers:
                for k, v in extra_headers.items():
                    self.send_header(k, v)
            self.send_header("Content-Length", "0")
            self.send_header("Connection", "close")
            self.end_headers()

        def end_headers(self):
            self.send_header("Access-Control-Allow-Origin", "*")
            self.send_header("Access-Control-Allow-Methods", "GET, HEAD, PUT, POST, OPTIONS")
            self.send_header("Access-Control-Allow-Headers", "Range, If-Match, Content-Type")
            self.send_header("Access-Control-Expose-Headers", "Content-Range, Content-Length, ETag, Accept-Ranges")
            super().end_headers()

        def do_OPTIONS(self):
            self._send_empty(204)

        def do_PUT(self):
            parsed = urllib.parse.urlsplit(self.path)
            length = int(self.headers.get("Content-Length", "0"))
            data = self.rfile.read(length) if length > 0 else b""
            etag = store.put(parsed.path, data)
            self._send_empty(200, {"ETag": etag})

        def do_POST(self):
            parsed = urllib.parse.urlsplit(self.path)
            if parsed.path == "/_fault":
                qs = urllib.parse.parse_qs(parsed.query)
                n = int(qs.get("fail_next", ["0"])[0])
                with store.lock:
                    store.fail_next = max(0, n)
                self._send_json(200, {"fail_next": n})
                return
            self._send_empty(404)

        def do_HEAD(self):
            parsed = urllib.parse.urlsplit(self.path)
            item = store.get(parsed.path)
            with store.lock:
                store.stats["head_requests"] += 1
            if not item:
                self._send_empty(404)
                return
            data, etag = item
            self.send_response(200)
            self.send_header("Content-Length", str(len(data)))
            self.send_header("ETag", etag)
            self.send_header("Accept-Ranges", "bytes")
            self.send_header("Connection", "close")
            self.end_headers()

        def do_GET(self):
            parsed = urllib.parse.urlsplit(self.path)
            if parsed.path == "/_stats":
                with store.lock:
                    snap = dict(store.stats)
                self._send_json(200, snap)
                return

            with store.lock:
                store.stats["get_requests"] += 1
                if store.fail_next > 0:
                    store.fail_next -= 1
                    store.stats["injected_503"] += 1
                    inject = True
                else:
                    inject = False
            if inject:
                self._send_empty(503)
                return

            item = store.get(parsed.path)
            if not item:
                self._send_empty(404)
                return
            data, etag = item

            if_match = self.headers.get("If-Match")
            if if_match is not None and if_match.strip() != etag:
                with store.lock:
                    store.stats["precondition_failed"] += 1
                self._send_empty(412, {"ETag": etag})
                return

            rng = self.headers.get("Range")
            if rng:
                if not rng.startswith("bytes="):
                    self._send_empty(416)
                    return
                spec = rng[6:].split(",", 1)[0].strip()
                parts = spec.split("-", 1)
                if len(parts) != 2 or not parts[0]:
                    self._send_empty(416)
                    return
                start = int(parts[0])
                end = int(parts[1]) if parts[1] else len(data) - 1
                if start < 0 or end < start or end >= len(data):
                    self._send_empty(416, {"Content-Range": f"bytes */{len(data)}"})
                    return
                chunk = data[start : end + 1]
                time.sleep(delay)
                with store.lock:
                    store.stats["range_requests"] += 1
                    store.stats["bytes_served"] += len(chunk)
                self.send_response(206)
                self.send_header("Content-Range", f"bytes {start}-{end}/{len(data)}")
                self.send_header("Content-Length", str(len(chunk)))
                self.send_header("ETag", etag)
                self.send_header("Accept-Ranges", "bytes")
                conn = "keep-alive" if self.headers.get("Connection", "").lower() == "keep-alive" else "close"
                self.send_header("Connection", conn)
                self.end_headers()
                self.wfile.write(chunk)
                return

            with store.lock:
                store.stats["bytes_served"] += len(data)
            self.send_response(200)
            self.send_header("Content-Length", str(len(data)))
            self.send_header("ETag", etag)
            self.send_header("Accept-Ranges", "bytes")
            self.send_header("Connection", "close")
            self.end_headers()
            self.wfile.write(data)

    return Handler


def main():
    ap = argparse.ArgumentParser(description="Mini local COS/S3 HTTP Range server")
    ap.add_argument("--host", default="127.0.0.1")
    ap.add_argument("--port", type=int, default=0)
    ap.add_argument("--seed", nargs=2, metavar=("KEY", "FILE"), action="append", default=[])
    ap.add_argument("--delay", type=float, default=0, help="seconds that each range is waited for")
    args = ap.parse_args()

    store = MiniCosStore()
    for key, path in args.seed:
        with open(path, "rb") as f:
            store.put(key, f.read())

    server_cls = getattr(http.server, "ThreadingHTTPServer", None)
    if server_cls is None:
        class _ThreadingHTTPServer(socketserver.ThreadingMixIn, http.server.HTTPServer):
            daemon_threads = True
        server_cls = _ThreadingHTTPServer
    server = server_cls((args.host, args.port), make_handler(store, args.delay))
    port = server.server_address[1]
    print(f"READY http://{args.host}:{port}", flush=True)
    try:
        server.serve_forever()
    except KeyboardInterrupt:
        pass
    finally:
        server.server_close()


if __name__ == "__main__":
    main()
