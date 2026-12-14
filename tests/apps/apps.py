#!/usr/bin/env python3
"""The application compatibility matrix of vmia (tests/apps/README.md): real applications from
Alpine packages, each with a representative workload, run under vmia and compared with what the
same workload answers natively.

    apps.py lock [--cache DIR] [--worker PATH]
    apps.py rootfs [--cache DIR] [--worker PATH]
    apps.py reference [--cache DIR] [--worker PATH] [--only PATTERN...]
    apps.py run --out DIR [--cache DIR] [--worker PATH] [--wine-worker PATH] [--only PATTERN...]
                [--native] [--skip vmia|wine...] [--resume] [--timeout-scale X]
    apps.py report DIR/results.json [--out MATRIX.md]
    apps.py list

`lock` resolves the packages below against Alpine 3.21's index as it is today and writes
packages.lock: every package of the rootfs at an exact version with the SHA-256 of its file, and
the sources the rootfs adds. `rootfs` builds DIR/rootfs (default ~/.cache/vmia-apps) from that
lock, without root: the Alpine minirootfs is only the bootstrap, apk runs in it under vmia and
installs the locked package files into a new root, and the programs the workloads run are built
in that root under vmia. `reference` (root: chroot and a mount namespace) runs every workload
natively and writes reference/: the RESULT lines of each, and reference.json with the native wall
times, the machine and the rootfs digest. `run` (no root) runs every workload under the Linux
worker it builds into OUT (unless --worker is given) and, with --wine-worker, under the Windows
x64 worker in wine, and compares each with the reference; --native (root) runs the native
comparator too and compares with it instead. It writes OUT/results.json (schema vmia-apps/2) and
OUT/matrix.md, and exits 1 when a workload that has an answer fails or answers differently.

Each run is a tree of host processes under this script (a child subreaper): at its time limit, or
when its first process exits, whatever is left of the tree is stopped and killed.

Needs an x86-64 Linux host; pip.*, apk.add and node.npm need the network (PyPI,
dl-cdn.alpinelinux.org, registry.npmjs.org), and lock and a rootfs not yet cached need
dl-cdn.alpinelinux.org, dl.google.com and www.lua.org.
"""

import argparse
import ctypes
import datetime
import fcntl
import fnmatch
import hashlib
import json
import os
from pathlib import Path
import platform
import re
import resource
import shutil
import signal
import socket
import ssl
import subprocess
import sys
import tarfile
import time
import urllib.error
import urllib.request

HERE = Path(__file__).resolve().parent
REPOSITORY = HERE.parent.parent
sys.path.insert(0, str(REPOSITORY / 'tests/perf'))

import rootfs as perf_rootfs  # noqa: E402  (fetch, the minirootfs and Lua pins)

SCHEMA = 'vmia-apps/2'
REFERENCE_SCHEMA = 'vmia-apps-reference/1'
DEFAULT_CACHE = Path.home() / '.cache' / 'vmia-apps'
LOCK = HERE / 'packages.lock'
REFERENCES = HERE / 'reference'
ALPINE = 'https://dl-cdn.alpinelinux.org/alpine/v3.21'
REPOSITORIES = ('main', 'community')
# What the rootfs is: the minirootfs's own world, and the packages the workloads run. `lock` pins
# them and every dependency apk picks for them at the index's versions of the day.
BASE = ('alpine-baselayout', 'alpine-keys', 'alpine-release', 'apk-tools', 'busybox', 'libc-utils')
PACKAGES = ('go', 'openjdk21-jdk', 'sqlite', 'redis', 'nginx', 'curl', 'apache2-utils', 'python3', 'python3-dev',
            'gcc', 'musl-dev', 'make', 'postgresql16', 'postgresql16-contrib', 'postgresql16-client', 'nodejs', 'npm')
# Std packages whose tests go.test-* runs, and the test binary each is built into.
GO_TESTS = {'sync': 'sync.test', 'time': 'time.test', 'os/exec': 'osexec.test', 'net/http': 'nethttp.test'}
# Guest files the rootfs's programs are built from (part of the rootfs digest), and guest files
# installed afresh for each run (their digest is recorded with the results and the references).
SETUP_SOURCES = ('stress.go', 'Stress.java')
RUN_FILES = ('run.sh', 'hello.go', 'pip-constraints.txt', 'npm/package.json', 'npm/package-lock.json')
RECIPE = 5  # bump when what rootfs puts in the rootfs changes

# The workloads: name -> (seconds the native run may take, what it exercises, the hosts it needs).
# vmia gets VMIA_TIME_FACTOR times as long (wine twice that again), times --timeout-scale.
PYPI = ('pypi.org', 'files.pythonhosted.org')
WORKLOADS = {
    'go.stress': (60, '1000 goroutines, 2000 timers, preemption of busy loops (SIGURG), GC, net/http on loopback', ()),
    'go.test-sync': (120, 'go test sync -short (prebuilt test binary)', ()),
    'go.test-time': (120, 'go test time -short', ()),
    'go.test-osexec': (120, 'go test os/exec -short (fork/exec, pipes, signals, fd inheritance)', ()),
    'go.test-nethttp': (240, 'go test net/http -short', ()),
    'go.build': (240, 'go build with an empty cache (compile/asm/link processes)', ()),
    'java.version': (30, 'java -version (JVM startup)', ()),
    'java.stress': (120, 'threads, C2 JIT, GC, ServerSocket on loopback', ()),
    'sqlite.wal': (60, 'WAL mode, a writer and 4 concurrent reader processes', ()),
    'sqlite.tx': (60, 'rollback journal, savepoints, 100k rows with an index', ()),
    'redis.persist': (90, 'redis-benchmark, AOF fsync always, BGSAVE and BGREWRITEAOF (fork), restart', ()),
    'nginx.static': (90, 'master + 2 workers, ab -c 8, curl, nginx -s reload, -s quit', ()),
    'pip.pure': (180, 'python3 -m venv, pip install requests (network)', PYPI),
    'pip.cext': (300, 'pip install markupsafe from source: builds a C extension with gcc (network)', PYPI),
    'apk.add': (120, 'apk add jq into a fresh root (network, signature checks)', ('dl-cdn.alpinelinux.org',)),
    'postgres.pgbench': (180, 'initdb, pg_ctl start, pgbench -c 4 (shared memory, many processes), su', ()),
    'node.npm': (180, 'npm ci of express from a lock file (network)', ('registry.npmjs.org',)),
    'gcc.make-j4': (180, 'make -j4 of Lua 5.4 with gcc', ()),
}
VMIA_TIME_FACTOR = 10
# Tasks (processes and threads) one run may have beyond what its user already has: RLIMIT_NPROC,
# which counts every task of the user, root excepted. Memory is not bounded (README.md, "Limits").
TASKS_MAX = 1024


