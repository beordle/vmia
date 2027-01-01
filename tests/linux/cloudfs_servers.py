#!/usr/bin/env python3
"""A metadata proxy and an S3 server for cloudfs's tests (runtime/refactor/63-cloudfs.md, section 8).

Usage: cloudfs_servers.py DIR

Listens on a port of 127.0.0.1 that the host chooses, writes it to DIR/port, and logs each request to
DIR/requests. The metadata proxy is at /meta, the bucket at /bucket. Everything is in memory, but for
the objects, which are files of DIR/objects.

It holds clients to the protocol: a request that is not signed right, or has no token, is refused. While
DIR/down exists every answer is a 503, and while DIR/no-objects does every one of the bucket; while DIR/lossy exists some requests are carried out and never
answered, and some connections are closed after an answer without a word of it. DIR/latency, when it
exists, is how many milliseconds an answer takes. While DIR/elsewhere exists the sessions' objects are in
another store, and a commit's is not looked for here.
"""

import datetime
import hashlib
import hmac
import http.server
import json
import os
import random
import re
import sys
import threading
import time
import urllib.parse

ACCESS, SECRET, TOKEN, SESSION_TOKEN, REGION = "AKTEST", "secret/of+tests", "metadata-token", "session-token", "test-1"
PAGE = 3  # names in one listing: every client meets more than one

root = sys.argv[1]
lock = threading.Lock()
sessions = {}


class Refused(Exception):
    def __init__(self, status, error):
        self.status, self.error = status, error


def metadata(method, path, query, body):
    """The engine: one lock for all sessions, which a real one need not have."""
    match = re.fullmatch(r"/sessions/([A-Za-z0-9._-]+)/(open|commits|versions/(\d+)/packs)", path)
    if not match:
        raise Refused(404, "no_such_path")
    name, action, version = match.groups()
    new = {"term": 0, "version": 0, "committed_term": 0, "log_position": 0, "packs": [], "last": None}
    session = sessions.setdefault(name, new)
    if action == "open" and method == "POST":
        session["term"] += 1
        answer = {key: str(session[key]) for key in ("term", "version", "committed_term", "log_position")}
        return dict(answer, pack_count=len(session["packs"]))
    if action == "commits" and method == "POST":
        asked = json.loads(body)
        assert all(isinstance(asked[key], str) for key in ("term", "base_version", "commit", "log_position"))
        if asked["commit"] != session["last"]:
            if int(asked["term"]) != session["term"]:
                raise Refused(409, "stale_term")
            if int(asked["base_version"]) != session["version"]:
                raise Refused(409, "stale_version")
            if not os.path.exists(os.path.join(root, "elsewhere")):
                size = os.path.getsize(object_path("brains/%s/%016x" % (name, int(asked["added"]["id"]))))
                assert size == int(asked["added"]["size"]), "a commit names an object that is not there whole"
            packs = [pack for pack in session["packs"] if pack["id"] not in asked["removed"]]
            session.update(packs=packs + [asked["added"]], version=session["version"] + 1, last=asked["commit"])
            session.update(committed_term=session["term"], log_position=int(asked["log_position"]))
        return {"version": session["version"]}
    if version and method == "GET":
        if int(version) != session["version"]:
            raise Refused(409, "stale_version")
        first = int(query["first"])
        return {"packs": session["packs"][first : first + int(query["count"])]}
    raise Refused(405, "no_such_method")


def object_path(key):
    return os.path.join(root, "objects", key.replace("/", "%"))


def signature(method, path, query, headers, names, payload):
    canonical = "\n".join(
        [method, path, query]
        + ["%s:%s" % (name, headers[name].strip()) for name in names]
        + ["", ";".join(names), payload]
    )
    stamp = headers["x-amz-date"]
    scope = "%s/%s/s3/aws4_request" % (stamp[:8], REGION)
    text = "\n".join(["AWS4-HMAC-SHA256", stamp, scope, hashlib.sha256(canonical.encode()).hexdigest()])
    key = ("AWS4" + SECRET).encode()
    for part in scope.split("/") + [text]:
        key = hmac.new(key, part.encode(), hashlib.sha256).digest()
    return scope, key.hex()


def check_signature(method, path, query, headers, body):
    names = ["host", "x-amz-content-sha256", "x-amz-date", "x-amz-security-token"]
    payload = headers.get("x-amz-content-sha256", "")
    if headers.get("x-amz-security-token") != SESSION_TOKEN:
        raise Refused(403, "InvalidToken")
    if payload != hashlib.sha256(body).hexdigest():
        raise Refused(400, "XAmzContentSHA256Mismatch")
    scope, wanted = signature(method, path, query, headers, names, payload)
    given = "AWS4-HMAC-SHA256 Credential=%s/%s, SignedHeaders=%s, Signature=%s" % (ACCESS, scope, ";".join(names), wanted)
    if headers.get("Authorization") != given:
        raise Refused(403, "SignatureDoesNotMatch")
    now = datetime.datetime.now(datetime.timezone.utc).replace(tzinfo=None)
    if abs((now - datetime.datetime.strptime(headers["x-amz-date"], "%Y%m%dT%H%M%SZ")).total_seconds()) > 900:
        raise Refused(403, "RequestTimeTooSkewed")


