# VMIA Cookbook & Recipes

Practical commands for building, snapshotting, debugging, and deploying VMIA across hosts. The native recipes use trusted programs, root filesystems, and snapshots. See the [security model](../SECURITY.md) for deployment boundaries.

---

## 1. Build for Every Host

Prerequisites: Zig 0.15.2 (`pip install ziglang==0.15.2`, or `ZIG=/path/to/zig`), plus Xcode Command Line Tools on macOS.

```sh
# Linux x86-64 (static musl)
sh runtime/tools/build_linux.sh /tmp/vmia

# macOS Apple Silicon (arm64 shadow + hv)
sh runtime/tools/build_macos.sh /tmp/vmia

# macOS Rosetta (x86-64, supports 64-bit Linux + Wine)
sh runtime/tools/build_macos_rosetta.sh /tmp/vmia-x64

# Windows x64 / ARM64 (cross-compiled with zig)
sh runtime/tools/build_windows.sh /tmp/vmia-win64
sh runtime/tools/build_windows.sh --arch aarch64 /tmp/vmia-win-arm64
```

---

## 2. Choose Execution Engine on macOS Apple Silicon (`shadow` vs. `hv`)

```sh
# Default: App Sandbox + shadow binary translator
/tmp/vmia/vmia run --root /tmp/alpine /bin/busybox uname -a

# Apple Hypervisor.framework: preemptive M:N vCPU pool + in-process fork
/tmp/vmia/vmia run --engine hv --root /tmp/alpine /bin/busybox sh -c 'nproc && ls / | wc -l'
```

---

## 3. Live Snapshot & HTTP `206 Range` Lazy Restore

