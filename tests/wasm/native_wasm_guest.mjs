// Automated check for native WASM32 guests (zero WASI) on vmia.wasm (refactor/54-native-wasm-guest.md).
//
// Builds freestanding wasm32 and x86-64 ELF test binaries with zig, packs them into an ELFROOT
// image, and verifies:
//   1. Native WASM32 basic Linux syscalls (getpid, uname, openat, read, write, exit_group);
//   2. Hybrid ELF -> pipe() -> fork() -> execve("/bin/hello.wasm") -> wait4() interop;
//   3. Native WASM32 compiled with -O2 (nested expression operand-stack spill + dynamic async_base):
//      true fork() + pipe2() + blocking read() (KERNEL_PARK) + wait4() with preserved stack locals;
//   4. Custom Section "vmia.meta" (NEEDS_ASYNC=0) 0ms fast-bypass verification.
//
// Usage: node tests/wasm/native_wasm_guest.mjs <vmia.wasm> <zig> <tmp_dir>

import assert from 'node:assert/strict';
import {execFileSync} from 'node:child_process';
import {chmodSync, mkdirSync, readFileSync, rmSync, writeFileSync} from 'node:fs';
import {dirname, join, resolve} from 'node:path';
import {fileURLToPath} from 'node:url';
import {Vmia} from '../../runtime/embed/js/vmia.mjs';

const [, , wasmPath, zigBin, tmpArg] = process.argv;
if (!wasmPath || !zigBin || !tmpArg) {
  console.error('usage: node tests/wasm/native_wasm_guest.mjs <vmia.wasm> <zig> <tmp_dir>');
  process.exit(2);
}

const repo = resolve(dirname(fileURLToPath(import.meta.url)), '../..');
const tmpDir = resolve(tmpArg);
const rootDir = join(tmpDir, 'rootfs');
rmSync(tmpDir, {recursive: true, force: true});
mkdirSync(join(rootDir, 'bin'), {recursive: true});
mkdirSync(join(rootDir, 'etc'), {recursive: true});
writeFileSync(join(rootDir, 'etc', 'hello.txt'), 'vmia-native-wasm-ok\n');

const HELLO_C = `
#include <stdint.h>
#include <stddef.h>
__attribute__((import_module("vmia"), import_name("syscall")))
extern int64_t vmia_syscall(int64_t nr, int64_t a0, int64_t a1, int64_t a2, int64_t a3, int64_t a4, int64_t a5);
enum { NR_OPENAT = 56, NR_CLOSE = 57, NR_READ = 63, NR_WRITE = 64, NR_EXIT_GROUP = 94, NR_UNAME = 160, NR_GETPID = 172, AT_FDCWD = -100 };
static void wstr(const char *s) { size_t n = 0; while (s[n]) ++n; vmia_syscall(NR_WRITE, 1, (int64_t)(uintptr_t)s, (int64_t)n, 0, 0, 0); }
static void wu64(uint64_t v) { char b[24], o[24]; int i = 0; if (!v) b[i++] = '0'; else while (v) { b[i++] = (char)('0' + v % 10); v /= 10; } for (int j = 0; j < i; ++j) o[j] = b[i - 1 - j]; vmia_syscall(NR_WRITE, 1, (int64_t)(uintptr_t)o, i, 0, 0, 0); }
struct uts { char sysname[65], nodename[65], release[65], version[65], machine[65], domainname[65]; };
void _start(void) {
  int64_t pid = vmia_syscall(NR_GETPID, 0, 0, 0, 0, 0, 0);
  struct uts u; for (size_t i = 0; i < sizeof(u); ++i) ((char *)&u)[i] = 0;
  vmia_syscall(NR_UNAME, (int64_t)(uintptr_t)&u, 0, 0, 0, 0, 0);
  int64_t fd = vmia_syscall(NR_OPENAT, AT_FDCWD, (int64_t)(uintptr_t)"/etc/hello.txt", 0, 0, 0, 0);
  char buf[64]; int64_t n = fd >= 0 ? vmia_syscall(NR_READ, fd, (int64_t)(uintptr_t)buf, sizeof(buf) - 1, 0, 0, 0) : 0;
  if (fd >= 0) vmia_syscall(NR_CLOSE, fd, 0, 0, 0, 0, 0);
  if (n < 0) n = 0; buf[n] = 0;
  wstr("pid="); wu64((uint64_t)pid); wstr(" os="); wstr(u.sysname); wstr(" file="); wstr(buf);
  vmia_syscall(NR_EXIT_GROUP, 0, 0, 0, 0, 0, 0);
}
`;

