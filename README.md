# VMIA

VMIA runs Linux ELF programs through user-mode runtime workers. The Apple Silicon macOS worker supports fixed-address AArch64 ELF translation, guest JIT code, and Alpine rootfs workloads. The Windows worker has an x86-64 execution path. The regression suite can also run fixtures directly on Linux for comparison.

- [Runtime build and execution](runtime/README.md)
- [ELF regression suite and application workloads](tests/elf-runtime/README.md)
- [AArch64 trace compilation and recovery](runtime/TRACE_COMPILATION.md)
- [Performance investigation and parallel tasks](runtime/PERFORMANCE_HANDOFF.md)
- [Runtime refactoring plan](runtime/REFACTOR_PLAN.md)
- [Cross-platform Linux and Android runtime design](outputs/cross-platform-linux-android-runtime.md)
- [Archived macOS native probe](experiments/macos-native-poc/)
