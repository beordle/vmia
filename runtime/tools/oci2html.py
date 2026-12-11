#!/usr/bin/env python3
"""oci2html — Turn any OCI / Docker image into a single offline HTML5 file (VMIAHTML1).

Pulls an image directly from any OCI Distribution v2 registry (Docker Hub, GHCR,
Quay, Harbor, ACR, TCR, etc.) or reads a local `docker save` / OCI tarball,
merges layers in memory with full OCI whiteout semantics (no root, no host
symlink issues), packs an ELFROOT3 rootfs.pack, and bundles it with vmia.wasm
into a single double-clickable HTML5 file via build_html.py.

Zero external Python dependencies (pure standard library).

Examples:
  python3 runtime/tools/oci2html.py alpine:3.21 -o alpine.html
  python3 runtime/tools/oci2html.py python:3.12-alpine --arch arm64 -o python.html
  python3 runtime/tools/oci2html.py ghcr.io/org/app:latest --wasm build/vmia.wasm -o app.html
  python3 runtime/tools/oci2html.py --tar ./saved-image.tar -o app.html
  python3 runtime/tools/oci2html.py alpine:3.21 --pack-only -o alpine.pack
"""

import argparse
import hashlib
import io
import json
import os
from pathlib import Path
import re
import shlex
import shutil
import subprocess
import sys
import tarfile
import tempfile
import urllib.error
import urllib.parse
import urllib.request

TOOLS_DIR = Path(__file__).resolve().parent
RUNTIME_DIR = TOOLS_DIR.parent
sys.path.insert(0, str(TOOLS_DIR))
import pack_rootfs  # noqa: E402

MANIFEST_ACCEPT = ", ".join([
    "application/vnd.oci.image.index.v1+json",
    "application/vnd.docker.distribution.manifest.list.v2+json",
    "application/vnd.oci.image.manifest.v1+json",
    "application/vnd.docker.distribution.manifest.v2+json",
])

STRIP_PREFIXES = (
    b"/usr/share/doc/",
    b"/usr/share/man/",
    b"/usr/share/info/",
    b"/var/cache/apk/",
    b"/var/lib/apt/lists/",
)


def parse_image_ref(ref: str) -> tuple[str, str, str]:
    """Parse an OCI image reference into (registry, repository, tag_or_digest)."""
    digest = ""
    if "@" in ref:
        ref, digest = ref.split("@", 1)
    first_slash = ref.find("/")
    if first_slash != -1 and (
        "." in ref[:first_slash]
        or ":" in ref[:first_slash]
        or ref[:first_slash] == "localhost"
    ):
        registry = ref[:first_slash]
        rest = ref[first_slash + 1:]
    else:
        registry = "registry-1.docker.io"
        rest = ref
    if registry in ("docker.io", "index.docker.io"):
        registry = "registry-1.docker.io"

    tag = "latest"
    if not digest:
        last_colon = rest.rfind(":")
        last_slash = rest.rfind("/")
        if last_colon > last_slash:
            tag = rest[last_colon + 1:]
            rest = rest[:last_colon]

    if registry == "registry-1.docker.io" and "/" not in rest:
        rest = f"library/{rest}"

    return registry, rest, (digest if digest else tag)


def parse_www_authenticate(header: str) -> dict[str, str]:
    """Parse a Bearer WWW-Authenticate header into key-value pairs."""
    if not header.lower().startswith("bearer "):
        return {}
    return dict(re.findall(r'([a-zA-Z0-9_-]+)="([^"]*)"', header[7:]))