const FORK_C = `
#include <stdint.h>
#include <stddef.h>
__attribute__((import_module("vmia"), import_name("syscall")))
extern int64_t vmia_syscall(int64_t nr, int64_t a0, int64_t a1, int64_t a2, int64_t a3, int64_t a4, int64_t a5);
enum { NR_CLOSE = 57, NR_PIPE2 = 59, NR_READ = 63, NR_WRITE = 64, NR_EXIT_GROUP = 94, NR_GETPID = 172, NR_CLONE = 220, NR_WAIT4 = 260, SIGCHLD = 17 };
__attribute__((noinline)) static uint32_t pure_mix(uint32_t x) { for (int i = 0; i < 1000; ++i) { x ^= x << 13; x ^= x >> 17; x ^= x << 5; } return x; }
static void wstr(int fd, const char *s) { size_t n = 0; while (s[n]) ++n; vmia_syscall(NR_WRITE, fd, (int64_t)(uintptr_t)s, (int64_t)n, 0, 0, 0); }
static void wu64(int fd, uint64_t v) { char b[24], o[24]; int i = 0; if (!v) b[i++] = '0'; else while (v) { b[i++] = (char)('0' + v % 10); v /= 10; } for (int j = 0; j < i; ++j) o[j] = b[i - 1 - j]; vmia_syscall(NR_WRITE, fd, (int64_t)(uintptr_t)o, i, 0, 0, 0); }
__attribute__((noinline)) static int do_fork(int seed) {
  int magic = seed * 100 + 7;
  int fds[2] = {-1, -1};
  if (vmia_syscall(NR_PIPE2, (int64_t)(uintptr_t)fds, 0, 0, 0, 0, 0) < 0) return 1;
  int64_t pid = vmia_syscall(NR_CLONE, SIGCHLD, 0, 0, 0, 0, 0);
  if (pid == 0) {
    vmia_syscall(NR_CLOSE, fds[0], 0, 0, 0, 0, 0);
    int64_t mypid = vmia_syscall(NR_GETPID, 0, 0, 0, 0, 0, 0);
    uint32_t m = pure_mix((uint32_t)magic);
    wstr(fds[1], "child="); wu64(fds[1], (uint64_t)mypid); wstr(fds[1], " magic="); wu64(fds[1], (uint64_t)magic); wstr(fds[1], " mix="); wu64(fds[1], m & 0xffffU);
    vmia_syscall(NR_CLOSE, fds[1], 0, 0, 0, 0, 0);
    vmia_syscall(NR_EXIT_GROUP, 42, 0, 0, 0, 0, 0);
    return 42;
  }
  vmia_syscall(NR_CLOSE, fds[1], 0, 0, 0, 0, 0);
  char buf[128];
  int64_t n = vmia_syscall(NR_READ, fds[0], (int64_t)(uintptr_t)buf, sizeof(buf) - 1, 0, 0, 0);
  vmia_syscall(NR_CLOSE, fds[0], 0, 0, 0, 0, 0);
  if (n < 0) n = 0; buf[n] = 0;
  int wstatus = 0;
  int64_t wp = vmia_syscall(NR_WAIT4, pid, (int64_t)(uintptr_t)&wstatus, 0, 0, 0, 0);
  int cexit = (wstatus >> 8) & 0xff;
  wstr(1, "parent_magic="); wu64(1, (uint64_t)magic); wstr(1, " wait="); wu64(1, (uint64_t)wp); wstr(1, " exit="); wu64(1, (uint64_t)cexit); wstr(1, " ["); wstr(1, buf); wstr(1, "]\\n");
  return (magic == 4207 && cexit == 42 && wp == pid) ? 0 : 2;
}
void _start(void) { vmia_syscall(NR_EXIT_GROUP, do_fork(42), 0, 0, 0, 0, 0); }
`;

