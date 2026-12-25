#!/usr/bin/env python3
"""The Darwin personality in the shared kernel, which only shrinks (refactor/48-personality.md,
section 3.9). core/ is Linux's kernel; Darwin's guest ABI is a personality above it, in files named
darwin_*. This counts, in every other file of core/, the identifiers that name Darwin (comments and
strings aside, included headers with them), and compares with tools/darwin_in_core.txt.

usage: darwin_in_core.py [--write]     in runtime/; --write takes lower counts into the list
"""
import os
import re
import sys

LIST = "tools/darwin_in_core.txt"
NOISE = re.compile(r'//[^\n]*|/\*.*?\*/|"(?:\\.|[^"\\\n])*"|\'(?:\\.|[^\'\\\n])*\'', re.S)
INCLUDE = re.compile(r'^[ \t]*#[ \t]*include[ \t]*["<][^">\n]*darwin[^">\n]*[">]', re.M | re.I)
NAME = re.compile(r"\b[A-Za-z_]*darwin\w*", re.I)


def count(path):
    text = open(path, encoding="utf-8").read()
    return len(INCLUDE.findall(text)) + len(NAME.findall(NOISE.sub(" ", text)))


def main():
    found = {}
    for directory, _, names in os.walk("core"):
        if "darwin" in directory:
            continue
        for name in names:
            path = os.path.join(directory, name).replace(os.sep, "/")
            if name.endswith((".c", ".h")) and not name.startswith("darwin_") and count(path):
                found[path] = count(path)
    lines = open(LIST, encoding="utf-8").read().splitlines()
    head = [line for line in lines if not line or line.startswith("#")]
    known = {path: int(number) for path, number in (line.split() for line in lines if line and line[0] != "#")}
    more = {path: number for path, number in found.items() if number > known.get(path, 0)}
    less = {path: number for path, number in known.items() if found.get(path, 0) < number}
    for path in sorted(more):
        print(f"check_layout: {path} names Darwin {more[path]} times, {known.get(path, 0)} are known: core/ does not "
              "learn of a personality (refactor/48-personality.md, section 3.9)", file=sys.stderr)
    if "--write" in sys.argv[1:] and not more:
        with open(LIST, "w", encoding="utf-8") as out:
            out.write("\n".join(head + [f"{path} {found[path]}" for path in sorted(found)]) + "\n")
        return 0
    for path in sorted(less):
        print(f"check_layout: {path} names Darwin {found.get(path, 0)} times, fewer than the {less[path]} of {LIST}: "
              "run python3 tools/darwin_in_core.py --write in runtime/", file=sys.stderr)
    return 1 if more or less else 0


if __name__ == "__main__":
    sys.exit(main())
