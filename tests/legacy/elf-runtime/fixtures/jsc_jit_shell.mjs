import { runJscJit } from "./jsc_jit_workload.mjs";

const seed = Number(globalThis.arguments[0] ?? 3735928559) >>> 0;
print(JSON.stringify(runJscJit({ seed, countCompiles: numberOfDFGCompiles, preventInlining: noInline })));