class OciClient:
    """Minimal OCI Distribution v2 HTTP client using only Python stdlib."""

    def __init__(self, registry: str, token: str = "", mirror: str = ""):
        self.registry = mirror.rstrip("/") if mirror else registry
        self.scheme = "http" if self.registry.startswith("localhost") else "https"
        self.token = token

    def _url(self, path: str) -> str:
        if self.registry.startswith(("http://", "https://")):
            return f"{self.registry}{path}"
        return f"{self.scheme}://{self.registry}{path}"

    def _fetch_token(self, challenge: dict[str, str]) -> str:
        realm = challenge.get("realm")
        if not realm:
            raise RuntimeError("OCI 401 challenge missing Bearer realm")
        params = {}
        if challenge.get("service"):
            params["service"] = challenge["service"]
        if challenge.get("scope"):
            params["scope"] = challenge["scope"]
        url = realm
        if params:
            sep = "&" if "?" in realm else "?"
            url = f"{realm}{sep}{urllib.parse.urlencode(params)}"
        req = urllib.request.Request(url, headers={"User-Agent": "vmia-oci2html/1.0"})
        with urllib.request.urlopen(req, timeout=60) as resp:
            data = json.loads(resp.read().decode("utf-8"))
        tok = data.get("token") or data.get("access_token")
        if not tok:
            raise RuntimeError(f"OCI token endpoint {realm} returned no token")
        return tok

    def request_bytes(self, path: str, accept: str = "*/*") -> bytes:
        url = self._url(path)
        for attempt in range(2):
            headers = {"Accept": accept, "User-Agent": "vmia-oci2html/1.0"}
            if self.token:
                headers["Authorization"] = f"Bearer {self.token}"
            req = urllib.request.Request(url, headers=headers)
            try:
                with urllib.request.urlopen(req, timeout=180) as resp:
                    return resp.read()
            except urllib.error.HTTPError as e:
                if e.code == 401 and attempt == 0:
                    www = e.headers.get("WWW-Authenticate", "")
                    challenge = parse_www_authenticate(www)
                    if challenge:
                        self.token = self._fetch_token(challenge)
                        continue
                body = e.read().decode("utf-8", errors="replace")[:300]
                raise RuntimeError(f"HTTP {e.code} for {url}: {body}") from e
        raise RuntimeError(f"failed to fetch {url}")

    def pull_manifest_and_config(
        self, repo: str, ref: str, requested_arch: str
    ) -> tuple[dict, dict, str]:
        raw = self.request_bytes(f"/v2/{repo}/manifests/{ref}", accept=MANIFEST_ACCEPT)
        doc = json.loads(raw.decode("utf-8"))

        chosen_arch = requested_arch if requested_arch != "auto" else "arm64"

        # Multi-arch Image Index / Docker Manifest List
        manifests = doc.get("manifests")
        if manifests:
            preferred = ["arm64", "amd64"] if requested_arch == "auto" else [requested_arch]
            selected = None
            for target_arch in preferred:
                for m in manifests:
                    plat = m.get("platform") or {}
                    if plat.get("os") == "linux" and plat.get("architecture") == target_arch:
                        # Skip attestation/unknown entries
                        if plat.get("variant") == "v7":
                            continue
                        selected = m
                        chosen_arch = target_arch
                        break
                if selected:
                    break
            if not selected:
                avail = [
                    f"{(m.get('platform') or {}).get('os')}/{(m.get('platform') or {}).get('architecture')}"
                    for m in manifests
                ]
                raise RuntimeError(
                    f"no linux/{requested_arch} manifest found in {repo}:{ref} (available: {', '.join(avail)})"
                )
            digest = selected["digest"]
            print(f"oci2html: selected linux/{chosen_arch} ({digest[:19]}...)")
            raw = self.request_bytes(f"/v2/{repo}/manifests/{digest}", accept=MANIFEST_ACCEPT)
            doc = json.loads(raw.decode("utf-8"))

        config_digest = (doc.get("config") or {}).get("digest")
        config = {}
        if config_digest:
            cfg_bytes = self.request_bytes(f"/v2/{repo}/blobs/{config_digest}")
            config = json.loads(cfg_bytes.decode("utf-8"))
            if requested_arch == "auto" and config.get("architecture") in ("arm64", "amd64"):
                chosen_arch = config["architecture"]
        return doc, config, chosen_arch

    def fetch_blob(self, repo: str, digest: str, cache_dir: Path) -> Path:
        algo, hex_hash = digest.split(":", 1)
        cached = cache_dir / f"{algo}_{hex_hash}.blob"
        if cached.is_file():
            return cached
        data = self.request_bytes(f"/v2/{repo}/blobs/{digest}")
        if algo == "sha256":
            actual = hashlib.sha256(data).hexdigest()
            if actual != hex_hash:
                raise RuntimeError(f"digest mismatch for {digest}: got {actual}")
        cached.parent.mkdir(parents=True, exist_ok=True)
        tmp = cached.with_suffix(".tmp")
        tmp.write_bytes(data)
        tmp.replace(cached)
        return cached


