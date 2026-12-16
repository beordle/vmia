// End-to-end real upstream package verification for wasm32-vmia-musl:
//   1. Unmodified Lua 5.4.7 (-rdynamic) + dynamic C extension .so (dlopen + cross-.so luaL_error)
//      + coroutines + os.getenv + real TTY Ctrl+C (SIGINT traceback).
//   2. Unmodified SQLite 3.47.2 CLI (-pthread + FTS5 + JSON1 + RTree) on vmia-mt.wasm & vmia.wasm
//      + 4-thread concurrent SQLITE_OPEN_FULLMUTEX insert stress test.
//
// Usage: node tests/wasm/native_wasm_real_pkgs.mjs VMIA_MT_WASM VMIA_ST_WASM MUSL_SDK_DIR WORK_DIR
import fs from 'node:fs';
import path from 'node:path';
import { execFileSync } from 'node:child_process';
import { Vmia } from '../../runtime/embed/js/vmia.mjs';

const [, , vmiaMtPath, vmiaStPath, sdkDir, workDir] = process.argv;
if (!vmiaMtPath || !vmiaStPath || !sdkDir || !workDir) {
  console.error('usage: node tests/wasm/native_wasm_real_pkgs.mjs VMIA_MT_WASM VMIA_ST_WASM MUSL_SDK_DIR WORK_DIR');
  process.exit(2);
}

const repoRoot = path.resolve(path.dirname(new URL(import.meta.url).pathname), '..', '..');
const vmiaCc = path.join(sdkDir, 'bin', 'wasm32-vmia-musl-cc');
const vmiaAr = path.join(sdkDir, 'bin', 'wasm32-vmia-musl-ar');
const vmiaRanlib = path.join(sdkDir, 'bin', 'wasm32-vmia-musl-ranlib');

fs.mkdirSync(workDir, { recursive: true });
const rootDir = path.join(workDir, 'root');
fs.mkdirSync(path.join(rootDir, 'usr', 'bin'), { recursive: true });
fs.mkdirSync(path.join(rootDir, 'usr', 'lib', 'lua', '5.4'), { recursive: true });

// 1. Fetch & build upstream Lua 5.4.7 if not already built in workDir
const luaTar = path.join(workDir, 'lua-5.4.7.tar.gz');
const luaSrc = path.join(workDir, 'lua-5.4.7', 'src');
if (!fs.existsSync(luaTar)) {
  execFileSync('curl', ['-fsSL', '-o', luaTar, 'https://www.lua.org/ftp/lua-5.4.7.tar.gz'], { stdio: 'inherit' });
}
if (!fs.existsSync(path.join(luaSrc, 'lua'))) {
  execFileSync('tar', ['-xzf', luaTar, '-C', workDir], { stdio: 'inherit' });
  execFileSync('make', [
    '-j8', 'posix',
    `CC=${vmiaCc}`,
    `AR=${vmiaAr} rcu`,
    `RANLIB=${vmiaRanlib}`,
    'MYCFLAGS=-O2 -fPIC -DLUA_USE_POSIX -DLUA_USE_DLOPEN',
    'MYLDFLAGS=-rdynamic',
    'MYLIBS=-ldl -lm',
  ], { cwd: luaSrc, stdio: 'inherit' });
}
fs.copyFileSync(path.join(luaSrc, 'lua'), path.join(rootDir, 'usr', 'bin', 'lua'));
fs.chmodSync(path.join(rootDir, 'usr', 'bin', 'lua'), 0o755);

const myExtC = path.join(workDir, 'myext.c');
fs.writeFileSync(myExtC, `
#include <lua.h>
#include <lauxlib.h>
static int ext_mul(lua_State *L) {
    lua_pushinteger(L, luaL_checkinteger(L, 1) * luaL_checkinteger(L, 2));
    return 1;
}
static int ext_boom(lua_State *L) { return luaL_error(L, "EXT_BOOM_42"); }
int luaopen_myext(lua_State *L) {
    static const luaL_Reg funcs[] = { {"mul", ext_mul}, {"boom", ext_boom}, {NULL, NULL} };
    luaL_newlib(L, funcs);
    return 1;
}
`);
execFileSync(vmiaCc, [
  '-O2', '-shared', `-I${luaSrc}`, myExtC,
  '-o', path.join(rootDir, 'usr', 'lib', 'lua', '5.4', 'myext.so'),
], { stdio: 'inherit' });

