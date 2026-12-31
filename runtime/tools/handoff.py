#!/usr/bin/env python3
"""Single-authority controller for pinned vMIA packs with private writable uppers.

Run on the authority's local disk. Agents speak binary stdio over a trusted,
authenticated channel. They never see the database or choose the next revision.
"""

import argparse
import contextlib
from concurrent.futures import ThreadPoolExecutor
import hashlib
import json
import os
from pathlib import Path
import secrets
import shutil
import sqlite3
import struct
import subprocess
import sys
import tempfile
import time


def require(condition, reason):
    if not condition:
        raise RuntimeError(reason)


def stream_digest(stream):
    h = hashlib.sha256()
    for block in iter(lambda: stream.read(1 << 20), b""):
        h.update(block)
    return h.hexdigest()


def digest(path):
    with path.open("rb") as stream:
        return stream_digest(stream)


def durable(stream, path):
    started = time.monotonic_ns()
    os.fsync(stream.fileno())
    if os.name == "posix":
        directory = os.open(path.parent, os.O_RDONLY)
        try:
            os.fsync(directory)
        finally:
            os.close(directory)
    return started, time.monotonic_ns()


def token():
    return "m" + secrets.token_hex(12)


class Authority:
    """One private directory per workspace. No timeout ever reassigns a lease."""

    def __init__(self, directory, create=False):
        self.directory = directory.absolute()
        if create:
            self.directory.mkdir(mode=0o700)
        path = self.directory / "authority.sqlite"
        require(create or path.is_file(), "no such authority")
        self.db = sqlite3.connect(path, timeout=5, isolation_level=None)
        self.db.row_factory = sqlite3.Row
        self.db.execute("PRAGMA synchronous=FULL")
        if create:
            self.db.executescript("""
                CREATE TABLE head(singleton INTEGER PRIMARY KEY CHECK(singleton=1),
                    revision INTEGER NOT NULL, owner TEXT NOT NULL, pack TEXT NOT NULL,
                    endpoint TEXT NOT NULL, phase TEXT NOT NULL);
                CREATE TABLE receipt(attempt TEXT PRIMARY KEY, base INTEGER NOT NULL,
                    source TEXT NOT NULL, target TEXT NOT NULL UNIQUE, endpoint TEXT NOT NULL,
                    snapshot TEXT NOT NULL, phase TEXT NOT NULL);
                CREATE TABLE retired(owner TEXT PRIMARY KEY, attempt TEXT NOT NULL UNIQUE);
            """)

    @contextlib.contextmanager
    def transaction(self):
        self.db.execute("BEGIN IMMEDIATE")
        try:
            yield
            self.db.commit()
        except BaseException:
            self.db.rollback()
            raise

    def head(self):
        row = self.db.execute("SELECT * FROM head").fetchone()
        require(row, "uninitialized workspace")
        return dict(row)

    def receipt(self, attempt):
        row = self.db.execute("SELECT * FROM receipt WHERE attempt=?", (attempt,)).fetchone()
        require(row, "no such attempt")
        return dict(row)

    def check(self, revision, phase):
        head = self.head()
        require(head["revision"] == revision and head["phase"] == phase, "stale revision or wrong phase")
        return head

    def previous(self, owner):
        row = self.db.execute("SELECT attempt,snapshot FROM receipt WHERE target=? AND phase='granted'",
                              (owner,)).fetchone()
        if row:
            return row["snapshot"], self.directory / (row["attempt"] + ".snap")
        return "-", None

    def reserve(self, revision, attempt, endpoint):
        # Claim the revision before contacting the source. Even a second
        # snapshot request queued on its control channel can delay its exit.
        with self.transaction():
            head = self.check(revision, "active")
            self.db.execute("INSERT INTO receipt VALUES(?,?,?,?,?,?, 'preparing')",
                            (attempt, revision, head["owner"], token(), endpoint, ""))
            self.db.execute("UPDATE head SET phase='preparing'")
        return head

    def bind(self, attempt, snapshot):
        with self.transaction():
            updated = self.db.execute("""UPDATE receipt SET snapshot=?
                WHERE attempt=? AND phase='preparing' AND snapshot=''""", (snapshot, attempt))
            require(updated.rowcount == 1, "cancelled or already bound")
        return self.receipt(attempt)

    def observe_exit(self, owner, status):
        # Only the foreground supervisor that launched this instance witnesses
        # its exit. A control-channel ACK alone can precede a broker's decision
        # reaching every worker. A normal program exit is not a transfer.
        with self.transaction():
            head = self.head()
            if head["owner"] == owner and head["phase"] == "retiring" and status == 0:
                self.db.execute("""INSERT INTO retired SELECT source, attempt FROM receipt
                                   WHERE source=? AND phase='retiring'""", (owner,))
            elif head["owner"] == owner and head["phase"] in ("active", "preparing"):
                # Preparation can outlast the application. Its natural exit must
                # never turn into a live owner when the receiver cancels.
                if head["phase"] == "preparing":
                    self.db.execute("""UPDATE receipt SET phase='cancelled'
                                       WHERE source=? AND base=? AND phase='preparing'""",
                                    (owner, head["revision"]))
                self.db.execute("UPDATE head SET phase='finished'")
        return status

    def retired(self, cut):
        return self.db.execute("SELECT 1 FROM retired WHERE owner=? AND attempt=?",
                               (cut["source"], cut["attempt"])).fetchone() is not None

    def transition(self, attempt, old, new):
        allowed = {("preparing", "cancelled"), ("preparing", "retiring"),
                   ("retiring", "committed")}
        require((old, new) in allowed, "invalid transfer")
        with self.transaction():
            cut = self.receipt(attempt)
            require(cut["phase"] == old, "attempt already decided")
            head = self.check(cut["base"], old)
            require(head["owner"] == cut["source"], "stale lease")
            if new == "retiring":
                require(cut["snapshot"], "unbound snapshot")
            if new == "committed":
                require(self.retired(cut), "source supervisor did not confirm exit")
                self.db.execute("UPDATE head SET revision=revision+1,owner=?,endpoint=?",
                                (cut["target"], cut["endpoint"]))
            phase = "active" if new == "cancelled" else new
            self.db.execute("UPDATE head SET phase=?", (phase,))
            self.db.execute("UPDATE receipt SET phase=? WHERE attempt=?", (new, attempt))

    def grant(self, attempt, instance):
        # A previous READY standby may still be draining after controller loss.
        # Only the winner can publish its physical name and send G.
        with self.transaction():
            cut = self.receipt(attempt)
            require(cut["phase"] == "committed", "no unspent committed grant")
            head = self.check(cut["base"] + 1, "committed")
            require(head["owner"] == cut["target"] and head["endpoint"] == cut["endpoint"], "stale lease")
            self.db.execute("UPDATE receipt SET target=?, phase='granted' WHERE attempt=?", (instance, attempt))
            self.db.execute("UPDATE head SET owner=?, phase='active'", (instance,))