# The lock

def read_lock(path=LOCK):
    """packages.lock: {'packages': {name: (version, repository, sha256)}, 'sources': {url: sha256}}."""
    if not path.exists():
        raise SystemExit(f'apps: no {path}: write it with apps.py lock')
    packages, sources = {}, {}
    for number, line in enumerate(path.read_text().splitlines(), 1):
        words = line.split('#', 1)[0].split()
        if not words:
            continue
        if words[0] == 'package' and len(words) == 5:
            packages[words[1]] = tuple(words[2:])
        elif words[0] == 'source' and len(words) == 3:
            sources[words[1]] = words[2]
        else:
            raise SystemExit(f'apps: {path}:{number}: not "package NAME VERSION REPOSITORY SHA256" '
                             f'or "source URL SHA256"')
    return {'packages': packages, 'sources': sources}


def rootfs_digest(lock):
    """What the rootfs is, in one SHA-256: the recipe, every locked package and source, and the
    guest sources of the programs built into it. A reference is valid only for this digest."""
    text = [f'recipe {RECIPE}']
    text += [f'package {name} {" ".join(entry)}' for name, entry in sorted(lock['packages'].items())]
    text += [f'source {url} {digest}' for url, digest in sorted(lock['sources'].items())]
    text += [f'setup {name} {hashlib.sha256((HERE / "guest" / name).read_bytes()).hexdigest()}'
             for name in SETUP_SOURCES]
    return hashlib.sha256('\n'.join(text).encode()).hexdigest()


def run_files_digest():
    digest = hashlib.sha256()
    for name in RUN_FILES:
        digest.update(name.encode() + b'\0' + (HERE / 'guest' / name).read_bytes() + b'\0')
    return digest.hexdigest()


def go_source(version):
    """The Go release's source tarball for an Alpine go package version (1.23.9-r0)."""
    return f'https://dl.google.com/go/go{version.split("-")[0]}.src.tar.gz'


def bootstrap(cache):
    """CACHE/bootstrap, a fresh copy of the pinned Alpine minirootfs: only the place apk runs in
    when the rootfs is locked or built (it is not the rootfs)."""
    perf_rootfs.fetch(cache, *perf_rootfs.MINIROOTFS)
    root = cache / 'bootstrap'
    shutil.rmtree(root, ignore_errors=True)
    root.mkdir(parents=True)
    with tarfile.open(cache / 'downloads' / perf_rootfs.MINIROOTFS[0].rsplit('/', 1)[1]) as archive:
        # Without root, owners are not set (vmia shows the files as root's) and a set-ID bit the
        # host refuses (RestrictSUIDSGID) is left out: tarfile reports both and goes on.
        archive.extractall(root, filter='fully_trusted')
    return root


def guest_run(worker, root, argv, mounts=(), env=None, timeout=3600, output=None):
    """ARGV under vmia with ROOT as /, for setup (lock and rootfs), not measured."""
    command = [str(worker), 'run']
    for host, guest in mounts:
        command += ['-v', f'{host}:{guest}']
    for name, value in (env or {}).items():
        command += ['-e', f'{name}={value}']
    command += ['--root', str(root), *argv]
    result = subprocess.run(command, stdin=subprocess.DEVNULL, timeout=timeout, text=True,
                            stdout=subprocess.PIPE if output is not None else None)
    if result.returncode != 0:
        what = ' '.join(argv)
        raise SystemExit(f'apps: setup step under vmia exited {result.returncode}: {what[:300]}')
    return result.stdout


def lock(args):
    """Writes packages.lock from Alpine's index of today."""
    cache = args.cache.resolve()
    worker = ensure_worker(args, cache / 'build')
    root = bootstrap(cache)
    (root / 'tmp/lock').mkdir(mode=0o755)
    def apk(command, *rest):
        return ['/sbin/apk', command, '--keys-dir', '/etc/apk/keys', '--repositories-file', '/etc/apk/repositories',
                *rest]
    guest_run(worker, root, apk('update', '-q'))
    guest_run(worker, root, apk('add', '-q', '--root', '/tmp/lock', '--initdb'))
    plan = guest_run(worker, root, apk('add', '--simulate', '--root', '/tmp/lock', *BASE, *PACKAGES), output=True)
    chosen = dict(re.findall(r'Installing (\S+) \((\S+)\)', plan))
    if not chosen:
        raise SystemExit(f'apps: apk chose no packages:\n{plan}')
    policy = guest_run(worker, root, apk('policy', *sorted(chosen)), output=True)
    repositories, name, version = {}, None, None
    for line in policy.splitlines():
        if m := re.match(r'^(\S+) policy:$', line):
            name = m.group(1)
        elif m := re.match(r'^  (\S+):$', line):
            version = m.group(1)
        elif (m := re.match(rf'^\s+{re.escape(ALPINE)}/(\w+)$', line)) and chosen.get(name) == version:
            repositories.setdefault(name, m.group(1))
    lines = ['# The apps rootfs (tests/apps/README.md): every package at the version apk chose from',
             f'# Alpine 3.21 on {datetime.date.today()}, with the SHA-256 of its file, and the sources the',
             '# rootfs adds. Written by `apps.py lock`; the references (reference/) hold for exactly this.']
    for name, version in sorted(chosen.items()):
        if name not in repositories:
            raise SystemExit(f'apps: apk policy names no repository for {name} {version}')
        path = fetch_package(cache, name, version, repositories[name], None)
        lines.append(f'package {name} {version} {repositories[name]} {sha256_file(path)}')
    for url in (perf_rootfs.LUA[0], go_source(chosen['go'])):
        known = perf_rootfs.LUA[1] if url == perf_rootfs.LUA[0] else None
        path = fetch_url(cache, url, known)
        lines.append(f'source {url} {sha256_file(path)}')
    LOCK.write_text('\n'.join(lines) + '\n')
    print(f'apps: wrote {LOCK} ({len(chosen)} packages); the references must be made again (apps.py reference)')


