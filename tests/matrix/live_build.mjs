// Keep the build cache, previous artifacts and a live imported module across cuts.
import assert from "node:assert/strict";
import {createHash} from "node:crypto";
import * as fs from "node:fs";
import path from "node:path";
import {pathToFileURL} from "node:url";
import {gzipSync, gunzipSync} from "node:zlib";

const src = path.resolve(process.argv[2]);
const load = name => import(pathToFileURL(path.join(src, name)).href);
const {createLocalBlobCache} = await load("workspace_store.mjs");
const {evdevKey} = await load("keys.mjs");
const cache = await createLocalBlobCache();
assert.equal(cache.tier, "memory");
const input = new Map(fs.readdirSync(src).filter(f => f.endsWith(".mjs")).sort()
    .map(name => [name, fs.readFileSync(path.join(src, name))]));
// Keep doing useful work while the controller prepares and freezes the
// guest. Each tick acknowledges one complete, verified archive rebuild.
const bundle = Buffer.concat([...input.values()]);
let tick = 0;
const hash = bytes => createHash("sha256").update(bytes).digest("hex");
fs.mkdirSync("dist");
for (let phase = 0; phase < 3; phase++) {
    if (phase) {
        do {
            const archive = gzipSync(bundle, {level: 1});
            assert.deepEqual(gunzipSync(archive), bundle);
            assert.ok(++tick <= 3600);
            fs.writeSync(1, "tick " + tick + "\n");
        } while (!fs.existsSync("stage-" + phase));
        assert.deepEqual(gunzipSync(fs.readFileSync("dist/revision.mjs.gz")), input.get("revision.mjs"));
    }
    assert.equal(evdevKey("KeyA"), 30);
    input.set("revision.mjs", Buffer.from("export const revision = " + phase + ";\n"));
    let rebuilt = 0;
    const manifest = [];
    for (const [name, bytes] of input) {
        const key = hash(bytes);
        const file = "dist/" + name + ".gz";
        let compressed = await cache.get(key);
        if (!compressed) {
            compressed = gzipSync(bytes);
            await cache.put(key, compressed);
            fs.writeFileSync(file + ".tmp", compressed);
            fs.renameSync(file + ".tmp", file);
            rebuilt++;
        }
        assert.deepEqual(fs.readFileSync(file), compressed);
        assert.deepEqual(gunzipSync(compressed), bytes);
        manifest.push([name, key]);
    }
    assert.equal(rebuilt, phase ? 1 : input.size);
    fs.writeSync(1, ["phase", phase, rebuilt, input.size, hash(JSON.stringify(manifest))].join(" ") + "\n");
}