def _decompress_if_zstd(raw: bytes) -> bytes:
    if raw[:4] != b"\x28\xb5\x2f\xfd":
        return raw
    try:
        import compression.zstd as zstd  # Python 3.14+
        return zstd.decompress(raw)
    except ImportError:
        pass
    zstd_bin = shutil.which("zstd")
    if not zstd_bin:
        raise RuntimeError("zstd layer encountered, but `zstd` CLI is not installed")
    res = subprocess.run([zstd_bin, "-dc"], input=raw, capture_output=True, check=True)
    return res.stdout


def _remove_subtree(entries: dict, target: bytes) -> None:
    prefix = target + b"/"
    for k in [k for k in entries if k == target or k.startswith(prefix)]:
        del entries[k]


def _remove_children(entries: dict, dir_path: bytes) -> None:
    prefix = b"/" if dir_path == b"/" else (dir_path + b"/")
    for k in [k for k in entries if k != dir_path and k.startswith(prefix)]:
        del entries[k]


def _ensure_parent_dirs(entries: dict, path: bytes) -> None:
    parts = path.strip(b"/").split(b"/")
    cur = b""
    for part in parts[:-1]:
        cur += b"/" + part
        if cur not in entries:
            entries[cur] = (0o040755, 0, 0, 0, cur, b"")


def apply_layer_bytes(entries: dict, raw: bytes) -> None:
    """Apply one OCI/Docker tar layer into `entries` with full whiteout semantics."""
    raw = _decompress_if_zstd(raw)
    bio = io.BytesIO(raw)
    with tarfile.open(fileobj=bio, mode="r:*") as tar:
        members = tar.getmembers()
        # Pass 1: handle OCI opaque & file whiteouts first
        for m in members:
            rel = os.path.normpath(m.name.lstrip("/")).replace(os.sep, "/")
            if rel in (".", "") or rel.startswith("../"):
                continue
            base = os.path.basename(rel)
            parent = os.path.dirname(rel)
            parent_b = b"/" if not parent or parent == "." else os.fsencode("/" + parent)
            if base == ".wh..wh..opq":
                _remove_children(entries, parent_b)
            elif base.startswith(".wh."):
                victim = base[4:]
                victim_b = (b"/" if parent_b == b"/" else parent_b + b"/") + os.fsencode(victim)
                _remove_subtree(entries, victim_b)

        # Pass 2: apply actual entries
        regular: dict[str, bytes] = {}
        for m in members:
            rel = os.path.normpath(m.name.lstrip("/")).replace(os.sep, "/")
            if rel in (".", "") or rel.startswith("../"):
                continue
            base = os.path.basename(rel)
            if base.startswith(".wh."):
                continue
            name = os.fsencode("/" + rel)
            _ensure_parent_dirs(entries, name)
            mode = m.mode & 0o7777
            if m.isdir():
                entries[name] = (0o040000 | mode, m.uid, m.gid, 0, name, b"")
            elif m.issym():
                target = os.fsencode(m.linkname)
                entries[name] = (0o120000 | mode, m.uid, m.gid, len(target), name, target)
            elif m.isfile():
                f = tar.extractfile(m)
                contents = f.read() if f is not None else b""
                regular[rel] = name
                entries[name] = (0o100000 | mode, m.uid, m.gid, len(contents), name, contents)
            elif m.islnk():
                src_rel = os.path.normpath(m.linkname.lstrip("/")).replace(os.sep, "/")
                src_name = regular.get(src_rel) or os.fsencode("/" + src_rel)
                if src_name in entries:
                    first = entries[src_name]
                    entries[name] = (0o100000 | mode, m.uid, m.gid, first[3], first[4], first[5])


