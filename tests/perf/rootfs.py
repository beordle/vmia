#!/usr/bin/env python3
"""Builds the benchmark root file system of tests/perf/bench.py: the Alpine 3.21 x86-64
minirootfs, pinned Alpine packages (compiler, python3, git, node) and pinned sources (Lua for
the compile case, SQLite for speedtest1), with programs built from them in place. Also fetches the
pinned gVisor release that bench.py runs as a comparator.

    python3 tests/perf/rootfs.py [--cache DIR]

DIR (default ~/.cache/vmia-perf) keeps the downloads, DIR/rootfs and DIR/tools/runsc (with
DIR/tools/runsc.json, its origin and SHA-256, which bench.py copies into each result). Every file fetched is checked
against, or recorded with, its SHA-256 in DIR/rootfs/bench/manifest.json, which bench.py copies
into each result. Packages are installed with the rootfs's own apk, run natively in a chroot, so
this needs root and network; the benchmark itself runs offline. A rootfs whose manifest has this
recipe is reused as it is.
"""

import argparse
import hashlib
import json
import os
from pathlib import Path
import shutil
import ssl
import subprocess
import tarfile
import urllib.request
import zipfile

ALPINE = 'https://dl-cdn.alpinelinux.org/alpine/v3.21'
MINIROOTFS = (f'{ALPINE}/releases/x86_64/alpine-minirootfs-3.21.3-x86_64.tar.gz',
              '1a694899e406ce55d32334c47ac0b2efb6c06d7e878102d1840892ad44cd5239')
LUA = ('https://www.lua.org/ftp/lua-5.4.7.tar.gz',
       '9fbf5e28ef86c69858f6d3d34eccc32e911c1a28b4120ff3e84aaa70cfbf1e30')
SQLITE = ('https://www.sqlite.org/2025/sqlite-src-3480000.zip',
          '2d7b032b6fdfe8c442aa809f850687a81d06381deecd7be3312601d28612e640')
# The packages the app.* cases run, at the versions they were pinned to (README.md). apk installs
# their dependencies at the versions the index has; the manifest records every one.
PACKAGES = ('gcc=14.2.0-r4', 'musl-dev=1.2.5-r12', 'make=4.4.1-r2', 'python3=3.12.16-r0',
            'git=2.47.3-r0', 'nodejs=22.23.5-r0', 'tcl=8.6.15-r0')
# gVisor's release, as published (its .sha512 file lists the same digest); the Ubuntu package
# (20230807) hangs at sandbox start here.
RUNSC = ('https://storage.googleapis.com/gvisor/releases/release/20241118.0/x86_64/runsc',
         '89dda1d8a02feb807da7e6a37e6194e526575fc1d5375014d9b173be0a5ba592', 'release-20241118.0')
RECIPE = 1  # bump when what this script puts in the rootfs changes
HERE = Path(__file__).resolve().parent


def fetch(cache, url, sha256):
    """The file at URL, downloaded once into CACHE and checked against SHA256."""
    path = cache / 'downloads' / url.rsplit('/', 1)[1]
    if not path.exists():
        path.parent.mkdir(parents=True, exist_ok=True)
        partial = path.with_suffix(path.suffix + '.part')
        with urllib.request.urlopen(url, timeout=300) as response, open(partial, 'wb') as out:
            shutil.copyfileobj(response, out)
        partial.rename(path)
    digest = hashlib.sha256(path.read_bytes()).hexdigest()
    if digest != sha256:
        raise SystemExit(f'rootfs: {path.name} has SHA-256 {digest}, expected {sha256}')
    return path


def chroot(root, *command, network=False):
    """Runs COMMAND natively in ROOT. With NETWORK, the host's resolver, proxy settings and CA
    bundle (which a proxy may need) are lent to it for the one command."""
    env = {'PATH': '/usr/sbin:/usr/bin:/sbin:/bin', 'HOME': '/root'}
    lent = []
    if network:
        shutil.copy('/etc/resolv.conf', root / 'etc/resolv.conf')
        bundle = ssl.get_default_verify_paths().cafile or '/etc/ssl/certs/ca-certificates.crt'
        if os.path.exists(bundle):
            shutil.copy(bundle, root / 'tmp/host-ca.crt')
            lent.append(root / 'tmp/host-ca.crt')
            env['SSL_CERT_FILE'] = '/tmp/host-ca.crt'
        for name in ('https_proxy', 'HTTPS_PROXY', 'no_proxy', 'NO_PROXY'):
            if name in os.environ:
                env[name] = os.environ[name]
    try:
        subprocess.run(['chroot', str(root), *command], env=env, check=True)
    finally:
        for path in lent:
            path.unlink()