const ELF_PARENT_C = `
#include <stdint.h>
#include <stddef.h>
enum { NR_READ = 0, NR_WRITE = 1, NR_CLOSE = 3, NR_PIPE = 22, NR_DUP2 = 33, NR_FORK = 57, NR_EXECVE = 59, NR_WAIT4 = 61, NR_EXIT_GROUP = 231 };
static inline int64_t sys6(int64_t nr, int64_t a0, int64_t a1, int64_t a2, int64_t a3, int64_t a4, int64_t a5) {
  int64_t ret; register int64_t r10 __asm__("r10") = a3, r8 __asm__("r8") = a4, r9 __asm__("r9") = a5;
  __asm__ volatile("syscall" : "=a"(ret) : "a"(nr), "D"(a0), "S"(a1), "d"(a2), "r"(r10), "r"(r8), "r"(r9) : "rcx", "r11", "memory");
  return ret;
}
static void wstr(const char *s) { size_t n = 0; while (s[n]) ++n; sys6(NR_WRITE, 1, (int64_t)(uintptr_t)s, (int64_t)n, 0, 0, 0); }
__attribute__((force_align_arg_pointer)) void _start(void) {
  int fds[2] = {-1, -1}; sys6(NR_PIPE, (int64_t)(uintptr_t)fds, 0, 0, 0, 0, 0);
  int64_t pid = sys6(NR_FORK, 0, 0, 0, 0, 0, 0);
  if (pid == 0) {
    sys6(NR_CLOSE, fds[0], 0, 0, 0, 0, 0); sys6(NR_DUP2, fds[1], 1, 0, 0, 0, 0); sys6(NR_CLOSE, fds[1], 0, 0, 0, 0, 0);
    char *argv[] = {"/bin/hello.wasm", NULL}, *envp[] = {NULL};
    sys6(NR_EXECVE, (int64_t)(uintptr_t)"/bin/hello.wasm", (int64_t)(uintptr_t)argv, (int64_t)(uintptr_t)envp, 0, 0, 0);
    sys6(NR_EXIT_GROUP, 127, 0, 0, 0, 0, 0);
  }
  sys6(NR_CLOSE, fds[1], 0, 0, 0, 0, 0);
  char buf[256]; size_t tot = 0;
  for (;;) { int64_t n = sys6(NR_READ, fds[0], (int64_t)(uintptr_t)(buf + tot), (int64_t)(sizeof(buf) - 1 - tot), 0, 0, 0); if (n <= 0) break; tot += (size_t)n; }
  buf[tot] = 0; sys6(NR_CLOSE, fds[0], 0, 0, 0, 0, 0);
  int ws = 0; sys6(NR_WAIT4, pid, (int64_t)(uintptr_t)&ws, 0, 0, 0, 0);
  wstr("elf_parent:"); wstr(buf);
  sys6(NR_EXIT_GROUP, (ws >> 8) & 0xff, 0, 0, 0, 0, 0);
}
`;

writeFileSync(join(tmpDir, 'hello.c'), HELLO_C);
writeFileSync(join(tmpDir, 'fork.c'), FORK_C);
writeFileSync(join(tmpDir, 'elf_parent.c'), ELF_PARENT_C);