def load_local_tar(tar_path: Path) -> tuple[dict, dict, str]:
    """Load layers & config from a `docker save` or OCI archive tarball."""
    entries: dict = {}
    config: dict = {}
    chosen_arch = "amd64"
    with tarfile.open(tar_path, "r:*") as outer:
        names = set(outer.getnames())
        if "manifest.json" in names:
            mf = json.loads(outer.extractfile("manifest.json").read().decode("utf-8"))
            item = mf[0]
            cfg_name = item.get("Config")
            if cfg_name and cfg_name in names:
                config = json.loads(outer.extractfile(cfg_name).read().decode("utf-8"))
                if config.get("architecture") in ("arm64", "amd64"):
                    chosen_arch = config["architecture"]
            for layer_name in item.get("Layers", []):
                print(f"oci2html: applying layer {layer_name}")
                apply_layer_bytes(entries, outer.extractfile(layer_name).read())
        elif "index.json" in names:
            idx = json.loads(outer.extractfile("index.json").read().decode("utf-8"))
            m_desc = idx["manifests"][0]
            algo, h = m_desc["digest"].split(":", 1)
            m_doc = json.loads(outer.extractfile(f"blobs/{algo}/{h}").read().decode("utf-8"))
            c_algo, c_h = m_doc["config"]["digest"].split(":", 1)
            config = json.loads(outer.extractfile(f"blobs/{c_algo}/{c_h}").read().decode("utf-8"))
            if config.get("architecture") in ("arm64", "amd64"):
                chosen_arch = config["architecture"]
            for layer in m_doc.get("layers", []):
                l_algo, l_h = layer["digest"].split(":", 1)
                print(f"oci2html: applying layer {l_h[:12]}")
                apply_layer_bytes(entries, outer.extractfile(f"blobs/{l_algo}/{l_h}").read())
        else:
            # Plain rootfs tar archive (e.g., alpine-minirootfs.tar.gz)
            print(f"oci2html: loading plain rootfs tar {tar_path}")
            apply_layer_bytes(entries, tar_path.read_bytes())
    return entries, config, chosen_arch


def strip_bloat(entries: dict) -> int:
    removed = 0
    for k in list(entries.keys()):
        if any(k.startswith(p) for p in STRIP_PREFIXES):
            del entries[k]
            removed += 1
    return removed


def default_cmd_from_config(config: dict) -> str:
    cfg = config.get("config") or {}
    parts = list(cfg.get("Entrypoint") or []) + list(cfg.get("Cmd") or [])
    if not parts:
        return "/bin/sh -l"
    # If the image's default CMD is a bare shell, keep `-l` for a nice login prompt
    if parts in (["/bin/sh"], ["sh"], ["/bin/ash"]):
        return "/bin/sh -l"
    return " ".join(shlex.quote(p) for p in parts)


def ensure_wasm(arch: str, explicit_wasm: str, work_dir: Path) -> Path:
    if explicit_wasm:
        p = Path(explicit_wasm)
        if not p.is_file():
            raise RuntimeError(f"--wasm file not found: {p}")
        return p

    wasm_name = "vmia-aarch64.wasm" if arch == "arm64" else "vmia.wasm"
    # Check common cached build locations first
    candidates = [
        RUNTIME_DIR.parent / ".moon/cache/outputs" / wasm_name,
        Path(f"/tmp/vmia-oci2html-wasm-{arch}") / wasm_name,
    ]
    for c in candidates:
        if c.is_file():
            print(f"oci2html: reusing {c}")
            return c

    out_dir = Path(f"/tmp/vmia-oci2html-wasm-{arch}")
    out_dir.mkdir(parents=True, exist_ok=True)
    cmd = ["sh", str(TOOLS_DIR / "build_wasm.sh"), str(out_dir)]
    if arch == "arm64":
        cmd += ["--arch", "aarch64"]
    print(f"oci2html: building {wasm_name} via build_wasm.sh ...")
    env = dict(os.environ)
    env.setdefault("VMIA_OBJECT_CACHE", "off")
    subprocess.run(cmd, check=True, env=env)
    built = out_dir / wasm_name
    if not built.is_file():
        raise RuntimeError(f"build_wasm.sh did not produce {built}")
    return built


