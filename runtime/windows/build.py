#!/usr/bin/env python3
"""Build the x86-64 Windows worker and matching Linux ELF smoke fixtures."""

import argparse
import hashlib
import os
from pathlib import Path
import re
import shutil
import stat
import struct
import subprocess
import sys

sys.path.insert(0, str(Path(__file__).resolve().parents[1]))
from elf_dependencies import CLI_TOOLS, cli_images, python_images


def runtime_manifest(runtime, *sections):
    """(files, include dirs) of the named sections of runtime/sources.txt (see tools/sources.sh)."""
    files, includes, section, missing = [], [], None, set(sections)
    for line in (runtime / 'sources.txt').read_text(encoding='utf-8').splitlines():
        line = line.strip()
        if not line or line.startswith('#'):
            continue
        if line.startswith('['):
            section = line[1:-1]
            missing.discard(section)
        elif section in sections:
            words = line.split()
            if words[0] == 'include':
                includes.append(runtime / words[1])
            elif words[0] == 'identity':
                pass  # the shadow engine's (tools/sources.sh); no section here uses it
            else:
                files.append(runtime / words[0])
    if missing:
        raise SystemExit(f'sources.txt: no section {sorted(missing)}')
    return files, includes


def fs_operand(raw):
    prefixes = re.match(rb'[\x64\x66]+', raw)
    if not prefixes or prefixes[0].count(b'\x64') != 1:
        raise ValueError('expected FS prefix')
    encoding = raw[prefixes.end():]
    width = 2 if b'\x66' in prefixes[0] else 4
    rex = encoding[0] if 0x40 <= encoding[0] <= 0x4f else 0
    operands = encoding[bool(rex):]
    if rex & 8:
        width = 8
    opcode, size = (0x100 | operands[1], 2) if operands[0] == 0x0f else (operands[0], 1)
    modrm = operands[size]
    mode, reg, rm = modrm >> 6, (modrm >> 3) & 7, modrm & 7
    if mode == 3:
        raise ValueError('expected memory operand')
    cursor = size + 1
    base, index, scale = rm | ((rex & 1) << 3), -1, 1
    displacement_size = (0, 1, 4)[mode]
    if rm == 4:
        sib = operands[cursor]
        cursor += 1
        base = (sib & 7) | ((rex & 1) << 3)
        index = ((sib >> 3) & 7) | ((rex & 2) << 2)
        if index == 4:
            index = -1
        scale = 1 << (sib >> 6)
        if mode == 0 and (sib & 7) == 5:
            base, displacement_size = -1, 4
    elif mode == 0 and rm == 5:
        base, displacement_size = 16, 4
    displacement = int.from_bytes(operands[cursor:cursor + displacement_size], 'little', signed=True)
    cursor += displacement_size
    extension, reg = reg, reg | ((rex & 4) << 1)
    operation, mem_destination, immediate_size, destination_width = None, 0, 0, width
    if opcode in (0x88, 0x89, 0x8a, 0x8b):
        operation, mem_destination = 'MOVE', int(opcode in (0x88, 0x89))
        width = destination_width = 1 if opcode in (0x88, 0x8a) else width
    elif opcode in (0xc6, 0xc7) and extension == 0:
        operation, mem_destination = 'MOVE', 1
        width = 1 if opcode == 0xc6 else width
        immediate_size = min(width, 4)
    elif opcode in (0x1b6, 0x1b7):
        operation = 'MOVE'
        width = 1 if opcode == 0x1b6 else 2
    elif opcode in (0x02, 0x03, 0x2a, 0x2b, 0x3a, 0x3b, 0x00, 0x01, 0x28, 0x29, 0x38, 0x39):
        operation = {0x00: 'ADD', 0x28: 'SUB', 0x38: 'CMP'}[opcode & ~3]
        mem_destination = int((opcode & 2) == 0)
        width = destination_width = width if opcode & 1 else 1
    elif opcode in (0x80, 0x81, 0x83) and extension in (0, 5, 7):
        operation, mem_destination = {0: 'ADD', 5: 'SUB', 7: 'CMP'}[extension], 1
        width = 1 if opcode == 0x80 else width
        immediate_size = 1 if opcode != 0x81 else min(width, 4)
    elif opcode in (0x86, 0x87):
        operation, mem_destination = 'XCHG', 1
        width = destination_width = 1 if opcode == 0x86 else width
    elif opcode == 0xf6 and extension == 0:
        operation, width, immediate_size = 'TEST', 1, 1
    elif opcode == 0xff and extension == 0:
        operation, mem_destination = 'INC', 1
    elif opcode == 0x111 and width == 4:
        operation, width, mem_destination = 'MOVUPS', 16, 1
    elif opcode == 0x116:
        operation, width = 'MOVHPS', 8
    if operation is None or cursor + immediate_size != len(operands):
        raise ValueError('unsupported opcode or operands')
    immediate = int.from_bytes(operands[cursor:], 'little', signed=True)
    high_byte = width == 1 and destination_width == 1 and not rex and reg >= 4 and not immediate_size
    if high_byte:
        reg -= 4
    return (f'TRAP_FS_{operation}', reg, width, destination_width, base, index, scale, displacement,
            mem_destination | (bool(immediate_size) << 1) | (high_byte << 2), immediate)


