# Excerpts removed from tests/elf-runtime/suite.py when the macOS native probe was archived
# (the --backend macos-poc adapter, --poc-dir, and the probe-only case rewrite.x18-interrupt).
# They are not runnable on their own; see ../../README.md for the commit that ran them.


ALPINE_ARM64 = {
    '/bin/busybox': '47a73e1bab69d71367333bf164b23089ba40b6af6df3be344c19c1594faaeed5',
    '/lib/ld-musl-aarch64.so.1': 'c51792635038f3fcfb27f44f977181c5bb043150a0d3074e0db7e3b3477a0ce0',
}

MAC_CASES = ('rewrite.x18-interrupt', 'isolation.raw-open')

def with_fds(command, *files):
    if len(files) == 1:
        shell = 'file=$1; shift; exec "$@" 3<"$file"'
    else:
        shell = 'elf=$1; interp=$2; shift 2; exec "$@" 3<"$elf" 4<"$interp"'
    return ['/bin/bash', '-c', shell, 'elf-test', *files, *command]


@contextmanager
def sandboxed_worker(poc):
    # In this local setup secinitd cannot initialize an executable under Documents.
    with tempfile.TemporaryDirectory(prefix='elf-runtime-tests-', dir='/private/tmp') as temporary:
        bundle = Path(temporary) / 'NativeELFProbe.app'
        worker = bundle / 'Contents/MacOS/NativeELFProbe'
        worker.parent.mkdir(parents=True)
        shutil.copy2(poc / 'Info.plist', bundle / 'Contents/Info.plist')
        shutil.copy2(poc / 'run', worker)
        expect(run(['/usr/bin/codesign', '--force', '--sign', '-', '--options', 'runtime',
                    '--entitlements', poc / 'sandbox.plist', bundle]), 0)
        expect(run(['/usr/bin/codesign', '--verify', '--strict', bundle]), 0)
        yield worker

def macos_fixture(rootfs, fixture):
    require(fixture.architecture == 'aarch64', 'macos-poc requires AArch64 ELF')
    for guest_path, expected in ALPINE_ARM64.items():
        path = rootfs / guest_path.lstrip('/')
        actual = hashlib.sha256(path.read_bytes()).hexdigest()
        require(actual == expected, f'{guest_path} does not match the PoC rewrite fixture: {actual}')

def check_interrupt(poc):
    command = with_fds([poc / 'run', '--check-interrupt'], poc / 'interrupt.elf')
    counts = []
    for name, value, environment in (
        ('physical', 0, clean_environment(KEEP_PHYSICAL_X18='1')),
        ('virtual', 12345, clean_environment()),
    ):
        result = run(command, environment=environment)
        expect(result, 0)
        matched = re.fullmatch(rb'(physical|virtual) x18: ([0-9]+) after ([0-9]+) signals delivered inside the loop\n',
                               result.stdout)
        require(matched and matched[1].decode() == name and int(matched[2]) == value and int(matched[3]) > 0,
                f'invalid {name} interrupt result: {result.stdout!r}')
        counts.append(int(matched[3]))
    return {'signals_in_physical_loop': counts[0], 'signals_in_virtual_loop': counts[1]}


def check_isolation(poc, worker, control_dir):
    # The test only accesses a new marker it creates itself.
    with tempfile.TemporaryDirectory(prefix='elf-runtime-marker-', dir=control_dir) as temporary:
        marker = Path(temporary) / 'host-only.txt'
        marker.write_bytes(b'ELF runtime sandbox regression fixture\n')
        expect(run([poc / 'run', '--check-sandbox', marker]), 0, b'raw Darwin open: allowed\n')
        blocked = run([worker, '--check-sandbox', marker], cwd=worker.parent)
        expect(blocked, 77)
        matched = re.fullmatch(rb'raw Darwin open: .* \(errno (1|13)\)\n', blocked.stdout)
        require(matched, f'expected EPERM/EACCES from the host kernel, got {blocked.stdout!r}')
        return {'sandbox_errno': int(matched[1])}