@contextlib.contextmanager
def child(argv):
    proc = subprocess.Popen(argv, stdin=subprocess.PIPE, stdout=subprocess.PIPE)
    try:
        yield proc
    finally:
        with contextlib.suppress(BrokenPipeError):
            proc.stdin.close()  # before commit EOF resumes the source and discards the target
        try:
            proc.wait(timeout=10)
        except subprocess.TimeoutExpired:
            proc.kill()
            proc.wait()
        proc.stdout.close()


def send(stream, data):
    stream.write(data)
    stream.flush()


def expect(stream, expected):
    require(stream.readline(128) == expected, "peer did not confirm " + expected.decode().strip())


def copy_cut(source, dest, length, checksum=None):
    require(0 < length < 1 << 63, "invalid length")
    while length:
        block = source.read(min(length, 1 << 20))
        require(block, "short snapshot")
        dest.write(block)
        if checksum is not None:
            checksum.update(block)
        length -= len(block)


# Only the source and the authority share the last granted cut. Keep offsets,
# never snapshot contents, in the index and plan. Unindexed bytes stay literal.
# Keep neighboring headers, page data and small seeks in the same read window.
# The default Windows file buffer is smaller than a typical 64 KiB run.
WINDOW = 1 << 20
MAX_RUNS = 65536
TOTAL = struct.Struct("<Q")
SPAN = struct.Struct("<QQ")  # base offset plus one (zero for literal), length
# The stream (core/snapshot/snapshot.h, pool.h).
MAGIC = struct.pack("<8sII", b"VMIASNAP", 3, 0)
END, PAGES, MEMBER, POOL = 0, 4, 16, 35
PACKED = 1 << 8       # section flag: stored compressed
GROUP_RAW, GROUP_SAME = 0, 3  # a group's codec: as it is, or an earlier group's bytes