def sha256_file(path):
    digest = hashlib.sha256()
    with open(path, 'rb') as source:
        for block in iter(lambda: source.read(1 << 20), b''):
            digest.update(block)
    return digest.hexdigest()


def fetch_url(cache, url, sha256, folder='downloads'):
    """URL, downloaded once into CACHE/FOLDER and, when SHA256 is given, checked against it."""
    path = cache / folder / url.rsplit('/', 1)[1]
    if not path.exists():
        path.parent.mkdir(parents=True, exist_ok=True)
        partial = path.with_suffix(path.suffix + '.part')
        with urllib.request.urlopen(url, timeout=300) as response, open(partial, 'wb') as out:
            shutil.copyfileobj(response, out)
        partial.rename(path)
    if sha256 and sha256_file(path) != sha256:
        raise SystemExit(f'apps: {path} has SHA-256 {sha256_file(path)}, the lock says {sha256}')
    return path


def fetch_package(cache, name, version, repository, sha256):
    url = f'{ALPINE}/{repository}/x86_64/{name}-{version}.apk'
    try:
        return fetch_url(cache, url, sha256, 'downloads/apk')
    except urllib.error.HTTPError as error:
        if error.code != 404:
            raise
        raise SystemExit(f'apps: {name} {version} is no longer on the mirror ({url}): Alpine keeps only the '
                         'newest build of each package. A cache that has it builds on; otherwise refresh the '
                         'lock (apps.py lock) and make the references again (apps.py reference), in one commit')


# The rootfs

def build_rootfs(cache, args):
    lock_data = read_lock()
    digest = rootfs_digest(lock_data)
    root = cache / 'rootfs'
    manifest_path = root / 'apps/manifest.json'
    if manifest_path.exists() and json.loads(manifest_path.read_text()).get('digest') == digest:
        print(f'apps: {root} is up to date ({digest[:12]})')
        return root
    worker = ensure_worker(args, cache / 'build')
    tools = bootstrap(cache)

    # The locked package files, fetched once into the cache and checked.
    packages = cache / 'downloads' / 'apk'
    names = []
    for name, (version, repository, sha256) in sorted(lock_data['packages'].items()):
        path = fetch_package(cache, name, version, repository, sha256)
        names.append(f'/packages/{path.name}')
    for url, sha256 in lock_data['sources'].items():
        fetch_url(cache, url, sha256)

    # apk, a guest program of the bootstrap root, installs those files (and nothing from an index)
    # into the new root; their scripts run in it (apk's chroot, vmia's), as root of the guest, so
    # the owners and set-ID bits they set are vmia's records (refactor/15-credentials.md, 4).
    staging = cache / 'rootfs.new'
    shutil.rmtree(staging, ignore_errors=True)
    staging.mkdir(mode=0o755, parents=True)
    guest_run(worker, tools, ['/sbin/apk', 'add', '-q', '--root', '/target', '--initdb', '--no-network',
                              '--keys-dir', '/etc/apk/keys', '--repositories-file', '/dev/null', *names],
              mounts=((staging, '/target'), (f'{packages}', '/packages:ro')))
    installed = dict(re.findall(r'^P:(\S+)\nV:(\S+)$', (staging / 'lib/apk/db/installed').read_text(), re.M))
    wanted = {name: entry[0] for name, entry in lock_data['packages'].items()}
    if installed != wanted:
        raise SystemExit(f'apps: apk installed another set than the lock: {describe_difference(wanted, installed)}')
    # What the scripts left in /dev (vmia shows its own /dev there), and the index the workloads'
    # own apk (apk.add) uses.
    for entry in (staging / 'dev').iterdir():
        if entry.is_file():
            entry.unlink()
    (staging / 'etc/apk/repositories').write_text(''.join(f'{ALPINE}/{name}\n' for name in REPOSITORIES))

    # The programs the workloads run, built in the new root under vmia (setup, not measured).
    apps = staging / 'apps'
    for name in ('src', 'bin', 'java'):
        (apps / name).mkdir(parents=True)
    for name in SETUP_SOURCES:
        shutil.copy(HERE / 'guest' / name, apps / 'src' / name)
    with tarfile.open(cache / 'downloads' / perf_rootfs.LUA[0].rsplit('/', 1)[1]) as archive:
        archive.extractall(apps / 'src', filter='data')
    # Alpine's go leaves the standard library's tests out: they come from the same release's
    # source, the packages' own files only (tests and testdata), next to the installed ones.
    go_url = go_source(lock_data['packages']['go'][0])
    with tarfile.open(cache / 'downloads' / go_url.rsplit('/', 1)[1]) as archive:
        def wanted_member(name):
            for package in GO_TESTS:
                rest = name.removeprefix(f'go/src/{package}/')
                if rest != name and (rest.startswith('testdata/') or ('/' not in rest and rest.endswith('_test.go'))):
                    return True
            return False
        members = [m for m in archive.getmembers() if wanted_member(m.name)]
        for member in members:
            member.name = 'usr/lib/' + member.name
        archive.extractall(staging, members=members, filter='data')
    # -vet=off: vet is go test's, not the test binary's; under vmia it once spun for good on
    # crypto/internal/nistec/fiat (90-known-defects.md, "应用矩阵").
    # javac -J-Xint: javac's JVM with its JIT crashes under vmia now and then (SIGSEGV, no hs_err;
    # 90-known-defects.md, "应用矩阵"); the class file is the same either way, and java.stress
    # still runs the JIT. One guest command per step, so that a failure names its step.
    go = 'export GOCACHE=/tmp/apps-setup/cache GOPATH=/tmp/apps-setup/gopath GOTOOLCHAIN=local && '
    steps = [go + 'go build -o /apps/bin/stress /apps/src/stress.go']
    steps += [go + f'go test -c -vet=off -o /apps/bin/{binary} {package}' for package, binary in GO_TESTS.items()]
    steps += ['rm -rf /tmp/apps-setup', 'javac -J-Xint -d /apps/java /apps/src/Stress.java']
    for step in steps:
        guest_run(worker, staging, ['/bin/sh', '-c', step], env=guest_env())

    manifest = {'recipe': RECIPE, 'alpine': '3.21', 'digest': digest, 'built_by': 'vmia',
                'packages': {name: entry[0] for name, entry in sorted(lock_data['packages'].items())},
                'sources': lock_data['sources']}
    (apps / 'manifest.json').write_text(json.dumps(manifest, indent=2) + '\n')
    shutil.rmtree(root, ignore_errors=True)
    staging.rename(root)
    shutil.rmtree(tools, ignore_errors=True)
    print(f'apps: built {root} ({len(installed)} packages, {digest[:12]})')
    return root


