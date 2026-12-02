import { noInline, numberOfDFGCompiles } from "bun:jsc";
import { runJscJit } from "./jsc_jit_workload.mjs";

console.log("BUN JSC READY");
const seed = Number(Bun.argv[2] ?? 3735928559) >>> 0;
console.log(JSON.stringify({ bun: Bun.version, ...runJscJit({ seed, countCompiles: numberOfDFGCompiles,
  preventInlining: noInline, clock: () => Bun.nanoseconds() }) }));