def stored_runs(stream, checksum=None):
    """Yield (key, offset, bytes, first page's place in them or None when they are compressed).

    The key finds a run in the other cut: pages stored as they are by their address, and what is
    compressed, or in the pool, by its content, since a group has no address and moves when one
    before it appears or goes. It only locates a candidate. Compare every byte.
    """
    # On the current cut, read forward exactly once, hashing metadata and
    # unrecognized records too.
    size = stream.seek(0, os.SEEK_END)
    stream.seek(0)
    cursor = 0

    def read_at(pos, length):
        nonlocal cursor
        if checksum is None:
            stream.seek(pos)
            return stream.read(length)
        require(pos >= cursor, "overlapping snapshot records")
        while cursor < pos:
            block = stream.read(min(WINDOW, pos - cursor))
            require(block, "short snapshot")
            checksum.update(block)
            cursor += len(block)
        data = stream.read(length)
        require(len(data) == length, "short snapshot record")
        checksum.update(data)
        cursor += length
        return data

    def pool(pos, end):
        # A word for each group, its stored length and codec, then the stored groups.
        if pos + 8 > end:
            return
        _, count = struct.unpack("<II", read_at(pos, 8))
        words = pos + 8
        pos = words + 4 * count
        if pos > end:
            return
        index = b"".join(read_at(at, min(WINDOW, pos - at)) for at in range(words, pos, WINDOW))
        for word, in struct.iter_unpack("<I", index):
            codec, length = word >> 30, word & (1 << 30) - 1
            if codec == GROUP_SAME:
                continue
            if length > end - pos:
                return
            if 64 < length <= WINDOW:
                body = read_at(pos, length)
                yield (POOL, hash(body), length), pos, body, 0 if codec == GROUP_RAW else None
            pos += length

    def walk(pos, end, depth, member):
        if depth > 1 or pos + 16 > end:
            return
        if read_at(pos, 16) != MAGIC:
            return
        pos += 16
        while pos + 16 <= end:
            kind, flags, length = struct.unpack("<IIQ", read_at(pos, 16))
            start = pos + 16
            pos = start + length
            if pos > end or kind == END:
                return
            if flags & PACKED:
                if 64 < length <= WINDOW:
                    body = read_at(start, length)
                    yield (kind, hash(body), length), start, body, None
            elif kind == MEMBER and length >= 4:
                yield from walk(start + 4, pos, depth + 1, read_at(start, 4))
            elif kind == POOL:
                yield from pool(start, pos)
            elif kind == PAGES and 64 < length <= WINDOW:
                body = read_at(start, length)
                yield (kind, member, body[:8], length), start, body, 8

    yield from walk(0, size, 0, None)
    if checksum is not None:
        read_at(size, 0)


def matches(current, prior, first):
    if current == prior:
        yield 0, len(current)
    elif first is not None:
        # A single changed page need not invalidate a whole run of pages
        # stored as they are. Keep compressed runs indivisible.
        begin = first
        for pos in range(first, len(current), 4096):
            if current[pos:pos+4096] != prior[pos:pos+4096]:
                if pos > begin:
                    yield begin, pos - begin
                begin = pos + 4096
        if begin < len(current):
            yield begin, len(current) - begin


