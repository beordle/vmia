import assert from 'node:assert/strict';
import test from 'node:test';
import { downloadIndex } from '../../runtime/embed/web/cloudflare/downloads/download_index.mjs';

const archive = 'vmia-linux-x86_64.tar.gz';
const oldVersion = 'v0.1.0-alpha.2';
const newVersion = 'v0.1.0-alpha.3';
const oldHash = 'a'.repeat(64);
const newHash = 'b'.repeat(64);

function memoryBucket() {
    const objects = new Map();
    return {
        put(key, uploaded, content = '') {
            objects.set(key, { key, uploaded: new Date(uploaded), text: async () => content });
        },
        async list({ prefix, cursor }) {
            const entries = [...objects.values()].filter(object => object.key.startsWith(prefix));
            const index = Number(cursor ?? 0);
            return {
                objects: entries.slice(index, index + 1),
                truncated: index + 1 < entries.length,
                cursor: String(index + 1),
            };
        },
        async get(key) {
            return objects.get(key) ?? null;
        },
    };
}

test('the download index advances after the new checksum manifest is available', async () => {
    const bucket = memoryBucket();
    bucket.put(`${oldVersion}/SHA256SUMS.txt`, 1, `${oldHash}  ${archive}\n`);
    bucket.put(`${newVersion}/${archive}`, 2);

    const pending = await downloadIndex(bucket, 'GET');
    assert.equal(pending.status, 200);
    const before = await pending.text();
    assert.ok(before.includes(`href="/downloads/${oldVersion}/${archive}"`));
    assert.ok(before.includes(`<code>${oldHash}</code>`));
    assert.ok(!before.includes(newVersion));

    bucket.put(`${newVersion}/SHA256SUMS.txt`, 3, `${newHash}  ${archive}\n`);
    const completed = await downloadIndex(bucket, 'GET');
    assert.equal(completed.status, 200);
    assert.equal(completed.headers.get('cache-control'), 'no-cache');
    const after = await completed.text();
    assert.ok(after.includes(`href="/downloads/${newVersion}/${archive}"`));
    assert.ok(after.includes(`href="/downloads/${newVersion}/SHA256SUMS.txt"`));
    assert.ok(after.includes(`<code>${newHash}</code>`));
    assert.ok(!after.includes(oldVersion));
});

test('the optional mirror lists the npm archive with its checksum', async () => {
    const bucket = memoryBucket();
    await bucket.put(`${newVersion}/SHA256SUMS.txt`, 1, `${newHash}  vmia-runtime.tar.gz\n`);
    const html = await (await downloadIndex(bucket, 'GET')).text();
    assert.ok(html.includes(`href="/downloads/${newVersion}/vmia-runtime.tar.gz"`));
    assert.ok(html.includes('JavaScript SDK (npm)'));
    assert.ok(html.includes(`<code>${newHash}</code>`));
});

test('the download index returns 404 for a bucket with no completed releases', async () => {
    const bucket = memoryBucket();
    bucket.put(`${newVersion}/${archive}`, 1);
    assert.equal((await downloadIndex(bucket, 'GET')).status, 404);
});