def describe_difference(expected, found):
    """The packages that differ between two {name: version} sets, named."""
    parts = []
    for name in sorted(set(expected) | set(found)):
        if expected.get(name) != found.get(name):
            parts.append(f'{name} {expected.get(name, "(none)")} -> {found.get(name, "(none)")}')
    return ', '.join(parts[:20]) + (f' and {len(parts) - 20} more' if len(parts) > 20 else '') or 'none'


def ensure_worker(args, build):
    """The worker given with --worker, or one built from this tree into BUILD (once per command)."""
    if not getattr(args, 'worker', None):
        subprocess.run(['sh', str(REPOSITORY / 'runtime/tools/build_linux.sh'), str(build)], check=True)
        args.worker = build / 'vmia'
    args.worker = Path(args.worker).resolve()
    return args.worker


# Running one workload

def become_subreaper():
    """Makes this process the child subreaper of everything it starts: a daemon a workload leaves
    behind (orphaned, double-forked) is still below it, so that the end of a run finds and ends it."""
    libc = ctypes.CDLL(None, use_errno=True)
    if libc.prctl(36, 1, 0, 0, 0) != 0:  # PR_SET_CHILD_SUBREAPER
        raise OSError(ctypes.get_errno(), 'prctl(PR_SET_CHILD_SUBREAPER)')


def descendants():
    """Every process below this one (zombies included), from /proc's children lists."""
    found, pending = [], [os.getpid()]
    while pending:
        pid = pending.pop()
        try:
            tasks = os.listdir(f'/proc/{pid}/task')
        except OSError:
            continue
        for task in tasks:
            try:
                children = Path(f'/proc/{pid}/task/{task}/children').read_text().split()
            except OSError:
                continue
            for child in map(int, children):
                found.append(child)
                pending.append(child)
    return found


def count_tasks(pids):
    total = 0
    for pid in pids:
        try:
            status = Path(f'/proc/{pid}/status').read_text()
            total += int(re.search(r'^Threads:\s*(\d+)', status, re.M).group(1))
        except (OSError, AttributeError):
            pass
    return total


def user_tasks():
    """Tasks of this process's real user, as RLIMIT_NPROC counts them."""
    uid, pids = os.getuid(), []
    for entry in os.listdir('/proc'):
        if entry.isdigit():
            try:
                if os.stat(f'/proc/{entry}').st_uid == uid:
                    pids.append(entry)
            except OSError:
                pass
    return count_tasks(pids)


def reap(main_pid, state):
    """Reaps every child that has exited, without blocking; records the first process's status
    and the largest resident set any of them had."""
    while True:
        try:
            pid, status, usage = os.wait4(-1, os.WNOHANG)
        except ChildProcessError:
            return
        if pid == 0:
            return
        state['max_rss_kib'] = max(state['max_rss_kib'], usage.ru_maxrss)
        if pid == main_pid:
            state['status'] = os.waitstatus_to_exitcode(status)


def end_tree(main_pid, state):
    """Stops then kills every process left below this one (stopped first, so that none forks out
    of the tree meanwhile), and reaps them."""
    for _ in range(100):
        pids = descendants()
        if not pids:
            return
        for sig in (signal.SIGSTOP, signal.SIGKILL):
            for pid in pids:
                try:
                    os.kill(pid, sig)
                except ProcessLookupError:
                    pass
        time.sleep(0.05)
        reap(main_pid, state)
    print(f'apps: processes still left after the run: {descendants()}', file=sys.stderr)


def run_tree(argv, env, log, limit):
    """Runs ARGV as a tree of its own, output to LOG, for at most LIMIT seconds."""
    tasks_limit = None
    if os.geteuid() != 0:
        tasks_limit = user_tasks() + TASKS_MAX

    def child():
        os.setsid()
        os.umask(0o022)
        os.nice(10)
        if tasks_limit:
            resource.setrlimit(resource.RLIMIT_NPROC, (tasks_limit, tasks_limit))

    state = {'status': None, 'max_rss_kib': 0}
    timed_out, peak, sampled = False, 0, 0.0
    start = time.monotonic()
    with open(log, 'wb') as output:
        process = subprocess.Popen(argv, env=env, stdin=subprocess.DEVNULL, stdout=output, stderr=subprocess.STDOUT,
                                   preexec_fn=child, cwd='/')
    try:
        while True:
            reap(process.pid, state)
            if state['status'] is not None:
                break
            now = time.monotonic()
            if now - start > limit:
                timed_out = True
                break
            if now - sampled >= 0.5:
                peak, sampled = max(peak, count_tasks(descendants())), now
            time.sleep(0.02)
        elapsed = time.monotonic() - start
        leftover = len([pid for pid in descendants() if pid != process.pid])
    finally:
        end_tree(process.pid, state)
        process.returncode = state['status'] if state['status'] is not None else -signal.SIGKILL
    return {'status': process.returncode, 'timed_out': timed_out, 'seconds': round(elapsed, 3), 'limit': limit,
            'leftover_processes': leftover, 'peak_tasks': peak, 'tasks_limit': tasks_limit,
            'max_rss_mib': round(state['max_rss_kib'] / 1024)}


