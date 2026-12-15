"""The comparators of tests/perf/bench.py: each turns "run this guest command in this root" into a
host command.

A guest command is written with guest paths. There are five roots (workloads.py):

  bench    a minimal root of the run's own (OUT/root) holding the static programs, under /bench/run
  alpine   the benchmark rootfs (rootfs.py), with the same /bench/run copied in
  host     the host's own file system, for programs linked against the host's C library
  overlay  the bench root as the read-only lower layer of an overlay, over an upper layer made
           empty for each run (vmia's --upper); native runs it as the bench root
  image    the bench root, read-only and declared immutable for the run (vmia's
           --root DIR:immutable: its names and stats kept in core); native runs it as the
           bench root

Every runner gets the same small environment (ENVIRONMENT), so that what the host's shell happens
to export does not reach one comparator and not another.
"""

from dataclasses import dataclass, field
import os
from pathlib import Path
import shutil
import subprocess
import tempfile
import uuid

ENVIRONMENT = {'PATH': '/usr/local/bin:/usr/bin:/bin:/usr/sbin:/sbin', 'HOME': '/root', 'LANG': 'C', 'TERM': 'dumb'}


@dataclass
class Launch:
    """A host command ready to start: argv, environment, working directory, and what to do in the
    child before exec (every runner passes one, so that every comparator is started the same way)."""
    argv: list
    env: dict
    cwd: str
    chroot: str = None
    cleanup: list = field(default_factory=list)

    def preexec(self):
        if self.chroot:
            os.chroot(self.chroot)
            os.chdir('/')

    def finish(self):
        for step in self.cleanup:
            step()


class Runner:
    """One comparator configuration. `family` groups configurations for n/a reasons; `config` is
    recorded with each result; `indicative` marks timings that only catch large regressions."""
    family = ''
    indicative = False
    # Starting through something that boots (a sandbox, a VM) is part of the startup number;
    # the report says so next to it.
    startup_note = ''
    # The CPUs this comparator runs on, when not the case's ('single', 'pair', 'all'; bench.py).
    pin = None

    def __init__(self, label, config):
        self.label = label
        self.config = config

    def unavailable(self):
        """Why this comparator cannot run here, or None."""
        return None

    def roots(self):
        """The roots this comparator can run commands in."""
        return ('bench', 'alpine', 'host')

    def stats_debug(self):
        """The debugging switches that make the engine print its statistics, or None."""
        return None

    def profile_debug(self):
        """The debugging switches of a run sampled by perf, or None."""
        return None

    def launch(self, argv, root, cwd, env=None, debug=()):
        raise NotImplementedError

    def versions(self):
        return {}

    def close(self):
        """Ends what the runner keeps between runs (bench.py calls it once at the end)."""


def guest_to_host(path, root_dir):
    return str(Path(root_dir) / str(path).lstrip('/'))


def bench_to_host(argv, root_dir):
    """ARGV with its guest paths under /bench made host paths in ROOT_DIR."""
    return [guest_to_host(arg, root_dir) if arg == '/bench' or str(arg).startswith('/bench/') else arg
            for arg in argv]


class Native(Runner):
    family = 'native'

    def __init__(self, roots, chroot=True):
        # chroot False (bench.py --rootless): the run's own roots' programs run where they are,
        # their /bench paths given as host paths (as QEMU gets them), without root; the benchmark
        # rootfs, whose programs need its C library at /, cannot run so.
        super().__init__('native', {'comparator': 'native'})
        self.root_dirs = roots
        self.chroot = chroot

    def roots(self):
        if not self.chroot:
            return ('bench', 'host', 'overlay', 'image')
        return ('bench', 'alpine', 'host', 'overlay', 'image')

    def launch(self, argv, root, cwd, env=None, debug=()):
        environment = {**ENVIRONMENT, **(env or {})}
        if root == 'host':
            return Launch(list(argv), environment, cwd)
        if not self.chroot:
            directory = self.root_dirs[root]
            return Launch(bench_to_host(argv, directory), environment, guest_to_host(cwd, directory))
        # chroot in the child, as the worker confines the guest to the root.
        directory = self.root_dirs[root]
        launch = Launch(list(argv), environment, '/', chroot=directory)
        launch.cwd = cwd
        return launch


