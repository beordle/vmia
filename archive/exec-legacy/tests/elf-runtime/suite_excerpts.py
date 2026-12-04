# Excerpts removed from tests/elf-runtime/suite.py when the Unicorn + AOT path was archived.
# They are not runnable on their own; see the archive README for the commit that ran them.

def aot_pack_report(stderr, status):
    metrics = re.search(rb'elfrun AOT pack=(\w+) scanned_words=(\d+) region_runs=(\d+)\n', stderr)
    require(metrics and metrics[1] == status.encode(), f'unexpected AOT pack status {stderr[-800:]!r}')
    scanned, regions = int(metrics[2]), int(metrics[3])
    require((scanned == 0) == (status == 'hit'), 'unexpected amount of AOT discovery work')
    return regions




# From check_claude_version:
        metrics = {'elapsed_seconds': round(time.monotonic() - start, 3)}
        if launcher:
            environment = clean_environment(ELFRUN_FIXED_AOT='1', ELFRUN_TRACE='1')
            result = run([*command, '/claude', '--version'], environment=environment, timeout=120)
            expect(result, 0, f'{CLAUDE_VERSION} (Claude Code)\n'.encode())
            zero = re.search(rb'elfrun AOT zero_runs=(\d+) zero_bytes=(\d+)\n', result.stderr)
            require(zero, 'missing Claude AOT counters')
            metrics.update(aot_zero_runs=int(zero[1]), aot_zero_bytes=int(zero[2]))
            head = re.search(rb'elfrun AOT head_runs=(\d+)\n', result.stderr)
            require(head, 'missing AOT side-exit counters')
            metrics.update(aot_head_runs=int(head[1]))
            pinned_interpreter = file_sha256(interpreter) == ALPINE_ARM64[ARM64_MUSL_PATH]
            if pinned_interpreter:
                require(metrics['aot_zero_runs'] > 0, 'Claude --version did not hit the native zero loop')
                require(metrics['aot_head_runs'] > 0, 'Claude --version did not hit a region with side exits')
            pack = run([launcher, 'aot-pack', '--rootfs', root, '/claude'], timeout=120)
            expect(pack, 0)
            path = Path(temporary) / 'claude.aot'
            path.write_bytes(pack.stdout)
            result = run([*command, '/claude', '--version'], timeout=120,
                         environment=environment | {'ELFRUN_AOT_PACK': str(path)})
            expect(result, 0, f'{CLAUDE_VERSION} (Claude Code)\n'.encode())
            aot_pack_report(result.stderr, 'hit')
            cached_zero = re.search(rb'elfrun AOT zero_runs=(\d+) zero_bytes=(\d+)\n', result.stderr)
            require(cached_zero, 'missing cached Claude AOT counters')
            cached_head = re.search(rb'elfrun AOT head_runs=(\d+)\n', result.stderr)
            require(cached_head, 'missing cached Claude side-exit counters')
            # These are independent launches of a multithreaded application.
            # The fixed ELF fixture separately checks exact deterministic counts.
            if pinned_interpreter:
                require(int(cached_zero[1]) > 0 and int(cached_head[1]) > 0, 'cached Claude missed the native regions')
            metrics.update(aot_pack_bytes=path.stat().st_size, aot_pack_status='hit',
                           aot_cached_zero_runs=int(cached_zero[1]), aot_cached_zero_bytes=int(cached_zero[2]),
                           aot_cached_head_runs=int(cached_head[1]))


