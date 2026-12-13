// Explicit external-kernel boot, no fallback to a different user-mode CPU.
import { readFileSync } from "node:fs";
import { pathToFileURL } from "node:url";
import assert from "node:assert/strict";

const [host, image, engine, initrd] = process.argv.slice(2);
const { Kernel } = await import(pathToFileURL(host));
const module = new WebAssembly.Module(readFileSync(image));
assert.equal(WebAssembly.Module.imports(module).filter(i => i.module === "vmia" && i.name === "run").length, 1);
let output = "";
const calls = [];
const highWrites = [];
const counts = { entries: 0, faults: 0, retired: 0 };
const limit = 1n << 47n;
class Linux extends Kernel {
  imports() {
    const imports = super.imports();
    const memory = this.memory;
    const kernelBytes = (addr, n) => {
      assert(addr >= 0n && addr + BigInt(n) <= BigInt(memory.buffer.byteLength), "bad kernel RAM range");
      return new Uint8Array(memory.buffer, Number(addr), n);
    };
    const linux = {
      read_pte: a => new DataView(memory.buffer).getBigUint64(Number(a), true),
      interrupted: a => new DataView(memory.buffer).getUint32(Number(a), true) !== 0,
      copy_in: (dest, src, n) => new Uint8Array(cpu.memory.buffer, dest, n).set(kernelBytes(src, n)),
      copy_out: (dest, src, n) => kernelBytes(dest, n).set(new Uint8Array(cpu.memory.buffer, src, n)),
    };
    const cpu = new WebAssembly.Instance(new WebAssembly.Module(readFileSync(engine)), { linux }).exports;
    cpu._initialize();
    imports.vmia = { run(c, r) {
      if (++counts.entries > 5000) throw new Error("guest failed to finish");
      const v = new DataView(memory.buffer);
      const reg = i => v.getBigUint64(Number(r) + 8 * i, true);
      const field = i => v.getBigUint64(Number(c) + i, true);
      const pc = reg(32);
      if (pc >= limit || reg(31) >= limit) throw new Error("guest address exceeds 47 bits");
      const before = field(32);
      const reason = cpu.run(c, r);
      counts.retired += Number(field(32) - before);
      if (reason === 1) {
        calls.push(Number(reg(8)));
        console.log("SVC", Number(reg(8)), "next PC", reg(32).toString(16));
      } else if (reason === 2) {
        counts.faults++;
        if (v.getUint32(Number(c) + 44, true) === 1 && field(48) === 0x400020000000n)
          highWrites.push(reg(32));
        console.log("fault", v.getUint32(Number(c) + 44, true), field(48).toString(16), "PC", reg(32).toString(16));
      } else if (reason !== 0 && reason !== 6) {
        throw new Error(`unexpected exit ${reason} pc=${reg(32).toString(16)} instruction=${field(56).toString(16)}`);
      }
      return reason;
    }};
    return imports;
  }
}
const kernel = new Linux({
  module, initrd: readFileSync(initrd), memoryMiB: 128, memory64: false, jit: false,
  cmdline: "console=hvc0 rdinit=/init",
  write(b) { output += Buffer.from(b).toString(); process.stdout.write(b); },
});
const result = await kernel.boot();
console.log(result, counts);
assert.equal(result.code, 0);
assert.match(output, /VMIA EL0 PID 1 OK/);
assert.equal(result.kind, "halt");
assert.deepEqual(calls.slice(0, 7), [172, 222, 222, 222, 172, 59, 220]);
// Parent and child scheduling order is not part of the ABI.
assert.deepEqual(calls.slice(7, -1).sort((a,b) => a-b), [63, 64, 64, 93, 260]);
assert.equal(calls.at(-1), 142);
assert.equal(new Set(highWrites).size, 2, "expected demand allocation and a distinct COW fault");
assert(counts.retired > 0);
