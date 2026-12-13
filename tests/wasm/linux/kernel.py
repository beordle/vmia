"""Prepare a local, single-CPU test kernel. Never modify the installed kernel."""
import hashlib
from pathlib import Path
import re
import subprocess
import sys
import tempfile

# Only this hash has been audited for the test CPU ABI and the static ELF layout.
EXPECTED = "462be42ae29e3b0797dbb49fd55bf1a092d8b7f31c4dcd781c42038edd52d61b"
# This fixture is built with a 48-bit TASK_SIZE. Constrain ELF placement and mmap
# for the probe. The production kernel must set TASK_SIZE at source instead.
FUNCTIONS = {"alloc_bprm", "load_elf_binary", "elf_load", "__get_unmapped_area",
             "generic_get_unmapped_area", "generic_get_unmapped_area_topdown", "__wasm_sys_brk"}


def bounds(top):
    return [top, top - 1, top - 8, top - 4096, top - (128 << 20),
            (top // 3 + 4095) & -4096, top // 6 * 5, top * 2 // 3,
            (top * 2 // 3 + 4095) & -4096]


def adapt(src, dst):
    layout = dict(zip(bounds(1 << 48), bounds(1 << 47)))
    current = None
    linked = False
    replaced = False
    adjusted = set()

    def adjust(match):
        value = int(match[1])
        if value not in layout:
            return match[0]
        adjusted.add(current)
        return f"(i64.const {layout[value]})"

    for line in src:
        if line.startswith(" (import ") and not linked:
            dst.write(' (import "vmia" "run" (func $kw_run (param i64 i64) (result i32)))\n')
            linked = True
        if line.startswith(" (func $"):
            current = line.split()[1][1:]
            if current == "kw_run":
                if "(param $0 i64) (param $1 i64) (result i32)" not in line:
                    raise ValueError("unexpected user-mode CPU signature")
                # Drop the old implementation entirely. All callers now use the import.
                for body in src:
                    if body.rstrip() == " )":
                        replaced = True
                        break
                current = None
                continue
        if current in FUNCTIONS and "i64.const" in line:
            line = re.sub(r"\(i64.const (\d+)\)", adjust, line)
        if line.rstrip() == " )":
            current = None
        dst.write(line)
    if not linked or not replaced or adjusted != FUNCTIONS:
        raise ValueError(f"unsupported kernel layout, adjusted {sorted(adjusted)}")


def main():
    deps, output = map(Path, sys.argv[1:])
    image = deps / "unkernel/dist/unkernel.wasm"
    if hashlib.sha256(image.read_bytes()).hexdigest() != EXPECTED:
        sys.exit("wrong fixture version")
    with tempfile.TemporaryDirectory() as folder:
        original = Path(folder) / "base.wat"
        adapted = Path(folder) / "test.wat"
        subprocess.run([deps / ".bin/wasm-dis", image, "-o", original], check=True)
        with original.open() as src, adapted.open("w") as dst:
            adapt(src, dst)
        subprocess.run([deps / ".bin/wasm-as", adapted, "--all-features", "--disable-compact-imports",
                        "-o", output], check=True)


if __name__ == "__main__":
    main()