Start with the [local checkpoint demo](../README.md#2-checkpoint-and-resume-a-live-counter) for a complete run from an empty Alpine setup. `vmia snapshot` saves running workloads started by VMIA. For a directory-backed guest, give `restore` the root filesystem and any required bind mounts again.

Inspect a trusted local snapshot on the destination without starting a worker or reopening guest paths.

```sh
vmia preflight app.snap
vmia preflight --root base.pack -v /srv/project:/work:ro app.snap
```

The first command lists dependencies and reports missing bindings. Supply the same guest mount points and access modes on the destination. A local pack can match by full SHA-256. Ordinary host directories remain `UNVERIFIED` even with `:ro` or `:immutable` because the snapshot has no pinned content version. An external writable upper layer is also unverified.

Exit 0 covers mount evidence only. Exit 1 means a blocked or unverified binding. Exit 2 means invalid arguments or unreadable, inconsistent or unsupported metadata. This [read-only diagnostic](../runtime/refactor/47-hostfs-handoff.md) skips page payloads and does not change `restore` or authorize a handoff.

For a controlled local pack transfer, use a trusted snapshot and the same pack bytes on both hosts. Start the first command in one terminal and take the snapshot from another.

```sh
vmia run --handoff --name source --root base.pack /usr/bin/counter
vmia snapshot --exit source app.snap
# Copy app.snap and base.pack to a compatible host.
vmia restore --handoff --lazy --root base.pack app.snap
```

Use `:ro` on both roots for a read-only guest root, or omit it on both for a private tmpfs upper. Use `--eager` to restore memory immediately. The launcher checks every session member against the pinned pack before any worker restores guest paths. Local snapshots from an ordinary run, directory binds, persistent uppers, remaps and remote page sources cannot be used for this transfer. On POSIX allow temporary space for both inputs even with lazy memory. On Windows keep the files available under a read-only sharing lock. This is a stopped-source transfer. It provides neither rollback after `--exit` nor exclusive ownership of external services. Recreate snapshots written with the previous mount format.

### Transfer a private writable upper with a single controller

Native packages include [handoff.py](../runtime/tools/handoff.py). Use Python 3 with SQLite and a private local directory on **one** trusted controller. The initial directory must not exist. The example uses an executable named `vmia` on PATH and a long-running guest. You can also pass `--vmia /path/to/vmia`. Keep the same local `VMIA_HOME` for the controller commands. Leave the foreground supervisor running. It records the source process exit separately from the control reply. Both confirmations are required before changing ownership.

```sh
# Terminal 1. Run in the foreground with a private writable tmpfs over the pack.
python3 handoff.py run --store ./job --root base.pack --cpu x86-64-v2 -- /usr/bin/my-worker
# Terminal 2. Stage the new worker and transfer revision 0. The guest output continues here.
python3 handoff.py move --store ./job --root base.pack --revision 0 --lazy
# Another terminal can check progress or look up the last attempt.
python3 handoff.py status --store ./job
python3 handoff.py status --store ./job --attempt ATTEMPT
```

Choose a CPU baseline supported on both hosts at launch. The x86-64 Linux and Windows test uses `run --cpu x86-64-v2`. Add `--timings` to `move` to log the snapshot size and elapsed milliseconds on stderr. The controller measures from requesting the cut to sending the grant, including staging and network waits. This interval does not measure guest downtime. The application may keep writing while the request is in flight.

Omit `--lazy` for eager restore. Each successful transfer advances the revision. For another host, pass `--to /absolute/path/to/endpoint` to `move`. This trusted executable receives one argument. For `receive` it must run `python3 handoff.py receive --root base.pack --lazy` on the destination with an identical local pack. For `send` it runs `python3 handoff.py send` there to move the guest out again. Use the same remote instance registry for both. Relay binary stdin and stdout over a private authenticated connection without a terminal, banners or text conversion. Preserve exit status and route diagnostics to stderr. Keep the endpoint path stable. Omit `--to` to move back to the controller host.

If the controller dies, check the attempt before acting. A stranded `preparing` attempt can be cancelled with `python3 handoff.py cancel --store ./job --attempt ATTEMPT`. A `committed` attempt has an unspent grant. Run `python3 handoff.py resume --store ./job --root base.pack --attempt ATTEMPT` to stage the same target again. A `retiring` record has no durable transfer decision. The controller refuses to guess whether the source exited. A `granted` record has spent its grant, even if the last reply was lost. Neither allows a second grant.

Keep the authority database, snapshots and endpoint wrappers private. Never clone the store, restore its snapshots manually or use a network filesystem for the database. Snapshots contain guest memory. This protects one managed pack and its private upper during transfer. It does not fence external services, shared directories or arbitrary copies launched outside the controller. Running writes remain in memory between cuts. The controller uses stdin for the protocol, so use a noninteractive guest.

### Testing a live transfer on two self-hosted runners

Dispatch `release-preflight.yml` with `live_handoff=true` on `main`. Use one Linux x64 and one Windows x64 runner labelled `vmia`. The Windows runner needs a private route to TCP 47961 on the Linux runner. Limit access to that peer. The job makes no network policy changes. Both jobs need outbound access to Actions and the fixture downloads. They exchange only public certificates and the static guest fixture through workflow artifacts. Each attempt generates a fresh pair of identities. The test transfers guest snapshots directly over mutual TLS. A rerun needs both jobs.

On a Windows runner in Session 0, the paired test uses `--sandbox none` only for the locally built counter fixture and exercises eager and lazy round trips with target aborts. Development workloads and memory measurements require an interactive Windows runner so the worker can use AppContainer. The controller rejects those selections on a Session 0 runner.

The [test](../tests/matrix/live_handoff.py) verifies sequential file writes, readback and ownership revisions. Its output gap is the interval between the last observed source line and the first target line on the controller. This includes the guest sleep interval and output transport. Snapshot size excludes the preinstalled pack and transport overhead.

For 100 consecutive round trips of one parent and child on the Linux runner, dispatch with `handoff_soak=true`. For 100 independent Node.js build round trips across both runners, dispatch with `node_return_soak=true`. The latter starts each round with a new ledger and guest instance, checks each build phase, and fails on any unexpected exit. Run the Node.js soak separately from the other paired suites.

### Remote page loading outside managed handoff

For remote lazy restore, first upload the trusted `.snap` to an HTTPS endpoint that serves byte-range requests with `206 Partial Content`. Pass that URL in place of the local snapshot path to `vmia restore --lazy` and supply the matching root filesystem on the destination. See the [lazy restore design and compatibility notes](../runtime/refactor/43-lazy-snapshot-cos.md).

---

## 4. Browser WebAssembly & Single-File HTML5 (`oci2html`)

Turn any OCI / Docker image (Docker Hub, GHCR, Quay, Harbor, or a local `docker save` tarball) directly into a double-clickable offline HTML5 file (`VMIAHTML1`) — zero Docker daemon required:

```sh
# Pull from OCI registry -> auto-select linux/arm64 (or --arch amd64) -> single offline .html
python3 runtime/tools/oci2html.py alpine:3.21 -o alpine.html

# With a registry mirror, custom startup command, or local `docker save` tar
python3 runtime/tools/oci2html.py alpine:3.21 --mirror mirror.gcr.io -o alpine.html
python3 runtime/tools/oci2html.py --tar ./my-image.tar --cmd "/bin/sh -l" -o app.html

# Thin ~2 MiB HTML pointing to a remote rootfs.pack on R2 / S3 / COS
python3 runtime/tools/oci2html.py alpine:3.21 --pack-only -o rootfs.pack
python3 runtime/tools/oci2html.py alpine:3.21 --rootfs-url https://.../rootfs.pack -o thin.html
```

Or build and serve the multi-core WebAssembly page (`vmia-mt.wasm` + zero-COOP fallback):

```sh
ZIG=.../zig sh runtime/tools/build_web.sh /path/to/rootfs /tmp/web

# With COOP/COEP -> automatically runs vmia-mt.wasm (multi-Worker M:N)
node runtime/embed/web/serve.mjs /tmp/web

# Plain static HTTP -> automatically falls back to vmia.wasm (no SAB required)
node runtime/embed/web/serve.mjs /tmp/web --no-isolation
```

Pass `?gui=COMMAND` in the URL to render guest Wayland windows on WebGPU / WebGL2 / 2D Canvas instead of xterm.js, or `--wisp wss://...` (`?wisp=`) to enable outbound TCP and DNS through a Wisp relay ([Node](../runtime/embed/wisp/server.mjs) or [Cloudflare Worker](../runtime/embed/wisp/cloudflare/)).

---

## 5. Configure Mounts and Egress for a Trusted Program

This example gives a trusted shell a read-only Alpine base, a writable upper layer for root changes, and read-only access to the current host directory. The current directory's contents are visible to the guest. Replace `/tmp/alpine` with your trusted Alpine root filesystem.

```sh
scratch=$(mktemp -d)
/tmp/vmia/vmia run -i -t --root /tmp/alpine:ro --upper "$scratch" \
  --egress deny -v "$PWD:/work:ro" -w /work /bin/sh
```

`--egress deny` disables VMIA-managed guest egress. Supply a SOCKS5 or HTTP proxy URL to configure guest proxying. These flags control the guest's filesystem view and network access. To run an untrusted script or agent, put the whole native deployment inside a separate OS sandbox or VM. See the [native CLI controls](../SECURITY.md#native-cli-controls).

---

## 6. Debug a Linux Binary from Host GDB / LLDB (No Root, No Disabling SIP)

```sh
/tmp/vmia/vmia run --debug gdb=1234 --root /tmp/alpine /bin/busybox ls

# In another terminal:
lldb -o "gdb-remote 127.0.0.1:1234"          # or: gdb -ex "target remote 127.0.0.1:1234"
```

Add `--trace=fs,net,mem,proc,sig,sync` to stream categorized Linux syscall traces to stderr.

---

## 7. Resume a 64-Bit Linux Snapshot on an 8 MiB PSRAM ESP32-S3

Build [runtime/embed/esp32/](../runtime/embed/esp32/) with ESP-IDF v5.3+ (`idf.py set-target esp32s3 && idf.py build`), pack Alpine into Flash XIP (`ELFROOT3`), and boot in QEMU 9.2.2 (`-machine esp32s3 -m 8M -nic user,model=open_eth`). The firmware lazily restores a snapshot over COS in ~100 ms and can immediately `fork + exec + wget` via lwIP *(verified on QEMU 9.2.2; physical board pending)*.