# From execute(), guest():
    def guest(arguments, payload, executable=None):
        if args.backend == 'macos-runtime':
            return run([worker, 'run', '--rootfs', args.rootfs, '/bin/busybox', *arguments], payload)
        if executable:
            command = with_fds([executable, *arguments], fixture.binary, fixture.interpreter)
            return run(command, payload, cwd=worker.parent)
        return run([fixture.interpreter, fixture.binary, *arguments], payload)

# From execute(), the ABI cases:
                    elif case in ABI_CASES:
                        if args.backend == 'macos-poc':
                            for executable in (args.poc_dir / 'run', worker):
                                try:
                                    check_abi(case, lambda a, p: guest(a, p, executable), fixture.architecture)
                                except AssertionError as error:
                                    raise AssertionError(f'{executable.name}: {error}') from error
                        else:
                            check_abi(case, guest, fixture.architecture)

# From execute(), the thread cases with --thread-fixtures:
                            elif worker:
                                command = with_fds([worker, '--thread-fixture', name, *arguments],
                                                   binary, fixture.interpreter)
                                expect(run(command, cwd=worker.parent), 0, stdout)

# From execute(), the end of the case dispatch:
                    elif case == 'rewrite.x18-interrupt':
                        record.update(check_interrupt(args.poc_dir))
                    elif args.backend == 'macos-runtime':
                        source = 'raw_darwin_aarch64.S'
                        probe = cross_compile_pie(source)
                        control = compile_fixture(source, output='raw-darwin-control')
                        check_runtime_isolation(case, worker, control, probe, args.control_dir)
                    else:
                        record.update(check_isolation(args.poc_dir, worker, args.control_dir))

# From main(), argument parsing and validation:
    parser.add_argument('--backend', choices=('macos-poc', 'macos-runtime', 'windows-runtime', 'linux-native'))
    parser.add_argument('--rootfs', type=lambda path: Path(path).resolve())
    parser.add_argument('--poc-dir', type=lambda path: Path(path).resolve())

            print(f'{case}\tmacos-poc, macos-runtime, windows-runtime, linux-native (with rootfs)')
        for case in MAC_CASES:
            backend = 'macos-poc, macos-runtime' if case == 'isolation.raw-open' else 'macos-poc'
            print(f'{case}\t{backend}')

            print(f'{case}\tlinux-native, macos-poc (prebuilt fixtures){macos}{windows}')

    if GVISOR_COMMON_CASE in (args.case or ()) and (not args.gvisor_elf or args.backend == 'macos-poc'):
        parser.error('gvisor.common requires --gvisor-elf on Linux or a runtime worker')

    if cli_selected and (not args.rootfs or args.backend == 'macos-poc'
                         or (args.backend == 'linux-native' and not args.linux_chroot)):
        parser.error('CLI cases require an Alpine --rootfs with ripgrep, Vim and tmux and --linux-chroot on Linux')

    if args.backend == 'macos-poc':
        if not (args.poc_dir and args.control_dir and args.rootfs):
            parser.error('macos-poc requires --poc-dir, --control-dir and --rootfs')
        if set(args.case or ()) - set(ABI_CASES + MAC_CASES + tuple(THREAD_CASES)):
            parser.error('the selected fixtures are unavailable on macos-poc')
        if not args.thread_fixtures and set(args.case or ()) & set(THREAD_CASES):
            parser.error('macos-poc thread cases require --thread-fixtures')
        cases = args.case or (ABI_CASES + MAC_CASES + (tuple(THREAD_CASES) if args.thread_fixtures else ()))

# From main(), running the backend:
        if args.backend == 'macos-poc':
            macos_fixture(args.rootfs, fixture)
            with sandboxed_worker(args.poc_dir) as worker:
                results = execute(args, cases, fixture, host_arch, worker)
