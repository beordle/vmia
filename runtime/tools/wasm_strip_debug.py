#!/usr/bin/env python3
"""Copies a WebAssembly module without its DWARF (the custom sections named .debug_*).

    python3 wasm_strip_debug.py IN.wasm OUT.wasm

What a page ships (tools/build_web.sh): a browser keeps a module's bytes as long as the module, and
vmia.wasm's DWARF is five times its code (refactor/39-terminals.md, section 6). The name section
stays, so that a stack in the browser names vmia's functions; the build directory's vmia.wasm keeps
everything, for a debugger. Standard library only.
"""
import sys


def uleb(data, at):
    value = shift = 0
    while True:
        byte = data[at]
        at += 1
        value |= (byte & 0x7F) << shift
        shift += 7
        if byte < 0x80:
            return value, at


def strip(data):
    if data[:4] != b"\0asm":
        raise SystemExit("wasm_strip_debug: not a WebAssembly module")
    out, at = bytearray(data[:8]), 8
    while at < len(data):
        start = at
        section = data[at]
        size, body = uleb(data, at + 1)
        at = body + size
        if section == 0:
            length, name_at = uleb(data, body)
            if data[name_at:name_at + length].startswith(b".debug_"):
                continue
        out += data[start:at]
    return bytes(out)


def main():
    if len(sys.argv) != 3:
        raise SystemExit("usage: python3 wasm_strip_debug.py IN.wasm OUT.wasm")
    with open(sys.argv[1], "rb") as f:
        data = f.read()
    with open(sys.argv[2], "wb") as f:
        f.write(strip(data))


if __name__ == "__main__":
    main()