def index_runs(base):
    if base is None:
        return None
    index = {}
    for key, start, _, _ in stored_runs(base):
        index.setdefault(key, start)
        if key[0] == POOL:
            index.setdefault(POOL, start)  # the first group
        if len(index) >= MAX_RUNS:
            break
    return (base, index) if index else None


def make_delta(src, size, indexed, checksum):
    base, index = indexed
    available = base.seek(0, os.SEEK_END)  # apply_delta takes no more than all of the base
    group = index.get(POOL)  # where the base's counterpart of the next group is, if nothing moved
    spans = []
    cursor = 0
    encoded = TOTAL.size
    for key, start, body, first in stored_runs(src, checksum):
        if len(spans) >= 2 * MAX_RUNS:
            continue  # still hash the literal tail
        offset = index.get(key)
        if key[0] == POOL:
            # An incompressible group with a changed page has another key.
            # Its other pages are found in the group after the last one found.
            if offset is None and first is not None:
                offset = group
            if offset is not None:
                group = offset + len(body)
        if offset is None:
            continue
        base.seek(offset)
        for skip, count in matches(body, base.read(len(body)), first):
            if len(spans) >= 2 * MAX_RUNS or count > available:
                break
            available -= count
            ref = offset + skip + 1
            gap = start + skip - cursor
            cursor = start + skip + count
            if not gap and spans and spans[-1][0] and sum(spans[-1]) == ref:
                spans[-1] = (spans[-1][0], spans[-1][1] + count)  # neighbors in both cuts
                continue
            if gap:
                spans.append((0, gap))
                encoded += SPAN.size + gap
            spans.append((ref, count))
            encoded += SPAN.size
    if cursor < size:
        spans.append((0, size - cursor))
        encoded += SPAN.size + size - cursor
    return (encoded, spans) if encoded < size else (size, None)


def read_record(stream, record):
    data = stream.read(record.size)
    require(len(data) == record.size, "short delta record")
    return record.unpack(data)


def apply_delta(stream, size, base, dest, checksum=None):
    require(base is not None and size >= TOTAL.size, "missing base or invalid patch")
    remaining, = read_record(stream, TOTAL)
    available = base_size = base.seek(0, os.SEEK_END)
    require(size < remaining < 1 << 63, "invalid reconstructed length")
    size -= TOTAL.size
    spans = 0
    while size:
        spans += 1
        require(spans <= 2 * MAX_RUNS + 1 and size >= SPAN.size, "invalid span table")
        ref, length = read_record(stream, SPAN)
        size -= SPAN.size
        require(0 < length <= remaining, "invalid span length")
        if ref:
            require(ref - 1 + length <= base_size and length <= available, "invalid base reference")
            available -= length
            base.seek(ref - 1)
            copy_cut(base, dest, length, checksum)
        else:
            require(length <= size, "short literal")
            copy_cut(stream, dest, length, checksum)
            size -= length
        remaining -= length
    require(not remaining, "short reconstructed snapshot")


@contextlib.contextmanager
def cached_cut(path, expected):
    with contextlib.ExitStack() as files:
        base = None
        if path and expected != "-":
            try:
                stream = files.enter_context(path.open("rb", buffering=WINDOW))
                if stream_digest(stream) == expected:
                    base = stream
            except OSError:
                pass  # A missing or evicted cache only changes the byte count.
        if base is None:
            files.close()
        yield base


def transmit(path, stream, owner, *, sha=None, indexed=None):
    with path.open("rb", buffering=WINDOW) as src:
        size = src.seek(0, os.SEEK_END)
        encoded, spans = size, None
        if indexed:
            checksum = hashlib.sha256()
            encoded, spans = make_delta(src, size, indexed, checksum)
            sha = checksum.hexdigest()
        elif sha is None:
            src.seek(0)
            sha = stream_digest(src)
        mode = "delta64" if spans else "full"
        send(stream, f"{owner} {encoded} {sha} {mode}\n".encode())
        if spans:
            stream.write(TOTAL.pack(size))
            cursor = 0
            for ref, length in spans:
                stream.write(SPAN.pack(ref, length))
                if not ref:
                    src.seek(cursor)
                    copy_cut(src, stream, length)
                cursor += length
        else:
            src.seek(0)
            copy_cut(src, stream, size)
    stream.flush()
    return encoded


