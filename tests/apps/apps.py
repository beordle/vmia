#!/usr/bin/env python3
"""The application compatibility matrix of vmia (tests/apps/README.md): real applications from
Alpine packages, each with a representative workload, run natively in a chroot and under vmia,
compared.

    apps.py rootfs [--cache DIR]
    apps.py run --out DIR [--cache DIR] [--worker PATH] [--wine-worker PATH] [--only PATTERN...]
                [--skip native|vmia|wine...] [--resume] [--timeout-scale X]
    apps.py report DIR/results.json [--out MATRIX.md]
    apps.py list

`rootfs` builds DIR/rootfs (default ~/.cache/vmia-apps) from the Alpine 3.21 minirootfs with the
pinned packages below (tests/perf/rootfs.py's fetch and chroot), and the programs the workloads
run, built natively in the chroot. `run` builds the Linux worker into OUT (unless --worker is
given), installs guest/run.sh into the rootfs and runs every workload natively, then under the
Linux worker, then, with --wine-worker, under the Windows x64 worker in wine; writes
OUT/results.json (schema vmia-apps/1) and OUT/matrix.md. Each run is a process tree of its own in
a pids (and memory) cgroup, ended with everything in it at its time limit or when it exits.

Needs an x86-64 Linux host and root (chroot, cgroups); the workloads pip.*, apk.add and node.npm
need the network (PyPI, dl-cdn.alpinelinux.org, registry.npmjs.org).
"""

import argparse
import fnmatch
import hashlib
import json
import os
from pathlib import Path
import platform
import re
import shutil
import signal
import ssl
import subprocess
import sys
import tarfile
import time

HERE = Path(__file__).resolve().parent
REPOSITORY = HERE.parent.parent
sys.path.insert(0, str(REPOSITORY / 'tests/perf'))

import rootfs as perf_rootfs  # noqa: E402  (fetch, chroot, the minirootfs and Lua pins)

SCHEMA = 'vmia-apps/1'
DEFAULT_CACHE = Path.home() / '.cache' / 'vmia-apps'
# Versions as the Alpine 3.21 index had them; apk adds their dependencies at the index's versions
# and the manifest records every package. A stable branch keeps only the newest build of each
# package, so when one of these is replaced the rootfs build fails at apk: bump the pin.
PACKAGES = ('go=1.23.9-r0', 'openjdk21-jdk=21.0.10_p7-r0', 'sqlite=3.48.0-r4', 'redis=7.2.11-r0',
            'nginx=1.26.3-r6', 'curl=8.14.1-r3', 'apache2-utils=2.4.71-r0', 'python3=3.12.16-r0',
            'gcc=14.2.0-r4', 'musl-dev=1.2.5-r12', 'make=4.4.1-r2', 'postgresql16=16.16-r0',
            'postgresql16-contrib=16.16-r0', 'postgresql16-client=16.16-r0', 'nodejs=22.23.5-r0',
            'npm=10.9.1-r0')
# Std packages whose tests go.test-* runs, and the test binary each is built into.
GO_TESTS = {'sync': 'sync.test', 'time': 'time.test', 'os/exec': 'osexec.test', 'net/http': 'nethttp.test'}
GO_SOURCE = ('https://dl.google.com/go/go1.23.9.src.tar.gz',
             '08f6419547563ed9e7037d12b9c8909677c72f75f62ef85887ed9dbf49b8d2dd')
RECIPE = 3  # bump when what rootfs puts in the rootfs changes

