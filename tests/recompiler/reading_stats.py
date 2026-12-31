#!/usr/bin/env python3
"""What the reading form of the recompiler's C (reading.c) still holds that a person would not
have written: one line of numbers, to follow from change to change."""
import re
import sys

import signal
signal.signal(signal.SIGPIPE, signal.SIG_DFL)  # whoever reads the first lines may stop there
text = open(sys.argv[1]).read()
bodies = re.split(r"(?m)^(?:void |IrV128 |ptr_t |u?int(?:8|16|32|64)_t |struct s[0-9]+ \*)f_[0-9a-f]+\([^;{]*\) \{\n", text)[1:]
lines = sorted(b.count("\n") for b in bodies)
count = lambda pattern: sum(len(re.findall(pattern, b)) for b in bodies)
used = sum(len(set(re.findall(r"goto (L_[0-9a-f]+)", b))) for b in bodies)
print("reading: %d functions, %d lines (median %d, longest %d); %d goto to %d labels; %d registers read as entered"
      " that are not parameters, %d of them the stack pointer; %d statements move the stack pointer; %d accesses of"
      " memory; %d calls and jumps by address" % (
          len(bodies), sum(lines), lines[len(lines) // 2] if lines else 0, lines[-1] if lines else 0,
          count(r"\bgoto L_"), used, count(r"= rc_entry"), count(r"= rc_entry\(rsp,"), count(r"(?m)^\s*r_rsp(?:_\d+)? = "),
          count(r"\bmem(?:8|16|32|64|128)\("), count(r"\brc_(?:call|jump|jump_vector)\(")))

# A register's variable that is only ever given values that do nothing but compute: nobody reads it,
# and tidy.c takes such statements out. One left is a mistake.
unread = 0
for b in bodies:
    declared = set()
    for m in re.finditer(r"(?m)^    (?:uint64_t|struct s\d+ \*)\s*((?:r_\w+(?:, )?)+);$", b):
        declared.update(m.group(1).split(", "))
    words = {}
    for w in re.findall(r"\br_\w+", b):
        words[w] = words.get(w, 0) + 1
    given = {}
    for name, rest in re.findall(r"(?m)^\s*(r_\w+) = ([^;{}]*);$", b):
        doing = re.search(r"\b(?:f_[0-9a-f]+|rc_call|rc_helper|rc_jump\w*|rc_syscall|rc_trap|rc_never)\(", rest)
        if not doing and name not in re.findall(r"\br_\w+", rest):
            given[name] = given.get(name, 0) + 1
    unread += sum(1 for n in declared if n in given and words.get(n, 0) - 1 == given[n])
print("reading: %d variables given a value nobody reads" % unread)

# Conversions between addresses and numbers that are still written: inside expressions, where they
# say which arithmetic is meant or let a field be reached.
print("reading: %d conversions of an address to a number, %d of something to a structure's address"
      % (len(re.findall(r"\(uint64_t\)&?[vr][a-z0-9_]*", text)), len(re.findall(r"\bS\d+\(", "\n".join(bodies)))))