class Vmia(Runner):
    """The Linux x86-64 worker (runtime/tools/build_linux.sh)."""
    family = 'vmia'

    def __init__(self, worker, roots, cpu, name=None, cpu_option=True):
        # `name`: another build of the worker, compared with the run's own (bench.py --worker).
        # `cpu_option` False: the worker shows the guest its own CPU and takes no --cpu (the Linux
        # AArch64 worker).
        super().__init__(f'vmia-{name}' if name else 'vmia-shadow' + ('' if cpu == 'host' else f'-{cpu}'),
                         {'comparator': 'vmia', 'backend': 'linux', 'engine': 'shadow', 'cpu': cpu,
                          **({'build': name} if name else {})})
        self.worker = worker
        self.root_dirs = roots
        self.cpu_option = cpu_option
        # The state directory, where vmia keeps translations between runs
        # (runtime/refactor/30-persistent-translations.md), is this run's own: a case's warmup fills
        # it, and its measured repetitions start as a user's second run does. Nothing of another run
        # or build is in it.
        self.state_dir = tempfile.mkdtemp(prefix='vmia-perf-state-')

    def roots(self):
        return ('bench', 'alpine', 'host', 'overlay', 'image')

    def stats_debug(self):
        return ('shadow-stats',)

    def profile_debug(self):
        # The engine names its translated code for perf (/tmp/perf-PID.map).
        return ('shadow-perfmap',)

    def launch(self, argv, root, cwd, env=None, debug=()):
        command = [str(self.worker), 'run', *(['--cpu', self.config['cpu']] if self.cpu_option else [])]
        for switch in debug:
            command += ['--debug', switch]
        for name, value in {**ENVIRONMENT, **(env or {})}.items():
            command += ['-e', f'{name}={value}']
        cleanup = []
        if root == 'host':
            # The host's root is not confined: the guest starts in the host's working directory.
            command += ['--root', '/']
            cwd_host = cwd
        else:
            command += ['--root', self.root_dirs[root] + (':immutable' if root == 'image' else '')]
            if root == 'overlay':
                upper = tempfile.mkdtemp(prefix='vmia-perf-upper-')
                command += ['--upper', upper]
                cleanup.append(lambda: shutil.rmtree(upper, ignore_errors=True))
            # The guest starts at its root; cases pass absolute paths.
            cwd_host = guest_to_host(cwd, self.root_dirs[root])
        return Launch([*command, *argv], {**ENVIRONMENT, 'VMIA_HOME': self.state_dir}, cwd_host, cleanup=cleanup)