# The workloads: name -> (seconds the native run may take, what it exercises). vmia gets
# VMIA_TIME_FACTOR times as long (wine twice that again), times --timeout-scale.
WORKLOADS = {
    'go.stress': (60, '1000 goroutines, 2000 timers, preemption of busy loops (SIGURG), GC, net/http on loopback'),
    'go.test-sync': (120, 'go test sync -short (prebuilt test binary)'),
    'go.test-time': (120, 'go test time -short'),
    'go.test-osexec': (120, 'go test os/exec -short (fork/exec, pipes, signals, fd inheritance)'),
    'go.test-nethttp': (240, 'go test net/http -short'),
    'go.build': (240, 'go build with an empty cache (compile/asm/link processes)'),
    'java.version': (30, 'java -version (JVM startup)'),
    'java.stress': (120, 'threads, C2 JIT, GC, ServerSocket on loopback'),
    'sqlite.wal': (60, 'WAL mode, a writer and 4 concurrent reader processes'),
    'sqlite.tx': (60, 'rollback journal, savepoints, 100k rows with an index'),
    'redis.persist': (90, 'redis-benchmark, AOF fsync always, BGSAVE and BGREWRITEAOF (fork), restart'),
    'nginx.static': (90, 'master + 2 workers, ab -c 8, curl, nginx -s reload, -s quit'),
    'pip.pure': (180, 'python3 -m venv, pip install requests (network)'),
    'pip.cext': (300, 'pip install markupsafe from source: builds a C extension with gcc (network)'),
    'apk.add': (120, 'apk add jq into a fresh root (network, signature checks)'),
    'postgres.pgbench': (180, 'initdb, pg_ctl start, pgbench -c 4 (shared memory, many processes), su'),
    'node.npm': (180, 'npm install express (network)'),
    'gcc.make-j4': (180, 'make -j4 of Lua 5.4 with gcc'),
}
VMIA_TIME_FACTOR = 10
PIDS_MAX = 1024              # processes and threads one run may have
MEMORY_MAX = 6 << 30         # bytes one run may use


# The rootfs

def build_rootfs(cache):
    root = cache / 'rootfs'
    manifest_path = root / 'apps/manifest.json'
    if manifest_path.exists() and json.loads(manifest_path.read_text()).get('recipe') == RECIPE:
        print(f'apps: {root} is up to date')
        return root
    if os.geteuid() != 0:
        raise SystemExit('apps: building the rootfs needs root (apk runs in a chroot)')
    staging = cache / 'rootfs.new'
    shutil.rmtree(staging, ignore_errors=True)
    staging.mkdir(parents=True)
    sources = {}
    for url, sha256 in (perf_rootfs.MINIROOTFS, perf_rootfs.LUA):
        perf_rootfs.fetch(cache, url, sha256)
        sources[url] = sha256
    with tarfile.open(cache / 'downloads' / perf_rootfs.MINIROOTFS[0].rsplit('/', 1)[1]) as archive:
        archive.extractall(staging, filter='fully_trusted')
    chroot = perf_rootfs.chroot
    chroot(staging, 'apk', 'update', network=True)
    (staging / 'var/cache/apps-apk').mkdir(parents=True)
    chroot(staging, 'apk', 'add', '--cache-dir', '/var/cache/apps-apk', *PACKAGES, network=True)
    fetched = sorted((staging / 'var/cache/apps-apk').glob('*.apk'))
    packages = {path.name: hashlib.sha256(path.read_bytes()).hexdigest() for path in fetched}
    shutil.rmtree(staging / 'var/cache/apps-apk')

    # The programs the workloads run, built natively (setup, not measured).
    apps = staging / 'apps'
    for name in ('src', 'bin', 'java'):
        (apps / name).mkdir(parents=True)
    for name in ('stress.go', 'hello.go', 'Stress.java'):
        shutil.copy(HERE / 'guest' / name, apps / 'src' / name)
    with tarfile.open(cache / 'downloads' / perf_rootfs.LUA[0].rsplit('/', 1)[1]) as archive:
        archive.extractall(apps / 'src', filter='data')
    # Alpine's go leaves the standard library's tests out: they come from the same release's
    # source, the packages' own files only (tests and testdata), next to the installed ones.
    perf_rootfs.fetch(cache, *GO_SOURCE)
    sources[GO_SOURCE[0]] = GO_SOURCE[1]
    with tarfile.open(cache / 'downloads' / GO_SOURCE[0].rsplit('/', 1)[1]) as archive:
        def wanted(name):
            for package in GO_TESTS:
                rest = name.removeprefix(f'go/src/{package}/')
                if rest != name and (rest.startswith('testdata/') or ('/' not in rest and rest.endswith('_test.go'))):
                    return True
            return False
        members = [m for m in archive.getmembers() if wanted(m.name)]
        for member in members:
            member.name = 'usr/lib/' + member.name
        archive.extractall(staging, members=members, filter='data')
    go = ('export GOCACHE=/tmp/apps-setup/cache GOPATH=/tmp/apps-setup/gopath GOTOOLCHAIN=local '
          'PATH=/usr/bin:/bin:/usr/sbin:/sbin HOME=/root')
    tests = ' && '.join(f'go test -c -o /apps/bin/{binary} {package}' for package, binary in GO_TESTS.items())
    setup = (f'{go} && go build -o /apps/bin/stress /apps/src/stress.go && {tests} && rm -rf /tmp/apps-setup && '
             'javac -d /apps/java /apps/src/Stress.java')
    subprocess.run(native_command(staging, ['/bin/sh', '-c', setup]), env={'PATH': '/usr/bin:/bin:/usr/sbin:/sbin'},
                   check=True)

    manifest = {'recipe': RECIPE, 'alpine': '3.21', 'sources': sources, 'packages': packages,
                'requested': list(PACKAGES)}
    (apps / 'manifest.json').write_text(json.dumps(manifest, indent=2) + '\n')
    shutil.rmtree(root, ignore_errors=True)
    staging.rename(root)
    print(f'apps: built {root} ({len(packages)} packages)')
    return root