// 2. Fetch & build upstream SQLite 3.47.2 CLI + 4-thread FULLMUTEX stress binary
const sqZip = path.join(workDir, 'sqlite-amalgamation-3470200.zip');
const sqDir = path.join(workDir, 'sqlite-amalgamation-3470200');
if (!fs.existsSync(sqZip)) {
  execFileSync('curl', ['-fsSL', '-o', sqZip, 'https://www.sqlite.org/2024/sqlite-amalgamation-3470200.zip'], { stdio: 'inherit' });
}
if (!fs.existsSync(path.join(sqDir, 'sqlite3.c'))) {
  execFileSync('unzip', ['-q', '-o', sqZip, '-d', workDir], { stdio: 'inherit' });
}
const sqBin = path.join(rootDir, 'usr', 'bin', 'sqlite3');
if (!fs.existsSync(sqBin)) {
  execFileSync(vmiaCc, [
    '-O2', '-pthread',
    '-DSQLITE_THREADSAFE=1', '-DSQLITE_ENABLE_FTS5', '-DSQLITE_ENABLE_JSON1', '-DSQLITE_ENABLE_RTREE',
    path.join(sqDir, 'shell.c'), path.join(sqDir, 'sqlite3.c'),
    '-lm', '-ldl', '-o', sqBin,
  ], { stdio: 'inherit' });
}
const sqMtC = path.join(workDir, 'sqlite_mt.c');
fs.writeFileSync(sqMtC, `
#include <stdio.h>
#include <stdint.h>
#include <pthread.h>
#include "sqlite3.h"
static sqlite3 *g_db = NULL;
static void *worker(void *arg) {
    int id = (int)(intptr_t)arg;
    char sql[128];
    for (int i = 0; i < 200; ++i) {
        snprintf(sql, sizeof(sql), "INSERT INTO t(tid, v) VALUES(%d, %d);", id, i);
        if (sqlite3_exec(g_db, sql, NULL, NULL, NULL) != SQLITE_OK) return (void *)1;
    }
    return NULL;
}
int main(void) {
    if (sqlite3_open_v2(":memory:", &g_db, SQLITE_OPEN_READWRITE | SQLITE_OPEN_CREATE | SQLITE_OPEN_FULLMUTEX, NULL) != SQLITE_OK) return 1;
    if (sqlite3_exec(g_db, "CREATE TABLE t(id INTEGER PRIMARY KEY AUTOINCREMENT, tid INT, v INT);", NULL, NULL, NULL) != SQLITE_OK) return 2;
    pthread_t th[4];
    for (int i = 0; i < 4; ++i) if (pthread_create(&th[i], NULL, worker, (void *)(intptr_t)(i + 1)) != 0) return 3;
    for (int i = 0; i < 4; ++i) { void *rv = NULL; pthread_join(th[i], &rv); if (rv) return 4; }
    sqlite3_stmt *st = NULL;
    sqlite3_prepare_v2(g_db, "SELECT count(*), sum(v) FROM t;", -1, &st, NULL);
    int cnt = 0, sum = 0;
    if (sqlite3_step(st) == SQLITE_ROW) { cnt = sqlite3_column_int(st, 0); sum = sqlite3_column_int(st, 1); }
    sqlite3_finalize(st);
    sqlite3_close(g_db);
    printf("SQLITE_MT_OK:%d,%d\\n", cnt, sum);
    return (cnt == 800 && sum == 79600) ? 0 : 5;
}
`);
const sqMtBin = path.join(rootDir, 'usr', 'bin', 'sqlite_mt');
if (!fs.existsSync(sqMtBin)) {
  execFileSync(vmiaCc, [
    '-O2', '-pthread', '-DSQLITE_THREADSAFE=1', `-I${sqDir}`,
    sqMtC, path.join(sqDir, 'sqlite3.c'), '-lm', '-ldl', '-o', sqMtBin,
  ], { stdio: 'inherit' });
}

const packPath = path.join(workDir, 'real_pkgs.pack');
execFileSync('python3', [path.join(repoRoot, 'runtime', 'tools', 'pack_rootfs.py'), rootDir, packPath], { stdio: 'inherit' });

const mtWasm = fs.readFileSync(vmiaMtPath);
const stWasm = fs.readFileSync(vmiaStPath);
const pack = fs.readFileSync(packPath);
const dec = new TextDecoder();

