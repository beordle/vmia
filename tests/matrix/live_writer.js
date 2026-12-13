// In-guest check of one description's cursor, contents and V8 state.
const fs = require("fs");
const assert = require("assert");
const fd = fs.openSync("/work.log", "wx+");
const dense = process.argv[2] === "dense";
const writes = dense ? 180 : 60;
const log = Buffer.alloc(writes * 4);
const delay = new Int32Array(new SharedArrayBuffer(4));
for (let i = 1; i <= writes; i++) {
    log.writeUInt32LE(i, (i - 1) * 4);
    assert.strictEqual(fs.writeSync(fd, log, (i - 1) * 4, 4), 4);
    fs.fsyncSync(fd);
    fs.writeSync(1, String(i) + "\n");
    Atomics.wait(delay, 0, 0, dense ? 20 : 150);
}
assert.deepStrictEqual(fs.readFileSync("/work.log"), log);
fs.closeSync(fd);
fs.writeSync(1, "VERIFIED\n");
