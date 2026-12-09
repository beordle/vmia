#!/usr/bin/env node
// Bidirectional WASM snapshot/restore verification:
//   - wasm-self:    WASM -> WASM (monotonic /usr/bin/counter across snapshot/restore)
//   - wasm-rosetta: WASM (--debug core-layout --cpu x86-64-v2) <-> macOS Rosetta 2
//
// Usage:
//   node tests/matrix/wasm_cross_migrate.mjs wasm-self VMIA_WASM ALPINE_PACK
//   node tests/matrix/wasm_cross_migrate.mjs wasm-rosetta VMIA_WASM ALPINE_PACK MACOS_ROSETTA_VMIA
import fs from "node:fs";
import os from "node:os";
import path from "node:path";
import { spawn, spawnSync } from "node:child_process";
import { Vmia } from "../../runtime/embed/js/vmia.mjs";

const [mode, wasmPath, packPath, rosettaVmia] = process.argv.slice(2);
if (!mode || !wasmPath || !packPath || (mode === "wasm-rosetta" && !rosettaVmia)) {
  console.error("usage: wasm_cross_migrate.mjs <wasm-self|wasm-rosetta> VMIA_WASM ALPINE_PACK [MACOS_ROSETTA_VMIA]");
  process.exit(2);
}

const wasmModule = await WebAssembly.compile(fs.readFileSync(wasmPath));
const packBytes = fs.readFileSync(packPath);
const decoder = new TextDecoder();

function checkTicks(label, preOut, postOut) {
  const preTicks = [...preOut.matchAll(/^tick (\d+)$/gm)].map((m) => Number(m[1]));
  const postTicks = [...postOut.matchAll(/^tick (\d+)$/gm)].map((m) => Number(m[1]));
  const last = preTicks.at(-1);
  const first = postTicks[0];
  if (!last || !first || first !== last + 1 || !postTicks.includes(12) || !/^DONE$/m.test(postOut)) {
    console.error(`[FAIL] ${label}: non-monotonic ticks (last_frozen=${last}, first_restored=${first})`);
    console.error("--- pre ---\n" + preOut);
    console.error("--- post ---\n" + postOut);
    process.exit(1);
  }
  console.log(`[OK] ${label} (frozen@tick ${last} -> resumed@tick ${first} .. DONE)`);
}

async function freezeWasmCounter() {
  let out = "";
  let err = "";
  let snap = null;
  let frozenOut = "";
  let vmia = null;
  vmia = await Vmia.load(wasmModule, {
    stdout: (chunk) => {
      const s = decoder.decode(chunk, { stream: true });
      out += s;
      if (!snap && /^tick 1$/m.test(out)) {
        frozenOut = out;
        snap = vmia.snapshot();
      }
    },
    stderr: (chunk) => {
      err += decoder.decode(chunk, { stream: true });
    },
  });
  vmia.image("alpine", packBytes);
  const rc = await vmia.run(["run", "--debug", "core-layout", "--cpu", "x86-64-v2", "alpine", "/usr/bin/counter"]);
  if (rc !== 0 || !snap || snap.length < 4096) {
    console.error("freezeWasmCounter failed:", { rc, snapLen: snap?.length, out, err });
    process.exit(1);
  }
  return { snap, preOut: frozenOut };
}

async function restoreInWasm(snapBytes) {
  let out = "";
  let err = "";
  const vmia = await Vmia.load(wasmModule, {
    stdout: (chunk) => {
      out += decoder.decode(chunk, { stream: true });
    },
    stderr: (chunk) => {
      err += decoder.decode(chunk, { stream: true });
    },
  });
  vmia.image("alpine", packBytes);
  vmia.snapshotSource(snapBytes.length, (offBig, len, dst) => {
    const off = Number(offBig);
    if (off < 0 || off + len > snapBytes.length) return -5;
    dst.set(snapBytes.subarray(off, off + len));
    return 0;
  });
  const rc = await vmia.run(["restore", "--lazy", "--remap", "/", "--root", "alpine", "mem://snap"]);
  if (rc !== 0) {
    console.error("restoreInWasm failed:", { rc, out, err });
    process.exit(1);
  }
  return out;
}

if (mode === "wasm-self") {
  const { snap, preOut } = await freezeWasmCounter();
  const postOut = await restoreInWasm(snap);
  checkTicks("WASM -> WASM", preOut, postOut);
  console.log("WASM_SELF_MIGRATE_OK");
  process.exit(0);
}

if (mode === "wasm-rosetta") {
  const tmpDir = fs.mkdtempSync(path.join(os.tmpdir(), "vmia-wros-"));
  const vmiaHome = fs.mkdtempSync(path.join(os.tmpdir(), "vmia-wh-"));
  try {
    // 1. WASM -> macOS Rosetta
    const { snap: wasmSnap, preOut: wasmPre } = await freezeWasmCounter();
    const wasmSnapPath = path.join(tmpDir, "wasm.snap");
    fs.writeFileSync(wasmSnapPath, wasmSnap);
    const res1 = spawnSync(rosettaVmia, ["restore", "--root", packPath, wasmSnapPath], {
      env: { ...process.env, VMIA_HOME: vmiaHome },
      encoding: "utf8",
    });
    if (res1.status !== 0) {
      console.error("WASM -> Rosetta restore failed:", res1.status, res1.stdout, res1.stderr);
      process.exit(1);
    }
    checkTicks("WASM -> macOS Rosetta", wasmPre, res1.stdout);

    // 2. macOS Rosetta -> WASM
    const rosSnapPath = path.join(tmpDir, "rosetta.snap");
    let rosPre = "";
    let rosErr = "";
    const child = spawn(rosettaVmia, ["run", "--name", "rw1", "--cpu", "x86-64-v2", "--root", packPath, "/usr/bin/counter"], {
      env: { ...process.env, VMIA_HOME: vmiaHome },
    });
    child.stdout.on("data", (d) => { rosPre += d.toString("utf8"); });
    child.stderr.on("data", (d) => { rosErr += d.toString("utf8"); });
    const deadline = Date.now() + 10000;
    while (!/^tick 1$/m.test(rosPre) && Date.now() < deadline) {
      await new Promise((r) => setTimeout(r, 50));
    }
    if (!/^tick 1$/m.test(rosPre)) {
      child.kill();
      console.error("Rosetta counter did not reach tick 1:", rosPre, rosErr);
      process.exit(1);
    }
    const snapRes = spawnSync(rosettaVmia, ["snapshot", "--exit", "rw1", rosSnapPath], {
      env: { ...process.env, VMIA_HOME: vmiaHome },
      encoding: "utf8",
    });
    await new Promise((r) => child.on("exit", r));
    if (snapRes.status !== 0 || !fs.existsSync(rosSnapPath)) {
      console.error("Rosetta snapshot failed:", snapRes.status, snapRes.stdout, snapRes.stderr, rosErr);
      process.exit(1);
    }
    const rosSnap = fs.readFileSync(rosSnapPath);
    const wasmPost = await restoreInWasm(rosSnap);
    checkTicks("macOS Rosetta -> WASM", rosPre, wasmPost);
    console.log("WASM_ROSETTA_BIDIRECTIONAL_MIGRATE_OK");
  } finally {
    fs.rmSync(tmpDir, { recursive: true, force: true });
    fs.rmSync(vmiaHome, { recursive: true, force: true });
  }
} else {
  console.error("unknown mode:", mode);
  process.exit(2);
}