def native_command(root, upper, argv):
    """ARGV run natively in ROOT, as the worker shows a guest its root: in a mount namespace of its
    own, on an overlay whose upper directory is UPPER (so that root's files stay out of the rootfs,
    which vmia runs as another user then write), with the kernel's /proc and the host's /dev and
    resolver (the rootfs has neither), then chroot."""
    script = ('set -e; root=$1 upper=$2; shift 2; m=$upper/merged; mkdir -p "$upper/upper" "$upper/work" "$m"; '
              'mount -t overlay overlay -o "lowerdir=$root,upperdir=$upper/upper,workdir=$upper/work" "$m"; '
              'mount -t proc proc "$m/proc"; mount --rbind /dev "$m/dev"; mount -t tmpfs -o mode=1777 tmpfs "$m/dev/shm"; '
              '[ -e "$m/etc/resolv.conf" ] || : >"$m/etc/resolv.conf"; mount --bind /etc/resolv.conf "$m/etc/resolv.conf"; '
              'exec chroot "$m" "$@"')
    return ['unshare', '--mount', '--propagation', 'private', 'sh', '-c', script, 'native', str(root), str(upper), *argv]


# Where run() puts the host's CA bundle in the rootfs: a proxy that intercepts TLS signs with a CA
# of its own, which the host trusts and the rootfs does not.
GUEST_CA = '/etc/ssl/apps-host-ca.crt'


def guest_env():
    return {'PATH': '/usr/local/bin:/usr/bin:/bin:/usr/sbin:/sbin', 'HOME': '/root', 'LANG': 'C.UTF-8',
            'TERM': 'dumb', 'SSL_CERT_FILE': GUEST_CA, 'PIP_CERT': GUEST_CA, 'NODE_EXTRA_CA_CERTS': GUEST_CA}


def install_run_files(root):
    """The workloads and the files they read, afresh in the rootfs for each run, and the host's
    CA bundle."""
    for name in RUN_FILES:
        target = root / 'apps' / ('run.sh' if name == 'run.sh' else f'src/{name}')
        target.parent.mkdir(parents=True, exist_ok=True)
        target.write_bytes((HERE / 'guest' / name).read_bytes())
    bundle = ssl.get_default_verify_paths().cafile or '/etc/ssl/certs/ca-certificates.crt'
    target = root / GUEST_CA.lstrip('/')
    shutil.copy(bundle if os.path.exists(bundle) else root / 'etc/ssl/certs/ca-certificates.crt', target)


def windows_path(path):
    return 'Z:' + str(path).replace('/', '\\')


def command_for(comparator, workload, root, args):
    """argv and environment of one run."""
    guest = ['/bin/sh', '/apps/run.sh', workload]
    env = guest_env()
    if comparator == 'native':
        upper = args.native_upper / workload
        shutil.rmtree(upper, ignore_errors=True)
        return native_command(root, upper, guest), env
    if comparator == 'vmia':
        variables = [word for item in env.items() for word in ('-e', '='.join(item))]
        return [str(args.worker), 'run', *variables, *args.vmia_option, '--root', str(root), *guest], env
    # The Windows x64 worker (engine-test build) under wine: the rootfs as a pack (a directory
    # mount would show the host what Alpine's absolute symbolic links name), its changes in an
    # upper directory of the run's.
    upper = args.wine_upper / workload
    shutil.rmtree(upper, ignore_errors=True)
    upper.mkdir(parents=True)
    command = [args.wine, windows_path(args.wine_worker), 'run', '--root', windows_path(args.wine_pack),
               '--upper', windows_path(upper)]
    for name, value in env.items():
        command += ['-e', f'{name}={value}']
    command += guest
    return command, {'PATH': env['PATH'], 'HOME': '/root', 'WINEPREFIX': args.wineprefix, 'WINEDEBUG': '-all'}


def pack_for_wine(root, out):
    """The rootfs as a pack for the Windows worker (runtime/tools/pack_rootfs.py), without /tmp."""
    sys.path.insert(0, str(REPOSITORY / 'runtime/tools'))
    from pack_rootfs import pack_rootfs
    pack = (out / 'wine' / 'rootfs.bin').resolve()
    pack.parent.mkdir(parents=True, exist_ok=True)
    folders = sorted(entry.name for entry in root.iterdir() if entry.name not in ('tmp', 'proc', 'sys', 'dev'))
    pack_rootfs(root, pack, folders)
    return pack


def run_one(comparator, workload, root, out, args):
    seconds = WORKLOADS[workload][0]
    limit = seconds * args.timeout_scale * (1 if comparator == 'native' else VMIA_TIME_FACTOR)
    if comparator == 'wine':
        limit *= 2
    argv, env = command_for(comparator, workload, root, args)
    log = out / 'logs' / f'{workload}.{comparator}.log'
    log.parent.mkdir(parents=True, exist_ok=True)
    result = run_tree(argv, env, log, limit)
    if comparator == 'native':
        shutil.rmtree(args.native_upper / workload, ignore_errors=True)
    text = log.read_text(errors='replace').replace('\r\n', '\n')
    result['results'] = [line[7:].strip() for line in text.splitlines() if line.startswith('RESULT ')]
    result['signature'] = signature(text, result['status'], result['timed_out'])
    # A run that succeeded without an answer (no RESULT line, or an empty one) did not succeed.
    if not result['results'] or '' in result['results']:
        result['no_answer'] = True
        result['signature'] = result['signature'] or ('an empty RESULT line' if result['results'] else 'no RESULT line')
    result['log'] = str(log.relative_to(out))
    return result