class VmiaWasm(Runner):
    """vmia.wasm (runtime/tools/build_wasm.sh) in Node through runtime/embed/js/node.mjs, the guest's
    root the bench root packed into an image (bench.py packs it once; what the guest writes stays in
    the instance's memory). Each run starts Node and compiles the module: that is in the startup
    numbers; in-guest timings exclude it."""
    family = 'vmia-wasm'
    startup_note = 'includes starting Node and compiling vmia.wasm'

    # What is added to the program's guest path: another build of it in the pack (VmiaWasm32; on an
    # AArch64 host the x86-64 build of the five set's programs, bench.py).
    program_suffix = ''

    def __init__(self, node, embedder, module, pack, program_suffix=None):
        super().__init__(*self.identity())
        self.node = node
        self.embedder = embedder
        self.module = module
        self.pack = pack
        if program_suffix is not None:
            self.program_suffix = program_suffix

    def identity(self):
        return 'vmia-wasm', {'comparator': 'vmia', 'backend': 'wasm-node', 'engine': 'wasm', 'cpu': 'default'}

    def unavailable(self):
        if not shutil.which(self.node):
            return f'{self.node} not found'
        return None

    def roots(self):
        return ('bench',)

    def launch(self, argv, root, cwd, env=None, debug=()):
        command = [self.node, str(self.embedder), '--wasm', str(self.module), '--image', f'bench={self.pack}', 'run']
        for switch in debug:
            command += ['--debug', switch]
        for name, value in {**ENVIRONMENT, **(env or {})}.items():
            command += ['-e', f'{name}={value}']
        if cwd != '/':
            command += ['-w', cwd]
        argv = [argv[0] + self.program_suffix, *argv[1:]] if self.program_suffix else list(argv)
        return Launch([*command, 'bench', *argv], dict(ENVIRONMENT), str(Path(self.pack).parent))

    def versions(self):
        try:
            return {'node': subprocess.run([self.node, '--version'], capture_output=True, text=True).stdout.strip()}
        except OSError:
            return {}


class VmiaWasm32(VmiaWasm):
    """vmia's native wasm32 channel (refactor/54-native-wasm-guest.md): the same vmia.wasm in Node and
    the same pack, running the program's wasm32 build (vmia-cc, PROGRAM.vmia.wasm beside it in the
    pack), which V8 compiles as it is; vmia executes its system calls."""
    family = 'vmia-wasm32'
    startup_note = 'includes starting Node, compiling vmia.wasm and the guest module'
    program_suffix = '.vmia.wasm'

    def identity(self):
        return 'vmia-wasm32', {'comparator': 'vmia', 'backend': 'wasm-node', 'engine': 'native-wasm32',
                               'cpu': 'default'}


class Wasi(Runner):
    """A plain WASI (preview 1) build of the program in a WebAssembly engine without vmia: Node's own
    WASI (tests/perf/wasi_run.mjs; the same V8 as vmia.wasm) or Wasmtime (tests/perf/wasi_run.py over
    the `wasmtime` package). The program is PROGRAMS/NAME.wasi.wasm for the guest path
    /bench/run/NAME. It sees no file system: only cases that need none can run so."""
    family = 'wasi'

    def __init__(self, engine, programs, node=None, python=None):
        label = {'node': 'wasi-node', 'wasmtime': 'wasmtime'}[engine]
        super().__init__(label, {'comparator': 'wasi', 'engine': engine})
        self.engine = engine
        self.programs = Path(programs)
        self.node = node
        self.python = python
        self.startup_note = ('includes starting Node and compiling the module' if engine == 'node' else
                             'includes starting Python and compiling the module (Cranelift)')
        self.environment = dict(ENVIRONMENT)
        if engine == 'wasmtime' and os.environ.get('PYTHONPATH'):
            # Where the pinned wasmtime package was installed, when not in the interpreter's own path.
            self.environment['PYTHONPATH'] = os.environ['PYTHONPATH']

    def unavailable(self):
        if self.engine == 'node':
            return None if self.node and shutil.which(self.node) else f'{self.node or "node"} not found'
        probe = subprocess.run([self.python, '-c', 'import wasmtime'], env=self.environment, capture_output=True)
        if probe.returncode:
            return 'the wasmtime package is not installed (pip install --require-hashes -r tests/perf/five-requirements.txt)'
        return None

    def roots(self):
        return ('bench',)

    def launch(self, argv, root, cwd, env=None, debug=()):
        module = self.programs / (Path(argv[0]).name + '.wasi.wasm')
        here = Path(__file__).resolve().parent
        if self.engine == 'node':
            command = [self.node, '--no-warnings', str(here / 'wasi_run.mjs'), str(module)]
        else:
            command = [self.python, str(here / 'wasi_run.py'), str(module)]
        return Launch([*command, *argv[1:]], self.environment, str(self.programs))

    def versions(self):
        try:
            if self.engine == 'node':
                return {'node': subprocess.run([self.node, '--version'], capture_output=True, text=True).stdout.strip()}
            version = subprocess.run([self.python, '-c', 'import wasmtime, importlib.metadata as m; '
                                      'print(m.version("wasmtime"))'], env=self.environment, capture_output=True,
                                     text=True).stdout.strip()
            return {'wasmtime': version}
        except OSError:
            return {}