# Running one workload

class Cgroup:
    """A pids cgroup (cgroup v1 or v2) and, where there is one, a memory cgroup, made below the
    ones this process is in, for one run; None where cgroups cannot be made (then RLIMIT_NPROC
    is the only bound, and root ignores it)."""

    def __init__(self, name):
        self.dirs = []
        for controller, limits in (('pids', {'pids.max': PIDS_MAX}),
                                   ('memory', {'memory.limit_in_bytes': MEMORY_MAX, 'memory.max': MEMORY_MAX})):
            parent = self.find(controller)
            if not parent:
                continue
            path = parent / name
            try:
                path.mkdir(exist_ok=True)
                for key, value in limits.items():
                    if (path / key).exists():
                        (path / key).write_text(str(value))
                self.dirs.append(path)
            except OSError:
                pass

    @staticmethod
    def find(controller):
        for line in Path('/proc/self/cgroup').read_text().splitlines():
            _, controllers, path = line.split(':', 2)
            if controller in controllers.split(','):
                base = Path('/sys/fs/cgroup') / controller
                return base / path.lstrip('/') if base.exists() else None
        unified = Path('/sys/fs/cgroup')
        for line in Path('/proc/self/cgroup').read_text().splitlines():
            if line.startswith('0::') and (unified / 'cgroup.controllers').exists():
                return unified / line[3:].lstrip('/')
        return None

    def enter(self):
        """In the child before exec: joins every cgroup."""
        for path in self.dirs:
            (path / 'cgroup.procs').write_text('0')

    def pids(self):
        found = set()
        for path in self.dirs:
            try:
                found |= {int(p) for p in (path / 'cgroup.procs').read_text().split()}
            except OSError:
                pass
        return found

    def peak_pids(self):
        for path in self.dirs:
            if (path / 'pids.peak').exists():
                return int((path / 'pids.peak').read_text())
        return None

    def kill_all(self):
        for _ in range(50):
            pids = self.pids()
            if not pids:
                return
            for pid in pids:
                try:
                    os.kill(pid, signal.SIGKILL)
                except ProcessLookupError:
                    pass
            time.sleep(0.1)

    def remove(self):
        self.kill_all()
        for path in self.dirs:
            for _ in range(20):
                try:
                    path.rmdir()
                    break
                except OSError:
                    time.sleep(0.1)


def native_command(root, argv):
    """ARGV run natively in ROOT, as the worker shows a guest its root: in a mount namespace of its
    own with the kernel's /proc and the host's /dev (the minirootfs has neither), then chroot."""
    script = ('set -e; mount -t proc proc "$1/proc"; mount --rbind /dev "$1/dev"; '
              'mount -t tmpfs -o mode=1777 tmpfs "$1/dev/shm"; root=$1; shift; exec chroot "$root" "$@"')
    return ['unshare', '--mount', '--propagation', 'private', 'sh', '-c', script, 'native', str(root), *argv]


# Where run() puts the host's CA bundle in the rootfs: a proxy that intercepts TLS signs with a CA
# of its own, which the host trusts and the rootfs does not.
GUEST_CA = '/etc/ssl/apps-host-ca.crt'