async function runGuest(label, wasm, argv, expectStatus, expectSubstr, opts = {}) {
  let out = '', err = '';
  const vm = await Vmia.load(wasm, {
    stdout: b => { out += dec.decode(b, { stream: true }); opts.onOut?.(out, vm); },
    stderr: b => { err += dec.decode(b, { stream: true }); },
  });
  vm.image('root', pack);
  const st = await vm.run(['run', '--root', 'root', ...argv], opts.runOpts);
  if (st !== expectStatus || (expectSubstr && !out.includes(expectSubstr))) {
    console.error(`FAIL ${label} status=${st} (want ${expectStatus}) stdout=${JSON.stringify(out)} stderr=${JSON.stringify(err)}`);
    process.exit(1);
  }
}

// Lua 5.4.7 checks
await runGuest('lua_version', stWasm, ['/usr/bin/lua', '-v'], 0, 'Lua 5.4.7');
await runGuest('lua_sjlj_coro_env_dlopen', stWasm, [
  '-e', 'LUA_TEST_ENV=VMIA_547', '-e', 'LUA_CPATH=/usr/lib/lua/5.4/?.so',
  '/usr/bin/lua', '-e', `
    local ok1, m1 = pcall(function() error("INNER_ERR") end)
    assert(not ok1 and m1:find("INNER_ERR"))
    local co = coroutine.create(function() for i=1,5 do coroutine.yield(i*i) end end)
    local s = 0; for i=1,5 do local _,v = coroutine.resume(co); s = s + v end
    assert(s == 55 and os.getenv("LUA_TEST_ENV") == "VMIA_547")
    local ext = require("myext")
    assert(ext.mul(6, 7) == 42)
    local ok2, m2 = pcall(ext.boom)
    assert(not ok2 and m2:find("EXT_BOOM_42"))
    print("LUA_FULL_OK:" .. s .. "," .. ext.mul(6, 7))
  `,
], 0, 'LUA_FULL_OK:55,42');
{
  let sent = false;
  await runGuest('lua_tty_ctrlc', stWasm, [
    '/usr/bin/lua', '-e', 'io.write("LUA_READY\\n"); io.flush(); io.read("*l")',
  ], 1, 'interrupted!', {
    runOpts: { terminal: { cols: 80, rows: 24 } },
    onOut: (out, vm) => {
      if (!sent && out.includes('LUA_READY')) {
        sent = true;
        setTimeout(() => vm.input(new Uint8Array([0x03])), 30);
      }
    },
  });
}

// SQLite 3.47.2 checks (vmia-mt.wasm + vmia.wasm + 4-thread FULLMUTEX)
await runGuest('sqlite_version_mt', mtWasm, ['/usr/bin/sqlite3', '--version'], 0, '3.47.2');
await runGuest('sqlite_disk_fts5_json_mt', mtWasm, [
  '/usr/bin/sqlite3', '/tmp/test.db', `
    CREATE TABLE items(id INTEGER PRIMARY KEY, name TEXT, payload TEXT);
    WITH RECURSIVE cnt(x) AS (SELECT 1 UNION ALL SELECT x+1 FROM cnt WHERE x < 2000)
    INSERT INTO items(id, name, payload) SELECT x, 'item_' || x, json_object('n', x, 'sq', x*x) FROM cnt;
    CREATE INDEX idx_items_name ON items(name);
    CREATE VIRTUAL TABLE docs USING fts5(title, body);
    INSERT INTO docs VALUES ('vmia', 'native wasm32 musl linux runtime');
    SELECT count(*), sum(json_extract(payload, '$.n')), max(json_extract(payload, '$.sq')) FROM items;
    SELECT title FROM docs WHERE docs MATCH 'wasm32';
    PRAGMA integrity_check;
  `,
], 0, '2000|2001000|4000000\nvmia\nok');
await runGuest('sqlite_st_fallback', stWasm, ['/usr/bin/sqlite3', ':memory:', 'SELECT sqlite_version(), 6*7;'], 0, '3.47.2|42');
await runGuest('sqlite_4thread_fullmutex', mtWasm, ['/usr/bin/sqlite_mt'], 0, 'SQLITE_MT_OK:800,79600');

console.log('wasm: native wasm32 real upstream packages (Lua 5.4.7 + SQLite 3.47.2 CLI + 4-thread FULLMUTEX) ok');