def profile(elf, objdump, name, canaries_only=False):
    disassembly = subprocess.check_output(
        [objdump, '-d', '--section=.text', str(elf)],
        text=True,
    )
    sites = []
    for match in re.finditer(r'^[ \t]*([0-9a-f]+): +([0-9a-f]{2}(?: +[0-9a-f]{2})*) *\t([^\n]+)$',
                             disassembly, re.M):
        address, words, instruction = match.groups()
        raw = bytes.fromhex(words)
        fields = ('TRAP_SYSCALL', 0, 0, 0, -1, -1, 1, 0, 0, 0)
        if instruction.strip() != 'syscall':
            if '%fs:' not in instruction:
                continue
            # Alpine's libcrypto includes inline lookup tables in .text. Limit the
            # linear scan to its compiler-generated stack-canary instruction pattern.
            if canaries_only and not re.fullmatch(rb'\x64[\x48\x4c][\x8b\x2b].\x25\x28\x00\x00\x00', raw, re.S):
                continue
            try:
                fields = fs_operand(raw)
            except (IndexError, ValueError) as error:
                raise SystemExit(f'{elf}: unsupported FS instruction at {address}: {instruction}') from error
        elif canaries_only:
            continue
        elif raw != b'\x0f\x05':
            raise SystemExit(f'{elf}: unsupported syscall encoding at {address}')
        initial = ', '.join(f'0x{byte:02x}' for byte in raw)
        operands = ', '.join(str(field) for field in fields[1:])
        sites.append((int(address, 16), f'    {{0x{address}, {fields[0]}, {len(raw)}, {operands}, {{{initial}}}}},\n'))
    addresses = [address for address, _ in sites]
    if addresses != sorted(set(addresses)):
        raise SystemExit('expected a sorted set of decoded x86-64 trap sites')
    digest = hashlib.sha256(elf.read_bytes()).digest()
    return len(sites), (
        f'static const unsigned char {name}_sha256[] = {{'
        + ', '.join(f'0x{value:02x}' for value in digest)
        + f'}};\nstatic const TrapSite {name}_sites[] = {{\n'
        + (''.join(line for _, line in sites) or '    {0},\n')
        + '};\n'
    )


OWNER_XATTR = 'user.vmia.owner'  # runtime/core/owner.h


def host_owner(path, status):
    """The guest owner of a host file: what the guest recorded (runtime/core/owner.h), else root.

    Returns (mode, uid, gid), the mode with the record's permission bits.
    """
    try:
        record = os.getxattr(path, OWNER_XATTR, follow_symlinks=False)
    except (AttributeError, OSError):
        return status.st_mode, 0, 0
    if len(record) != 16 or record[0] != 1:
        return status.st_mode, 0, 0
    uid, gid, bits = struct.unpack_from('<III', record, 4)
    mode = (status.st_mode & ~0o7777) | (bits & 0o7777) if record[1] & 1 else status.st_mode | (bits & 0o7000)
    return mode, uid, gid