def guest_env():
    return {'PATH': '/usr/local/bin:/usr/bin:/bin:/usr/sbin:/sbin', 'HOME': '/root', 'LANG': 'C.UTF-8',
            'TERM': 'dumb', 'SSL_CERT_FILE': GUEST_CA, 'PIP_CERT': GUEST_CA, 'NODE_EXTRA_CA_CERTS': GUEST_CA}


def install_ca(root):
    bundle = ssl.get_default_verify_paths().cafile or '/etc/ssl/certs/ca-certificates.crt'
    target = root / GUEST_CA.lstrip('/')
    if os.path.exists(bundle):
        shutil.copy(bundle, target)
    else:
        shutil.copy(root / 'etc/ssl/certs/ca-certificates.crt', target)


def windows_path(path):
    return 'Z:' + str(path).replace('/', '\\')


def command_for(comparator, workload, root, args):
    """argv, environment and chroot directory of one run."""
    guest = ['/bin/sh', '/apps/run.sh', workload]
    env = guest_env()
    if comparator == 'native':
        return native_command(root, guest), env, None
    if comparator == 'vmia':
        variables = [word for item in env.items() for word in ('-e', '='.join(item))]
        return [str(args.worker), 'run', *variables, *args.vmia_option, '--root', str(root), *guest], env, None
    # The Windows x64 worker (engine-test build) under wine: the rootfs as a pack (a directory
    # mount would show the host what Alpine's absolute symbolic links name), its changes in an
    # upper directory of the run's. The program is the host file the shell's link leads to.
    upper = args.wine_upper / workload
    shutil.rmtree(upper, ignore_errors=True)
    upper.mkdir(parents=True)
    command = [args.wine, windows_path(args.wine_worker), 'run', '--env-clear', '--rootfs', windows_path(args.wine_pack),
               '--rootfs-upper', windows_path(upper), '--argv0', guest[0]]
    for name, value in env.items():
        command += ['--env', f'{name}={value}']
    command += [windows_path(root / 'bin/busybox'), *guest[1:]]
    return command, {'PATH': env['PATH'], 'HOME': '/root', 'WINEPREFIX': args.wineprefix, 'WINEDEBUG': '-all'}, None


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
    seconds, _ = WORKLOADS[workload]
    limit = seconds * args.timeout_scale * (1 if comparator == 'native' else VMIA_TIME_FACTOR)
    if comparator == 'wine':
        limit *= 2
    argv, env, chroot_dir = command_for(comparator, workload, root, args)
    log = out / 'logs' / f'{workload}.{comparator}.log'
    log.parent.mkdir(parents=True, exist_ok=True)
    cgroup = Cgroup(f'vmia-apps-{os.getpid()}-{comparator}')

    def child():
        os.setsid()
        cgroup.enter()
        if chroot_dir:
            os.chroot(chroot_dir)
        os.chdir('/')
        os.nice(10)

    start = time.monotonic()
    status, timed_out = None, False
    try:
        with open(log, 'wb') as output:
            process = subprocess.Popen(argv, env=env, stdin=subprocess.DEVNULL, stdout=output,
                                       stderr=subprocess.STDOUT, preexec_fn=child, cwd='/')
            try:
                status = process.wait(timeout=limit)
            except subprocess.TimeoutExpired:
                timed_out = True
                cgroup.kill_all()
                try:
                    os.killpg(process.pid, signal.SIGKILL)
                except ProcessLookupError:
                    pass
                process.wait()
                status = process.returncode
        elapsed = time.monotonic() - start
        leftover = len(cgroup.pids())
        peak = cgroup.peak_pids()
    finally:
        cgroup.remove()  # also when this script is interrupted (SIGTERM is SystemExit, run())
    text = log.read_text(errors='replace').replace('\r\n', '\n')
    results = [line[7:].strip() for line in text.splitlines() if line.startswith('RESULT ')]
    return {
        'status': status, 'timed_out': timed_out, 'seconds': round(elapsed, 3), 'limit': limit,
        'results': results, 'leftover_processes': leftover, 'peak_pids': peak,
        'signature': signature(text, status, timed_out), 'log': str(log.relative_to(out)),
    }


