// /dev/vmia-swap (runtime/refactor/62-swap-device.md) from a wasm32-vmia-musl guest with threads:
//
//   node tests/wasm/native_wasm_swap.mjs VMIA_MT_WASM MUSL_SDK_DIR OUT_DIR
//
// What several threads write and read at once comes back; neither the guest's memory nor the
// kernel's grows with what is swapped out; what the device refuses, it refuses; an area goes with
// its last descriptor, a killed program's too; and without a backend there is no device.
import assert from 'node:assert/strict';
import {execFileSync} from 'node:child_process';
import fs from 'node:fs';
import path from 'node:path';
import {fileURLToPath, pathToFileURL} from 'node:url';
import {Vmia} from '../../runtime/embed/js/vmia.mjs';

const [wasmPath, sdkDir, outDir] = process.argv.slice(2).map(p => path.resolve(p));
if (!outDir) {
  console.error('usage: native_wasm_swap.mjs VMIA_MT_WASM MUSL_SDK_DIR OUT_DIR');
  process.exit(2);
}
const here = path.dirname(fileURLToPath(import.meta.url));
const root = path.join(outDir, 'rootfs'), swapDir = path.join(outDir, 'swap');
for (const dir of [path.join(root, 'bin'), swapDir]) {
  fs.rmSync(dir, {recursive: true, force: true});
  fs.mkdirSync(dir, {recursive: true});
}

const THREADS = 4, BLOCKS = 128, BLOCK = 1 << 20; // 512 MiB in all
const source = path.join(outDir, 'swap.c');
fs.writeFileSync(source, `
#include "core/fs/swap_abi.h"
#include <errno.h>
#include <fcntl.h>
#include <pthread.h>
#include <signal.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/ioctl.h>
#include <sys/mman.h>
#include <sys/stat.h>
#include <sys/uio.h>
#include <unistd.h>

enum { THREADS = ${THREADS}, BLOCKS = ${BLOCKS}, BLOCK = ${BLOCK} };
static int swap_fd;
static unsigned word_at(unsigned block, unsigned word) { return (block * 2654435761u) ^ (word * 40503u + 7); }

// Writes its blocks, one buffer for all of them, then reads them back last to first.
static void *worker(void *arg) {
    unsigned thread = (unsigned)(uintptr_t)arg;
    unsigned *buffer = malloc(BLOCK);
    if (!buffer) return "malloc";
    for (unsigned i = 0; i < BLOCKS; ++i) {
        unsigned block = i * THREADS + thread;
        for (unsigned w = 0; w < BLOCK / 4; ++w) buffer[w] = word_at(block, w);
        if (pwrite(swap_fd, buffer, BLOCK, (off_t)block * BLOCK) != BLOCK) return "pwrite";
    }
    for (unsigned i = BLOCKS; i-- > 0;) {
        unsigned block = i * THREADS + thread;
        memset(buffer, 0, BLOCK);
        if (pread(swap_fd, buffer, BLOCK, (off_t)block * BLOCK) != BLOCK) return "pread";
        for (unsigned w = 0; w < BLOCK / 4; ++w) if (buffer[w] != word_at(block, w)) return "data";
    }
    free(buffer);
    return NULL;
}

#define EXPECT(what) do { if (!(what)) { printf("BAD:%d:%s:%d\\n", __LINE__, #what, errno); return 1; } } while (0)

static int rules(void) {
    char bytes[16] = "0123456789abcdef", back[16] = {0};
    int a = open(VMIA_SWAP_DEVICE, O_RDWR), b = open(VMIA_SWAP_DEVICE, O_RDWR), r = open(VMIA_SWAP_DEVICE, O_RDONLY);
    EXPECT(a >= 0 && b >= 0 && r >= 0);
    struct stat st;
    EXPECT(!fstat(a, &st) && S_ISCHR(st.st_mode));
    EXPECT(pwrite(a, bytes, 16, 1000) == 16);
    EXPECT(pread(a, back, 16, 1008) == 8 && !memcmp(back, bytes + 8, 8)); // short at the end
    EXPECT(pread(a, back, 16, 992) == 16 && !memcmp(back, "\\0\\0\\0\\0\\0\\0\\0\\0" "01234567", 16)); // a hole
    EXPECT(pread(b, back, 16, 1000) == 0); // an open is an area of its own
    int c = dup(a);
    EXPECT(!close(a) && pread(c, back, 16, 1000) == 16 && !memcmp(back, bytes, 16)); // and dup shares it
    struct iovec out[2] = {{bytes, 5}, {bytes + 5, 11}}, in[2] = {{back, 9}, {back + 9, 7}};
    memset(back, 0, 16);
    EXPECT(pwritev(c, out, 2, 4096) == 16 && preadv(c, in, 2, 4096) == 16 && !memcmp(back, bytes, 16));
    struct vmia_swap_range range = {1000, 8};
    EXPECT(!ioctl(c, VMIA_SWAP_DISCARD, &range));
    EXPECT(pread(c, back, 16, 1000) == 16 && !memcmp(back, "\\0\\0\\0\\0\\0\\0\\0\\0" "89abcdef", 16));
    EXPECT(ioctl(r, VMIA_SWAP_DISCARD, &range) == -1 && errno == EBADF);
    EXPECT(pwrite(r, bytes, 16, 0) == -1 && errno == EBADF);
    EXPECT(pread(c, back, 16, -1) == -1 && errno == EINVAL);
    EXPECT(pread(99, back, 16, 0) == -1 && errno == EBADF);
    EXPECT(write(c, bytes, 16) == -1 && errno == EINVAL);
    EXPECT(read(c, back, 16) == -1 && errno == EINVAL);
    EXPECT(lseek(c, 0, SEEK_SET) == -1 && errno == ESPIPE);
    EXPECT(mmap(NULL, 4096, PROT_READ, MAP_PRIVATE, c, 0) == MAP_FAILED && errno == ENODEV);
    EXPECT(mmap(NULL, 4096, PROT_READ | PROT_WRITE, MAP_SHARED, c, 0) == MAP_FAILED && errno == ENODEV);
    EXPECT(!close(b) && !close(c) && !close(r));
    return 0;
}

static void *rules_thread(void *arg) { *(int *)arg = rules(); return NULL; }

int main(int argc, char **argv) {
    if (argc > 1 && !strcmp(argv[1], "none")) {
        printf("NONE:%d\\n", open(VMIA_SWAP_DEVICE, O_RDWR) == -1 && errno == ENOENT);
        return 0;
    }
    swap_fd = open(VMIA_SWAP_DEVICE, O_RDWR | O_CLOEXEC);
    if (swap_fd < 0) { printf("OPEN:%d\\n", errno); return 1; }
    if (argc > 1 && !strcmp(argv[1], "killed")) {
        if (pwrite(swap_fd, "x", 1, 0) != 1) return 1;
        kill(getpid(), SIGKILL);
        return 1;
    }
    int bad = rules(); // on the main thread, and on one with a worker of its own
    pthread_t threads[THREADS];
    if (pthread_create(&threads[0], NULL, rules_thread, &bad) || pthread_join(threads[0], NULL) || bad) return 1;
    size_t before = __builtin_wasm_memory_size(0);
    printf("BEGIN\\n");
    fflush(stdout);
    for (unsigned i = 0; i < THREADS; ++i)
        if (pthread_create(&threads[i], NULL, worker, (void *)(uintptr_t)i)) return 1;
    for (unsigned i = 0; i < THREADS; ++i) {
        void *failed = NULL;
        pthread_join(threads[i], &failed);
        if (failed) { printf("FAILED:%s\\n", (char *)failed); return 1; }
    }
    printf("END grown=%zu\\n", (__builtin_wasm_memory_size(0) - before) * 65536);
    return 0;
}
`);
execFileSync(path.join(sdkDir, 'bin', 'vmia-cc'),
             ['-O2', '-pthread', '-I', path.join(here, '../../runtime'), source, '-o', path.join(root, 'bin/swap')],
             {stdio: 'inherit'});
