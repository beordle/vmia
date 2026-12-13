# Show HN draft

Title (79 characters; the limit is 80):

> Show HN: VMIA – Move a running Linux process to another OS and resume it, no VM

URL: the repository. Text:

---

VMIA runs unmodified Linux ELF programs as ordinary user processes on Linux, macOS, Windows and
in WebAssembly (Node.js, Chromium). It does not boot a kernel, and it needs no container runtime and no root. It translates
the guest's x86-64 or AArch64 code and implements the Linux system calls itself. The same
implementation of processes, files, sockets and terminals is compiled for each host. As a
result, a snapshot of a running process taken on one host can be restored on another.

What this looks like on Linux x86-64, from the README (I ran these commands while writing this):

    vmia run --name counter --cpu x86-64-v2 --root alpine.pack /bin/sh -c 'i=0; while :; do ...; echo tick $i; done' &
    vmia snapshot --exit counter counter.snap       # last line: tick 900000
    node runtime/embed/js/node.mjs --wasm vmia.wasm --image alpine=alpine.pack \
      --snapshot counter.snap restore --lazy --root alpine mem://snap
                                                    # first line: tick 1000000

The shell's loop counter survives the move from a native Linux process into WebAssembly. The
development suites also move processes in both directions between Linux and macOS (Apple
Silicon, and x86-64 under Rosetta), between WebAssembly and macOS Rosetta, and between the iOS
Simulator and macOS. Each run checks that the counter continues with the next tick.

Use case: an AI agent that must stop and wait for a human. Snapshot the agent when it asks for
approval, release the machine, and restore it after approval, with its proposed patch still in
memory. The repository has a small offline example (no model or API key):
examples/coding-agent.

What it is not:

- It is not a security sandbox. The guest runs with your user's permissions. Untrusted code
  needs an outer sandbox or VM around all of VMIA. Snapshots contain process memory, so treat
  them like secrets.
- It is not a full kernel. VMIA implements the interfaces that programs use, and some are
  missing or wrong. The known-defects list is in the repository.
- It is alpha. Release checks cover Linux x86-64 and Apple Silicon (run, snapshot, restore on the
  same host). Cross-OS migration, the browser, Windows and iOS are covered by development tests.
  Windows x64 has been tested under Wine, not natively. Windows ARM64 is compiled only. iOS has run in the
  Simulator, not on a device.
- It is slower than native. Compute-bound code takes about 1.1 to 1.7 times as long as native on
  Linux x86-64. SQLite, Python and git workloads take 2.2 to 2.8 times as long. Process creation
  is the weak spot: fork takes about 10 times as long as native, and fork+exec about 20 times.
  docs/benchmarks.md has the methods and raw reports.

docs/comparison.md compares VMIA with WebVM/CheerpX, v86, container2wasm, Blink, QEMU user
mode, gVisor, CRIU, box64/FEX and the VM-based desktop tools, with citations. Corrections are
welcome.

MIT licensed. I would especially like to hear about programs that fail. A failing system call is
what we fix next. `--trace` shows the system calls.

---

Notes for whoever posts this:

- Post the text as written. Leave out claims that are not in the README or the capability matrix.
- Answer questions on security first, and link SECURITY.md.
- If someone asks "why not CRIU?": CRIU checkpoints programs that run natively on Linux, and it needs
  CAP_SYS_ADMIN or CAP_CHECKPOINT_RESTORE to run without root. VMIA trades speed for portability
  across host OSes and needs no privileges.
