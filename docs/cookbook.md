# VMIA Cookbook & Recipes

Practical commands for building, sandboxing, snapshotting, debugging, and deploying VMIA across hosts.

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

```sh
/tmp/vmia/vmia run --name app --root /tmp/alpine /bin/busybox sh -c \
  'i=0; while :; do i=$((i+1)); [ $((i % 2000000)) = 0 ] && echo tick $i; done' &
sleep 3
/tmp/vmia/vmia snapshot --exit app /tmp/app.snap && wait

# Local lazy restore
/tmp/vmia/vmia restore --lazy --root /tmp/alpine /tmp/app.snap

# Direct S3 / COS HTTP 206 Range lazy restore
/tmp/vmia/vmia restore --lazy --root /tmp/alpine https://.../app.snap
```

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

## 5. Jail an AI Agent or Untrusted Script

```sh
/tmp/vmia/vmia run --root /tmp/alpine:ro --upper /tmp/scratch \
  --egress deny -v /path/to/workspace:/work -w /work /bin/sh
```

Swap `--egress deny` for `--egress socks5://127.0.0.1:1080` or `http://...` to route all guest TCP and DNS through a proxy.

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
