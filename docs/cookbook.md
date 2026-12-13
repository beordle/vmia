# VMIA Cookbook & Recipes

For a first run from a release archive, start with [Install VMIA](install.md).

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
sh runtime/tools/build_windows.sh /tmp/vmia-win-arm64 --arch aarch64
```

### Windows x64 with the default AppContainer

Extract the Windows x64 ZIP, then double-click `vmia.exe` to start a persistent Alpine session. You can also open PowerShell in the extracted folder and run the following command.

```powershell
.\vmia.exe shell
```

The first launch downloads and verifies Alpine 3.21.3. In a terminal, VMIA shows the transferred size and the percentage when the server supplies the total. After a connection failure it removes the partial download and tries again from the beginning, waiting one second before the second attempt and two before the third. Certificate or SHA-256 verification failures stop setup. Subsequent launches reuse the local image. If you cannot reach the download server, use `.\vmia.exe import .\alpine.tar.gz` in PowerShell with a trusted x86-64 Alpine minirootfs archive before the first successful launch.

Use Tab to complete paths, Up to recall the last command, Ctrl+U to clear the line before the cursor and Ctrl+C to interrupt a foreground command. Ctrl+D at an empty prompt exits. Resizing the console updates the Linux terminal size.

Inside the shell, run `echo hello > /root/note` and `exit`. From PowerShell, read the file in another session.

```powershell
.\vmia.exe shell -- cat /root/note
.\vmia.exe shell -- apk add tree
.\vmia.exe shell -- tree --version
```

By default the image, home directory and packages live under `%LOCALAPPDATA%\VMIA`. To keep them elsewhere, set `$env:VMIA_HOME` to a dedicated location on NTFS before the first launch. VMIA initializes access for its own empty `home` and `packages` directories. It leaves access to explicit directory mounts under your control.

#### Full-screen programs

Run these commands inside the Linux shell. BusyBox supplies `top`. Vim and Nano need a one-time install.

```sh
apk add vim nano
vim note.txt
nano note.txt
top
```

In Vim press `i` to edit, then Esc, `:wq` and Enter to save and leave. In Nano press Ctrl+O, Enter and Ctrl+X. Press `q` to leave Top.

On Windows, Top shows the current VMIA instance. Allow a second for the first CPU interval and five seconds for the first load sample.

- CPU includes all the instance's workers, including translation overhead. One busy thread uses about 12.5% on eight available CPUs.
- Used memory counts resident Linux mappings across the instance. VMIA counts each tracked shared object page once and excludes the Windows runtime and translator. Total is the host's physical RAM as a reference. Free is the difference, so it can overstate what Windows can allocate. Check Task Manager for host memory pressure.
- Load averages track runnable guest tasks over 1, 5 and 15 minutes. The history starts over with a new broker, including after migration.

Run `top -d 1` and wait for the second refresh to compare processes. In the default Windows worker mode, each process row uses the CPU time of its worker, including its threads. Alpine's BusyBox Top shows `VSZ` and `%VSZ`. These measure guest virtual mappings, including the initial stack. Reserving address space can increase VSZ without using RAM.

For resident memory, read `VmRSS` in `/proc/<pid>/status`. VMIA counts resident pages in that process's Linux mappings, including its stack. Windows runtime and translator memory are excluded. A shared page counts in each process that maps it, so adding up RSS can double-count shared memory. The summary identifies shared pages by object and offset. Private mappings and pages with no tracked shared identity are counted separately, even when Windows happens to share their physical storage.

Reading `/proc/meminfo` or calling `sysinfo()` refreshes the instance total on demand, with a one-second cache. There is no background memory scan. `Shmem` shows the resident portion of tracked shared mappings.

VMIA samples RSS when opening `stat`, `status` or `statm` under a process directory. The three files share a sample for up to one second. Mapping or unmapping memory invalidates it immediately. The experimental shared-worker mode still lacks separate CPU counters for each guest process.

#### Work with a Windows project

From PowerShell, install the Linux tools once. Choose a dedicated NTFS project directory that you own.

```powershell
.\vmia.exe shell -- apk add python3 git nodejs
$project = (Resolve-Path 'C:\work\my project').Path
.\vmia.exe shell -v "${project}:/work" -w /work
```

The shell starts in `/work`. Edits and deletions there immediately affect the Windows files. To inspect a project without allowing guest writes, use a read-only mount.

```powershell
.\vmia.exe shell -v "${project}:/work:ro" -w /work -- git log -1
```

In the default Windows sandbox, the instance broker opens files under the selected directory with your Windows permissions. The worker reads and writes the opened files directly. VMIA leaves project ACLs unchanged, including during a session. Older commands with `:share` and `:share,ro` use the same broker. Choose a project folder to limit which files the guest can change.

VMIA keeps Windows-compatible project names such as `README.md`, `Source Files`, `说明.txt` and `.git/HEAD` in their original spelling. You can alternate between Git for Windows and Linux Git in the same checkout. Let one command finish before the other changes the index.

An explicit Windows `-v` mount follows the native parent directory's lookup rules, including on `:ro` and `:immutable` mounts. In a typical Windows directory, writing `makefile` can overwrite `Makefile`. A case-sensitive directory can hold both files. Git probes this when initializing a checkout. VMIA leaves the Git configuration and directory flags alone.

Guest components must be valid UTF-8, at most 255 bytes and representable as Windows names. Device names such as `NUL`, forbidden characters such as `:` and trailing dots or spaces fail. Files beginning with `.vx~`, `.vc~` or `.vu~` are ordinary files with those exact names. There is no legacy decoding or conversion. For repositories requiring Linux-only names or two case variants, use a fresh checkout in the private shell home or another filesystem that supports them.

Linux symlinks created in these directories are regular files on Windows. VMIA stores the target text in the file and the link type in an NTFS extended attribute. Guest programs resolve absolute targets from the Linux root. Tools that discard extended attributes during copying lose the link type. VMIA does not translate native Windows junctions into guest links.

#### Run a temporary session

For a temporary session, use a packed x86-64 Linux filesystem. The launcher opens the pack once and hands its file handle to the worker. Directory mounts also require Windows to authorize access to the individual files inside them.

To prepare a pack from a trusted Alpine x86-64 minirootfs tarball, run this command from a source checkout with Python 3. Copy the resulting file next to the extracted Windows executable.

```sh
python3 runtime/tools/pack_rootfs.py alpine.tar.gz alpine.pack
```

From PowerShell in the extracted directory, run a program with the default sandbox.

```powershell
.\vmia.exe --version
.\vmia.exe run --engine shadow --root .\alpine.pack /bin/busybox uname -m
```

The expected architecture is `x86_64`. Start an interactive Alpine shell in the same PowerShell window.

```powershell
.\vmia.exe run -it --name demo --root .\alpine.pack /bin/sh -i
```

In a second PowerShell window in the same directory, open another shell in the running instance.

```powershell
.\vmia.exe exec -it demo /bin/sh -i
```

Try `stty size`, resize the window and run it again. Type `cat /etc/alpine-rel`, press Tab, then Enter.
Exit the second shell first. Exiting the first shell ends the instance. Changes to the packed filesystem
live in memory for this session.

For an offline check of a development build, stage the test bundle on a Linux build host with `sh tests/release/windows_fixture.sh dist/windows-smoke`. Copy the entire directory to Windows and run `.\windows_smoke.ps1` inside it. Then run `$env:VMIA_HOME = "$PWD\state"` and `.\terminal.exe` from the same directory. The tests use the included guest programs and require no Alpine download.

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

### Transfer the writable upper with a single controller

Native packages include [handoff.py](../runtime/tools/handoff.py). Use Python 3 with SQLite and a private local directory on **one** trusted controller. The initial directory must not exist. The example uses an executable named `vmia` on PATH and a long-running guest. You can also pass `--vmia /path/to/vmia`. Keep the same local `VMIA_HOME` for the controller commands. Leave the foreground supervisor running. It records the source process exit separately from the control reply. Both confirmations are required before changing ownership.

```sh
# Terminal 1. Run in the foreground with a private writable tmpfs over the pack.
python3 handoff.py run --store ./job --root base.pack -- /usr/bin/my-worker
# Terminal 2. Stage the new worker and transfer revision 0. The guest output continues here.
python3 handoff.py move --store ./job --root base.pack --revision 0 --lazy
# Another terminal can check progress or look up the last attempt.
python3 handoff.py status --store ./job
python3 handoff.py status --store ./job --attempt ATTEMPT
```

Choose a CPU baseline supported on both hosts at launch. The x86-64 Linux and Windows test uses `run --cpu x86-64-v2`. Before requesting a cut, the controller brings up the receiver and compares the digest of its pinned root pack with the workspace identity. The source can keep writing throughout this preparation. A mismatched pack cancels the attempt before the source is frozen. Use the same controller and agent protocol on both hosts.

Add `--timings` to `move` to log the snapshot size and phase timings on stderr. `prepare_ms` covers opening the target and verifying its pack. `request_to_grant_ms` starts with the subsequent request to the source. It includes obtaining the cut, syncing and binding it, staging the target up to READY, and waiting for retirement and the durable grant. The controller overlaps its file sync with digest verification and standby preparation. The standby independently checks the actual snapshot file before READY. `sync_ms` measures the background sync and `sync_tail_ms` measures how long it still needed after READY. Both are included in the total. Neither value measures guest downtime. The application can still write during part of the request. On a return to the controller host the remote sender can connect during local preparation. The controller withholds the source instance name until the target has pinned the correct pack. To isolate native restore time on the destination, add `--timings` to `receive`. Its `restore_ms` runs from delivering the snapshot digest to READY, after the file has arrived. Compare elapsed times across hosts, never absolute monotonic timestamps.

Omit `--lazy` for eager restore. On Linux and Windows, a multithreaded guest restored lazily from a local snapshot loads executable and writable pages before its threads resume. Cold read-only data can still load on demand. Each successful transfer advances the revision. For another host, pass `--to /absolute/path/to/endpoint` to `move`. This trusted executable receives one argument. For `receive` it must run `python3 handoff.py receive --root base.pack --lazy` on the destination with an identical local pack. For `send` it runs `python3 handoff.py send` there to move the guest out again. Use the same remote instance registry for both. Relay binary stdin and stdout over a private authenticated connection without a terminal, banners or text conversion. Preserve exit status and route diagnostics to stderr. Keep the endpoint path stable. Omit `--to` to move back to the controller host.

Use the same build of vMIA and the controller scripts on both hosts. A compressed handoff snapshot can reference matching 4 KiB pages directly in the pinned pack. Keep that pack for the entire lifetime of the workspace, including recovery. The worker compares the full page before saving a reference. On restore the worker copies those bytes from the verified pack, including for lazy restore. Other pages use the usual snapshot format.

To reduce traffic on the return leg, give both endpoint commands the same private local cache directory. For example, a wrapper on a POSIX endpoint can run these commands for the respective actions.

```sh
python3 handoff.py receive --root base.pack --lazy --cache /private/job/active
python3 handoff.py send --cache /private/job/active
```

The remote sender uses `snapshot --hold --defer-sync` for its disposable copy. Only use this option with a controller that persists and verifies a separate recovery file before authorizing source exit. A failed sync cancels the handoff even if the target has already reported READY. Ordinary snapshots and `--hold` without this flag retain their original sync behavior.

The receiving supervisor keeps the incoming snapshot for the lifetime of that instance. On return, both sides verify the previous grant's digest against their local files. The agent compares stored runs and can reuse unchanged 4 KiB pages inside a modified raw run. Compressed runs must match in full. The `delta64` wire format streams literals and 64-bit file references with bounded buffers. Deploy matching versions of the controller and agent together. The sender indexes up to 65,536 runs before freezing the guest and sends unindexed bytes literally. A missing or mismatched base or a delta with no size benefit selects a full transfer. The sender hashes the complete cut while planning the delta. The remote receiving agent hashes the bytes in reconstruction order as it writes. The authority starts syncing its recovery file, then reads the file independently to verify its digest while the sync runs. Verification must pass before the authority binds the cut to the attempt. A broken transfer fails before source retirement. Recovery always uses the full cut on the authority. A killed supervisor may leave private data in the cache. Remove abandoned instance directories once their supervisors and guests have exited.

On the remote sender, `digest_encode_write_ms` includes hashing, planning and writing the transfer. The timing report includes `snapshot_bytes` for the complete cut on the authority and `sent_bytes` and `received_bytes` for the actual snapshot payload on each link. These exclude control messages, transport framing and the preinstalled pack. A local move transfers zero bytes on both links.

If the controller dies, check the attempt before acting. A stranded `preparing` attempt can be cancelled with `python3 handoff.py cancel --store ./job --attempt ATTEMPT`. A `committed` attempt has an unspent grant. Run `python3 handoff.py resume --store ./job --root base.pack --attempt ATTEMPT` to stage the same cut on the same endpoint. Each recovery uses a fresh instance name so an old standby can still be exiting. Only the winner publishes its name and spends the grant, in one transaction. Read the active name from `status` after recovery. A `retiring` record has no durable transfer decision. The controller refuses to guess whether the source exited. A `granted` record has spent its grant, even if the last reply was lost. Neither allows a second grant.

To instrument the remote source, use `send --timings`. Its `snapshot_ms` starts immediately before launching the native snapshot command and ends when the complete file is available and the source is held. It includes command startup, freeze, capture and publication. The agent also reports base verification, digest calculation and encoding plus writing. Compare the sender's `request_ns` and `frozen_ns` only with events on the sender's performance clock. These intervals overlap the controller's measurements.

For a persistent Python endpoint, `handoff.send_cut(reader, writer, vmia, cache, timings=True)` serves one request over an already authenticated binary channel. Pass the local executable and a private cache path or `None`. A true return confirms the retirement command succeeded. The authority still waits for the separate supervisor exit record. Close the channel on failure or cancellation. The paired test uses this entry point on Windows and queues an incoming TCP connection on Linux. Each request still authenticates a fresh TLS session. A wrapper that opens a new transport or interpreter for every transfer will have different setup costs.

Keep the authority database, snapshots and endpoint wrappers private. Never clone the store, restore its snapshots manually or use a network filesystem for the database. Snapshots contain guest memory. This protects one managed pack and its private upper during transfer. It does not fence external services, shared directories or arbitrary copies launched outside the controller. Running writes remain in memory between cuts. The controller uses stdin for the protocol, so use a noninteractive guest.

### Testing a live transfer on two self-hosted runners

Dispatch `release-preflight.yml` with `live_handoff=true` from a trusted branch. Use one Linux x64 and one Windows x64 runner labelled `vmia`. The Windows runner needs a private route to TCP 47961 on the Linux runner. Limit access to that peer. The job makes no network policy changes. Both jobs need outbound access to Actions and the fixture downloads. They exchange only public certificates and the static guest fixture through workflow artifacts. Each attempt generates a fresh pair of identities. The test transfers guest snapshots directly over mutual TLS. A rerun needs both jobs.

The [test](../tests/matrix/live_handoff.py) verifies sequential file writes, readback and ownership revisions. It also runs a [page probe](../tests/matrix/live_pages.py) natively on Linux and through eager and lazy round trips. The probe checks modified, discarded, replaced and untouched pages against known bytes. The suite runs four Node.js round trips at each requested delay, 60 writes at 150 ms and 180 writes at 20 ms. Its output gap is the interval between the last observed source line and the first target line on the controller. This includes the guest sleep interval and output transport. Snapshot size excludes the preinstalled pack and transport overhead.

With `--timings`, the controller reports `retire_ns` when the snapshot command or its wrapper exits successfully and `witness_ns` when the controller observes the matching exit record. `exit_polls` counts unsuccessful checks. The foreground supervisor reports `exit_ns` after its child exits and `recorded_ns` after the database transaction. Match its `instance` to the retiring source. These four timestamps share the authority host's monotonic clock. Remote agents report separate local times. Subtract timestamps only on the same host and clock.

The paired Windows fixture enables `VMIA_HANDOFF_PROFILE`. Ordinary builds leave it off. For a single-process capture, `handoff capture` gives the start of freeze, end of freeze, end of capture and end of pipe writes. `handoff pages` brackets memory encoding. `handoff encoding` gives the same start, accumulated image lookup and LZ4 times, then the matched and compression input byte counts. `handoff reused` gives the page encoding start and the subset of matched bytes reused from continuously read-only private Windows mappings. Subtract that subset from matched bytes to find the bytes matched by content. `handoff publish` brackets flushing and renaming. `handoff exiting` and `handoff worker-exit` bracket worker teardown as observed by the launcher. These native timestamps and durations are in nanoseconds. The fixture uses Windows performance counters, as does the Windows Python agent's `perf_counter_ns()`. Per-page measurement adds overhead. Use uninstrumented builds when comparing overall performance.

To measure reuse on the same Node.js snapshots, enable the optional [offline check](../tests/matrix/handoff_bytes.py).

```sh
gh workflow run release-preflight.yml --ref BRANCH -f live_handoff=true -f handoff_bytes=true
```

The Linux job prints three `node bytes` JSON records per successful Node.js round trip. Compare `snapshot` with `encoded` for each direction using the shared pack. The third record models the same return snapshot with the outbound snapshot also available. Each reconstruction must match every byte of the original. The offline check measures potential additional reuse after the native pack references have been written. See the controller timings for the live transfer sizes. The encoded size includes references, residual data and metadata. The `files` counts are decoded page bytes credited to the first exact match in the pack. They cannot be subtracted from the compressed snapshot size.

### Testing large working sets and development tools

Run the workload suite on the paired runners. Both use the same pinned Alpine pack with Git, Python, Node.js and the repository's web sources.

```sh
gh workflow run release-preflight.yml --ref BRANCH -f live_handoff=true -f handoff_workloads=true
```

Each workload starts in a fresh workspace. It runs once in each direction of the eager/lazy pairing. The Linux runner first produces native reference output. A guest reports progress while waiting for migration. Only after the target starts producing output does its agent create the next stage marker via `vmia exec`. The test compares all three stages against Linux, verifies continuous ticks and checks both grants and source exits.

The [memory test](../tests/matrix/live_memory.c) fills 32 MiB, 128 MiB and 1 GiB with pseudorandom data. A second 1 GiB case repeats a word unique to each page. It verifies every byte on Windows, rewrites one page per MiB and verifies the modified image on Linux. The 128 MiB and 1 GiB pseudorandom cases require a delta smaller than 10% of the guest mapping on return. The first transfer has no shared baseline and sends the complete encoded snapshot. Size the runners for both working memory and full temporary snapshots on disk, even when the return payload is small.

The [Python test](../tests/matrix/live_project.py) builds an ELFROOT3 image with the project's packer and commits the inputs and output with Git. It checks the entire history, pack digest, clean working tree and Git object database. The [Node.js test](../tests/matrix/live_build.mjs) rebuilds compressed web assets using the project's in-memory blob cache. It checks incremental cache hits, output files and decompressed bytes. The Node.js process also continuously compresses and verifies the combined sources while migration is requested. Git and Python migrate between commits with the parent interpreter, an open journal and a waitable child exit status still live. Combine the flag with `handoff_soak=true` to run the 100 round trips and the regular checks before these workloads.

### Stressing a single writer for 100 round trips

Use a trusted ref with the following workflow inputs. The first command runs on one self-hosted Linux runner with separate instance directories. The second runs on the private pair described above, then runs the regular live suite.

```sh
gh workflow run release-preflight.yml --ref BRANCH -f handoff_soak=true
gh workflow run release-preflight.yml --ref BRANCH -f handoff_soak=true -f live_handoff=true
```

For a local Linux or macOS run, build [counter.c](../tests/matrix/counter.c) for the guest ISA and pack it as `/usr/bin/counter`. Run `python3 tests/matrix/handoff_soak.py /path/to/vmia /path/to/test.pack --rounds 100`. The [test](../tests/matrix/handoff_soak.py) keeps one parent and child alive for 200 transfers. It alternates eager and lazy restore, injects failures every 25 rounds starting with round 1, checks ownership and source exit after each grant, and reads the entire guest log back at the end. Each `soak` line contains JSON. The controller records `gap_ms` from the last observed source output to the first target output. For uninterrupted transfers, `timing` contains phase durations. Add `launch_to_request_ms` and `request_to_first_ms` for the total interval from starting the move to observing the target. The gap excludes time spent preparing while the source continues to produce output. The four controller restarts still count towards gap percentiles but have no continuous phase trace. An unexpected failure stops the run at the first affected transfer.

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
