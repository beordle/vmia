# Show HN draft

Title (77 characters; the limit is 80; the anchor sentence itself, with VMIA as the first words
of the text):

> Show HN: Save a running Linux process in your browser, load it on your laptop

URL: https://play.wisp.me. Text:

---

VMIA: open https://play.wisp.me and you get an Alpine Linux shell in a few seconds. It is Alpine's own
x86-64 busybox and musl, run by VMIA in WebAssembly inside the page; no server runs your
commands. Start something (a loop, a few variables), then:

- **Share link** saves the running process and uploads it; the link opens the same session, at
  the same instruction, in someone else's browser for 7 days. The page asks first, because the
  snapshot holds everything in memory.
- **Download file** saves it as `session.vmia-snap`. On Linux x86-64:

      curl -fsSL https://play.wisp.me/install.sh | sh
      ~/.local/bin/vmia restore ~/Downloads/session.vmia-snap

  and the shell continues natively, variables, working directory and terminal included. The
  first restore fetches the page's root file system (about 8 MiB) once and checks its SHA-256.
  Windows x64 has the same command (`install.ps1`).
- **Drop an ELF file** on the page (a static or musl x86-64 or AArch64 Linux program) and it runs
  in the shell. One `vmia.wasm` runs both architectures.

The page needs no COOP/COEP headers (no SharedArrayBuffer), so any static host can serve it.

VMIA runs unmodified Linux ELF programs as ordinary user processes: it translates the guest's
code and implements the Linux system calls itself, in user space. It boots no kernel and needs no
VM, container runtime or root. The same implementation of processes, files, sockets and terminals
is compiled for each host, which is why a snapshot taken in one place restores in another.

Use case: an AI agent that must stop and wait for a human. Snapshot the agent when it asks for
approval, release the machine, and restore it after approval, with its proposed patch still in
memory. The repository has a small offline example (no model or API key):
examples/coding-agent.

What is checked, and what is not:

- Every push to main moves a running process between Linux x86-64, Windows x64 and WebAssembly
  in all six directions and checks that it continues with the next step (tests/migrate/across.py).
  The Windows side is a real Windows machine, but a CI service: it runs the worker without the
  default AppContainer sandbox (`--sandbox none`), so the path a Windows user gets by default is
  not exercised in CI.
- The browser check (headless Chromium, Firefox and WebKit) saves a session in the page and
  restores it natively on Linux without `--root`. Restoring a page session on Windows has not
  been run yet.
- macOS is early: the release is one universal `vmia`, cross-built on Linux and tested on GitHub's
  macOS runners (VMs), not yet on a user's own Mac. On Apple Silicon its x86-64 part runs under
  Rosetta and restores the page's sessions; on GitHub's `macos-15` runner that has passed. Intel
  Macs and some steps are still being fixed.
- Windows ARM64 is compiled only. iOS has run in the Simulator, not on a device.

What it is not:

- It is not a security sandbox. The guest runs with your user's permissions, natively. Restore
  only snapshots you made or trust; `vmia restore URL` names the host and asks first. Untrusted
  code needs an outer sandbox or VM around all of VMIA. Snapshots contain process memory, so
  treat them like secrets.
- It is not a full kernel. VMIA implements the interfaces that programs use, and some are
  missing or wrong. The known-defects list is in the repository.
- Connections to other machines do not survive a restore: the program sees them reset. In the
  browser the network goes through a WebSocket relay (TCP and DNS, no UDP).
- It is slower than native. On Linux x86-64, compute-bound code takes 1.1 to 2.0 times as long as
  native; SQLite, Python and git workloads 2.2 to 2.8 times. Process creation is the weak spot:
  fork takes about 10 times as long as native, and fork+exec about 20 times. These are one run on
  a shared 4-CPU VM, in tests/perf/results/f457797-linux-x86_64.md, which says which numbers to
  trust.
- It is alpha.

docs/comparison.md compares VMIA with WebVM/CheerpX, v86, container2wasm, Blink, QEMU user
mode, gVisor, CRIU, box64/FEX and the VM-based desktop tools, with citations. Corrections are
welcome.

MIT licensed; the code is at https://github.com/beordle/vmia. I would especially like to hear
about programs that fail. A failing system call is
what we fix next. `--trace` shows the system calls.

---

Notes for whoever posts this:

- Post the text as written. Leave out claims that are not in the README or the capability matrix.
- Before posting: the installers take their releases from https://github.com/beordle/vmia (the
  wisp.me mirror first); the newest release there must be one whose `vmia restore` finds the page's
  root by itself.
- Answer questions on security first, and link SECURITY.md.
- If someone asks "why not CRIU?": CRIU checkpoints programs that run natively on Linux, and it needs
  CAP_SYS_ADMIN or CAP_CHECKPOINT_RESTORE to run without root. VMIA trades speed for portability
  across host OSes and needs no privileges.
- If someone asks about the startup time: the deployed page's prompt came after 3.1 to 4.4 s in
  headless Chromium (runtime/refactor/39-terminals.md), and after about 3 to 4 s on 2026-12-14.