def main() -> None:
    ap = argparse.ArgumentParser(
        description="Turn any OCI / Docker image into a single offline HTML5 file (VMIAHTML1)"
    )
    ap.add_argument("image", nargs="?", help="OCI image reference (e.g., alpine:3.21, ghcr.io/org/app:tag)")
    ap.add_argument("--tar", help="local `docker save`, OCI archive, or rootfs tar instead of pulling")
    ap.add_argument(
        "--arch",
        choices=["auto", "arm64", "amd64"],
        default="auto",
        help="target Linux guest architecture (default: auto, prefers arm64 for faster Wasm JIT)",
    )
    ap.add_argument("--wasm", default="", help="path to prebuilt vmia.wasm / vmia-aarch64.wasm")
    ap.add_argument("--cmd", default="", help="override default guest command (default: OCI Entrypoint/Cmd or '/bin/sh -l')")
    ap.add_argument("--gui", default="", help="default GUI command to open desktop mode automatically")
    ap.add_argument("--wisp", default="", help="default Wisp WebSocket relay URL (wss://...)")
    ap.add_argument("--title", default="", help="HTML page title")
    ap.add_argument("--token", default="", help="optional Bearer token for private OCI registries")
    ap.add_argument("--mirror", default="", help="optional registry mirror host (e.g., mirror.gcr.io)")
    ap.add_argument("--no-strip", action="store_true", help="keep docs/man/package caches inside rootfs")
    ap.add_argument("--pack-only", action="store_true", help="write ELFROOT3 .pack only (skip HTML bundling)")
    ap.add_argument("--rootfs-url", default="", help="emit thin ~2 MiB HTML pointing to remote rootfs.pack URL")
    ap.add_argument("-o", "--output", required=True, help="output .html (or .pack with --pack-only)")
    args = ap.parse_args()

    if not args.image and not args.tar:
        ap.error("provide an OCI image reference (e.g., alpine:3.21) or --tar PATH")

    cache_dir = Path(os.environ.get("VMIA_HOME", Path.home() / ".vmia")) / "oci-cache"

    if args.tar:
        entries, config, chosen_arch = load_local_tar(Path(args.tar))
        if args.arch != "auto":
            chosen_arch = args.arch
        label = Path(args.tar).stem
    else:
        registry, repo, ref = parse_image_ref(args.image)
        label = args.image
        print(f"oci2html: pulling {registry}/{repo}:{ref} (arch={args.arch}) ...")
        client = OciClient(registry, token=args.token, mirror=args.mirror)
        manifest, config, chosen_arch = client.pull_manifest_and_config(repo, ref, args.arch)
        layers = manifest.get("layers") or []
        if not layers:
            raise RuntimeError(f"manifest for {args.image} has no layers")
        entries = {}
        for i, layer in enumerate(layers, 1):
            digest = layer["digest"]
            size_kb = (layer.get("size") or 0) // 1024
            print(f"oci2html: [{i}/{len(layers)}] layer {digest[:19]}... ({size_kb} KiB)")
            blob_path = client.fetch_blob(repo, digest, cache_dir)
            apply_layer_bytes(entries, blob_path.read_bytes())

    if not args.no_strip:
        stripped = strip_bloat(entries)
        if stripped:
            print(f"oci2html: stripped {stripped} doc/man/cache entries")

    print(f"oci2html: merged rootfs has {len(entries)} entries (linux/{chosen_arch})")

    with tempfile.TemporaryDirectory(prefix="vmia-oci2html-") as tmp:
        tmp_dir = Path(tmp)
        pack_path = Path(args.output) if args.pack_only else (tmp_dir / "rootfs.pack")
        pack_path.parent.mkdir(parents=True, exist_ok=True)
        pack_rootfs.write_image(pack_path, entries)
        pack_mib = pack_path.stat().st_size / 1048576
        print(f"oci2html: packed {pack_path} ({pack_mib:.2f} MiB ELFROOT3)")
        if args.pack_only:
            return

        wasm_path = ensure_wasm(chosen_arch, args.wasm, tmp_dir)
        guest_cmd = args.cmd or default_cmd_from_config(config)
        title = args.title or f"VMIA — {label} ({chosen_arch})"

        build_cmd = [
            sys.executable,
            str(TOOLS_DIR / "build_html.py"),
            "--wasm", str(wasm_path),
            "--cmd", guest_cmd,
            "--title", title,
            "-o", args.output,
        ]
        if args.rootfs_url:
            build_cmd += ["--rootfs-url", args.rootfs_url]
        else:
            build_cmd += ["--rootfs", str(pack_path)]
        if args.gui:
            build_cmd += ["--gui", args.gui]
        if args.wisp:
            build_cmd += ["--wisp", args.wisp]

        subprocess.run(build_cmd, check=True)


if __name__ == "__main__":
    main()