const pack = path.join(outDir, 'root.pack');
execFileSync('python3', [path.join(here, '../../runtime/tools/pack_rootfs.py'), root, pack], {stdio: 'inherit'});

const wasm = await WebAssembly.compile(fs.readFileSync(wasmPath));
const counters = new Int32Array(new SharedArrayBuffer(32));

async function run(argument, swap) {
  let out = '', err = '', begin = 0, end = 0;
  const vm = await Vmia.load(wasm, {
    swap,
    stdout: bytes => {
      out += Buffer.from(bytes).toString();
      if (!begin && out.includes('BEGIN')) begin = vm.memoryStats().linearBytes;
      if (out.includes('END')) end = vm.memoryStats().linearBytes;
    },
    stderr: bytes => { err += Buffer.from(bytes).toString(); },
  });
  vm.image('root', fs.readFileSync(pack));
  const status = await vm.run(['run', '--root', 'root', '--', '/bin/swap', ...(argument ? [argument] : [])]);
  return {status, out, err, grown: end - begin};
}

const swap = {
  module: pathToFileURL(path.join(here, 'swap_file_backend.mjs')).href,
  config: {directory: swapDir, counters: counters.buffer},
};
const started = performance.now();
const result = await run('', swap);
const seconds = (performance.now() - started) / 1000;
assert.equal(result.status, 0, JSON.stringify(result));
const guestGrown = Number(/END grown=(\d+)/.exec(result.out)[1]);
const swapped = THREADS * BLOCKS * BLOCK;
assert.ok(counters[4] * 1024 >= swapped, `only ${counters[4]} KiB reached the backend`);
assert.ok(guestGrown <= 16 << 20, `the guest's memory grew by ${guestGrown}`);
// Through the kernel's copy of the guest's memory it would be 4 MiB: each thread's buffer.
assert.ok(result.grown <= 1 << 20, `the kernel's memory grew by ${result.grown}`);
assert.ok(counters[3] >= 2, 'no two threads were in the backend at once');
assert.equal(counters[1], 0, 'areas left open');
assert.deepEqual(fs.readdirSync(swapDir), []);

const killed = await run('killed', swap);
assert.equal(killed.status, 137, JSON.stringify(killed));
assert.equal(counters[1], 0, "a killed program's area is left");
assert.deepEqual(fs.readdirSync(swapDir), []);

const none = await run('none', undefined);
assert.equal(none.out, 'NONE:1\n', JSON.stringify(none));

console.log(`PASS native_wasm_swap: ${swapped >> 20} MiB out and back in ${seconds.toFixed(1)} s, guest +${guestGrown >> 10} KiB, ` +
            `kernel +${result.grown >> 10} KiB, ${counters[3]} threads at once`);
process.exit(0);
