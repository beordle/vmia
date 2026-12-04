# VMIA

VMIA runs Linux ELF programs through user-mode runtime workers. The Apple Silicon macOS worker runs AArch64 ELF in place or through a shadow translator, supports guest JIT code, and runs Alpine rootfs workloads. The Windows worker has an x86-64 execution path. The regression suite can also run fixtures directly on Linux for comparison.

- [Runtime build and execution](runtime/README.md). On Apple Silicon macOS, `sh runtime/build_standalone_macos.sh` builds the standalone `dist/vmia`; build outputs are not committed.
- [ELF regression suite and application workloads](tests/elf-runtime/README.md)
- [Archived execution paths](archive/exec-legacy/README.md)
- [Performance investigation and parallel tasks](runtime/PERFORMANCE_HANDOFF.md)
- [Runtime refactoring plan](runtime/REFACTOR_PLAN.md)
- [Cross-platform Linux and Android runtime design](archive/cross-platform-linux-android-runtime.md)
- [Archived macOS native probe](archive/macos-native-poc/README.md)