const hasNoStackFirst = execFileSync(zigBin, ['wasm-ld', '--help'], {encoding: 'utf8'}).includes('--no-stack-first');
const ldFlags = ['--no-entry', '--export=_start', '--global-base=65536', ...(hasNoStackFirst ? ['--no-stack-first'] : []), '-z', 'stack-size=65536'];
const compileWasm = (srcPath, outPath, defines = []) => {
  const obj = `${srcPath}.o`;
  execFileSync(zigBin, ['cc', '-target', 'wasm32-freestanding', '-O2', ...defines, '-c', srcPath, '-o', obj]);
  execFileSync(zigBin, ['wasm-ld', ...ldFlags, obj, '-o', outPath]);
};
compileWasm(join(tmpDir, 'hello.c'), join(rootDir, 'bin', 'hello.wasm'));
compileWasm(join(tmpDir, 'fork.c'), join(rootDir, 'bin', 'fork.wasm'));
execFileSync(zigBin, ['cc', '-target', 'x86_64-linux-musl', '-O2', '-fno-builtin', '-nostdlib', '-static', '-Wl,-e,_start',
  join(tmpDir, 'elf_parent.c'), '-o', join(rootDir, 'bin', 'elf_parent.elf')]);

// Build hello_meta.wasm with vmia.meta Custom Section (flags=0 -> NEEDS_ASYNC=0 fast bypass)
{
  const raw = readFileSync(join(rootDir, 'bin', 'hello.wasm'));
  const name = Buffer.from('vmia.meta');
  const hdr = Buffer.alloc(1 + name.length + 12);
  hdr[0] = name.length;
  name.copy(hdr, 1);
  Buffer.from('VMIA').copy(hdr, 1 + name.length);
  hdr.writeUInt32LE(0, 1 + name.length + 4); // flags = 0 (fast bypass)
  hdr.writeUInt32LE(0, 1 + name.length + 8);
  const sec = Buffer.concat([Buffer.from([0, hdr.length]), hdr]);
  writeFileSync(join(rootDir, 'bin', 'hello_meta.wasm'), Buffer.concat([raw, sec]));
}

for (const f of ['hello.wasm', 'hello_meta.wasm', 'fork.wasm', 'elf_parent.elf']) {
  chmodSync(join(rootDir, 'bin', f), 0o755);
}

const packPath = join(tmpDir, 'test.pack');
execFileSync('python3', [join(repo, 'runtime/tools/pack_rootfs.py'), rootDir, packPath]);

const vmiaWasm = readFileSync(wasmPath);
const packBytes = readFileSync(packPath);

async function runGuest(prog) {
  let out = '', err = '';
  let lastStats = null, memory = null;
  const dec = new TextDecoder();
  const vmia = await Vmia.load(vmiaWasm, {
    stdout: b => { out += dec.decode(b, {stream: true}); memory = vmia.programMemory; },
    stderr: b => { err += dec.decode(b, {stream: true}); },
    nativeWasmStats: s => { lastStats = s; },
  });
  vmia.image('root', packBytes);
  const status = await vmia.run(['run', '--root', 'root', prog]);
  return {status, out, err, stats: lastStats, memory, memoryAfter: vmia.programMemory};
}

// 1. Basic native WASM32 Linux syscalls
{
  const r = await runGuest('/bin/hello.wasm');
  assert.equal(r.status, 0, `hello.wasm failed: ${r.err}`);
  assert.equal(r.out, 'pid=1 os=Linux file=vmia-native-wasm-ok\n');
  assert.ok(r.memory.bytes > 0 && r.memory.bytes % 65536 === 0 && r.memory.limit === 2 ** 32, 'a running program has memory');
  assert.deepEqual(r.memoryAfter, {bytes: 0, limit: 0}, 'an ended program has none');
}

// 2. vmia.meta fast bypass (NEEDS_ASYNC=0)
{
  const r = await runGuest('/bin/hello_meta.wasm');
  assert.equal(r.status, 0, `hello_meta.wasm failed: ${r.err}`);
  assert.equal(r.out, 'pid=1 os=Linux file=vmia-native-wasm-ok\n');
  assert.equal(r.stats?.hasMeta, true);
  assert.equal(r.stats?.fastBypass, true);
  assert.equal(r.stats?.rewrittenFuncs, 0);
}

// 3. Hybrid ELF -> pipe -> fork -> execve(/bin/hello.wasm) -> wait4
{
  const r = await runGuest('/bin/elf_parent.elf');
  assert.equal(r.status, 0, `elf_parent.elf failed: ${r.err}`);
  assert.equal(r.out, 'elf_parent:pid=2 os=Linux file=vmia-native-wasm-ok\n');
}