def signature(text, status, timed_out):
    """One line that says how a failed run failed: the first line that looks like an error."""
    if status == 0 and not timed_out:
        return ''
    patterns = (r'^FAIL ', r'^--- FAIL', r'panic:|fatal error:|SIGSEGV|segmentation|Exception|Error|error|ERROR|not implemented|'
                r'Function not implemented|Operation not supported|Invalid argument|Bad address|vmia:')
    lines = [line for line in text.splitlines() if not line.startswith('=== ')]  # go test -v's progress
    for pattern in patterns:
        for line in lines:
            if re.search(pattern, line):
                return ('timeout; ' if timed_out else '') + line.strip()[:200]
    tail = lines[-1].strip()[:200] if lines else ''
    return ('timeout' if timed_out else f'exit {status}') + (f'; {tail}' if tail else '')


def unreachable(hosts):
    """The first of HOSTS this host cannot open a TLS connection to on port 443, or None."""
    context = ssl.create_default_context()
    for host in hosts:
        try:
            with socket.create_connection((host, 443), timeout=15) as raw:
                with context.wrap_socket(raw, server_hostname=host):
                    pass
        except OSError as error:
            return f'{host}: {error}'
    return None


def ok(result):
    return result is not None and result['status'] == 0 and not result['timed_out'] and not result.get('no_answer')


def verdict(baseline, other):
    """pass, fail or mismatch against BASELINE (the reference, or this run's native result); n/a,
    with why, when there is nothing to compare with or the network was not there."""
    if other.get('skipped'):
        return 'n/a', other['skipped']
    if baseline is None:
        return 'n/a', 'no reference'
    if not ok(baseline):
        return 'n/a', 'native failed'
    if not ok(other):
        return 'fail', ''
    if baseline['results'] != other['results']:
        return 'mismatch', ''
    return 'pass', ''


# References

def reference_path(workload):
    return REFERENCES / f'{workload}.result'


def load_references(lock_data):
    """reference.json and the RESULT lines of each workload, checked against the rootfs's digest."""
    path = REFERENCES / 'reference.json'
    if not path.exists():
        raise SystemExit(f'apps: no {path}: make the references with apps.py reference (root)')
    document = json.loads(path.read_text())
    if document.get('schema') != REFERENCE_SCHEMA:
        raise SystemExit(f'apps: {path} is not {REFERENCE_SCHEMA}')
    digest = rootfs_digest(lock_data)
    if document['rootfs']['digest'] != digest:
        locked = {name: entry[0] for name, entry in lock_data['packages'].items()}
        difference = describe_difference(document['rootfs']['packages'], locked)
        if document['rootfs'].get('recipe') != RECIPE:
            difference += f'; recipe {document["rootfs"].get("recipe")} -> {RECIPE}'
        raise SystemExit(f'apps: the references were made from another rootfs ({document["rootfs"]["digest"][:12]}, '
                         f'this lock is {digest[:12]}): {difference}. Make them again (apps.py reference) '
                         'for this lock, or check out the lock they were made from')
    for workload, entry in document['workloads'].items():
        if ok(entry):
            entry['results'] = reference_path(workload).read_text().splitlines()
    return document


def reference(args):
    if os.geteuid() != 0:
        raise SystemExit('apps: reference runs the workloads natively, in a chroot: it needs root')
    become_subreaper()
    signal.signal(signal.SIGTERM, lambda *_: sys.exit(143))
    cache = args.cache.resolve()
    with cache_lock(cache):
        lock_data = read_lock()
        root = build_rootfs(cache, args)
        install_run_files(root)
        selected = select(args.only)
        path = REFERENCES / 'reference.json'
        digest = rootfs_digest(lock_data)
        document = json.loads(path.read_text()) if path.exists() else None
        if not document or document['rootfs']['digest'] != digest or document.get('guest') != run_files_digest():
            if args.only:
                raise SystemExit('apps: the references are of another rootfs or other workloads: make them all '
                                 '(no --only)')
            document = None
        document = document or {'schema': REFERENCE_SCHEMA, 'workloads': {}}
        document.update({
            'rootfs': {'digest': digest, 'recipe': RECIPE,
                       'packages': {name: entry[0] for name, entry in sorted(lock_data['packages'].items())}},
            'guest': run_files_digest(), 'made': datetime.datetime.now(datetime.timezone.utc).isoformat(timespec='seconds'),
            'commit': build_info(args)['commit'], 'host': host_info()})
        out = cache / 'reference-logs'
        args.native_upper = cache / 'native-upper'
        REFERENCES.mkdir(exist_ok=True)
        for workload in selected:
            print(f'apps: {workload} native ...', end='', flush=True)
            result = run_one('native', workload, root, out, args)
            entry = {key: result[key] for key in ('status', 'timed_out', 'seconds', 'signature', 'no_answer')
                     if key in result}
            document['workloads'][workload] = entry
            if ok(result):
                reference_path(workload).write_text(''.join(f'{line}\n' for line in result['results']))
            else:
                reference_path(workload).unlink(missing_ok=True)
            print(f' {result["seconds"]:.1f}s {"ok" if ok(result) else result["signature"]}', flush=True)
        document['workloads'] = dict(sorted(document['workloads'].items(), key=lambda kv: list(WORKLOADS).index(kv[0])))
        path.write_text(json.dumps(document, indent=2) + '\n')
        print(f'apps: wrote {REFERENCES}; native logs in {out}')


# The run

def select(patterns):
    return [w for w in WORKLOADS if not patterns or any(fnmatch.fnmatch(w, p) for p in patterns)]