class VmiaWine(Runner):
    """The Windows x64 worker's engine-test build under wine. Its numbers are indicative only:
    wine is Win32 on Linux, so neither its system calls nor its process creation are Windows'."""
    family = 'vmia-wine'
    indicative = True

    def __init__(self, worker, wine, prefix, roots, cpu, name=None):
        super().__init__(f'vmia-wine-{name}' if name else 'vmia-wine-shadow' + ('' if cpu == 'host' else f'-{cpu}'),
                         {'comparator': 'vmia', 'backend': 'windows-wine', 'engine': 'shadow', 'cpu': cpu,
                          **({'build': name} if name else {})})
        self.worker = worker
        self.wine = wine
        self.prefix = prefix
        self.root_dirs = roots

    def unavailable(self):
        if not shutil.which(self.wine):
            return 'wine not found'
        return None

    def roots(self):
        # The guest's root is empty (the image scratch), and the run's /bench is mounted in it.
        return ('bench',)

    @staticmethod
    def windows_path(path):
        return 'Z:' + str(path).replace('/', '\\')

    def launch(self, argv, root, cwd, env=None, debug=()):
        base = self.root_dirs['bench']
        command = [self.wine, self.windows_path(self.worker), 'run', '--cpu', self.config['cpu'],
                   '-v', f'{self.windows_path(Path(base) / "bench")}:/bench']
        for name, value in {**ENVIRONMENT, **(env or {})}.items():
            command += ['-e', f'{name}={value}']
        for setting in debug:
            command += ['--debug', setting]
        environment = {'PATH': ENVIRONMENT['PATH'], 'HOME': ENVIRONMENT['HOME'], 'WINEPREFIX': self.prefix,
                       'WINEDEBUG': '-all'}
        return Launch([*command, 'scratch', *argv], environment, guest_to_host(cwd, base))

    def versions(self):
        try:
            return {'wine': subprocess.run([self.wine, '--version'], capture_output=True, text=True).stdout.strip()}
        except OSError:
            return {}


