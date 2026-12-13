"""Smoke-test vmia_image.py using a local OCI-compatible Docker archive."""

import io
import json
import os
from pathlib import Path
import re
import struct
import subprocess
import sys
import tarfile
import tempfile


TOOL = Path(__file__).resolve().parents[2] / "runtime" / "tools" / "vmia_image.py"
PROBE = r"""
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>

static int content_is(const char *name, const char *want) {
    FILE *file = fopen(name, "rb");
    char bytes[16] = {0};
    if (!file) return 0;
    size_t size = fread(bytes, 1, sizeof(bytes), file);
    fclose(file);
    return size == strlen(want) && !memcmp(bytes, want, size);
}

int main(int argc, char **argv) {
    char cwd[256];
    if (argc != 3 || !getcwd(cwd, sizeof(cwd))) return 4;
    if (!content_is("/app/new", "new") || !content_is("/app/alias", "old") ||
        !access("/app/deleted", F_OK) || !access("/app/opaque/hidden", F_OK) ||
        !content_is("/app/opaque/fresh", "fresh")) return 5;
    printf("%s|%s|%u:%u|%s|%s\n", cwd, getenv("IMAGE_TEST"), getuid(), getgid(), argv[1], argv[2]);
    return 7;
}
"""


def add_file(tar, name, data, mode=0o644):
    item = tarfile.TarInfo(name)
    item.size = len(data)
    item.mode = mode
    tar.addfile(item, io.BytesIO(data))


def make_archive(path, program):
    base = io.BytesIO()
    with tarfile.open(fileobj=base, mode="w:gz") as tar:
        add_file(tar, "bin/probe", program.read_bytes(), 0o755)
        add_file(tar, "app/new", b"old")
        add_file(tar, "app/deleted", b"remove")
        add_file(tar, "app/opaque/hidden", b"remove")
        add_file(tar, "etc/passwd", b"guest:x:123:12::/app:/bin/false\n")
        add_file(tar, "etc/group", b"guestgroup:x:124:\n")
        alias = tarfile.TarInfo("app/alias")
        alias.type = tarfile.LNKTYPE
        alias.linkname = "app/new"
        tar.addfile(alias)
    upper = io.BytesIO()
    with tarfile.open(fileobj=upper, mode="w:gz") as tar:
        add_file(tar, "app/.wh.deleted", b"")
        add_file(tar, "app/opaque/.wh..wh..opq", b"")
        add_file(tar, "app/opaque/fresh", b"fresh")
        add_file(tar, "app/new", b"new")
    with tarfile.open(path, "w") as tar:
        add_file(tar, "manifest.json", json.dumps([
            {"Config": "config.json", "Layers": ["base.tar.gz", "upper.tar.gz"]},
        ]).encode())
        add_file(tar, "config.json", json.dumps({
            "os": "linux", "architecture": "amd64",
            "config": {
                "Entrypoint": ["/bin/probe", "entry argument"],
                "Cmd": ["default argument"],
                "Env": ["IMAGE_TEST=value with spaces"],
                "WorkingDir": "/app", "User": "guest:guestgroup",
            },
        }).encode())
        add_file(tar, "base.tar.gz", base.getvalue())
        add_file(tar, "upper.tar.gz", upper.getvalue())


def move_file_past_3gib(path):
    # Preserve the pack and its metadata, but put /app/new at a sparse offset.
    record = struct.Struct("<QQQIIII")
    with path.open("r+b") as pack:
        _, count, pool_end = struct.unpack("<8sQQ", pack.read(24))
        table = pack.read(record.size * count)
        pool_start = pack.tell()
        pool = pack.read(pool_end - pool_start)
        for index, (name, offset, size, *_metadata) in enumerate(record.iter_unpack(table)):
            start = name - pool_start
            if pool[start:pool.index(b"\0", start)] != b"/app/new":
                continue
            pack.seek(offset)
            content = pack.read(size)
            high_offset = (3 << 30) + 4096
            pack.seek(high_offset)
            pack.write(content)
            pack.seek(24 + record.size * index + 8)
            pack.write(struct.pack("<Q", high_offset))
            return
    raise AssertionError("image is missing /app/new")


def main():
    wasm, zig, node = sys.argv[1:]
    with tempfile.TemporaryDirectory(prefix="vmia-image-test-") as tmp:
        directory = Path(tmp)
        program = directory / "probe"
        subprocess.run([zig, "cc", "-target", "x86_64-linux-musl", "-static", "-O2",
                        "-x", "c", "-", "-o", program], input=PROBE, text=True, check=True)
        archive = directory / "docker.tar"
        make_archive(archive, program)
        bundle = directory / "test image"
        subprocess.run([sys.executable, TOOL, "build", "--tar", archive, "-o", bundle], check=True)
        # Use the same Node executable as the rest of check V.
        (directory / "node").symlink_to(Path(node).resolve())
        env = dict(os.environ, PATH=str(directory) + os.pathsep + os.environ["PATH"])
        for overrides in ([], ["--", "hello world"]):
            result = subprocess.run([sys.executable, TOOL, "run", "--wasm", wasm, bundle, *overrides],
                                    env=env, capture_output=True, text=True)
            want = f"/app|value with spaces|123:124|entry argument|{overrides[-1] if overrides else 'default argument'}\n"
            if result.returncode != 7 or result.stdout != want:
                raise AssertionError(f"guest status {result.returncode}, output {result.stdout!r}, stderr {result.stderr!r}")
        html = directory / "test.html"
        subprocess.run([sys.executable, TOOL, "export", "--wasm", wasm, "-o", html,
                        bundle, "--", "hello world"], check=True)
        document = html.read_text(encoding="utf-8")
        settings = json.loads(re.search(r"const CFG = (\{[^\n]+\});", document)[1])
        if settings["cmd"] != ["/bin/probe", "entry argument", "hello world"]:
            raise AssertionError(f"bad exported command: {settings['cmd']}")
        if settings["runOptions"] != ["-w", "/app", "--egress", "deny", "--user", "123:124",
                                      "-e", "IMAGE_TEST=value with spaces"]:
            raise AssertionError(f"bad exported options: {settings['runOptions']}")
        if not re.search(r'<script[^>]+ id="vmia-rootfs"', document):
            raise AssertionError("offline HTML export is missing the embedded rootfs")
        if "Linux ELF (ARM64 / AMD64). Windows .exe requires Wine." not in document:
            raise AssertionError("HTML export is missing the executable format hint")
        move_file_past_3gib(bundle / "rootfs.pack")
        result = subprocess.run([sys.executable, TOOL, "run", "--wasm", wasm, bundle],
                                env=env, capture_output=True, text=True, timeout=30)
        if result.returncode != 7 or result.stdout != "/app|value with spaces|123:124|entry argument|default argument\n":
            raise AssertionError(f"failed reading the sparse pack: {result.returncode}, {result.stdout!r}, {result.stderr!r}")
    print("wasm: image build, run and HTML export ok")


if __name__ == "__main__":
    main()
