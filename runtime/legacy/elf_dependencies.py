"""Find the ELF files needed by stock Alpine application profiles."""

import re
import subprocess

CLI_TOOLS = ('rg', 'tmux', 'vim')


def elf_dependencies(root, binaries, objdump, interpreter):
    paths = list(dict.fromkeys(path.resolve() for path in binaries))
    initial_count = len(paths)
    seen = {interpreter}
    for path in paths:
        if not path.is_relative_to(root):
            raise SystemExit(f'{path} resolves outside {root}')
        headers = subprocess.check_output([*objdump, '-p', str(path)], text=True)
        for name in re.findall(r'^\s+NEEDED\s+(\S+)$', headers, re.MULTILINE):
            if name in seen:
                continue
            seen.add(name)
            library = next((root / directory / name for directory in ('lib', 'usr/lib')
                            if (root / directory / name).is_file()), None)
            if library is None:
                raise SystemExit(f'{path.name} requires {name}, which is missing from {root}')
            library = library.resolve()
            if library not in paths:
                paths.append(library)
    return paths[:initial_count], paths[initial_count:]


def python_images(root, objdump, arch):
    program = root / 'usr/bin/python3'
    extensions = sorted((root / 'usr/lib').glob('python3.*/lib-dynload/*.so'))
    if not program.is_file() or not extensions:
        raise SystemExit(f'install Alpine python3 and its standard extensions in {root}')
    images, libraries = elf_dependencies(root, [program, *extensions], objdump, f'libc.musl-{arch}.so.1')
    return images[0], images[1:] + libraries


def cli_images(root, objdump, arch):
    binaries = [root / 'usr/bin' / name for name in CLI_TOOLS]
    for binary in binaries:
        if not binary.is_file():
            raise SystemExit(f'install Alpine ripgrep, tmux and vim in {root}')
    return elf_dependencies(root, binaries, objdump, f'libc.musl-{arch}.so.1')
