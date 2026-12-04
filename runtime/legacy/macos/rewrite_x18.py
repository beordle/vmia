from bisect import bisect_right
from collections import deque
from hashlib import sha256
from itertools import islice
from pathlib import Path
import re
import struct
import subprocess
import sys
import tempfile
import zlib

sys.path.insert(0, str(Path(__file__).resolve().parents[1]))
from elf_dependencies import CLI_TOOLS, cli_images, elf_dependencies, python_images


SLOT = 0x400000
STUBS = 0x180000
STUB_SIZE = 64
CELL = 0x7FC000
STACK_REGION = 0x200000
X18 = re.compile(r'\b([xw])18\b')
LINE = re.compile(r'^\s*([0-9a-f]+):\s+([0-9a-f]{8})\s+([a-z][a-z0-9.]*)\s+(.*)$')
STACK = re.compile(r'\[sp(?:, #(-?(?:0x[0-9a-f]+|[0-9]+)))?\]')
NATIVE_OPS = {
    'adc', 'adcs', 'add', 'adds', 'and', 'ands', 'asr', 'bfi', 'bfxil', 'bic', 'ccmp', 'cinc', 'clz',
    'cmn', 'cmp', 'csel', 'cset', 'csetm', 'csinc', 'csinv', 'dup', 'eor', 'extr', 'ldarb', 'ldp',
    'ldr', 'ldrb', 'ldrh', 'ldrsb', 'ldrsh', 'ldrsw', 'ldur', 'ldurb', 'ldurh', 'lsl', 'lsr',
    'madd', 'mneg', 'mov', 'movk', 'msub', 'mul', 'mvn', 'neg', 'orn', 'orr', 'prfm', 'rbit', 'rev',
    'ror', 'sbc', 'sbfiz', 'sdiv', 'smaddl', 'smsubl', 'smull', 'st1', 'stlrb', 'stnp', 'stp', 'str',
    'strb', 'strh', 'stur', 'sturb', 'sturh', 'sub', 'subs', 'sxtb', 'sxtw', 'tst', 'udiv',
    'ubfiz', 'ubfx', 'umaddl', 'umulh', 'umull', 'umsubl',
}
CONDITIONAL_BRANCHES = {'cbz', 'cbnz', 'tbz', 'tbnz'}


def branch(pc, target):
    delta = target - pc
    assert delta % 4 == 0 and -(1 << 27) <= delta < (1 << 27)
    return 0x14000000 | ((delta >> 2) & 0x3FFFFFF)


def adrp(pc, target, reg):
    pages = (target >> 12) - (pc >> 12)
    assert -(1 << 20) <= pages < (1 << 20)
    return 0x90000000 | ((pages & 3) << 29) | (((pages >> 2) & 0x7FFFF) << 5) | reg


def directive(word):
    return f'.inst 0x{word:08x}'


def elf_section(elf, name):
    fields = struct.unpack_from('<16sHHIQQQIHHHHHH', elf)
    offset, size, count, names = fields[6], fields[11], fields[12], fields[13]
    sections = [struct.unpack_from('<IIQQQQIIQQ', elf, offset + size * i) for i in range(count)]
    name_table = sections[names]
    names = elf[name_table[4]:name_table[4] + name_table[5]]
    for section in sections:
        if names[section[0]:].split(b'\x00', 1)[0] == name:
            if section[4] + section[5] > len(elf):
                break
            return elf[section[4]:section[4] + section[5]]
    raise ValueError(f'missing {name.decode()} section')


def code_markers(path, rootfs, elf):
    # OpenSSL's assembly places lookup tables in .text. Its stripped ELF no
    # longer carries the ARM mapping symbols that distinguish data from code.
    debuglink = elf_section(elf, b'.gnu_debuglink')
    name = debuglink.split(b'\x00', 1)[0].decode('ascii')
    debug = rootfs / 'usr/lib/debug' / path.parent.relative_to(rootfs) / name
    expected_crc, = struct.unpack_from('<I', debuglink, (len(name) + 4) & ~3)
    if not debug.is_file() or zlib.crc32(debug.read_bytes()) != expected_crc:
        raise SystemExit(f'{path.name} requires the matching Alpine openssl-dbg package')
    output = subprocess.check_output(['xcrun', 'llvm-nm', '-an', str(debug)], text=True)
    markers = [(int(pc, 16), kind) for pc, kind in re.findall(
        r'^([0-9a-f]+) t \$([xd])(?:\.\S+)?$', output, re.MULTILINE)]
    if not any(kind == 'd' for _, kind in markers):
        raise SystemExit(f'{debug} has no ARM data mapping symbols')
    return markers