def write_image(archive_path, entries):
    """Writes an ELFROOT3 image (runtime/core/fs/imagefs.h) of `entries`.

    `entries` maps a guest path (bytes) to (mode, uid, gid, length, data key, data): `data` is
    bytes, or a function that writes the contents to a file; entries with the same data key share
    one copy.
    """
    names = sorted(entries)
    path_offset = 24 + 40 * len(names)
    pool_end = path_offset + sum(len(name) + 1 for name in names)
    data_offset = pool_end
    records, data, shared = [], [], {}
    for name in names:
        mode, uid, gid, length, key, contents = entries[name]
        if key not in shared:
            shared[key] = data_offset
            data.append(contents)
            data_offset += length
        records.append(struct.pack('<QQQIIII', path_offset, shared[key], length, mode, 0, uid, gid))
        path_offset += len(name) + 1
    with archive_path.open('wb') as archive:
        archive.write(struct.pack('<8sQQ', b'ELFROOT3', len(names), pool_end))
        archive.writelines(records)
        archive.writelines(name + b'\0' for name in names)
        for contents in data:
            if callable(contents):
                contents(archive)
            else:
                archive.write(contents)


def pack_rootfs(root, archive_path, folders):
    """Packs `folders` below `root` into an ELFROOT3 image (runtime/core/fs/imagefs.h).

    Directories, regular files and symbolic links keep their modes, and links stay links wherever
    they point. Hard links share one copy of their data. Files are root's unless the guest gave
    them an owner (their user.vmia.owner attribute).
    """
    entries = {}

    def copier(path):
        def copy(archive):
            with path.open('rb') as source:
                shutil.copyfileobj(source, archive)
        return copy

    def add(path):
        status = path.lstat()
        name = os.fsencode('/' + path.relative_to(root).as_posix())
        mode, uid, gid = host_owner(path, status)
        if stat.S_ISLNK(status.st_mode):
            target = os.readlink(os.fsencode(path))
            entries[name] = mode, uid, gid, len(target), name, target
        elif stat.S_ISREG(status.st_mode) and path.resolve() != archive_path:
            entries[name] = mode, uid, gid, status.st_size, (status.st_dev, status.st_ino), copier(path)
        elif stat.S_ISDIR(status.st_mode):
            entries[name] = mode, uid, gid, 0, name, b''

    for folder in folders:
        top = root / folder
        if top != root:
            add(top)
        for directory, subdirectories, names in os.walk(top):
            for name in subdirectories + names:
                add(Path(directory, name))
    write_image(archive_path, entries)