def check_fixed_aot(binary, variant, launcher):
    prefix = b'fixed ELF AOT preserved registers and flags\n'
    command = [launcher, 'run', binary] if launcher else [binary]

    def timed(environment):
        result = run(command, environment=environment, timeout=60)
        expect(result, 0)
        require(result.stdout.startswith(prefix) and len(result.stdout) == len(prefix) + 8,
                f'bad AOT fixture output {result.stdout!r}')
        elapsed, = struct.unpack('<Q', result.stdout[len(prefix):])
        require(elapsed > 0, 'missing hot loop elapsed time')
        return result.stderr, elapsed

    def counters(stderr, entered, invalidated):
        stats = re.search(rb'elfrun AOT compiled=(\d+) entered=(\d+) invalidated=(\d+) compile_ns=(\d+)\n',
                          stderr)
        require(stats and int(stats[1]) >= 6 and int(stats[3]) == invalidated and
                (int(stats[2]) > 0 if entered is None else int(stats[2]) == entered),
                f'unexpected AOT counters {stderr[-800:]!r}')
        return int(stats[4])

    def nested_counters(stderr):
        stats = re.search(rb'elfrun AOT nested_runs=(\d+) nested_blocks=(\d+) nested_fuel_exits=(\d+) '
                          rb'nested_memory_exits=(\d+)\n', stderr)
        require(stats, f'missing nested-region counters {stderr[-800:]!r}')
        return tuple(map(int, stats.groups()))

    def inherited_terminal(command):
        master, slave = os.openpty()
        try:
            result = subprocess.run([*command, 'termios'], stdin=slave, stdout=slave,
                                    stderr=subprocess.PIPE, timeout=10, env=clean_environment())
            require(result.returncode == 0, f'inherited termios exit={result.returncode}, stderr={result.stderr[:700]!r}')
        finally:
            os.close(slave)
            os.close(master)

    baseline_stderr, baseline_ns = timed(clean_environment())
    require(not baseline_stderr, f'unexpected baseline stderr {baseline_stderr[-500:]!r}')
    expect(run([*command, 'multi-block']), 0, b'')
    expect(run([*command, 'data-loop']), 0, b'')
    expect(run([*command, 'fair-scheduling'], timeout=10), 0, b'')
    expect(run([*command, 'anonymous-code-discard']), 0, b'')
    expect(run([*command, 'vector-loop']), 0, b'')
    expect(run([*command, 'pointer-loop']), 0, b'')
    for mode in ('loop-in-page', 'cross-page'):
        expect(run([*command, mode]), 0, b'')
    expect(run([*command, 'scan-bitset']), 0, b'')
    for mode in ('equal', 'exit-early'):
        expect(run([*command, mode]), 0, b'')
    zero_commands = command, ([launcher, 'run', variant] if launcher else [variant])
    if not launcher:
        inherited_terminal(command)
        expect(run([*command, 'revoke']), -11, b'')
        expect(run([*command, 'guard-data']), -11, b'')
        expect(run([*command, 'keep-pointer-read-only']), -11, b'')
        expect(run([*command, 'blocked-nested-write']), -11, b'')
        expect(run([*command, 'x-page-fault']), -11, b'')
        zero_statuses = []
        for target in zero_commands:
            zero = run([*target, 'zero'])
            require(zero.returncode in (0, 77) and not zero.stdout, 'Linux cache-line zero failed')
            zero_statuses.append(zero.returncode)
            if zero.returncode == 0:
                expect(run([*target, 'write-protected']), -11, b'')
        if zero_statuses[-1] == 0:
            expect(run([*zero_commands[-1], 'near-miss']), 0, b'')
        return {'native_loop_ns': baseline_ns, 'zero_line_tested': zero_statuses == [0, 0]}

    environment = clean_environment(ELFRUN_FIXED_AOT='1', ELFRUN_TRACE='1')
    stderr, aot_ns = timed(environment)
    compilation_ns = counters(stderr, entered=None, invalidated=0)
    require(nested_counters(stderr)[1] > 0, 'hot loop did not fuse across the outer backedge')
    require(b'elfrun translated fast_clocks=2\n' in stderr, 'translated clock calls missed the fast path')
    scheduled = run([*command, 'fair-scheduling'], environment=environment, timeout=10)
    expect(scheduled, 0, b'')
    entered, _, fuel_exits, _ = nested_counters(scheduled.stderr)
    require(entered > 0 and fuel_exits > 0, 'sibling missed the nested-region scheduling boundary')
    revoked = run([*command, 'revoke'], environment=environment)
    expect(revoked, 139, b'')
    counters(revoked.stderr, entered=1, invalidated=1)
    for target in zero_commands:
        expect(run([*target, 'zero']), 0, b'')
        zero = run([*target, 'zero'], environment=environment)
        expect(zero, 0, b'')
        counters(zero.stderr, entered=1, invalidated=0)
        require(b'elfrun AOT zero_runs=1 zero_bytes=320\n' in zero.stderr, 'zero fill did not run natively')
        protected = run([*target, 'write-protected'], environment=environment)
        expect(protected, 139, b'')
        counters(protected.stderr, entered=0, invalidated=0)
    different_base = run([*zero_commands[-1], 'near-miss'], environment=environment)
    expect(different_base, 0, b'')
    counters(different_base.stderr, entered=0, invalidated=0)
    region = run([*command, 'multi-block'], environment=environment)
    expect(region, 0, b'')
    require(aot_pack_report(region.stderr, 'none') == 1, 'did not run the linked region')
    vector = run([*command, 'vector-loop'], environment=environment)
    expect(vector, 0, b'')
    require(b'elfrun AOT vector_runs=1\n' in vector.stderr, 'integer SIMD region missed the AOT path')
    with tempfile.TemporaryDirectory(prefix='elfrun-aot-pack-', dir='/private/tmp') as temporary:
        root = Path(temporary)
        compiled = run([launcher, 'aot-pack', binary])
        expect(compiled, 0)
        expect(run([launcher, 'aot-pack', binary]), 0, compiled.stdout)
        pack = root / 'fixture.aot'
        pack.write_bytes(compiled.stdout)
        cached = environment | {'ELFRUN_AOT_PACK': str(pack)}
        region = run([*command, 'multi-block'], environment=cached)
        expect(region, 0, b'')
        require(aot_pack_report(region.stderr, 'hit') == 1, 'did not run the cached linked region')
        vector = run([*command, 'vector-loop'], environment=cached)
        expect(vector, 0, b'')
        require(aot_pack_report(vector.stderr, 'hit') == 0 and b'elfrun AOT vector_runs=1\n' in vector.stderr,
                'cached integer SIMD region missed the AOT path')
        pointer = run([*command, 'pointer-loop'], environment=cached)
        expect(pointer, 0, b'')
        require(aot_pack_report(pointer.stderr, 'hit') == 0 and b'elfrun AOT pointer_runs=1\n' in pointer.stderr,
                'cached pointer loop missed the AOT path')
        readonly = run([*command, 'keep-pointer-read-only'], environment=cached)
        expect(readonly, 139, b'')
        require(aot_pack_report(readonly.stderr, 'hit') == 0 and b'elfrun AOT pointer_runs=0\n' in readonly.stderr,
                'pointer loop accepted a store into read-only guest data')
        nested = run([*command, 'loop-in-page'], environment=cached)
        expect(nested, 0, b'')
        aot_pack_report(nested.stderr, 'hit')
        entries, blocks, fuel, memory = nested_counters(nested.stderr)
        require(entries == 1 and blocks >= 12 and fuel == memory == 0,
                'nested loop left the validated page or split into multiple entries')
        crossed = run([*command, 'cross-page'], environment=cached)
        expect(crossed, 0, b'')
        require(nested_counters(crossed.stderr)[3] > 0, 'cross-page access missed the precise fallback')
        fault = run([*command, 'x-page-fault'], environment=cached)
        expect(fault, 139, b'')
        require(nested_counters(fault.stderr)[3] == 1 and b'elfrun: translated ARM64 stopped' in fault.stderr,
                'cross-page fault did not return through the guest fault path')
        readonly = run([*command, 'blocked-nested-write'], environment=cached)
        expect(readonly, 139, b'')
        require(nested_counters(readonly.stderr)[0] == 0, 'nested region entered with a read-only window')
        bitset = run([*command, 'scan-bitset'], environment=cached)
        expect(bitset, 0, b'')
        aot_pack_report(bitset.stderr, 'hit')
        stats = re.search(rb'elfrun AOT bitset_runs=1 bitset_blocks=(\d+)\n', bitset.stderr)
        require(stats and int(stats[1]) >= 3, 'bitset walk missed the guarded native region')
        for mode in ('equal', 'exit-early'):
            compare = run([*command, mode], environment=cached)
            expect(compare, 0, b'')
            require(b'elfrun AOT head_runs=1\n' in compare.stderr, 'side-exit region missed the AOT path')
        data_region = run([*command, 'data-loop'], environment=cached)
        expect(data_region, 0, b'')
        require(aot_pack_report(data_region.stderr, 'hit') == 1, 'did not run the cached scalar memory region')
        guarded = run([*command, 'guard-data'], environment=cached)
        expect(guarded, 139, b'')
        require(aot_pack_report(guarded.stderr, 'hit') == 0, 'accepted a store into read-only guest data')
        revoked = run([*command, 'revoke'], environment=cached)
        expect(revoked, 139, b'')
        counters(revoked.stderr, entered=1, invalidated=1)
        aot_pack_report(revoked.stderr, 'hit')
        other = run([*zero_commands[-1], 'multi-block'], environment=cached)
        expect(other, 0, b'')
        require(aot_pack_report(other.stderr, 'rejected') == 1, 'mismatched ELF did not rebuild')
        supervisors = []
        control = root / 'control.sock'
        rootfs = root / 'rootfs'
        rootfs.mkdir()
        shutil.copy2(binary, rootfs / 'fixture')
        inherited_terminal([launcher, 'run', '--rootfs', rootfs, '/fixture'])
        try:
            start_instance(launcher, rootfs, control, supervisors)
            region = run([launcher, 'run', '--instance', control, '/fixture', 'multi-block'], environment=cached)
            expect(region, 0, b'')
            require(aot_pack_report(region.stderr, 'hit') == 1, 'instance did not use the cache')
        finally:
            clean_instances(supervisors)
        # The final word is the emitted return in the last region. A mismatch
        # must discard the entire cache, even when earlier records were accepted.
        corrupted = bytearray(compiled.stdout)
        corrupted[-1] ^= 1
        pack.write_bytes(corrupted)
        result = run([*command, 'multi-block'], environment=cached)
        expect(result, 0, b'')
        require(aot_pack_report(result.stderr, 'rejected') == 1, 'modified native text was accepted')
    return {'dbt_loop_ns': baseline_ns, 'aot_loop_ns': aot_ns, 'aot_compilation_ns': compilation_ns,
            'aot_pack_bytes': len(compiled.stdout), 'aot_pack_status': 'hit', 'sandbox': 'App Sandbox'}