class Runsc(Runner):
    """gVisor: `runsc run` on an OCI bundle made for each run. The sandbox boot is in the startup
    numbers; in-guest timings exclude it."""
    family = 'runsc'
    startup_note = 'includes booting the gVisor sandbox'
    # gVisor runs on every CPU of the case set: its systrap platform hands each system call from
    # the stub thread to the sentry and back while the other side spins on another CPU. Confined
    # to one or two CPUs every call becomes scheduler round trips (getpid 23-30 us here, against
    # 3-5 us unpinned), which would measure the pinning, not gVisor.
    pin = 'all'

    def __init__(self, runsc, platform, roots, state_dir):
        super().__init__(f'runsc-{platform}', {'comparator': 'runsc', 'platform': platform})
        self.runsc = runsc
        self.platform = platform
        self.root_dirs = roots
        self.state_dir = Path(state_dir)

    def unavailable(self):
        if not self.runsc or not os.access(self.runsc, os.X_OK):
            return 'runsc not found (pass --runsc)'
        return None

    def launch(self, argv, root, cwd, env=None, debug=()):
        import json
        bundle = self.state_dir / 'bundles' / uuid.uuid4().hex[:12]
        bundle.mkdir(parents=True)
        environment = {**ENVIRONMENT, **(env or {})}
        mounts = [{'destination': '/proc', 'type': 'proc', 'source': 'proc'},
                  {'destination': '/dev', 'type': 'tmpfs', 'source': 'tmpfs'}]
        if root == 'host':
            # The host's file system, read-only; the case's work directory writable through the gofer.
            root_path, readonly = '/', True
            mounts.append({'destination': cwd, 'type': 'bind', 'source': cwd, 'options': ['rbind', 'rw']})
        else:
            root_path, readonly = self.root_dirs[root], False
        spec = {
            'ociVersion': '1.0.0',
            'process': {'terminal': False, 'user': {'uid': 0, 'gid': 0}, 'args': list(argv),
                        'env': [f'{k}={v}' for k, v in environment.items()], 'cwd': cwd,
                        'capabilities': {}},
            'root': {'path': root_path, 'readonly': readonly},
            'hostname': 'bench',
            'mounts': mounts,
            'linux': {'namespaces': [{'type': 'pid'}, {'type': 'ipc'}, {'type': 'uts'}, {'type': 'mount'},
                                     {'type': 'network'}]},
        }
        (bundle / 'config.json').write_text(json.dumps(spec))
        container = 'bench-' + bundle.name
        state = self.state_dir / 'state'
        command = [self.runsc, '--root', str(state), f'--platform={self.platform}', '--network=none',
                   '--ignore-cgroups', '--overlay2=none', 'run', '--bundle', str(bundle), container]

        def remove():
            subprocess.run([self.runsc, '--root', str(state), 'delete', '-force', container],
                           stdout=subprocess.DEVNULL, stderr=subprocess.DEVNULL)
            shutil.rmtree(bundle, ignore_errors=True)
        return Launch(command, {'PATH': ENVIRONMENT['PATH']}, '/', cleanup=[remove])

    def versions(self):
        try:
            out = subprocess.run([self.runsc, '--version'], capture_output=True, text=True).stdout
            return {'runsc': out.splitlines()[0].split()[-1]}
        except (OSError, IndexError):
            return {}


class Qemu(Runner):
    """QEMU user mode, TCG on the host's own architecture: the emulation reference. It does not
    follow execve (on a same-architecture host the new program runs natively), so cases that
    exec are n/a for it."""
    family = 'qemu'

    def __init__(self, qemu, roots):
        super().__init__('qemu', {'comparator': 'qemu'})
        self.qemu = qemu
        self.root_dirs = roots

    def unavailable(self):
        if not shutil.which(self.qemu):
            return 'qemu-x86_64 not found'
        return None

    def launch(self, argv, root, cwd, env=None, debug=()):
        environment = {**ENVIRONMENT, **(env or {})}
        if root == 'host':
            return Launch([self.qemu, '-cpu', 'max', *argv], environment, cwd)
        # -L makes QEMU look up the interpreter and libraries in the root. It does not confine the
        # program, which sees the host's file system: arguments that are the run's guest paths
        # (/bench/...) are given as host paths.
        directory = self.root_dirs[root]
        args = [guest_to_host(a, directory) if a.startswith('/bench/') else a for a in argv[1:]]
        return Launch([self.qemu, '-cpu', 'max', '-L', directory, guest_to_host(argv[0], directory), *args],
                      environment, guest_to_host(cwd, directory))

    def versions(self):
        try:
            out = subprocess.run([self.qemu, '--version'], capture_output=True, text=True).stdout
            return {'qemu': out.split()[2]}
        except (OSError, IndexError):
            return {}