def pack_rootfs_tar(tar_path, archive_path):
    """Packs a tar archive (a rootfs, such as Alpine's minirootfs) into an ELFROOT3 image.

    Each file's mode, uid and gid are its header's. Directories, regular files, symbolic links and
    hard links are packed; other members (devices, FIFOs) are left out.
    """
    import tarfile
    entries = {}
    with tarfile.open(tar_path) as tar:
        members = tar.getmembers()
        regular = {}
        for member in members:
            relative = os.path.normpath(member.name.lstrip('/')).replace(os.sep, '/')
            if relative in ('.', '') or relative.startswith('../'):
                continue
            name = os.fsencode('/' + relative)
            mode = member.mode & 0o7777
            if member.isdir():
                entries[name] = 0o040000 | mode, member.uid, member.gid, 0, name, b''
            elif member.issym():
                target = os.fsencode(member.linkname)
                entries[name] = 0o120000 | mode, member.uid, member.gid, len(target), name, target
            elif member.isfile():
                contents = tar.extractfile(member).read()
                regular[relative] = name
                entries[name] = 0o100000 | mode, member.uid, member.gid, len(contents), name, contents
            elif member.islnk():
                source = os.path.normpath(member.linkname.lstrip('/')).replace(os.sep, '/')
                if source in regular:
                    first = entries[regular[source]]
                    entries[name] = 0o100000 | mode, member.uid, member.gid, first[3], first[4], first[5]
    write_image(archive_path, entries)


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument('build_dir', type=Path)
    parser.add_argument('--zig', default='zig')
    parser.add_argument('--objdump', default='llvm-objdump')
    parser.add_argument('--lld', default='ld.lld', help='ELF linker, either ld.lld or rust-lld')
    parser.add_argument('--engine-test', action='store_true',
                        help='also build a separate fixture-only executable for compatibility testing')
    parser.add_argument('--alpine-rootfs', type=Path, help='add the original Alpine 3.21.3 x86-64 executable profiles')
    parser.add_argument('--nodejs', action='store_true', help='include the stock Node ELF and Alpine library profiles')
    parser.add_argument('--python3', action='store_true', help='include Alpine Python and its standard native modules')
    parser.add_argument('--cli-tools', action='store_true', help='include Alpine ripgrep, tmux and Vim')
    parser.add_argument('--test-elf', type=Path, action='append', default=[],
                        help='record a rewrite profile for a prebuilt x86-64 Linux test ELF')
    args = parser.parse_args()
    if (args.nodejs or args.python3 or args.cli_tools) and not args.alpine_rootfs:
        parser.error('--nodejs, --python3 and --cli-tools require --alpine-rootfs with their packages installed')
    directory = args.build_dir.resolve()
    directory.mkdir(parents=True, exist_ok=True)
    platform = Path(__file__).resolve().parent
    runtime = platform.parent
    fixtures = runtime.parent / 'tests/elf-runtime/fixtures'
    elf_linker = [args.lld]
    if Path(args.lld).stem == 'rust-lld':
        elf_linker += ['-flavor', 'gnu']
    descriptions = []
    c_fixtures = {'fd_events_x86_64': 'fd_events.c', 'vdso_x86_64': 'vdso.c', 'tcp_http_x86_64': 'tcp_http.c'}
    for name in ('static_entry_x86_64', 'exec_target_x86_64', 'thread_tls_x86_64', 'red_zone_x86_64',
                 'generated_code_x86_64', *c_fixtures):
        obj, elf = directory / f'{name}.o', directory / f'{name}.elf'
        source = fixtures / c_fixtures.get(name, f'{name}.S')
        subprocess.run([args.zig, 'cc', '-target', 'x86_64-linux-gnu', '-c', '-ffreestanding',
                        '-fno-stack-protector', '-fPIE', '-O2', str(source),
                        '-o', str(obj)], check=True)
        subprocess.run([*elf_linker, '-pie', '--no-dynamic-linker', '-z', 'max-page-size=4096',
                        str(obj), '-o', str(elf)], check=True)
        site_count, declarations = profile(elf, args.objdump, name)
        descriptions.append((name, site_count, declarations))
    if args.alpine_rootfs:
        for name, path, expected in (
            ('alpine_busybox', 'bin/busybox',
             '7da62d35e17190bb032a55c5e0390e0d832cb2f3f7fc5c4e83ae48fff471f2d6'),
            ('alpine_musl', 'lib/ld-musl-x86_64.so.1',
             'a3f9d4664f494ffd08fec303e9ad8e20561befe4f307343a00638f8e741d51b1'),
        ):
            elf = args.alpine_rootfs / path
            if hashlib.sha256(elf.read_bytes()).hexdigest() != expected:
                raise SystemExit(f'{elf} does not match the Alpine 3.21.3 x86-64 profile')
            count, declarations = profile(elf, args.objdump, name)
            descriptions.append((name, count, declarations))
        crt = directory / 'musl_start_x86_64.o'
        obj = directory / 'pthread_tls_musl_x86_64.o'
        elf = directory / 'pthread_tls_musl_x86_64.elf'
        compiler = [args.zig, 'cc', '-target', 'x86_64-linux-musl', '-fPIE', '-O2', '-c']
        for source, output in ((fixtures / 'musl_start_x86_64.S', crt), (fixtures / 'pthread_tls.c', obj)):
            subprocess.run([*compiler, str(source), '-o', str(output)], check=True)
        interpreter = '/lib/ld-musl-x86_64.so.1'
        subprocess.run([*elf_linker, '-pie', '--dynamic-linker', interpreter, '-z', 'max-page-size=4096',
                        str(crt), str(obj), str(args.alpine_rootfs / interpreter[1:]), '-o', str(elf)], check=True)
        name = 'pthread_tls_musl_x86_64'
        count, declarations = profile(elf, args.objdump, name)
        descriptions.append((name, count, declarations))
    if args.nodejs:
        root = args.alpine_rootfs.resolve()
        libraries = ('libz.so.1', 'libada.so.2', 'libsimdjson.so.23', 'libsimdutf.so.11', 'libbrotlidec.so.1',
                     'libbrotlienc.so.1', 'libbrotlicommon.so.1', 'libcares.so.2', 'libnghttp2.so.14',
                     'libsqlite3.so.0', 'libzstd.so.1', 'libcrypto.so.3', 'libssl.so.3', 'libicui18n.so.74',
                     'libicuuc.so.74', 'libicudata.so.74', 'libstdc++.so.6', 'libgcc_s.so.1')
        descriptions.append(('nodejs', *profile(root / 'usr/bin/node', args.objdump, 'nodejs')))
        for index, library in enumerate(libraries):
            path = next((p for p in (root / 'lib' / library, root / 'usr/lib' / library) if p.is_file()), None)
            if path is None:
                raise SystemExit(f'missing Node shared library {library} in {root}')
            name = f'node_library_{index}'
            descriptions.append((name, *profile(path, args.objdump, name, library == 'libcrypto.so.3')))
        pack_rootfs(root, directory / 'node-rootfs.bin', ('lib', 'usr/lib', 'etc', 'usr/share/icu'))
    if args.python3:
        root = args.alpine_rootfs.resolve()
        program, libraries = python_images(root, [args.objdump], 'x86_64')
        descriptions.append(('python3', *profile(program, args.objdump, 'python3')))
        for index, path in enumerate(libraries):
            name = f'python_library_{index}'
            descriptions.append((name, *profile(path, args.objdump, name, path.name == 'libcrypto.so.3')))
        pack_rootfs(root, directory / 'python-rootfs.bin', ('.',))
    if args.cli_tools:
        root = args.alpine_rootfs.resolve()
        programs, libraries = cli_images(root, [args.objdump], 'x86_64')
        for name, program in zip(CLI_TOOLS, programs, strict=True):
            descriptions.append((name, *profile(program, args.objdump, name)))
        for index, path in enumerate(libraries):
            name = f'cli_library_{index}'
            descriptions.append((name, *profile(path, args.objdump, name)))
        pack_rootfs(root, directory / 'cli-rootfs.bin', ('.',))
    for index, elf in enumerate(args.test_elf):
        name = f'extra_test_{index}'
        descriptions.append((name, *profile(elf, args.objdump, name)))
    data = '/* Generated from the supported ELFs. */\n'
    data += ''.join(declarations for _, _, declarations in descriptions)
    data += 'static const RewriteProfile profiles[] = {\n'
    for name, site_count, _ in descriptions:
        data += f'    {{{name}_sha256, {name}_sites, {site_count}, {int(name == "alpine_musl")}}},\n'
    (directory / 'static_profile.h').write_text(data + '};\n', encoding='ascii')

    sources, includes = runtime_manifest(runtime, 'core', 'host-win32', 'abi-x86_64', 'windows-common', 'windows-x64')
    command = [args.zig, 'cc', '-target', 'x86_64-windows-gnu', '-municode',
               '-std=c11', '-O2', '-Wall', '-Wextra', '-Werror', '-Wl,--stack,4194304',
               '-I', str(directory), '-I', str(runtime),
               *(arg for path in includes for arg in ('-I', str(path))),
               *map(str, sources),
               '-lbcrypt', '-luserenv', '-lole32', '-ladvapi32', '-lws2_32']
    subprocess.run([*command, '-o', str(directory / 'elfrun.exe')], check=True)
    if args.engine_test:
        subprocess.run([*command, '-DELF_RUNTIME_ENGINE_TEST', '-o', str(directory / 'elfrun-engine-test.exe')],
                       check=True)


if __name__ == '__main__':
    main()