def trap_patch(word):
    if word == 0xd4000001:
        return 0xd420e240
    if word & ~31 == 0xd53bd040:
        return 0xd420e800 | ((word & 31) << 5)
    if word & ~31 == 0xd51bd040:
        return 0xd420ec00 | ((word & 31) << 5)
    return None


def append_stub(lines, slot, start, pc, operation, operands, storage, cell, exclusive=()):
    instructions = '\n'.join(exclusive) if exclusive else operands
    used = {int(reg) for reg in re.findall(r'\b[xw](\d+)\b', instructions)}
    value, address = [reg for reg in range(17, -1, -1) if reg not in used][:2]
    frame_size = 16
    sp_change = 0
    if operation == 'stp' and (pre := STACK.search(operands)) and operands.endswith(']!'):
        sp_change = int(pre[1] or '0', 0)
        if sp_change != -16:
            raise ValueError(f'unsupported SP writeback: {operation} {operands}')
        frame_size -= sp_change
        operands = operands[:-1]
    elif operation == 'ldp' and (post := re.search(r'\[sp\], #(0x[0-9a-f]+|\d+)$', operands)):
        sp_change = int(post[1], 0)
        if sp_change != 16:
            raise ValueError(f'unsupported SP writeback: {operation} {operands}')
        operands = operands[:post.start()] + '[sp]'
    body = [f'stp x{value}, x{address}, [sp, #-{frame_size}]!']
    def load_cell_address():
        if storage == 'pthread':
            # The worker validates the Darwin TSD layout and substitutes its allocated key.
            body.extend([f'mrs x{address}, tpidrro_el0', f'and x{address}, x{address}, #-8',
                         f'ldr x{address}, [x{address}, #32760]'])
        elif storage == 'stack':
            body.extend([f'mov x{address}, sp', f'and x{address}, x{address}, #{-STACK_REGION}'])
        else:
            body.append(directive(adrp(slot + start + 4 * len(body), cell, address)))

    load_cell_address()
    body.append(f'ldr x{value}, [x{address}]')
    if exclusive:
        # Spill and reload outside the LDXR/STXR pair so the monitor is untouched.
        body.extend(X18.sub(lambda match: f"{match[1]}{value}", insn) for insn in exclusive)
    elif operation == 'adrp':
        assert operands.startswith('x18, ')
        target = int(operands.split(', ')[1], 16) + slot
        body.append(directive(adrp(slot + start + 4 * len(body), target, value)))
    elif operation in CONDITIONAL_BRANCHES:
        *arguments, target = operands.split(', ')
        target = int(target, 16)
        arguments[0] = arguments[0][0] + str(value)
        body.append(f'{operation} {", ".join(arguments)}, 1f')
    else:
        if operation not in NATIVE_OPS:
            raise ValueError(f'unsupported instruction: {operation} {operands}')
        uses_sp = re.search(r'\bsp\b', operands)
        if uses_sp:
            sp_add = operation == 'add' and re.fullmatch(
                r'x\d+, sp, (?:x18|#(?:0x[0-9a-f]+|\d+)(?:, lsl #12)?)', operands)
            sp_mov = operation == 'mov' and operands == 'x18, sp'
            sp_index = re.search(r'\[sp, [xw]18(?:, [a-z]+(?: #\d+)?)?\]$', operands)
            sp_offset = STACK.search(operands) and operands.count('sp') == 1 and operands.endswith(']')
            if not (sp_add or sp_mov or sp_index or sp_offset):
                raise ValueError(f'unsupported SP addressing: {operation} {operands}')
            body.append(f'add x{address}, sp, #{frame_size}')
            operands = re.sub(r'\bsp\b', f'x{address}', operands)
        if operation == 'ldr' and '[' not in operands:
            raise ValueError(f'unsupported literal load: {operation} {operands}')
        body.append(f'{operation} {X18.sub(lambda match: f"{match[1]}{value}", operands)}')
        if uses_sp:
            load_cell_address()
    restore = [f'str x{value}, [x{address}]', f'ldp x{value}, x{address}, [sp], #{frame_size}']
    if sp_change:
        adjust = 'add' if sp_change > 0 else 'sub'
        restore.append(f'{adjust} sp, sp, #{abs(sp_change)}')
    return_pc = start + 4 * (len(body) + len(restore))
    body.extend(restore + [directive(branch(return_pc, pc + 4 * (len(exclusive) or 1)))])
    if operation in CONDITIONAL_BRANCHES:
        body.extend(['1:', *restore, directive(branch(return_pc + 12, target))])
    if 4 * (len(body) - (operation in CONDITIONAL_BRANCHES)) > STUB_SIZE:
        raise ValueError(f'x18 stub exceeds slot: {operation} {operands}')
    lines.extend(body)


