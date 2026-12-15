#!/usr/bin/env node
// vmia.wasm as one host of a migration (refactor/11-snapshot.md, "跨主机迁移"): freezes the
// counter guest (tests/matrix/counter.c, /usr/bin/counter in a rootfs pack) at its second tick, or
// restores a snapshot any host froze, in Node. The frozen guest is shown CPU (--cpu), or vmia.wasm's
// default baseline (x86-64-v2) without one. tests/migrate/across.py drives it; the functions are
// also tests/matrix/wasm_cross_migrate.mjs's.
//
//   node tests/migrate/wasm_host.mjs freeze VMIA_WASM PACK SNAPSHOT_OUT BEFORE_OUT [CPU]
//   node tests/migrate/wasm_host.mjs restore VMIA_WASM PACK SNAPSHOT     (the guest's output on stdout,
//                                                                          its stderr on stderr)
//
// BEFORE_OUT is what tests/migrate/across.py keeps of the frozen guest: its stdout up to the
// freeze, then the first "cpu" line it wrote on stderr (tests/matrix/counter.c).
//
// Exits 1 with what it saw when the guest does not run as it should.
import fs from "node:fs";
import path from "node:path";
import { fileURLToPath } from "node:url";
import { Vmia } from "../../runtime/embed/js/vmia.mjs";

const decoder = () => new TextDecoder();

// The tick the guest is frozen at: early enough that most of its run is left for the restore.
export const FREEZE_TICK = 2;

function fail(what, detail) {
  console.error(what, detail);
  process.exit(1);
}

// Runs the counter until it prints FREEZE_TICK, snapshots it there and lets it end: the snapshot and
// the output before it. `cpu`: the baseline it is shown (--cpu), or none for vmia.wasm's default.
export async function freezeCounter(wasmModule, packBytes, cpu) {
  let out = "";
  let err = "";
  let snap = null;
  let before = "";
  const text = decoder();
  const errors = decoder();
  const vmia = await Vmia.load(wasmModule, {
    stdout: (chunk) => {
      out += text.decode(chunk, { stream: true });
      if (!snap && new RegExp(`^tick ${FREEZE_TICK}$`, "m").test(out)) {
        before = out;
        snap = vmia.snapshot();
      }
    },
    stderr: (chunk) => {
      err += errors.decode(chunk, { stream: true });
    },
  });
  vmia.image("root", packBytes);
  // core-layout: the guest's addresses as the native workers place them, so that they can take it.
  const status = await vmia.run(["run", "--debug", "core-layout", ...(cpu ? ["--cpu", cpu] : []), "root", "/usr/bin/counter"]);
  if (status !== 0 || !snap || snap.length < 4096) fail("wasm freeze failed:", { status, snapLen: snap?.length, out, err });
  return { snap, before, errors: err };
}

// Restores SNAP (from any host) and runs the guest to its end: its output.
export async function restoreCounter(wasmModule, packBytes, snapBytes) {
  return (await restoreCounterStreams(wasmModule, packBytes, snapBytes)).out;
}

// The same: what the guest wrote on stdout (`out`) and on stderr (`err`).
export async function restoreCounterStreams(wasmModule, packBytes, snapBytes) {
  let out = "";
  let err = "";
  const text = decoder();
  const errors = decoder();
  const vmia = await Vmia.load(wasmModule, {
    stdout: (chunk) => {
      out += text.decode(chunk, { stream: true });
    },
    stderr: (chunk) => {
      err += errors.decode(chunk, { stream: true });
    },
  });
  vmia.image("root", packBytes);
  vmia.snapshotSource(snapBytes.length, (offset, length, into) => {
    const at = Number(offset);
    if (at < 0 || at + length > snapBytes.length) return -5;
    into.set(snapBytes.subarray(at, at + length));
    return 0;
  });
  const status = await vmia.run(["restore", "--lazy", "--remap", "/", "--root", "root", "mem://snap"]);
  if (status !== 0) fail("wasm restore failed:", { status, out, err });
  return { out, err };
}

if (process.argv[1] && path.resolve(process.argv[1]) === fileURLToPath(import.meta.url)) {
  const [command, wasmPath, packPath, snapPath, beforePath, cpu] = process.argv.slice(2);
  if (!(command === "freeze" && beforePath) && !(command === "restore" && snapPath)) {
    console.error("usage: wasm_host.mjs freeze VMIA_WASM PACK SNAPSHOT_OUT BEFORE_OUT [CPU] | restore VMIA_WASM PACK SNAPSHOT");
    process.exit(2);
  }
  const wasmModule = await WebAssembly.compile(fs.readFileSync(wasmPath));
  const packBytes = fs.readFileSync(packPath);
  if (command === "freeze") {
    const { snap, before, errors } = await freezeCounter(wasmModule, packBytes, cpu);
    fs.writeFileSync(snapPath, snap);
    // The first: what it was shown when it started (it goes on to its end here after the snapshot).
    const shown = errors.match(/^cpu .*$/m);
    fs.writeFileSync(beforePath, before + (shown ? `${shown[0]}\n` : ""));
  } else {
    const { out, err } = await restoreCounterStreams(wasmModule, packBytes, fs.readFileSync(snapPath));
    process.stderr.write(err);
    process.stdout.write(out);
  }
  process.exit(0);
}