class cache_lock:
    """The cache's lock, held for a whole command: two runs on one cache would share the rootfs."""

    def __init__(self, cache):
        cache.mkdir(parents=True, exist_ok=True)
        self.file = open(cache / 'lock', 'w')

    def __enter__(self):
        try:
            fcntl.flock(self.file, fcntl.LOCK_EX | fcntl.LOCK_NB)
        except BlockingIOError:
            print('apps: waiting for another run on this cache', flush=True)
            fcntl.flock(self.file, fcntl.LOCK_EX)
        return self

    def __exit__(self, *_):
        self.file.close()


def run(args):
    become_subreaper()
    signal.signal(signal.SIGTERM, lambda *_: sys.exit(143))  # so that the run's processes are ended
    out = args.out.resolve()
    out.mkdir(parents=True, exist_ok=True)
    cache = args.cache.resolve()
    with cache_lock(cache):
        lock_data = read_lock()
        references = None if args.native else load_references(lock_data)
        if args.native and os.geteuid() != 0:
            raise SystemExit('apps: --native runs the workloads in a chroot: it needs root')
        ensure_worker(args, out / 'build')
        args.native_upper = out / 'native-upper'
        root = build_rootfs(cache, args)
        install_run_files(root)
        return compare(args, out, root, references)


def compare(args, out, root, references):
    selected = select(args.only)
    comparators = [c for c in ('native', 'vmia', 'wine') if c not in args.skip and (c != 'native' or args.native)]
    if not args.wine_worker and 'wine' in comparators:
        comparators.remove('wine')
    if 'wine' in comparators:
        args.wine_worker = args.wine_worker.resolve()
        args.wine_pack = pack_for_wine(root, out)
        args.wine_upper = out / 'wine' / 'upper'
    results_path = out / 'results.json'
    if references:
        baseline = {'kind': 'reference', 'made': references['made'], 'host': references['host'],
                    'commit': references['commit'], 'guest_differs': references['guest'] != run_files_digest()}
    else:
        baseline = {'kind': 'native', 'host': host_info()}
    document = {'schema': SCHEMA, 'host': host_info(), 'build': build_info(args), 'baseline': baseline,
                'rootfs': rootfs_digest(read_lock()), 'workloads': {}}
    if results_path.exists() and args.resume:
        document['workloads'] = json.loads(results_path.read_text()).get('workloads', {})
    for workload in selected:
        entry = document['workloads'].setdefault(workload, {'what': WORKLOADS[workload][1]})
        if references:
            entry['reference'] = references['workloads'].get(workload)
        missing = unreachable(WORKLOADS[workload][2]) if WORKLOADS[workload][2] else None
        for comparator in comparators:
            print(f'apps: {workload} {comparator} ...', end='', flush=True)
            if missing:
                entry[comparator] = {'skipped': f'network: {missing}', 'status': None, 'timed_out': False,
                                     'seconds': 0, 'results': [], 'signature': ''}
                print(f' not run, network: {missing}', flush=True)
                continue
            result = run_one(comparator, workload, root, out, args)
            entry[comparator] = result
            print(f' {result["seconds"]:.1f}s {"ok" if ok(result) else result["signature"]}', flush=True)
        base = entry.get('native') if args.native else entry.get('reference')
        for comparator in ('vmia', 'wine'):
            if comparator in entry:
                entry[comparator]['verdict'], entry[comparator]['why'] = verdict(base, entry[comparator])
                if base and base.get('seconds') and entry[comparator].get('seconds'):
                    entry[comparator]['ratio'] = round(entry[comparator]['seconds'] / base['seconds'], 2)
        results_path.write_text(json.dumps(document, indent=2) + '\n')
    (out / 'matrix.md').write_text(report(document))
    print(f'apps: {results_path}, {out / "matrix.md"}')
    shutil.rmtree(out / 'wine', ignore_errors=True)  # the pack is as large as the rootfs
    lines = summary(document, selected)
    for line in lines:
        print(line)
    return 1 if any(line.startswith('apps: failed') for line in lines) else 0


def summary(document, selected):
    """The verdict lines: the workloads that failed, and those not compared, each named."""
    by_verdict = {}
    for workload, entry in document['workloads'].items():
        if workload not in selected:
            continue
        for comparator in ('vmia', 'wine'):
            if comparator in entry:
                result = entry[comparator]
                detail = result.get('why') or result.get('signature') or result['verdict']
                by_verdict.setdefault(result['verdict'], []).append(f'{workload} ({comparator}: {detail})')
    lines = [f'apps: {verdict_name}: {len(names)}' for verdict_name, names in sorted(by_verdict.items())]
    for verdict_name in ('fail', 'mismatch'):
        if by_verdict.get(verdict_name):
            lines.append(f'apps: failed ({verdict_name}): ' + ', '.join(by_verdict[verdict_name]))
    if by_verdict.get('n/a'):
        lines.append('apps: not compared: ' + ', '.join(by_verdict['n/a']))
    return lines


def host_info():
    model = ''
    try:
        model = re.search(r'^model name\s*:\s*(.*)$', Path('/proc/cpuinfo').read_text(), re.M).group(1)
    except (OSError, AttributeError):
        pass
    return {'machine': platform.machine(), 'cpu': model, 'kernel': platform.release(), 'cpus': os.cpu_count(),
            'load': os.getloadavg()[0]}


def build_info(args):
    commit = subprocess.run(['git', '-C', str(REPOSITORY), 'rev-parse', 'HEAD'], capture_output=True,
                            text=True).stdout.strip()
    dirty = bool(subprocess.run(['git', '-C', str(REPOSITORY), 'status', '--porcelain', '--untracked-files=no'],
                                capture_output=True, text=True).stdout.strip())
    return {'commit': commit, 'dirty': dirty, 'worker': str(getattr(args, 'worker', None)),
            'wine_worker': str(args.wine_worker) if getattr(args, 'wine_worker', None) else None}


# The matrix