// 4. Native WASM32 -O2 nested expression + true fork() + pipe2() + blocking read() + wait4()
{
  const r = await runGuest('/bin/fork.wasm');
  assert.equal(r.status, 0, `fork.wasm failed: ${r.err} out=${r.out}`);
  assert.match(r.out, /^parent_magic=4207 wait=2 exit=42 \[child=2 magic=4207 mix=\d+\]\n$/);
  assert.ok(r.stats && r.stats.passthroughBytes > 0, 'pure_mix should pass through without AST rewriting');
}

// 5. Portable VMIAWASM snapshot & cross-instance restore (mid-loop pause -> disk -> fresh instance resume)
{
  const COUNTER_C = `
#include <stdint.h>
#include <stddef.h>
__attribute__((import_module("vmia"), import_name("syscall")))
extern int64_t vmia_syscall(int64_t nr, int64_t a0, int64_t a1, int64_t a2, int64_t a3, int64_t a4, int64_t a5);
enum { NR_WRITE = 64, NR_EXIT_GROUP = 94, NR_NANOSLEEP = 101 };
struct ts { int64_t sec, nsec; };
static void sleep_ms(int ms) { struct ts r = {0, (int64_t)ms * 1000000LL}; vmia_syscall(NR_NANOSLEEP, (int64_t)(uintptr_t)&r, 0, 0, 0, 0, 0); }
static void wstr(const char *s) { size_t n = 0; while (s[n]) ++n; vmia_syscall(NR_WRITE, 1, (int64_t)(uintptr_t)s, (int64_t)n, 0, 0, 0); }
static void wu64(uint64_t v) { char b[24], o[24]; int i = 0; if (!v) b[i++] = '0'; else while (v) { b[i++] = (char)('0' + v % 10); v /= 10; } for (int j = 0; j < i; ++j) o[j] = b[i - 1 - j]; vmia_syscall(NR_WRITE, 1, (int64_t)(uintptr_t)o, i, 0, 0, 0); }
__attribute__((noinline)) static uint64_t run_counter(int limit) {
  uint64_t acc = 0x12345678ULL;
  for (int i = 1; i <= limit; ++i) {
    acc = (acc * 1315423911ULL) ^ (uint64_t)(i * 2654435761ULL);
    wstr("tick="); wu64((uint64_t)i); wstr(" acc="); wu64(acc & 0xffffffffULL); wstr("\\n");
    sleep_ms(5);
  }
  return acc;
}
void _start(void) {
  uint64_t f = run_counter(8);
  wstr("DONE="); wu64(f & 0xffffffffULL); wstr("\\n");
  vmia_syscall(NR_EXIT_GROUP, 0, 0, 0, 0, 0, 0);
}
`;
  writeFileSync(join(tmpDir, 'counter.c'), COUNTER_C);
  compileWasm(join(tmpDir, 'counter.c'), join(rootDir, 'bin', 'counter.wasm'));
  chmodSync(join(rootDir, 'bin', 'counter.wasm'), 0o755);
  execFileSync('python3', [join(repo, 'runtime/tools/pack_rootfs.py'), rootDir, packPath]);
  const packWithCounter = readFileSync(packPath);
  const dec = new TextDecoder();

  let refOut = '';
  const refVmia = await Vmia.load(vmiaWasm, {stdout: b => { refOut += dec.decode(b, {stream: true}); }});
  refVmia.image('root', packWithCounter);
  assert.equal(await refVmia.run(['run', '--root', 'root', '/bin/counter.wasm']), 0);

  let outA = '', snapPromise = null;
  const vmiaA = await Vmia.load(vmiaWasm, {
    stdout: b => {
      outA += dec.decode(b, {stream: true});
      if (!snapPromise && outA.includes('tick=4 ')) snapPromise = vmiaA.snapshotNativeWasm({exit: true});
    },
  });
  vmiaA.image('root', packWithCounter);
  assert.equal(await vmiaA.run(['run', '--root', 'root', '/bin/counter.wasm']), 0);
  assert.ok(snapPromise, 'snapshot should trigger during tick=4');
  const snapBytes = await snapPromise;

  let outB = '';
  const vmiaB = await Vmia.load(vmiaWasm, {stdout: b => { outB += dec.decode(b, {stream: true}); }});
  vmiaB.image('root', packWithCounter);
  assert.equal(await vmiaB.restoreNativeWasm(snapBytes, 'root', '/bin/counter.wasm'), 0);
  assert.ok(outA.length > 0 && outB.length > 0, 'both instances must produce part of the output');
  assert.equal(outA + outB, refOut, 'snapshot+restore output must match uninterrupted run bit-for-bit');
}