# From the loader.fixed-arm64 case (Unicorn hot traces):
                        trace_pattern = (rb'translated traces samples=(\d+) promotions=(\d+) compiled=(\d+) '
                                         rb'side_exits=(\d+) demotions=(\d+)')
                        trace_env = stats_env | {'ELFRUN_HOT_TRACES': '1'}
                        for mode in ('hot-trace', 'alternating'):
                            result = run([*command, mode], environment=trace_env)
                            expect(result, 0, b'')
                            trace = re.search(trace_pattern, result.stderr)
                            if not trace:
                                continue
                            samples, promotions, compiled, side_exits, demotions = map(int, trace.groups())
                            if mode == 'hot-trace':
                                require(promotions >= 4 and compiled > promotions and side_exits >= 16 and demotions > 0,
                                        f'trace did not retrain or recompile after an RWX write: {trace.groups()!r}')
                                record.update(trace_samples=samples, trace_promotions=promotions,
                                              trace_compilations=compiled, trace_side_exits=side_exits,
                                              trace_demotions=demotions)
                            else:
                                require(0 < samples <= 16 and promotions == compiled == side_exits == demotions == 0,
                                        f'balanced branch should finish training without a trace: {trace.groups()!r}')
                                record['balanced_trace_samples'] = samples


# From the loader.fixed-arm64 case (hot traces through an instance):
                            if 'trace_promotions' in record:
                                with tempfile.TemporaryDirectory(prefix='elfrun-trace-', dir='/private/tmp') as temporary_root:
                                    root = Path(temporary_root)
                                    shutil.copy2(binary, root / 'guest')
                                    control = root / 'control.sock'
                                    supervisors = []
                                    try:
                                        start_instance(worker, root, control, supervisors)
                                        cmd = [worker, 'run', '--instance', control, '/guest', 'hot-trace']
                                        result = run(cmd, environment=trace_env)
                                        expect(result, 0, b'')
                                        require(re.search(trace_pattern, result.stderr),
                                                'instance did not forward the trace option')
                                    finally:
                                        clean_instances(supervisors)


# Case rewrite.fixed-aot-arm64:
                    elif case == FIXED_AOT_CASE:
                        source = 'fixed_aot_aarch64.S'
                        if worker:
                            binary = cross_compile_pie(source, fixed=True)
                            variant = cross_compile_pie(source, fixed=True, defines=('AOT_ZERO_VARIANT',))
                        else:
                            flags = ('-nostdlib', '-no-pie', '-Wl,-Ttext-segment=0x200000,-z,max-page-size=16384')
                            binary = compile_fixture(source, *flags, output='fixed-aot')
                            variant = compile_fixture(source, *flags, '-DAOT_ZERO_VARIANT', output='fixed-aot-variant')
                        check_fixed_binary(binary)
                        check_fixed_binary(variant)
                        record['fixture_sha256'] = file_sha256(binary)
                        record['variant_sha256'] = file_sha256(variant)
                        record.update(check_fixed_aot(binary, variant, worker))