def objects(method, key, query, headers, body):
    """A status, header fields and a body."""
    if method == "GET" and not key:
        names = sorted(name.replace("%", "/") for name in os.listdir(os.path.join(root, "objects")))
        names = [name for name in names if name.startswith(query["prefix"]) and name > query["marker"]]
        contents = "".join("<Contents><Key>%s</Key><Size>1</Size></Contents>" % name for name in names[:PAGE])
        more = "true" if len(names) > PAGE else "false"
        text = "<ListBucketResult><IsTruncated>%s</IsTruncated>%s</ListBucketResult>" % (more, contents)
        return 200, {}, text.encode()
    path = object_path(key)
    if method == "PUT":
        with open(path + "~", "wb") as file:
            file.write(body)
        os.rename(path + "~", path)
        return 200, {}, b""
    if method == "DELETE":
        if os.path.exists(path):
            os.unlink(path)
        return 204, {}, b""
    if not os.path.exists(path):
        raise Refused(404, "NoSuchKey")
    first, last = map(int, re.fullmatch(r"bytes=(\d+)-(\d+)", headers["Range"]).groups())
    with open(path, "rb") as file:
        file.seek(first)
        part = file.read(last - first + 1)
    whole = os.path.getsize(path)
    return 206, {"Content-Range": "bytes %d-%d/%d" % (first, first + len(part) - 1, whole)}, part


class Handler(http.server.BaseHTTPRequestHandler):
    protocol_version = "HTTP/1.1"
    timeout = 2  # a connection that rests this long is closed, as servers do
    disable_nagle_algorithm = True  # the head of an answer and its body are two writes

    def log_message(self, *arguments):
        pass

    def serve(self):
        length = int(self.headers.get("Content-Length", 0))
        try:
            body = self.rfile.read(length)
        except ConnectionResetError:
            body = b""
        if len(body) < length:  # the instance was killed while it sent this, which is no request then
            self.close_connection = True
            return
        path, _, query = self.path.partition("?")
        values = dict(urllib.parse.parse_qsl(query, keep_blank_values=True))
        fields, lossy = {}, os.path.exists(os.path.join(root, "lossy"))
        try:
            if os.path.exists(os.path.join(root, "down")):
                raise Refused(503, "SlowDown")
            if path.startswith("/meta/"):
                if self.headers.get("Authorization") != "Bearer " + TOKEN:
                    raise Refused(401, "no_token")
                with lock:
                    answer = metadata(self.command, path[5:], values, body)
                status, text = 200, json.dumps(answer).encode()
            else:
                if os.path.exists(os.path.join(root, "no-objects")):
                    raise Refused(503, "SlowDown")
                check_signature(self.command, path, query, self.headers, body)
                status, fields, text = objects(self.command, path[len("/bucket/") :], values, self.headers, body)
        except Refused as refused:
            status = refused.status
            text = json.dumps({"error": refused.error}).encode()
            if not path.startswith("/meta/"):
                text = b"<Error><Code>%s</Code></Error>" % refused.error.encode()
        if os.path.exists(os.path.join(root, "latency")):
            with open(os.path.join(root, "latency")) as file:
                time.sleep(int(file.read()) / 1000)
        lost = lossy and random.random() < 0.2
        with open(os.path.join(root, "requests"), "a") as log:
            log.write("%s %s %d %d%s\n" % (self.command, self.path, status, len(body) or len(text), " lost" if lost else ""))
        self.close_connection = lost or (lossy and random.random() < 0.2)
        if lost:
            return
        self.send_response(status)
        for name, value in fields.items():
            self.send_header(name, value)
        if status != 204:
            self.send_header("Content-Length", str(len(text)))
        self.end_headers()
        if status != 204:
            self.wfile.write(text)

    do_GET = do_PUT = do_POST = do_DELETE = serve


class Server(http.server.ThreadingHTTPServer):
    def handle_error(self, request, client_address):
        if not isinstance(sys.exc_info()[1], ConnectionError):  # a client that was killed
            super().handle_error(request, client_address)


os.makedirs(os.path.join(root, "objects"), exist_ok=True)
server = Server(("127.0.0.1", 0), Handler)
with open(os.path.join(root, "port~"), "w") as file:
    file.write(str(server.server_port))
os.rename(os.path.join(root, "port~"), os.path.join(root, "port"))
server.serve_forever()
