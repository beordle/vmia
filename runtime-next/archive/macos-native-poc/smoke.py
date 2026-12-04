from pathlib import Path
import shutil
from statistics import median
import subprocess
import sys
import tempfile


base = Path(__file__).resolve().parent
rootfs = base.parents[1] / 'work/mac-linux-smoke/arm64-rootfs'
marker = rootfs.parent / 'host-only-test.txt'


def launch(executable, args, input_data=None):
    command = [
        '/bin/bash', '-c',
        'root=$1; shift; exec "$@" 3<"$root/bin/busybox" 4<"$root/lib/ld-musl-aarch64.so.1"',
        'launch', rootfs, executable, *args,
    ]
    return subprocess.run(command, capture_output=True, input=input_data)


def verify(executable, trials):
    cases = [
        (['uname', '-m'], b'', b'aarch64\n'),
        (['wc', '-l'], b'one two\nthree\n', b'2\n'),
        (['sha256sum'], b'abc', b'ba7816bf8f01cfea414140de5dae2223b00361a396177a9cb410ff61f20015ad  -\n'),
    ]
    failures = 0
    for _ in range(trials):
        for args, input_data, expected in cases:
            result = launch(executable, args, input_data)
            if result.returncode != 0 or result.stdout != expected:
                print(f'{args} exit={result.returncode} stdout={result.stdout!r} stderr={result.stderr!r}')
                failures += 1
    print(f'{executable.name}: {trials * len(cases) - failures}/{trials * len(cases)} smoke checks passed')
    return failures == 0


with tempfile.TemporaryDirectory(prefix='codex-elf-app-', dir='/private/tmp') as temporary:
    bundle = Path(temporary) / 'NativeELFProbe.app'
    worker = bundle / 'Contents/MacOS/NativeELFProbe'
    worker.parent.mkdir(parents=True)
    shutil.copy2(base / 'Info.plist', bundle / 'Contents/Info.plist')
    shutil.copy2(base / 'run', worker)
    subprocess.run([
        'codesign', '--force', '--sign', '-', '--options', 'runtime',
        '--entitlements', base / 'sandbox.plist', bundle,
    ], check=True)
    subprocess.run(['codesign', '--verify', '--strict', bundle], check=True)
    subprocess.run([base / 'run', '--check-sandbox', marker], check=True)
    blocked = subprocess.run([worker, '--check-sandbox', marker], cwd=temporary)
    if blocked.returncode != 77:
        raise SystemExit(f'expected EACCES/EPERM from sandboxed executable, got exit {blocked.returncode}')
    normal = verify(base / 'run', 10)
    sandbox = verify(worker, 10)
    if not (normal and sandbox):
        raise SystemExit(1)
    if '--bench' in sys.argv:
        command = ['/bin/bash', '-c', 'exec "$1" --bench 3<"$2"', 'bench', worker, base / 'hotloops.elf']
        sample = subprocess.check_output(command, cwd=temporary, text=True)
        (base / 'benchmark-sandboxed.txt').write_text(sample)
        rows = [list(map(int, line.split()[1:3] + line.split()[4:])) for line in sample.splitlines()]
        for label, index in [('compute', 0), ('memory', 2)]:
            ratio = median(row[index + 1] / row[index] for row in rows)
            print(f'{label}: {ratio:.3f}× ELF/Mach-O median paired thread CPU time, {len(rows)} pairs')