def exclusive_add_loop(block):
    if len(block) != 4:
        return ()
    (pc, _, load, source), (add_pc, _, add, values), (store_pc, _, store, dest), (retry_pc, _, retry, target) = block
    if (load, add, store, retry) != ('ldxr', 'add', 'stxr', 'cbnz') or (
            add_pc, store_pc, retry_pc) != (pc + 4, pc + 8, pc + 12):
        return ()
    loaded, source_base = source.split(', ', 1)
    status, stored, dest_base = dest.split(', ', 2)
    if (source_base != dest_base or values != f'{stored}, {loaded}, #0x1' or
            target != f'{status}, {pc:#x}' or not X18.search(f'{source} {values} {dest}')):
        return ()
    return f'{load} {source}', f'{add} {values}', f'{store} {dest}'


def decoded_instructions(dump, markers):
    for line in dump.splitlines():
        match = LINE.match(line)
        if not match:
            continue
        address, word, operation, operands = match.groups()
        pc = int(address, 16)
        word = int(word, 16)
        if markers:
            marker = bisect_right(markers, (pc, 'x')) - 1
            if marker >= 0 and markers[marker][1] == 'd':
                continue
        operands = operands.split('//', 1)[0].split(' <', 1)[0].strip()
        yield pc, word, operation, operands


def instruction_windows(instructions):
    window = deque(islice(instructions, 4))
    while window:
        yield window
        window.popleft()
        following = next(instructions, None)
        if following:
            window.append(following)


