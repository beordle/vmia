#!/usr/bin/env python3
"""Import and reuse validated ARM64 AOT packages through a local RocksDB."""

import argparse
import hashlib
import os
from pathlib import Path
import subprocess
import sys
import tempfile


MAGIC = b'ELFAOT64'
MAX_PACKAGE_BYTES = 5 * 1024 * 1024


def package_bytes(path):
    with path.open('rb') as source:
        data = source.read(MAX_PACKAGE_BYTES + 1)
    if len(data) < 32 or len(data) > MAX_PACKAGE_BYTES or not data.startswith(MAGIC):
        raise ValueError('invalid ARM64 AOT package')
    return data


def package_key(text):
    try:
        key = bytes.fromhex(text)
    except ValueError as error:
        raise argparse.ArgumentTypeError('expected a 64-digit package SHA-256') from error
    if len(text) != 64 or len(key) != 32:
        raise argparse.ArgumentTypeError('expected a 64-digit package SHA-256')
    return key


def read_package(database, key):
    data = database.get(key)
    if data is not None and (len(data) > MAX_PACKAGE_BYTES or hashlib.sha256(data).digest() != key):
        raise ValueError('cached package failed its SHA-256 check')
    return data


def run_cached(data, command):
    environment = os.environ.copy()
    environment.pop('ELFRUN_AOT_PACK', None)
    environment['ELFRUN_FIXED_AOT'] = '1'
    if data is None:
        status = subprocess.call(command, env=environment)
    else:
        with tempfile.TemporaryDirectory(prefix='elfrun-aot-cache-') as directory:
            path = Path(directory) / 'package.aot'
            path.write_bytes(data)
            status = subprocess.call(command, env=environment | {'ELFRUN_AOT_PACK': str(path)})
    return status if status >= 0 else 128 - status


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument('--db', type=Path, required=True)
    commands = parser.add_subparsers(dest='operation', required=True)
    commands.add_parser('import').add_argument('package', type=Path)
    commands.add_parser('export').add_argument('key', type=package_key)
    run = commands.add_parser('run')
    run.add_argument('key', type=package_key)
    run.add_argument('command', nargs=argparse.REMAINDER)
    args = parser.parse_args()
    if args.operation == 'run':
        if args.command and args.command[0] == '--':
            args.command.pop(0)
        if not args.command:
            parser.error('run requires an elfrun command')
    try:
        from rocksdict import AccessType, Options, Rdict
    except ImportError:
        parser.exit(2, 'aot-cache: install the optional rocksdict package\n')
    try:
        options = Options(raw_mode=True)
        options.create_if_missing(args.operation == 'import')
        if args.operation == 'import':
            data = package_bytes(args.package)
            key = hashlib.sha256(data).digest()
            with Rdict(str(args.db), options) as database:
                database[key] = data
            print(key.hex())
            return 0

        data = None
        if args.operation != 'run' or args.db.exists():
            with Rdict(str(args.db), options, access_type=AccessType.read_only(False)) as database:
                data = read_package(database, args.key)
    except Exception as error:
        if args.operation != 'run':
            parser.exit(1, f'aot-cache: {error}\n')
        print(f'aot-cache: using local compilation after cache read failed ({error})', file=sys.stderr)
        data = None
    if args.operation == 'run':
        try:
            return run_cached(data, args.command)
        except OSError as error:
            parser.exit(1, f'aot-cache: {error}\n')
    if data is None:
        parser.exit(1, 'aot-cache: package not found\n')
    sys.stdout.buffer.write(data)
    return 0


if __name__ == '__main__':
    raise SystemExit(main())