def unpack_cut(stream, dest, base, checksum=None):
    owner, size, sha, mode = stream.readline(160).decode("ascii").split()
    size = int(size)
    require(owner.isalnum() and len(owner) == 25 and len(sha) == 64, "bad offer")
    if mode == "delta64":
        apply_delta(stream, size, base, dest, checksum)
    else:
        require(mode == "full", "unknown encoding")
        copy_cut(stream, dest, size, checksum)
    return owner, sha, size


def receive(stream, path, base=None):
    checksum = hashlib.sha256()
    with path.open("xb", buffering=WINDOW) as dest:
        owner, sha, size = unpack_cut(stream, dest, base, checksum)
    require(checksum.hexdigest() == sha, "snapshot digest mismatch")
    return owner, sha, size


@contextlib.contextmanager
def agent_directory(cache, owner):
    if not cache:
        with tempfile.TemporaryDirectory() as work:
            yield Path(work)
        return
    cache.mkdir(mode=0o700, parents=True, exist_ok=True)
    directory = cache / owner
    directory.mkdir(mode=0o700)
    try:
        yield directory
    finally:
        shutil.rmtree(directory, ignore_errors=True)


def restore(args, owner, path):
    return [args.vmia, "restore", "--handoff", "--standby", "-", "--lazy" if args.lazy else "--eager",
            "--name", owner, "--root", args.root, "--engine", args.engine,
            *(["--sandbox", args.sandbox] if args.sandbox else []),
            *(["--debug", "shadow-faults"] if args.shadow_faults else []), path]


def retire(source):
    send(source.stdin, b"C")
    source.stdin.close()
    require(source.wait(timeout=60) == 0, "source retirement unconfirmed")


def run_target(target, timing=None, trace_owner=None):
    send(target.stdin, b"G")
    target.stdin.close()
    if timing:
        timing["grant"] = time.monotonic_ns()

        def elapsed(first, last):
            return (timing[last] - timing[first]) // 1000000

        # All timestamps belong to the authority machine, including remote cuts.
        report = {
            "sent_bytes": timing.get("sent", 0), "received_bytes": timing.get("received", 0),
            "snapshot_bytes": timing["size"], "request_ns": timing["request"], "grant_ns": timing["grant"],
            "prepare_ms": elapsed("prepare", "request"),
            "request_to_cut_ms": elapsed("request", "cut"),
            "cut_to_stage_ms": elapsed("cut", "stage"),
            "stage_to_ready_ms": elapsed("stage", "ready"),
            "sync_ms": elapsed("sync_start", "synced"),
            "sync_tail_ms": max(0, elapsed("ready", "synced")),
            "ready_to_retire_ms": elapsed("ready", "retire"),
            "exit_wait_ms": elapsed("retire", "witness"),
            "retire_ns": timing["retire"], "witness_ns": timing["witness"],
            "exit_polls": timing["polls"],
            "commit_ms": elapsed("witness", "grant"),
            "ready_to_grant_ms": elapsed("ready", "grant"),
            "received_to_grant_ms": elapsed("cut", "grant"),
            "request_to_grant_ms": elapsed("request", "grant"),
        }
        print("handoff timing", json.dumps(report), file=sys.stderr, flush=True)
    while True:
        data = target.stdout.read1(65536)
        if not data:
            break
        send(sys.stdout.buffer, data)
    eof = time.perf_counter_ns()
    status = target.wait()
    if trace_owner:
        print("handoff launcher", json.dumps({"instance": trace_owner, "eof_ns": eof,
              "exit_ns": time.perf_counter_ns()}), file=sys.stderr, flush=True)
    if status < 0:
        print(f"handoff: target terminated by signal {-status}", file=sys.stderr, flush=True)
        return 128 - status
    return status


