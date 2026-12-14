#!/usr/bin/env node
// Bidirectional WASM snapshot/restore verification:
//   - wasm-self:    WASM -> WASM (monotonic /usr/bin/counter across snapshot/restore), with vmia.wasm's
//                   default baseline (x86-64-v2) and with --cpu x86-64-v3-crypto (the native default)
//   - wasm-rosetta: WASM (--debug core-layout, its default baseline) <-> macOS Rosetta 2 (its default)
//
// Usage:
//   node tests/matrix/wasm_cross_migrate.mjs wasm-self VMIA_WASM ALPINE_PACK
//   node tests/matrix/wasm_cross_migrate.mjs wasm-rosetta VMIA_WASM ALPINE_PACK MACOS_ROSETTA_VMIA
import fs from "node:fs";
import os from "node:os";
import path from "node:path";
import { spawn, spawnSync } from "node:child_process";
import { freezeCounter, restoreCounter } from "../migrate/wasm_host.mjs";

const [mode, wasmPath, packPath, rosettaVmia] = process.argv.slice(2);
if (!mode || !wasmPath || !packPath || (mode === "wasm-rosetta" && !rosettaVmia)) {
  console.error("usage: wasm_cross_migrate.mjs <wasm-self|wasm-rosetta> VMIA_WASM ALPINE_PACK [MACOS_ROSETTA_VMIA]");
  process.exit(2);
}

const wasmModule = await WebAssembly.compile(fs.readFileSync(wasmPath));
const packBytes = fs.readFileSync(packPath);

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

// The counter frozen and restored in vmia.wasm, as tests/migrate/across.py's wasm host does it.
async function freezeWasmCounter(cpu) {
  const { snap, before } = await freezeCounter(wasmModule, packBytes, cpu);
  return { snap, preOut: before };
}

function restoreInWasm(snapBytes) {
  return restoreCounter(wasmModule, packBytes, snapBytes);
}

if (mode === "wasm-self") {
  for (const cpu of [undefined, "x86-64-v3-crypto"]) {
    const { snap, preOut } = await freezeWasmCounter(cpu);
    const postOut = await restoreInWasm(snap);
    checkTicks(`WASM -> WASM (${cpu ?? "default baseline"})`, preOut, postOut);
  }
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
    const child = spawn(rosettaVmia, ["run", "--name", "rw1", "--root", packPath, "/usr/bin/counter"], {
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
