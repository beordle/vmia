#!/usr/bin/env python3
"""What the reading form of the recompiler's C (reading.c) still holds that a person would not
have written: one line of numbers, to follow from change to change."""
import re
import sys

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