def read_owner(inp, sending):
    fields = inp.readline(128).decode("ascii").split()
    if sending and not fields:
        return None  # controller cancelled while pinning the local destination
    require(len(fields) == (2 if sending else 1), "invalid agent request")
    require(fields[0].isalnum() and len(fields[0]) == 25, "invalid instance")
    return fields


def send_cut(inp, out, vmia, cache=None, timings=False):
    """Serve one request on authenticated binary streams. Only C retires the source."""
    fields = read_owner(inp, True)
    if not fields:
        return False
    owner = fields[0]
    started = time.perf_counter_ns()
    previous = cache / owner / "cut.snap" if cache else None
    with agent_directory(None, owner) as work, cached_cut(previous, fields[1]) as base:
        path = work / "cut.snap"
        # Scan the immutable baseline while the guest can still make progress.
        indexed = index_runs(base)
        request = time.perf_counter_ns()
        with child([vmia, "snapshot", "--hold", "--defer-sync", owner, path]) as source:
            expect(source.stdout, b"FROZEN\n")
            frozen = time.perf_counter_ns()
            sent = transmit(path, out, owner, indexed=indexed)
            if base is not None:
                base.close()  # Windows supervisor removes its cache on retirement.
            if timings:
                print("handoff source", json.dumps({
                    "instance": owner, "request_ns": request, "frozen_ns": frozen,
                    "base_ms": (request - started) // 1000000,
                    "snapshot_ms": (frozen - request) // 1000000,
                    "digest_encode_write_ms": (time.perf_counter_ns() - frozen) // 1000000,
                    "sent_bytes": sent,
                }), file=sys.stderr, flush=True)
            if inp.read(1) != b"C":
                return False
            retiring = time.perf_counter_ns()
            retire(source)
            if timings:
                print("handoff retire", json.dumps({"instance": owner, "command_ns": retiring,
                      "ack_ns": time.perf_counter_ns()}), file=sys.stderr, flush=True)
            return True