def generate(name, path, slot, storage='stack', stub_offset=STUBS, cell=CELL,
             markers=(), include_traps=False):
    dump = subprocess.check_output(['xcrun', 'llvm-objdump', '-d', str(path)], text=True)
    lines = ['.text']
    sites = []
    stubs = 0
    skip = 0
    for window in instruction_windows(decoded_instructions(dump, markers)):
        pc, word, operation, operands = window[0]
        if skip:
            sites.append((pc, word, 0xd4200000))
            skip -= 1
            continue
        trap = trap_patch(word) if include_traps else None
        if include_traps and word == 0xd61f0240:  # br x18
            trap = 0xd420f000
        if trap is not None:
            sites.append((pc, word, trap))
            continue
        exclusive = exclusive_add_loop(window) if operation == 'ldxr' else ()
        if not exclusive and not X18.search(operands):
            continue
        offset = stubs * STUB_SIZE
        start = stub_offset + offset
        lines.append(f'.org {offset}')
        append_stub(lines, slot, start, pc, operation, operands, storage, cell, exclusive)
        sites.append((pc, word, branch(pc, start)))
        skip = len(exclusive) - 1 if exclusive else 0
        stubs += 1
    lines.append(f'.org {stubs * STUB_SIZE}')
    with tempfile.TemporaryDirectory() as temp:
        obj = Path(temp) / 'stubs.o'
        subprocess.run(['xcrun', 'clang', '--target=aarch64-linux-gnu', '-march=armv8-a+sve', '-c', '-x', 'assembler',
                        '-', '-o', str(obj)], input='\n'.join(lines), text=True, check=True)
        data = elf_section(obj.read_bytes(), b'.text')
    assert len(data) == stubs * STUB_SIZE
    print(f'static const struct x18_site {name}_sites[] = {{')
    for site in sites:
        print('    { ' + ', '.join(f'0x{item:x}' for item in site) + ' },')
    print('};')
    print(f'static const uint32_t {name}_stubs[] = {{')
    for offset in range(0, len(data), STUB_SIZE):
        words = struct.unpack_from('<' + 'I' * (STUB_SIZE // 4), data, offset)
        print('    ' + ', '.join(f'0x{word:08x}' for word in words) + ',')
    print('};')
    print(f'{name}: {len(sites)} instructions patched', file=sys.stderr)
    return len(data)


def emit_layout():
    print('// Generated ARM64 x18 patch profile.')
    print(f'enum {{ x18_stub_offset = {STUBS:#x}, x18_cell_offset = {CELL:#x}, '
          f'guest_stack_region = {STACK_REGION:#x} }};')


def emit_alpine(rootfs, fixtures=None, test_elf=None):
    images = (
        ('busybox', 'bin/busybox', 0, '47a73e1bab69d71367333bf164b23089ba40b6af6df3be344c19c1594faaeed5'),
        ('musl', 'lib/ld-musl-aarch64.so.1', SLOT, 'c51792635038f3fcfb27f44f977181c5bb043150a0d3074e0db7e3b3477a0ce0'),
    )
    emit_layout()
    print(f'enum {{ alpine_image_slot = {SLOT:#x} }};')
    for name, guest_path, slot, expected in images:
        path = rootfs / guest_path
        if sha256(path.read_bytes()).hexdigest() != expected:
            raise SystemExit(f'{guest_path} does not match the supported Alpine 3.21.3 AArch64 profile')
        generate(name, path, slot, storage='pthread')
        digest = ', '.join(f'0x{item:02x}' for item in bytes.fromhex(expected))
        print(f'static const unsigned char {name}_sha256[] = {{ {digest} }};')
    programs = []
    if fixtures:
        programs.extend((name, fixtures / f'{name}.elf') for name in ('pthread_tls', 'clone_tid', 'futex_private'))
    if test_elf:
        programs.append(('test_elf', test_elf))
    if programs:
        for name, path in programs:
            generate(name, path, 0, storage='pthread')
            digest = ', '.join(f'0x{byte:02x}' for byte in sha256(path.read_bytes()).digest())
            print(f'static const unsigned char {name}_sha256[] = {{ {digest} }};')
        print('static const X18Profile musl_fixtures[] = {')
        for name, _ in programs:
            print(f'    X18_PROFILE({name}),')
        print('};')


def emit_node(rootfs):
    rootfs = rootfs.resolve()
    node = rootfs / 'usr/bin/node'
    digest = '27fb13fc61aba64ea73df9f34afbcf0b3a0682ddef3a8dc0aaaf1e596afad454'
    if sha256(node.read_bytes()).hexdigest() != digest:
        raise SystemExit(f'{node} does not match Alpine nodejs 22.23.5-r0 AArch64')
    _, libraries = elf_dependencies(rootfs, [node], ['xcrun', 'llvm-objdump'], 'libc.musl-aarch64.so.1')
    emit_application('node', rootfs, node, libraries, 0x4000000, 0x3200000, jit=True)


def emit_python(rootfs):
    rootfs = rootfs.resolve()
    program, libraries = python_images(rootfs, ['xcrun', 'llvm-objdump'], 'aarch64')
    emit_application('python', rootfs, program, libraries, SLOT, STUBS)


def emit_cli(rootfs):
    rootfs = rootfs.resolve()
    programs, libraries = cli_images(rootfs, ['xcrun', 'llvm-objdump'], 'aarch64')
    loader_offset, main_stubs = 0x800000, 0x400000
    image_end = emit_libraries('cli', rootfs, libraries, loader_offset + SLOT)
    for name, program in zip(CLI_TOOLS, programs, strict=True):
        emit_program(name, program, main_stubs)
        emit_profile(name, 'cli', loader_offset, main_stubs, image_end, False)


def emit_install_tools(rootfs):
    rootfs = rootfs.resolve()
    tools = {'bash': rootfs / 'bin/bash', 'curl': rootfs / 'usr/bin/curl'}
    zstd = rootfs / 'usr/bin/zstd'
    if zstd.is_file():
        tools['zstd'] = zstd
    programs, libraries = elf_dependencies(rootfs, tools.values(), ['xcrun', 'llvm-objdump'], 'libc.musl-aarch64.so.1')
    loader_offset, main_stubs = 0x800000, 0x400000
    image_end = emit_libraries('install_tools', rootfs, libraries, loader_offset + SLOT)
    for name, program in zip(tools, programs, strict=True):
        emit_program(name, program, main_stubs)
        emit_profile(name, 'install_tools', loader_offset, main_stubs, image_end, False)


def emit_application(app, rootfs, program, libraries, loader_offset, main_stubs, jit=False):
    emit_program(app, program, main_stubs)
    image_end = emit_libraries(app, rootfs, libraries, loader_offset + SLOT)
    emit_profile(app, app, loader_offset, main_stubs, image_end, jit)


def emit_program(app, program, main_stubs):
    generate(app, program, 0, storage='pthread', stub_offset=main_stubs)
    digest = ', '.join(f'0x{byte:02x}' for byte in sha256(program.read_bytes()).digest())
    print(f'static const unsigned char {app}_sha256[] = {{ {digest} }};')


def emit_libraries(app, rootfs, libraries, slot):
    page = 0x4000
    entries = []
    for index, path in enumerate(libraries):
        name = f'{app}_dso_{index}'
        data = path.read_bytes()
        header = struct.unpack_from('<16sHHIQQQIHHHHHH', data)
        end = 0
        for number in range(header[10]):
            kind, _, _, address, _, _, size, _ = struct.unpack_from(
                '<IIQQQQQQ', data, header[5] + number * header[9])
            if kind == 1:
                end = max(end, address + size)
        stubs = (end + page - 1) & -page
        markers = code_markers(path, rootfs, data) if path.name == 'libcrypto.so.3' else ()
        count = generate(name, path, slot, storage='pthread', stub_offset=stubs,
                         markers=markers, include_traps=True)
        digest = ', '.join(f'0x{byte:02x}' for byte in sha256(data).digest())
        entries.append(f'    {{ {len(data)}, {{ {digest} }}, {slot:#x}, {stubs:#x}, '
                       f'{name}_sites, sizeof({name}_sites) / sizeof({name}_sites[0]), '
                       f'{name}_stubs, sizeof({name}_stubs) }},')
        slot += stubs + ((count + page - 1) & -page)
    print(f'static const LibraryProfile {app}_libraries[] = {{')
    print('\n'.join(entries))
    print('};')
    return slot


def emit_profile(app, libraries, loader_offset, main_stubs, image_end, jit):
    print(f'static const ApplicationProfile {app}_profile = {{')
    print(f'    X18_PROFILE({app}), {loader_offset:#x}, {main_stubs:#x}, {image_end:#x}, {int(jit)},')
    print(f'    {libraries}_libraries, sizeof({libraries}_libraries) / sizeof({libraries}_libraries[0]),')
    print('};')


def main():
    if sys.argv[1] == '--alpine-profile':
        import argparse
        parser = argparse.ArgumentParser()
        parser.add_argument('rootfs', type=Path)
        parser.add_argument('fixtures', type=Path, nargs='?')
        parser.add_argument('--test-elf', type=Path)
        args = parser.parse_args(sys.argv[2:])
        emit_alpine(args.rootfs, args.fixtures, args.test_elf)
        return
    if len(sys.argv) == 3 and sys.argv[1] == '--node-profile':
        emit_node(Path(sys.argv[2]))
        return
    if len(sys.argv) == 3 and sys.argv[1] == '--python-profile':
        emit_python(Path(sys.argv[2]))
        return
    if len(sys.argv) == 3 and sys.argv[1] == '--cli-profile':
        emit_cli(Path(sys.argv[2]))
        return
    if len(sys.argv) == 3 and sys.argv[1] == '--install-tools-profile':
        emit_install_tools(Path(sys.argv[2]))
        return
    rootfs = Path(sys.argv[1])
    emit_layout()
    generate('busybox', rootfs / 'bin/busybox', 0)
    generate('musl', rootfs / 'lib/ld-musl-aarch64.so.1', SLOT)
    generate('interrupt', Path(sys.argv[2]), 0, storage='process')
    for entry in sys.argv[3:]:
        name, path = entry.split('=', 1)
        generate(name, Path(path), 0)


if __name__ == '__main__':
    main()
