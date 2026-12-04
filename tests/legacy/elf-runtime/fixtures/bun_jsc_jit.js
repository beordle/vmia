import { numberOfDFGCompiles } from "bun:jsc";
import { runJscJit } from "./jsc_jit_workload.mjs";

const seed = Number(Bun.argv[2] ?? 3735928559) >>> 0;
const jitDisabled = Bun.env.BUN_JSC_useJIT === "false" || Bun.env.BUN_JSC_useJIT === "0";
console.log(JSON.stringify({ bun: Bun.version, ...runJscJit({ seed, countCompiles: numberOfDFGCompiles, jitDisabled }) }));