def agent(args):
    inp, out = sys.stdin.buffer, sys.stdout.buffer
    if args.action == "send":
        return 0 if send_cut(inp, out, args.vmia, args.cache, args.timings) else 1
    owner, = read_owner(inp, False)
    with agent_directory(args.cache, owner) as work:
        path = work / "cut.snap"
        with child(restore(args, owner, path)) as target:
            send(out, pinned(target))
            offered, sha, _ = receive(inp, path)
            require(offered == owner, "wrong target")
            staging = time.monotonic_ns()
            send(target.stdin, sha.encode("ascii"))
            expect(target.stdout, b"READY\n")
            if args.timings:
                print("handoff restore", json.dumps({"instance": owner,
                      "restore_ms": (time.monotonic_ns() - staging) // 1000000}), file=sys.stderr, flush=True)
            send(out, b"READY\n")
            require(inp.read(1) == b"G", "transfer cancelled")
            return run_target(target, trace_owner=owner if args.timings else None)


def pinned(target):
    frame = target.stdout.readline(80)
    require(len(frame) == 72 and frame.startswith(b"PINNED ") and frame.endswith(b"\n"),
            "target did not pin its pack")
    return frame


@contextlib.contextmanager
def prepare(args, endpoint, instance, path, pack):
    # Warm the actual receiver, including its authenticated transport and
    # immutable pack handle. The source has not been asked to freeze yet.
    cmd = [endpoint, "receive"] if endpoint else restore(args, instance, path)
    with child(cmd) as target:
        if endpoint:
            send(target.stdin, (instance + "\n").encode("ascii"))
        require(pinned(target) == f"PINNED {pack}\n".encode("ascii"), "wrong target pack")
        yield target


def stage(target, instance, cut, path, timing=None):
    if timing:
        timing["stage"] = time.monotonic_ns()
    if cut["endpoint"]:
        sent = transmit(path, target.stdin, instance, sha=cut["snapshot"])
        if timing:
            timing["sent"] = sent
    else:
        send(target.stdin, cut["snapshot"].encode("ascii"))
    expect(target.stdout, b"READY\n")
    if timing:
        timing.update(ready=time.monotonic_ns(), size=path.stat().st_size)


def activate(auth, target, instance, cut, source=None, timing=None):
    require(target.poll() is None, "lost standby")
    attempt = cut["attempt"]
    if source is not None:
        auth.transition(attempt, "preparing", "retiring")
        retire(source)
        if timing:
            timing["retire"] = time.monotonic_ns()
        # A normal remote exit takes tens of milliseconds. Keep the
        # observation lag small for that window, then back off for stragglers.
        started = time.monotonic()
        deadline = started + 30
        interval = 0.002
        polls = 0
        while not auth.retired(cut):
            polls += 1
            require(time.monotonic() < deadline, "source exit unconfirmed, grant withheld")
            time.sleep(interval)
            if time.monotonic() - started >= 0.1:
                interval = min(interval * 1.5, 0.025)
        if timing:
            timing["witness"] = time.monotonic_ns()
            timing["polls"] = polls
        auth.transition(attempt, "retiring", "committed")
    # After a crash in committed, the target can be staged again. Spend the
    # grant durably BEFORE writing G. Even a lost reply cannot repeat G.
    require(target.poll() is None, "lost committed standby")
    auth.grant(attempt, instance)
    status = run_target(target, timing)
    exited = time.monotonic_ns()
    result = auth.observe_exit(instance, status)
    if timing:
        print("handoff supervisor", json.dumps({"instance": instance, "status": status, "exit_ns": exited,
              "recorded_ns": time.monotonic_ns()}), file=sys.stderr, flush=True)
    return result


def move(auth, args):
    attempt = token()
    path = auth.directory / (attempt + ".snap")
    head = auth.reserve(args.revision, attempt, args.to)
    owner, endpoint = head["owner"], head["endpoint"]
    # The local writer owns the recovery file. Keep its original descriptor's
    # writeback checks. Only a remote sender can discard its temporary copy.
    cmd = [endpoint, "send"] if endpoint else [args.vmia, "snapshot", "--hold", owner, path]
    try:
        print("attempt", attempt, file=sys.stderr, flush=True)
        preparing = time.monotonic_ns()
        instance = auth.receipt(attempt)["target"]
        with contextlib.ExitStack() as children:
            # Overlap a return connection with local pack verification. Do not
            # identify the guest to the sender until the standby is pinned.
            # Two remote legs can share a listener, so keep those sequential.
            source = children.enter_context(child(cmd)) if endpoint and not args.to else None
            target = children.enter_context(prepare(args, args.to, instance, path, head["pack"]))
            require(auth.receipt(attempt)["phase"] == "preparing", "transfer cancelled during preparation")
            previous, prior = auth.previous(owner) if endpoint else ("-", None)
            received = 0
            with contextlib.ExitStack() as files:
                with cached_cut(prior, previous) as base:
                    start = time.monotonic_ns()
                    if source is None:
                        source = children.enter_context(child(cmd))
                    if endpoint:
                        if base is None:
                            previous = "-"
                        send(source.stdin, f"{owner} {previous}\n".encode())
                        # Sync the original writing descriptor to catch writeback errors.
                        stream = files.enter_context(path.open("xb", buffering=WINDOW))
                        sender, expected, received = unpack_cut(source.stdout, stream, base)
                        require(sender == owner, "wrong sender")
                        stream.flush()
                    else:
                        expect(source.stdout, b"FROZEN\n")
                        stream = files.enter_context(path.open("rb+"))
                # The cut is immutable now. READY alone must never retire the source.
                # Even on a failed stage join the writer before closing its descriptor.
                with ThreadPoolExecutor(max_workers=1) as worker:
                    sync = worker.submit(durable, stream, path)
                    # Start writeback before hashing the authority's recovery
                    # file. The standby independently checks its pinned copy.
                    sha = digest(path)
                    if endpoint:
                        require(sha == expected, "snapshot digest mismatch")
                    timing = dict(prepare=preparing, request=start, cut=time.monotonic_ns(),
                                  received=received) if args.timings else None
                    cut = auth.bind(attempt, sha)
                    stage(target, instance, cut, path, timing)
                    started, synced = sync.result()
                    if timing:
                        timing.update(sync_start=started, synced=synced)
            return activate(auth, target, instance, cut, source, timing)
    except BaseException:
        if auth.receipt(attempt)["phase"] == "preparing":
            auth.transition(attempt, "preparing", "cancelled")
        raise


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    commands = parser.add_subparsers(dest="action", required=True)
    for name in ("run", "move", "resume", "cancel", "status", "send", "receive"):
        p = commands.add_parser(name)
        if name not in ("send", "receive"):
            p.add_argument("--store", type=Path, required=True)
        if name not in ("status", "cancel"):
            p.add_argument("--vmia", default="vmia")
        if name not in ("status", "cancel", "send"):
            p.add_argument("--root", type=Path, required=True)
            p.add_argument("--engine", default="shadow")
            p.add_argument("--sandbox", help="host sandbox passed to vmia run or restore")
            if name != "run":
                p.add_argument("--lazy", action="store_true")
                p.add_argument("--shadow-faults", action="store_true", help="trace faults on this local restore")
        if name == "run":
            p.add_argument("--cpu", help="guest CPU baseline supported on both hosts")
            p.add_argument("program", nargs="+")
        if name in ("send", "receive"):
            p.add_argument("--cache", type=Path, help="private directory for this endpoint's active bases")
        if name in ("move", "receive", "send"):
            p.add_argument("--timings", action="store_true", help="report handoff timings on stderr")
        if name == "move":
            p.add_argument("--revision", type=int, required=True)
            p.add_argument("--to", default="", help="trusted endpoint wrapper executable")
        if name in ("status", "resume", "cancel"):
            p.add_argument("--attempt", required=name != "status")
    args = parser.parse_args()
    if args.action in ("send", "receive"):
        return agent(args)
    auth = Authority(args.store, args.action == "run")
    if args.action == "run":
        owner = token()
        auth.db.execute("INSERT INTO head VALUES(1,0,?,?,'','active')", (owner, digest(args.root)))
        cpu = ["--cpu", args.cpu] if args.cpu else []
        status = subprocess.call([args.vmia, "run", "--handoff", *cpu, "--name", owner, "--engine", args.engine,
                                  *(["--sandbox", args.sandbox] if args.sandbox else []),
                                  "--root", args.root, *args.program], stdin=subprocess.DEVNULL)
        return auth.observe_exit(owner, status)
    if args.action == "move":
        if args.to:
            args.to = str(Path(args.to).resolve(strict=True))
        return move(auth, args)
    if args.action == "cancel":
        auth.transition(args.attempt, "preparing", "cancelled")
    if args.action == "resume":
        cut = auth.receipt(args.attempt)
        require(cut["phase"] == "committed", "no unspent committed grant")
        path = auth.directory / (cut["attempt"] + ".snap")
        require(digest(path) == cut["snapshot"], "snapshot changed")
        instance = token()
        with prepare(args, cut["endpoint"], instance, path, auth.head()["pack"]) as target:
            stage(target, instance, cut, path)
            return activate(auth, target, instance, cut)
    result = auth.receipt(args.attempt) if args.attempt else auth.head()
    if not args.attempt:
        latest = auth.db.execute("SELECT attempt FROM receipt ORDER BY rowid DESC LIMIT 1").fetchone()
        result["last_attempt"] = latest[0] if latest else None
    print(json.dumps(result, sort_keys=True))
    return 0


if __name__ == "__main__":
    try:
        sys.exit(main())
    except (OSError, ValueError, RuntimeError, sqlite3.Error, subprocess.TimeoutExpired) as exc:
        sys.exit(f"handoff: {exc}")
