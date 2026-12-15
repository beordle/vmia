#!/usr/bin/env python3
"""Runs a plain WASI (preview 1) command module in Wasmtime, for tests/perf/bench.py's "same source,
five ways" set (README.md, "Same source, five ways"): the plain-WebAssembly reference in another
engine (Cranelift, compiled ahead of the run).

    wasi_run.py MODULE.wasm [ARG...]

Wasmtime is the `wasmtime` Python package (its C API, the release five-requirements.txt pins by
version and SHA-256). The module sees no directories and the given arguments, and inherits this
process's standard streams; its exit status is this process's.
"""

import sys


def main(argv):
    if len(argv) < 2:
        print('usage: wasi_run.py MODULE.wasm [ARG...]', file=sys.stderr)
        return 2
    try:
        import wasmtime
    except ImportError:
        print('wasi_run: needs the wasmtime package (pip install --require-hashes -r tests/perf/five-requirements.txt)',
              file=sys.stderr)
        return 125
    engine = wasmtime.Engine()
    module = wasmtime.Module.from_file(engine, argv[1])
    linker = wasmtime.Linker(engine)
    linker.define_wasi()
    store = wasmtime.Store(engine)
    wasi = wasmtime.WasiConfig()
    wasi.argv = argv[1:]
    wasi.inherit_stdout()
    wasi.inherit_stderr()
    store.set_wasi(wasi)
    instance = linker.instantiate(store, module)
    try:
        instance.exports(store)['_start'](store)
    except wasmtime.ExitTrap as exit_trap:
        return exit_trap.code
    return 0


if __name__ == '__main__':
    sys.exit(main(sys.argv))