def build(cache):
    root = cache / 'rootfs'
    manifest_path = root / 'bench/manifest.json'
    if manifest_path.exists() and json.loads(manifest_path.read_text()).get('recipe') == RECIPE:
        print(f'rootfs: {root} is up to date')
        return root
    if os.geteuid() != 0:
        raise SystemExit('rootfs: building the rootfs needs root (apk runs in a chroot)')
    staging = cache / 'rootfs.new'
    shutil.rmtree(staging, ignore_errors=True)
    staging.mkdir(parents=True)
    sources = {}
    for url, sha256 in (MINIROOTFS, LUA, SQLITE):
        fetch(cache, url, sha256)
        sources[url] = sha256
    with tarfile.open(cache / 'downloads' / MINIROOTFS[0].rsplit('/', 1)[1]) as archive:
        archive.extractall(staging, filter='fully_trusted')

    # Packages: installed through a cache directory of their own, whose files are then hashed.
    chroot(staging, 'apk', 'update', network=True)
    (staging / 'var/cache/bench-apk').mkdir(parents=True)
    chroot(staging, 'apk', 'add', '--cache-dir', '/var/cache/bench-apk', *PACKAGES, network=True)
    fetched = sorted((staging / 'var/cache/bench-apk').glob('*.apk'))
    packages = {path.name: hashlib.sha256(path.read_bytes()).hexdigest() for path in fetched}
    shutil.rmtree(staging / 'var/cache/bench-apk')

    # Sources and the programs built from them, natively in the chroot (setup, not measured).
    bench = staging / 'bench'
    (bench / 'src').mkdir(parents=True)
    (bench / 'bin').mkdir()
    with tarfile.open(cache / 'downloads' / LUA[0].rsplit('/', 1)[1]) as archive:
        archive.extractall(bench / 'src', filter='data')
    with zipfile.ZipFile(cache / 'downloads' / SQLITE[0].rsplit('/', 1)[1]) as archive:
        for member in archive.infolist():
            path = Path(archive.extract(member, bench / 'src'))
            # zipfile drops the Unix mode, and the build runs scripts from the tree.
            if member.external_attr >> 16 and not member.is_dir():
                path.chmod(member.external_attr >> 16 & 0o777)
    sqlite = '/bench/src/sqlite-src-3480000'
    # The amalgamation is generated with tclsh; speedtest1 is built from it, as SQLite's own
    # Makefile does.
    chroot(staging, 'sh', '-c', f'cd {sqlite} && ./configure --disable-tcl >/dev/null && make sqlite3.c >/dev/null && '
           f'gcc -O2 -DSQLITE_OMIT_LOAD_EXTENSION -I. test/speedtest1.c sqlite3.c -o /bench/bin/speedtest1 -lm')
    shutil.copy(HERE / 'hello.c', bench / 'src/hello.c')
    chroot(staging, 'gcc', '-O2', '/bench/src/hello.c', '-o', '/bench/bin/hello-dynamic')
    # bench.py installs /bench/run and the workload scripts at the start of each run.

    manifest = {'recipe': RECIPE, 'alpine': '3.21', 'sources': sources, 'packages': packages,
                'requested': list(PACKAGES)}
    (bench / 'manifest.json').write_text(json.dumps(manifest, indent=2) + '\n')
    shutil.rmtree(root, ignore_errors=True)
    staging.rename(root)
    print(f'rootfs: built {root} ({len(packages)} packages)')
    return root


def fetch_runsc(cache):
    """DIR/tools/runsc, the pinned gVisor release, executable, with its origin beside it."""
    url, digest, version = RUNSC
    path = fetch(cache, url, digest)
    tools = cache / 'tools'
    tools.mkdir(exist_ok=True)
    if not (tools / 'runsc').exists():
        shutil.copy(path, tools / 'runsc')
    (tools / 'runsc').chmod(0o755)
    (tools / 'runsc.json').write_text(json.dumps({'url': url, 'version': version}, indent=2) + '\n')
    print(f'rootfs: {tools / "runsc"} ({version})')


def main():
    parser = argparse.ArgumentParser(description=__doc__, formatter_class=argparse.RawDescriptionHelpFormatter)
    parser.add_argument('--cache', type=Path, default=Path.home() / '.cache/vmia-perf')
    args = parser.parse_args()
    build(args.cache.resolve())
    fetch_runsc(args.cache.resolve())


if __name__ == '__main__':
    main()