// 6-8. Native wasm guests are scheduled cooperatively (refactor/54-native-wasm-guest.md section 2.6):
// a system call is where one gives the worker up. Each program forks a child that waits for the
// parent on a blocking read, so the child can only answer once the parent's slice ends.
{
  const COMMON_C = `
#include <stdint.h>
#include <stddef.h>
__attribute__((import_module("vmia"), import_name("syscall")))
extern int64_t vmia_syscall(int64_t nr, int64_t a0, int64_t a1, int64_t a2, int64_t a3, int64_t a4, int64_t a5);
enum { NR_CLOSE = 57, NR_PIPE2 = 59, NR_READ = 63, NR_WRITE = 64, NR_EXIT_GROUP = 94, NR_NANOSLEEP = 101,
       NR_SCHED_YIELD = 124, NR_CLONE = 220, NR_WAIT4 = 260, SIGCHLD = 17, O_NONBLOCK = 04000 };
#define SYS(nr, a, b, c) vmia_syscall(nr, (int64_t)(a), (int64_t)(b), (int64_t)(c), 0, 0, 0)
static void wstr(const char *s) { size_t n = 0; while (s[n]) ++n; SYS(NR_WRITE, 1, (uintptr_t)s, n); }
static void wu64(uint64_t v) { char b[24], o[24]; int i = 0; if (!v) b[i++] = '0'; else while (v) { b[i++] = (char)('0' + v % 10); v /= 10; } for (int j = 0; j < i; ++j) o[j] = b[i - 1 - j]; SYS(NR_WRITE, 1, (uintptr_t)o, i); }
`;
  // The parent spins on a non-blocking read of the child's answer: with sched_yield (6), or with
  // nothing but the read (7), which only the end of its time slice can interrupt.
  const SPIN_C = `${COMMON_C}
#define LIMIT 3000000u
void _start(void) {
  int go[2] = {-1, -1}, answer[2] = {-1, -1};
  SYS(NR_PIPE2, (uintptr_t)go, 0, 0);
  SYS(NR_PIPE2, (uintptr_t)answer, O_NONBLOCK, 0);
  int64_t pid = SYS(NR_CLONE, SIGCHLD, 0, 0);
  if (pid == 0) {
    char c;
    SYS(NR_READ, go[0], (uintptr_t)&c, 1);
    SYS(NR_WRITE, answer[1], (uintptr_t)"a", 1);
    SYS(NR_EXIT_GROUP, 0, 0, 0);
  }
  SYS(NR_WRITE, go[1], (uintptr_t)"g", 1);
  char c = 0;
  int64_t n = -1;
  uint32_t spins = 0;
  for (; spins < LIMIT; ++spins) {
    n = SYS(NR_READ, answer[0], (uintptr_t)&c, 1);
    if (n == 1) break;
    if (YIELD) SYS(NR_SCHED_YIELD, 0, 0, 0);
  }
  int status = 0;
  SYS(NR_WAIT4, pid, (uintptr_t)&status, 0);
  if (n == 1) { wstr("answer spins="); wu64(spins); wstr("\\n"); } else wstr("starved\\n");
  SYS(NR_EXIT_GROUP, n == 1 ? 0 : 1, 0, 0);
}
`;
  // A blocking read reached through a function pointer (call_indirect) parks while a value lives in
  // its caller: the call's way back must keep it (8).
  const INDIRECT_C = `${COMMON_C}
typedef int64_t (*Reader)(int fd, char *buf, int64_t size);
__attribute__((noinline)) static int64_t read_fd(int fd, char *buf, int64_t size) { return SYS(NR_READ, fd, (uintptr_t)buf, size); }
Reader volatile reader = read_fd;
__attribute__((noinline)) static void through_pointer(int fd, uint64_t seed) {
  uint64_t kept = seed * 0x9e3779b97f4a7c15ULL;
  char buf[16];
  int64_t n = reader(fd, buf, sizeof(buf) - 1);
  if (n < 0) n = 0;
  buf[n] = 0;
  wstr("n="); wu64((uint64_t)n); wstr(" buf="); wstr(buf);
  wstr(" kept="); wu64(kept == seed * 0x9e3779b97f4a7c15ULL); wstr("\\n");
}
void _start(void) {
  int fds[2] = {-1, -1};
  SYS(NR_PIPE2, (uintptr_t)fds, 0, 0);
  int64_t pid = SYS(NR_CLONE, SIGCHLD, 0, 0);
  if (pid == 0) {
    struct { int64_t sec, nsec; } wait = {0, 10000000};
    SYS(NR_NANOSLEEP, (uintptr_t)&wait, 0, 0);
    SYS(NR_WRITE, fds[1], (uintptr_t)"hi", 2);
    SYS(NR_EXIT_GROUP, 0, 0, 0);
  }
  SYS(NR_CLOSE, fds[1], 0, 0);
  through_pointer(fds[0], (uint64_t)pid + 3);
  int status = 0;
  SYS(NR_WAIT4, pid, (uintptr_t)&status, 0);
  SYS(NR_EXIT_GROUP, 0, 0, 0);
}
`;
  const programs = {'spin_yield.wasm': [SPIN_C, '-DYIELD=1'], 'spin_read.wasm': [SPIN_C, '-DYIELD=0'],
                    'indirect.wasm': [INDIRECT_C, null]};
  for (const [name, [source, define]] of Object.entries(programs)) {
    const c = join(tmpDir, name.replace('.wasm', '.c'));
    writeFileSync(c, source);
    compileWasm(c, join(rootDir, 'bin', name), define ? [define] : []);
    chmodSync(join(rootDir, 'bin', name), 0o755);
  }
  execFileSync('python3', [join(repo, 'runtime/tools/pack_rootfs.py'), rootDir, packPath]);
  const pack = readFileSync(packPath);
  const run = async prog => {
    let out = '', err = '';
    const dec = new TextDecoder();
    const vmia = await Vmia.load(vmiaWasm, {
      stdout: b => { out += dec.decode(b, {stream: true}); },
      stderr: b => { err += dec.decode(b, {stream: true}); },
    });
    vmia.image('root', pack);
    const status = await vmia.run(['run', '--root', 'root', prog]);
    return {status, out, err};
  };

  // 6. sched_yield gives the rest of the slice up at once: the child answers within a spin or two.
  {
    const r = await run('/bin/spin_yield.wasm');
    assert.equal(r.status, 0, `spin_yield.wasm: ${r.out}${r.err}`);
    const spins = Number(/^answer spins=(\d+)\n$/.exec(r.out)?.[1]);
    assert.ok(spins <= 2, `sched_yield should let the child run at once, took ${spins} spins`);
  }
  // 7. Any system call gives the worker up once the slice's time is over.
  {
    const r = await run('/bin/spin_read.wasm');
    assert.equal(r.status, 0, `spin_read.wasm: ${r.out}${r.err}`);
    assert.match(r.out, /^answer spins=\d+\n$/);
  }
  // 8. A park through a function pointer keeps its caller's state.
  {
    const r = await run('/bin/indirect.wasm');
    assert.equal(r.status, 0, `indirect.wasm: ${r.out}${r.err}`);
    assert.equal(r.out, 'n=2 buf=hi kept=1\n');
  }
}

console.log('wasm: native wasm32 guest (syscalls, vmia.meta bypass, ELF+WASM execve, -O2 fork+pipe+wait4, snapshot+restore, cooperative yield, indirect park) ok');