def signature(text, status, timed_out):
    """One line that says how a failed run failed: the first line that looks like an error."""
    if status == 0 and not timed_out:
        return ''
    patterns = (r'^FAIL ', r'panic:|fatal error:|SIGSEGV|segmentation|Exception|Error|error|ERROR|not implemented|'
                r'Function not implemented|Operation not supported|Invalid argument|Bad address|elfrun')
    lines = text.splitlines()
    for pattern in patterns:
        for line in lines:
            if re.search(pattern, line):
                return ('timeout; ' if timed_out else '') + line.strip()[:200]
    tail = lines[-1].strip()[:200] if lines else ''
    return ('timeout' if timed_out else f'exit {status}') + (f'; {tail}' if tail else '')


def verdict(native, other):
    """pass, fail or mismatch (both exited 0, different answers); n/a when native failed."""
    if native and (native['status'] != 0 or native['timed_out']):
        return 'n/a'
    if other['status'] != 0 or other['timed_out']:
        return 'fail'
    if native and native['results'] != other['results']:
        return 'mismatch'
    return 'pass'


def run(args):
    signal.signal(signal.SIGTERM, lambda *_: sys.exit(143))  # so that the run's processes are ended
    out = args.out.resolve()
    out.mkdir(parents=True, exist_ok=True)
    root = build_rootfs(args.cache.resolve())
    if not args.worker:
        subprocess.run(['sh', str(REPOSITORY / 'runtime/tools/build_linux.sh'), str(out / 'build')], check=True)
        args.worker = out / 'build/vmia'
    args.worker = Path(args.worker).resolve()
    (root / 'apps/run.sh').write_bytes((HERE / 'guest/run.sh').read_bytes())
    install_ca(root)
    selected = [w for w in WORKLOADS if not args.only or any(fnmatch.fnmatch(w, p) for p in args.only)]
    comparators = [c for c in ('native', 'vmia', 'wine') if c not in args.skip]
    if not args.wine_worker and 'wine' in comparators:
        comparators.remove('wine')
    if 'wine' in comparators:
        args.wine_worker = args.wine_worker.resolve()
        args.wine_pack = pack_for_wine(root, out)
        args.wine_upper = out / 'wine' / 'upper'
    results_path = out / 'results.json'
    document = {'schema': SCHEMA, 'host': host_info(), 'build': build_info(args), 'workloads': {}}
    if results_path.exists() and args.resume:
        document['workloads'] = json.loads(results_path.read_text()).get('workloads', {})
    for workload in selected:
        entry = document['workloads'].setdefault(workload, {'what': WORKLOADS[workload][1]})
        for comparator in comparators:
            print(f'apps: {workload} {comparator} ...', end='', flush=True)
            result = run_one(comparator, workload, root, out, args)
            entry[comparator] = result
            state = 'ok' if result['status'] == 0 and not result['timed_out'] else result['signature']
            print(f' {result["seconds"]:.1f}s {state}', flush=True)
        native = entry.get('native')
        for comparator in ('vmia', 'wine'):
            if comparator in entry:
                entry[comparator]['verdict'] = verdict(native, entry[comparator])
                if native and native['seconds']:
                    entry[comparator]['ratio'] = round(entry[comparator]['seconds'] / native['seconds'], 2)
        results_path.write_text(json.dumps(document, indent=2) + '\n')
    (out / 'matrix.md').write_text(report(document))
    print(f'apps: {results_path}, {out / "matrix.md"}')
    shutil.rmtree(out / 'wine', ignore_errors=True)  # the pack is as large as the rootfs
    # Failed: a workload that passes natively and not under a worker (or with another answer).
    failed = [f'{workload} ({comparator}: {entry[comparator]["verdict"]})'
              for workload, entry in document['workloads'].items() if workload in selected
              for comparator in ('vmia', 'wine') if entry.get(comparator, {}).get('verdict') in ('fail', 'mismatch')]
    if failed:
        print('apps: failed: ' + ', '.join(failed))
    return 1 if failed else 0


def host_info():
    return {'machine': platform.machine(), 'kernel': platform.release(), 'cpus': os.cpu_count(),
            'load': os.getloadavg()[0]}


