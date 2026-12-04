# Runtime refactor on local main

This directory contains the complete runtime refactor and its tests from commit `92ff811`. It uses the source layout in [runtime/sources.txt](runtime/sources.txt), including the Darwin shared instance, tmpfs descriptor handoff, Rosetta worker, and cross-platform regression runners.

The repository root continues to provide the desktop and checkpoint runtime. Run the refactored runtime's commands from this directory so that its relative paths resolve against the matching sources and tests.

- [Runtime build and usage](runtime/README.md)
- [Shared ELF regression commands](tests/elf-runtime/README.md)
- [Platform capability baseline](tests/elf-runtime/BASELINE.md)
- [Refactor roadmap](runtime/refactor/23-roadmap.md)