def report(document):
    build, host, baseline = document['build'], document['host'], document['baseline']
    lines = [f'# vmia application matrix: {build["commit"][:12]}{" (dirty tree)" if build["dirty"] else ""}', '',
             f'Host: {host["machine"]} {host.get("cpu", "")}, Linux {host["kernel"]}, {host["cpus"]} CPUs, '
             f'load {host["load"]:.1f} at the start. Rootfs {document.get("rootfs", "?")[:12]}.', '']
    if baseline['kind'] == 'reference':
        made = baseline['host']
        lines += [f'Compared with the references (tests/apps/reference/) made natively on {baseline["made"][:10]} '
                  f'at {baseline["commit"][:12]} on {made.get("cpu") or made["machine"]}, {made["cpus"]} CPUs: '
                  'the answer is the workload\'s RESULT lines, which must be the reference\'s; the ratio is this '
                  'run\'s wall time over the reference\'s native one, from another run and maybe another machine, '
                  'so it is indicative only.', '']
        if baseline.get('guest_differs'):
            lines += ['**The workloads (guest/run.sh and the files it reads) differ from those the references were '
                      'made with**: a mismatch may be the script\'s; make the references again.', '']
    else:
        lines += ['Compared with native runs on this machine, one run each: ratios are indicative.', '']
    for comparator, title in (('vmia', 'Linux x86-64 worker'), ('wine', 'Windows x64 worker under wine')):
        rows = [(w, e) for w, e in document['workloads'].items() if comparator in e]
        if not rows:
            continue
        lines += [f'## {title}', '', '| App | Workload | Native | vmia | Verdict | Ratio | Failure signature |',
                  '| --- | --- | --- | --- | --- | --- | --- |']
        for workload, entry in rows:
            app, _, name = workload.partition('.')
            native = entry.get('native') if baseline['kind'] == 'native' else entry.get('reference')
            other = entry[comparator]
            why = other.get('why') or ''
            text = other['signature'] or why
            lines.append(f'| {app} | {name}: {entry["what"]} | {cell(native)} | {cell(other)} | '
                         f'{other.get("verdict", "?")} | {ratio(other)} | {escape(text)} |')
        counts = {}
        for _, entry in rows:
            counts[entry[comparator].get('verdict')] = counts.get(entry[comparator].get('verdict'), 0) + 1
        lines += ['', ', '.join(f'{k}: {v}' for k, v in sorted(counts.items(), key=lambda kv: str(kv[0]))), '']
    return '\n'.join(lines) + '\n'


def cell(result):
    if not result:
        return '-'
    if result.get('skipped'):
        return 'not run'
    if result['timed_out']:
        return f'timeout ({result.get("limit", 0):.0f} s)'
    answer = '; '.join(result.get('results', []))
    answer = answer if len(answer) <= 60 else answer[:57] + '...'
    state = 'ok' if result['status'] == 0 else f'exit {result["status"]}'
    return escape(f'{state} {result["seconds"]:.1f} s' + (f' `{answer}`' if answer else ''))


def ratio(result):
    return f'{result["ratio"]:.1f}x' if result.get('ratio') and result.get('verdict') == 'pass' else ''


def escape(text):
    return text.replace('|', '\\|').replace('\n', ' ')


def main():
    os.umask(0o022)  # what the rootfs and the runs make is readable by the guest's other users
    parser = argparse.ArgumentParser(description=__doc__, formatter_class=argparse.RawDescriptionHelpFormatter)
    commands = parser.add_subparsers(dest='command', required=True)
    for name in ('lock', 'rootfs', 'reference'):
        p = commands.add_parser(name)
        p.add_argument('--cache', type=Path, default=DEFAULT_CACHE)
        p.add_argument('--worker', type=Path, help='the Linux vmia that runs apk and the setup '
                                                   '(default: build one into CACHE/build)')
        if name == 'reference':
            p.add_argument('--only', nargs='*', help='workload name patterns (fnmatch)')
            p.add_argument('--timeout-scale', type=float, default=1.0)
    p = commands.add_parser('run')
    p.add_argument('--out', type=Path, required=True)
    p.add_argument('--cache', type=Path, default=DEFAULT_CACHE)
    p.add_argument('--worker', type=Path, help='the Linux vmia to run (default: build one into OUT/build)')
    p.add_argument('--wine-worker', type=Path, help='vmia-engine-test.exe: also run under wine')
    p.add_argument('--wine', default=os.environ.get('WINE', 'wine'))
    p.add_argument('--wineprefix', default=os.environ.get('WINEPREFIX', str(Path.home() / '.wine')))
    p.add_argument('--only', nargs='*', help='workload name patterns (fnmatch), e.g. "go.*" redis.persist')
    p.add_argument('--native', action='store_true',
                   help='also run natively (root) and compare with that instead of the references')
    p.add_argument('--skip', nargs='*', default=[], choices=('native', 'vmia', 'wine'),
                   help='comparators not to run (their results in OUT/results.json are kept with --resume)')
    p.add_argument('--resume', action='store_true', help='keep the results of OUT/results.json not run again')
    p.add_argument('--timeout-scale', type=float, default=1.0)
    p.add_argument('--vmia-option', action='append', default=[],
                   help='an option word for vmia run, e.g. --vmia-option=--trace=fs (repeat for more)')
    p = commands.add_parser('report')
    p.add_argument('results', type=Path)
    p.add_argument('--out', type=Path)
    commands.add_parser('list')
    args = parser.parse_args()
    if args.command == 'lock':
        with cache_lock(args.cache.resolve()):
            lock(args)
    elif args.command == 'rootfs':
        with cache_lock(args.cache.resolve()):
            build_rootfs(args.cache.resolve(), args)
    elif args.command == 'reference':
        args.vmia_option, args.wine_worker = [], None
        reference(args)
    elif args.command == 'run':
        sys.exit(run(args))
    elif args.command == 'report':
        text = report(json.loads(args.results.read_text()))
        if args.out:
            args.out.write_text(text)
        else:
            sys.stdout.write(text)
    else:
        for name, (seconds, what, hosts) in WORKLOADS.items():
            print(f'{name:20} {what}' + (f' [{", ".join(hosts)}]' if hosts else ''))


if __name__ == '__main__':
    main()