def build_info(args):
    commit = subprocess.run(['git', '-C', str(REPOSITORY), 'rev-parse', 'HEAD'], capture_output=True,
                            text=True).stdout.strip()
    dirty = bool(subprocess.run(['git', '-C', str(REPOSITORY), 'status', '--porcelain', '--untracked-files=no'],
                                capture_output=True, text=True).stdout.strip())
    return {'commit': commit, 'dirty': dirty, 'worker': str(args.worker),
            'wine_worker': str(args.wine_worker) if args.wine_worker else None}


# The matrix

def report(document):
    build = document['build']
    lines = [f'# vmia application matrix: {build["commit"][:12]}{" (dirty tree)" if build["dirty"] else ""}', '',
             f'Host: {document["host"]["machine"]}, Linux {document["host"]["kernel"]}, '
             f'{document["host"]["cpus"]} CPUs, load {document["host"]["load"]:.1f} at the start. '
             'Times are wall clock of the whole workload, one run each, on a shared machine: ratios are '
             'indicative. The answer is the workload\'s RESULT lines, which must match native\'s.', '']
    for comparator, title in (('vmia', 'Linux x86-64 worker'), ('wine', 'Windows x64 worker under wine')):
        rows = [(w, e) for w, e in document['workloads'].items() if comparator in e]
        if not rows:
            continue
        lines += [f'## {title}', '', '| App | Workload | Native | vmia | Verdict | Ratio | Failure signature |',
                  '| --- | --- | --- | --- | --- | --- | --- |']
        for workload, entry in rows:
            app, _, name = workload.partition('.')
            native, other = entry.get('native'), entry[comparator]
            lines.append(f'| {app} | {name}: {entry["what"]} | {cell(native)} | {cell(other)} | '
                         f'{other.get("verdict", "?")} | {ratio(other)} | {escape(other["signature"]) or ""} |')
        counts = {}
        for _, entry in rows:
            counts[entry[comparator].get('verdict')] = counts.get(entry[comparator].get('verdict'), 0) + 1
        lines += ['', ', '.join(f'{k}: {v}' for k, v in sorted(counts.items(), key=lambda kv: str(kv[0]))), '']
    return '\n'.join(lines) + '\n'


def cell(result):
    if not result:
        return '-'
    if result['timed_out']:
        return f'timeout ({result["limit"]:.0f} s)'
    answer = '; '.join(result['results'])
    answer = answer if len(answer) <= 60 else answer[:57] + '...'
    state = 'ok' if result['status'] == 0 else f'exit {result["status"]}'
    return escape(f'{state} {result["seconds"]:.1f} s' + (f' `{answer}`' if answer else ''))


def ratio(result):
    return f'{result["ratio"]:.1f}x' if result.get('ratio') and result.get('verdict') == 'pass' else ''


def escape(text):
    return text.replace('|', '\\|').replace('\n', ' ')


def main():
    parser = argparse.ArgumentParser(description=__doc__, formatter_class=argparse.RawDescriptionHelpFormatter)
    commands = parser.add_subparsers(dest='command', required=True)
    p = commands.add_parser('rootfs')
    p.add_argument('--cache', type=Path, default=DEFAULT_CACHE)
    p = commands.add_parser('run')
    p.add_argument('--out', type=Path, required=True)
    p.add_argument('--cache', type=Path, default=DEFAULT_CACHE)
    p.add_argument('--worker', type=Path, help='the Linux vmia to run (default: build one into OUT/build)')
    p.add_argument('--wine-worker', type=Path, help='elfrun-engine-test.exe: also run under wine')
    p.add_argument('--wine', default=os.environ.get('WINE', 'wine'))
    p.add_argument('--wineprefix', default=os.environ.get('WINEPREFIX', str(Path.home() / '.wine')))
    p.add_argument('--only', nargs='*', help='workload name patterns (fnmatch), e.g. "go.*" redis.persist')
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
    if args.command == 'rootfs':
        build_rootfs(args.cache.resolve())
    elif args.command == 'run':
        sys.exit(run(args))
    elif args.command == 'report':
        text = report(json.loads(args.results.read_text()))
        if args.out:
            args.out.write_text(text)
        else:
            sys.stdout.write(text)
    else:
        for name, (seconds, what) in WORKLOADS.items():
            print(f'{name:20} {what}')


if __name__ == '__main__':
    main()