class Firecracker(Runner):
    """A Firecracker microVM booting the benchmark rootfs (with the run's /bench/run in it) as an
    ext4 image. Its init (written into the image) mounts /proc, /sys and /tmp, brings up lo, runs
    the command, prints the exit status and powers off; the command's output arrives on the serial
    console, which is the firecracker process's stdout, with the kernel quiet. Each launch is a
    VM boot, so the startup cases include it (as runsc's include its sandbox). Needs /dev/kvm, a
    firecracker binary and an uncompressed x86-64 kernel (vmlinux) with virtio-blk and ext4."""
    family = 'firecracker'
    startup_note = 'includes booting the microVM'
    INIT = """#!/bin/sh
mount -t proc proc /proc; mount -t sysfs sys /sys; mount -t tmpfs tmp /tmp
ip link set lo up 2>/dev/null || ifconfig lo 127.0.0.1 up
echo "$1" | base64 -d >/tmp/command
sh /tmp/command
echo "firecracker-exit $?" >&2
sync
reboot -f
"""

    def __init__(self, firecracker, kernel, roots, state_dir):
        super().__init__('firecracker', {'comparator': 'firecracker'})
        self.firecracker = firecracker
        self.kernel = kernel
        self.root_dirs = roots
        self.state_dir = Path(state_dir)
        self.image = None

    def unavailable(self):
        if not os.access('/dev/kvm', os.R_OK | os.W_OK):
            return 'no /dev/kvm on this host'
        if not self.firecracker or not shutil.which(self.firecracker):
            return 'firecracker not found (pass --firecracker)'
        if not self.kernel or not os.path.exists(self.kernel):
            return 'no guest kernel (pass --kernel VMLINUX)'
        if 'alpine' not in self.root_dirs:
            return 'needs the benchmark rootfs'
        return None

    def roots(self):
        # Both run in the rootfs image, which has /bench/run at the same guest paths.
        return ('bench', 'alpine')

    def make_image(self):
        """The rootfs as an ext4 image, made once per run (the VM writes to it)."""
        if self.image is None:
            source = Path(self.root_dirs['alpine'])
            (source / 'bench/firecracker-init').write_text(self.INIT)
            (source / 'bench/firecracker-init').chmod(0o755)
            used = int(subprocess.run(['du', '-sk', str(source)], capture_output=True, text=True,
                                      check=True).stdout.split()[0])
            self.state_dir.mkdir(parents=True, exist_ok=True)
            self.image = self.state_dir / 'rootfs.ext4'
            subprocess.run(['mkfs.ext4', '-q', '-F', '-d', str(source), str(self.image), f'{used + 1024 * 1024}k'],
                           check=True)
        return self.image

    def launch(self, argv, root, cwd, env=None, debug=()):
        import base64
        import json
        import shlex
        environment = {**ENVIRONMENT, **(env or {})}
        assignments = ' '.join(f'{k}={shlex.quote(v)}' for k, v in environment.items())
        command = (f'mkdir -p {shlex.quote(cwd)} /bench/work && cd {shlex.quote(cwd)} && '
                   f'env -i {assignments} {shlex.join(argv)}')
        encoded = base64.b64encode(command.encode()).decode()
        config = {
            'boot-source': {'kernel_image_path': self.kernel,
                            'boot_args': f'console=ttyS0 reboot=k panic=1 pci=off quiet loglevel=0 '
                                         f'init=/bench/firecracker-init -- {encoded}'},
            'drives': [{'drive_id': 'rootfs', 'path_on_host': str(self.make_image()), 'is_root_device': True,
                        'is_read_only': False}],
            # Two vCPUs, for the two-party cases; the VM's threads inherit the run's pinning.
            'machine-config': {'vcpu_count': 2, 'mem_size_mib': 2048},
        }
        path = self.state_dir / f'vm-{uuid.uuid4().hex[:12]}.json'
        path.write_text(json.dumps(config))
        return Launch([self.firecracker, '--no-api', '--config-file', str(path)], {'PATH': ENVIRONMENT['PATH']}, '/',
                      cleanup=[path.unlink])

    def close(self):
        if self.image:
            self.image.unlink(missing_ok=True)
            (Path(self.root_dirs['alpine']) / 'bench/firecracker-init').unlink(missing_ok=True)

    def versions(self):
        try:
            out = subprocess.run([self.firecracker, '--version'], capture_output=True, text=True).stdout
            return {'firecracker': out.split()[1]}
        except (OSError, IndexError):
            return {}
