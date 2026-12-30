// The kernel's imports for the host's files (core/fs), over synchronous requests to the embedder's
// server: what a worker uses, which cannot call the embedder's JavaScript. `config` is
// {baseUrl, token}; without one, or outside a browser, there are none.
import {refreshed, release} from './shared_memory.mjs';

export function httpHostfsImports(config, memory) {
  if (!config || !config.baseUrl || typeof XMLHttpRequest === 'undefined') {
    return {
      hostfs_available: () => 0,
      hostfs_stat: () => -1,
      hostfs_open: () => -1,
      hostfs_pread: () => -1,
      hostfs_pwrite: () => -1,
      hostfs_ftruncate: () => -1,
      hostfs_unlink: () => -1,
      hostfs_mkdir: () => -1,
      hostfs_readdir: () => -1,
      hostfs_symlink: () => -1,
      hostfs_readlink: () => -1,
      hostfs_rename: () => -1,
      hostfs_chmod: () => -1,
    };
  }
  const baseUrl = String(config.baseUrl).replace(/\/+$/, '');
  const token = config.token ? String(config.token) : '';
  const dec = new TextDecoder();
  const enc = new TextEncoder();
  const readStr = (ptr, len) => {
    const p = ptr >>> 0, n = len >>> 0;
    if (!n) return '';
    // Copy out of SharedArrayBuffer before TextDecoder.decode (V8/JSC reject shared views).
    return dec.decode(new Uint8Array(refreshed(memory).buffer, p, n).slice());
  };
  // One for all of a thread's requests: each keeps its bytes until it is collected, and the collector does not count them.
  const xhr = new XMLHttpRequest();
  const syncReq = (op, queryObj, bodyBytes) => {
    const params = token ? {token, ...queryObj} : queryObj;
    const qs = new URLSearchParams(params).toString();
    xhr.open(bodyBytes ? 'POST' : 'GET', `${baseUrl}/${op}?${qs}`, false);
    xhr.responseType = op === 'pread' ? 'arraybuffer' : '';
    xhr.send(bodyBytes || null);
    return xhr;
  };
  return {
    hostfs_available: () => 1,
    hostfs_stat: (pathPtr, pathLen, sizeOut, isDirOut, mtimeOut) => {
      const x = syncReq('fstat', {path: readStr(pathPtr, pathLen)});
      if (x.status !== 200) return -1;
      const info = JSON.parse(x.responseText);
      const dv = new DataView(refreshed(memory).buffer);
      if (sizeOut) dv.setBigUint64(sizeOut >>> 0, BigInt(info.size || 0), true);
      if (isDirOut) {
        const kind = info.isSymlink ? 2 : (info.isDir ? 1 : 0);
        const mode = info.mode ? (info.mode & 0o7777) : 0;
        dv.setInt32(isDirOut >>> 0, kind | (mode << 8), true);
      }
      if (mtimeOut) dv.setBigInt64(mtimeOut >>> 0, BigInt(info.mtime || 0), true);
      return 0;
    },
    hostfs_open: (pathPtr, pathLen, create, truncate) =>
      syncReq('open', {
        path: readStr(pathPtr, pathLen),
        create: create ? '1' : '0',
        truncate: truncate ? '1' : '0',
      }).status === 200 ? 0 : -1,
    hostfs_pread: (pathPtr, pathLen, offset, dstPtr, len) => {
      const x = syncReq('pread', {
        path: readStr(pathPtr, pathLen),
        offset: String(Number(offset)),
        length: String(len >>> 0),
      });
      if (x.status !== 200) return -1;
      const src = new Uint8Array(x.response);
      const n = Math.min(src.byteLength, len >>> 0);
      if (n > 0) new Uint8Array(refreshed(memory).buffer, dstPtr >>> 0, n).set(src.subarray(0, n));
      release(src.buffer);
      return n;
    },
    hostfs_pwrite: (pathPtr, pathLen, offset, srcPtr, len) => {
      const n = len >>> 0;
      const slice = new Uint8Array(refreshed(memory).buffer, srcPtr >>> 0, n).slice();
      const x = syncReq('pwrite', {
        path: readStr(pathPtr, pathLen),
        offset: String(Number(offset)),
      }, slice);
      release(slice.buffer);
      return x.status === 200 ? n : -1;
    },
    hostfs_ftruncate: (pathPtr, pathLen, size) =>
      syncReq('ftruncate', {path: readStr(pathPtr, pathLen), size: String(Number(size))}).status === 200 ? 0 : -1,
    hostfs_unlink: (pathPtr, pathLen) =>
      syncReq('unlink', {path: readStr(pathPtr, pathLen)}).status === 200 ? 0 : -1,
    hostfs_mkdir: (pathPtr, pathLen) =>
      syncReq('mkdir', {path: readStr(pathPtr, pathLen)}).status === 200 ? 0 : -1,
    hostfs_readdir: (pathPtr, pathLen, dstPtr, cap) => {
      const x = syncReq('readdir', {path: readStr(pathPtr, pathLen)});
      if (x.status !== 200) return -1;
      const entries = (JSON.parse(x.responseText).entries) || [];
      const out = new Uint8Array(refreshed(memory).buffer, dstPtr >>> 0, cap >>> 0);
      let pos = 0;
      for (const e of entries) {
        const nb = enc.encode(String(e.name || ''));
        if (pos + nb.length + 2 > out.length) break;
        out.set(nb, pos);
        pos += nb.length;
        out[pos++] = 0;
        out[pos++] = e.isDir ? 1 : 0;
      }
      return pos;
    },
    hostfs_symlink: (tPtr, tLen, pPtr, pLen) =>
      syncReq('symlink', {target: readStr(tPtr, tLen), path: readStr(pPtr, pLen)}).status === 200 ? 0 : -1,
    hostfs_readlink: (pPtr, pLen, outPtr, cap) => {
      const x = syncReq('readlink', {path: readStr(pPtr, pLen)});
      if (x.status !== 200) return -1;
      const target = JSON.parse(x.responseText).target ?? '';
      const tb = enc.encode(String(target));
      const n = Math.min(tb.length, cap >>> 0);
      if (n > 0) new Uint8Array(refreshed(memory).buffer, outPtr >>> 0, n).set(tb.subarray(0, n));
      return n;
    },
    hostfs_rename: (fPtr, fLen, tPtr, tLen) =>
      syncReq('rename', {from: readStr(fPtr, fLen), to: readStr(tPtr, tLen)}).status === 200 ? 0 : -1,
    hostfs_chmod: (pPtr, pLen, mode) =>
      syncReq('chmod', {path: readStr(pPtr, pLen), mode: String(mode >>> 0)}).status === 200 ? 0 : -1,
  };
}
