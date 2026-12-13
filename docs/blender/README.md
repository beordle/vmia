# Render with Linux Blender in VMIA

Give Linux Blender a Python file and a writable output directory. The
[scene](scene.py) builds the tiles, lettering, lights and camera from scratch.
Cycles renders on the CPU, so you can run this example without a display or GPU.

[![Three stacked tiles in navy, blue and teal with a white V on top](preview.png)](scene.py)

This 600 × 400 frame came from the [native macOS run](../../README.md#render-with-blender).
It uses 24 samples and CPU denoising. The smaller frames below use two samples
without denoising, so some grain is visible.

## Compare the renders

Each cell links to the original PNG from a separate run of Alpine Linux
Blender 4.3.0. All four runs used `scene.py --small` and exited with status 0.

| Linux x86-64 in QEMU | macOS on Apple Silicon | macOS via Rosetta | Node.js 24 on macOS |
| :---: | :---: | :---: | :---: |
| [![Linux x86-64 render](linux-x64.png)](linux-x64.png) | [![macOS ARM64 render](macos-arm64.png)](macos-arm64.png) | [![Rosetta x86-64 render](rosetta-x64.png)](rosetta-x64.png) | [![Wasm x86-64 render](node-wasm.png)](node-wasm.png) |
| Linux x86-64 guest | Linux AArch64 guest | Linux x86-64 guest | Linux x86-64 guest in Wasm |

The three x86-64 runs produced **identical RGBA pixels**. The AArch64 render
differs slightly. This comparison covers one scene, one frame and these builds.
The PNG files include metadata, so compare decoded pixels rather than file bytes.

```sh
for name in linux-x64 rosetta-x64 node-wasm macos-arm64; do
    echo "$name"
    ffmpeg -v error -i "docs/blender/$name.png" -pix_fmt rgba -f hash -hash sha256 -
done
```

We built the Linux and macOS ARM64 CLIs from `12aebb23` and the Rosetta CLI
and single-threaded Wasm module from `8e63c3fb`. Linux ran in QEMU with
`--cpu x86-64-v2` passed to `vmia shell`. The Linux and Wasm renders used one
thread. The two macOS CLIs used four. The Wasm run used Node.js 24.3.0.
These are local runs. Windows and browser rendering are outside this comparison.

## Render one frame

Follow the [quick start](../../README.md#quick-start) to build the CLI and
set `VMIA_BIN`. Run from the repository root with a trusted guest environment.
The first install needs network access and about 550 MiB of space. VMIA keeps
the installed packages for subsequent renders.

```sh
"$VMIA_BIN" shell -- apk add --no-cache blender-headless
out=$(mktemp -d)
"$VMIA_BIN" shell --egress deny -v "$PWD/docs/blender:/scene:ro" -v "$out:/out" -- \
    /usr/bin/blender-headless -b --factory-startup -t 4 --python-exit-code 1 \
    -P /scene/scene.py -o '/out/frame_####' -f 1 -- --small &&
    file "$out/frame_0001.png"
```

Expect a 96 × 64 PNG. Check the exit status too, since Blender writes the
file before shutdown. Remove `-- --small` for the larger image above.

## Render the animation

Use the same installation. [animate.py](animate.py) moves the tiles and camera
in 3D. Blender renders 48 frames at 384 × 256. FFmpeg on the host encodes them
as the four-second loop in the [project README](../../README.md).

```sh
frames=$(mktemp -d)
"$VMIA_BIN" shell --egress deny -v "$PWD/docs/blender:/scene:ro" -v "$frames:/out" -- \
    /usr/bin/blender-headless -b --factory-startup -t 4 --python-exit-code 1 \
    -P /scene/scene.py -P /scene/animate.py -o '/out/stack_####' -a &&
ffmpeg -framerate 12 -start_number 1 -i "$frames/stack_%04d.png" \
    -filter_complex 'split[a][b];[a]palettegen[p];[b][p]paletteuse=dither=none' \
    -loop 0 "$frames/stack.gif"
echo "$frames/stack.gif"
```

## Render in Node.js with Wasm

Start with a clean, dedicated **x86-64** Alpine installation from the one-frame
demo. On Apple Silicon, use the [Rosetta CLI](../cookbook.md#1-build-for-every-host)
for that installation and export. The native CLI prepares the filesystem.
Node runs Linux Blender inside `vmia.wasm`.

Use Zig 0.15.2, Python 3.12+, Node.js 22+ and a POSIX shell. The intermediate
files include the guest's `etc` and `tmp` directories. Keep them private and
use an environment containing only the demo packages.

```sh
(
    set -eu
    work=$(mktemp -d)
    mkdir "$work/scene" "$work/out"
    cp docs/blender/scene.py tests/release/verify_frame.py "$work/scene/"
    "$VMIA_BIN" shell --egress deny -w / -- /bin/busybox tar -cf - \
        bin etc lib sbin usr var tmp > "$work/root.tar"
    COPYFILE_DISABLE=1 tar -rf "$work/root.tar" -C "$work" scene out
    python3 runtime/tools/pack_rootfs.py "$work/root.tar" "$work/root.pack"
    sh runtime/tools/build_wasm.sh dist/wasm
    node runtime/embed/js/node.mjs --wasm dist/wasm/vmia.wasm \
        --image "blender=$work/root.pack" run --egress deny --root blender \
        /usr/bin/blender-headless -b --factory-startup -t 1 --python-exit-code 1 \
        -P /scene/scene.py -o '/out/frame_####' -f 1 -P /scene/verify_frame.py \
        --python-expr "import base64; print('FRAME_DATA',base64.b64encode(open('/out/frame_0001.png','rb').read()).decode(),flush=True)" \
        -- --small > "$work/render.log"
    grep -Fx 'BLENDER_FRAME_OK 96x64' "$work/render.log"
    sed -n 's/^FRAME_DATA //p' "$work/render.log" | base64 -d > "$work/wasm.png"
    file "$work/wasm.png"
)
```

[verify_frame.py](../../tests/release/verify_frame.py) reopens the PNG in
the guest and checks the dimensions and two pixels. The last Python expression
sends the PNG to the host through standard output. Keep `wasm.png` and remove
the temporary directory when you finish.

## Windows PowerShell

Use an interactive Windows desktop with the default sandbox. From the repository
root, set `$env:VMIA_BIN` to the full path of the native Windows x64 `vmia.exe`.
This recipe is separate from the four recorded runs. The Windows service
session skips Blender.

```powershell
$scene = (Resolve-Path .\docs\blender).Path
$out = (New-Item -ItemType Directory -Path (Join-Path $env:TEMP ([guid]::NewGuid().ToString()))).FullName
& $env:VMIA_BIN shell -- apk add --no-cache blender-headless
if ($LASTEXITCODE -ne 0) { throw "Blender installation failed ($LASTEXITCODE)" }
& $env:VMIA_BIN shell --egress deny -v "${scene}:/scene:ro" -v "${out}:/out" -- `
    /usr/bin/blender-headless -b --factory-startup -t 4 --python-exit-code 1 `
    -P /scene/scene.py -o '/out/frame_####' -f 1 -- --small
if ($LASTEXITCODE -ne 0) { throw "Blender exited with $LASTEXITCODE" }
Get-Item (Join-Path $out frame_0001.png) -ErrorAction Stop
```
