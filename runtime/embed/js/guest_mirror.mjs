// The bytes a system call of a native wasm32 guest reads and writes, between the guest's own linear
// memory and the kernel's mirror of it (WasmSpace's chunks). The kernel only sees the mirror, so
// what a call takes is copied in before it and what it gives is copied out after. Every thread of a
// guest copies this way, the one that runs the kernel (vmia.mjs) and the others
// (native_wasm_mt_worker.mjs): a call missing here reads whatever the mirror had.

import {refreshed} from './shared_memory.mjs';

const MAX_VECTORS = 1024; // Linux's UIO_MAXIOV

// `exports` and `kernelMemory` are the kernel's instance on this thread and its memory.
export function guestMirror(exports, kernelMemory, proc, guestMemory) {
  return {exports, kernelMemory, proc, guestMemory, mappedBytes: 0, sharedMaps: []};
}

// Around a system call of the guest, from before its bytes are copied in until after its results are
// copied out, also while it is parked: between calls the kernel lets go of what the mirror took.
export function mirrorEnter(mirror) { mirror.exports.vmia_native_wasm_mirror_enter(mirror.proc); }
export function mirrorLeave(mirror) { mirror.exports.vmia_native_wasm_mirror_leave(mirror.proc); }

// Tells the kernel of memory the guest grew since, on whichever thread: before a call that may write
// to it. The mirror of a page takes no memory until a call touches it.
export function mirrorGrowth(mirror) {
  const bytes = mirror.guestMemory.buffer.byteLength;
  if (bytes <= mirror.mappedBytes) return;
  mirror.exports.vmia_native_wasm_map(mirror.proc, bytes);
  mirror.mappedBytes = bytes;
}

// O(len) targeted byte-range sync between guest linear memory and VMIA WasmSpace chunks.
export function mirrorRange(mirror, addr, len, toKernel) {
  let a = Number(addr) >>> 0;
  let rem = Number(len) >>> 0;
  if (!rem) return;
  const guestBuf = new Uint8Array(mirror.guestMemory.buffer);
  if (a >= guestBuf.byteLength) return;
  if (a + rem > guestBuf.byteLength) rem = guestBuf.byteLength - a;
  while (rem > 0) {
    const offInChunk = a & 0xffff;
    const take = Math.min(rem, 65536 - offInChunk);
    const hostPtr = mirror.exports.vmia_native_wasm_chunk(mirror.proc, a >>> 16) >>> 0; // 0 for chunk 0
    if (hostPtr) {
      const kernelBuf = new Uint8Array(refreshed(mirror.kernelMemory, hostPtr + offInChunk + take).buffer);
      if (toKernel) kernelBuf.set(guestBuf.subarray(a, a + take), hostPtr + offInChunk);
      else guestBuf.set(kernelBuf.subarray(hostPtr + offInChunk, hostPtr + offInChunk + take), a);
    }
    a += take;
    rem -= take;
  }
}

function mirrorString(mirror, addr, limit = 4096) {
  const a = Number(addr) >>> 0;
  const guestBuf = new Uint8Array(mirror.guestMemory.buffer);
  if (a === 0 || a >= guestBuf.byteLength) return;
  const max = Math.min(limit, guestBuf.byteLength - a);
  let len = 0;
  while (len < max && guestBuf[a + len] !== 0) ++len;
  mirrorRange(mirror, a, Math.min(len + 1, max), true);
}

// Targeted per-syscall memory sync (Linux aarch64/asm-generic syscall numbers).
// Returns true if handled with exact range sync, false for a call it does not know.
export function mirrorSyscall(mirror, nr, a0, a1, a2, a3, a4, a5, toKernel, retVal = 0n) {
  const n = Number(nr);
  const guest = mirror.guestMemory.buffer;
  switch (n) {
    // Pure scalar syscalls: 0 bytes synced even if guest heap is 500 MB!
    case 19: case 20: case 23: case 24: case 32: case 46: case 47: case 55: case 57: case 62:
    case 81: case 82: case 83: case 93: case 94: case 124: case 129: case 130: case 131:
    case 166: case 172: case 173: case 174: case 175: case 176: case 177: case 178:
    case 198: case 201: case 210: case 215: case 226: case 233:
      return true;
    case 222: { // mmap (device MAP_SHARED | MAP_FIXED mappings such as /dev/dri/renderD128)
      const len = Number(a1) >>> 0;
      const flags = Number(a3) >>> 0;
      const fd = Number(a4) | 0;
      if (toKernel) {
        const addr = Number(a0) >>> 0;
        if (addr && len > 0 && (flags & 0x10)) {
          // Advance native_wasm_mem_bytes before kernel mm_map installs the device mapping.
          mirror.exports.vmia_native_wasm_chunk(mirror.proc, ((addr + len - 1) >>> 16));
        }
      } else if (retVal >= 0n && (flags & 1) && fd >= 0 && len > 0) {
        const addr = Number(retVal) >>> 0;
        mirror.sharedMaps = mirror.sharedMaps.filter((m) => !(m.addr === addr && m.len === len));
        mirror.sharedMaps.push({ fd, addr, len });
        mirrorRange(mirror, addr, len, false);
      }
      return true;
    }
    case 25: { // fcntl (pointer args for F_GETLK/F_SETLK/F_SETLKW/F_OFD_* and F_GETOWN_EX/F_SETOWN_EX)
      const cmd = Number(a1) | 0;
      if (cmd === 5 || cmd === 6 || cmd === 7 || cmd === 36 || cmd === 37 || cmd === 38) {
        if (a2) mirrorRange(mirror, a2, 32, toKernel);
      } else if (cmd === 15 || cmd === 16) {
        if (a2) mirrorRange(mirror, a2, 8, toKernel);
      }
      return true;
    }
    case 21: // epoll_ctl (struct epoll_event = 16 bytes on aarch64/wasm32)
      if (toKernel && a3) mirrorRange(mirror, a3, 16, true);
      return true;
    case 22: // epoll_pwait
      if (toKernel && a4) mirrorRange(mirror, a4, 8, true);
      if (!toKernel && retVal > 0n && a1) {
        mirrorRange(mirror, a1, Number(retVal) * 16, false);
      }
      return true;
    case 29: { // ioctl (Linux _IOC_SIZE(req) + legacy TTY/socket ioctls + DRM virtgpu nested pointers)
      const req = Number(a1) >>> 0;
      let size = (req >>> 16) & 0x3fff;
      if (size === 0) {
        if (req === 0x5401 || req === 0x5402 || req === 0x5403 || req === 0x5404) size = 60; // TCGETS/TCSETS*
        else if (req === 0x5413 || req === 0x5414) size = 8; // TIOCGWINSZ/TIOCSWINSZ
        else if (req === 0x541b || req === 0x5421 || req === 0x540f || req === 0x5410) size = 4; // FIONREAD/FIONBIO/TIOCGPGRP/TIOCSPGRP
        else if (a2) return false; // unlisted legacy ioctl with pointer arg: fall back to full sync
      }
      if (a2 && size > 0) mirrorRange(mirror, a2, size, toKernel);
      if (a2 && ((req >>> 8) & 0xff) === 0x64) {
        const drmNr = req & 0xff;
        const base = Number(a2) >>> 0;
        const dv = new DataView(guest);
        const blen = guest.byteLength;
        if (toKernel) {
          if (drmNr === 0x4b && base + 16 <= blen) { // VIRTGPU_CONTEXT_INIT
            const numParams = dv.getUint32(base, true);
            const ptr = Number(dv.getBigUint64(base + 8, true)) >>> 0;
            if (ptr && numParams > 0) mirrorRange(mirror, ptr, numParams * 16, true);
          } else if (drmNr === 0x42 && base + 32 <= blen) { // VIRTGPU_EXECBUFFER
            const cmdSize = dv.getUint32(base + 4, true);
            const cmdPtr = Number(dv.getBigUint64(base + 8, true)) >>> 0;
            const boPtr = Number(dv.getBigUint64(base + 16, true)) >>> 0;
            const numBo = dv.getUint32(base + 24, true);
            if (cmdPtr && cmdSize > 0) mirrorRange(mirror, cmdPtr, cmdSize, true);
            if (boPtr && numBo > 0) mirrorRange(mirror, boPtr, numBo * 4, true);
          } else if (drmNr === 0x4a && base + 40 <= blen) { // VIRTGPU_RESOURCE_CREATE_BLOB
            const cmdSize = dv.getUint32(base + 28, true);
            const cmdPtr = Number(dv.getBigUint64(base + 32, true)) >>> 0;
            if (cmdPtr && cmdSize > 0) mirrorRange(mirror, cmdPtr, cmdSize, true);
          }
        } else if (drmNr === 0x48 && retVal === 0n) { // VIRTGPU_WAIT: pull host-written DRM reply blobs
          const fd = Number(a0) | 0;
          for (const m of mirror.sharedMaps) {
            if (m.fd === fd) mirrorRange(mirror, m.addr, m.len, false);
          }
        }
      }
      return true;
    }
    case 73: { // ppoll
      const nfds = Number(a1) >>> 0;
      if (a0 && nfds > 0) mirrorRange(mirror, a0, nfds * 8, toKernel);
      if (a2) mirrorRange(mirror, a2, 16, toKernel);
      if (toKernel && a3) mirrorRange(mirror, a3, 8, true);
      return true;
    }
    case 199: // socketpair
      if (!toKernel && retVal === 0n && a3) mirrorRange(mirror, a3, 8, false);
      return true;
    case 200: // bind
    case 203: // connect
      if (toKernel && a1 && a2 > 0n) mirrorRange(mirror, a1, a2, true);
      return true;
    case 202: case 204: case 205: { // accept / getsockname / getpeername
      if (toKernel) {
        if (a2) mirrorRange(mirror, a2, 4, true);
      } else if (retVal >= 0n && a2) {
        const lenAddr = Number(a2) >>> 0;
        const dv = new DataView(guest);
        const hasLen = lenAddr + 4 <= guest.byteLength;
        const inLen = hasLen ? dv.getUint32(lenAddr, true) : 0;
        mirrorRange(mirror, a2, 4, false);
        if (a1 && hasLen) {
          const outLen = dv.getUint32(lenAddr, true);
          const take = Math.min(inLen, outLen);
          if (take > 0) mirrorRange(mirror, a1, take, false);
        }
      }
      return true;
    }
    case 206: // sendto
      if (toKernel) {
        if (a1 && a2 > 0n) mirrorRange(mirror, a1, a2, true);
        if (a4 && a5 > 0n) mirrorRange(mirror, a4, a5, true);
      }
      return true;
    case 207: { // recvfrom
      if (toKernel) {
        if (a5) mirrorRange(mirror, a5, 4, true);
      } else if (retVal >= 0n) {
        const payTake = a2 <= 0n ? 0n : (retVal > a2 ? a2 : retVal);
        if (a1 && payTake > 0n) mirrorRange(mirror, a1, payTake, false);
        if (a5) {
          const lenAddr = Number(a5) >>> 0;
          const dv = new DataView(guest);
          const hasLen = lenAddr + 4 <= guest.byteLength;
          const inLen = hasLen ? dv.getUint32(lenAddr, true) : 0;
          mirrorRange(mirror, a5, 4, false);
          if (a4 && hasLen) {
            const outLen = dv.getUint32(lenAddr, true);
            const take = Math.min(inLen, outLen);
            if (take > 0) mirrorRange(mirror, a4, take, false);
          }
        }
      }
      return true;
    }
    case 208: // setsockopt
      if (toKernel && a3 && a4 > 0n) mirrorRange(mirror, a3, a4, true);
      return true;
    case 209: { // getsockopt
      if (toKernel) {
        if (a4) mirrorRange(mirror, a4, 4, true);
      } else if (retVal === 0n && a4) {
        const lenAddr = Number(a4) >>> 0;
        const dv = new DataView(guest);
        const hasLen = lenAddr + 4 <= guest.byteLength;
        const inLen = hasLen ? dv.getUint32(lenAddr, true) : 0;
        mirrorRange(mirror, a4, 4, false);
        if (a3 && hasLen) {
          const outLen = dv.getUint32(lenAddr, true);
          const take = Math.min(inLen, outLen);
          if (take > 0) mirrorRange(mirror, a3, take, false);
        }
      }
      return true;
    }
    case 211: case 212: { // sendmsg / recvmsg (Linux 64-bit msghdr = 56 bytes, iovec = 16 bytes)
      const mhAddr = Number(a1) >>> 0;
      if (!mhAddr) return true;
      const dv = new DataView(guest);
      if (mhAddr + 56 > guest.byteLength) return false;
      const namePtr = Number(dv.getBigUint64(mhAddr + 0, true)) >>> 0;
      const nameLen = dv.getUint32(mhAddr + 8, true);
      const iovPtr = Number(dv.getBigUint64(mhAddr + 16, true)) >>> 0;
      const iovLenBig = dv.getBigUint64(mhAddr + 24, true);
      if (iovPtr && iovLenBig > MAX_VECTORS) return true; // EMSGSIZE
      const iovLen = Number(iovLenBig) >>> 0;
      if (iovPtr && iovLen > 0 && iovPtr + iovLen * 16 > guest.byteLength) return false;
      const ctrlPtr = Number(dv.getBigUint64(mhAddr + 32, true)) >>> 0;
      const ctrlLen = Number(dv.getBigUint64(mhAddr + 40, true)) >>> 0;
      if (toKernel) {
        mirrorRange(mirror, mhAddr, 56, true);
        if (namePtr && nameLen) mirrorRange(mirror, namePtr, nameLen, true);
        if (iovPtr && iovLen > 0) {
          mirrorRange(mirror, iovPtr, iovLen * 16, true);
          if (n === 211) {
            for (let i = 0; i < iovLen; ++i) {
              const base = Number(dv.getBigUint64(iovPtr + i * 16, true)) >>> 0;
              const len = Number(dv.getBigUint64(iovPtr + i * 16 + 8, true)) >>> 0;
              if (base && len) mirrorRange(mirror, base, len, true);
            }
          }
        }
        if (n === 211 && ctrlPtr && ctrlLen) mirrorRange(mirror, ctrlPtr, ctrlLen, true);
      } else if (n === 212 && retVal >= 0n) {
        mirrorRange(mirror, mhAddr, 56, false);
        const outNameLen = dv.getUint32(mhAddr + 8, true);
        const syncNameLen = Math.min(nameLen, outNameLen);
        if (namePtr && syncNameLen) mirrorRange(mirror, namePtr, syncNameLen, false);
        const outCtrlLen = Number(dv.getBigUint64(mhAddr + 40, true)) >>> 0;
        const syncCtrlLen = Math.min(ctrlLen, outCtrlLen);
        if (ctrlPtr && syncCtrlLen) mirrorRange(mirror, ctrlPtr, syncCtrlLen, false);
        let rem = Number(retVal) >>> 0;
        if (iovPtr && iovLen > 0) {
          for (let i = 0; i < iovLen && rem > 0; ++i) {
            const base = Number(dv.getBigUint64(iovPtr + i * 16, true)) >>> 0;
            const len = Number(dv.getBigUint64(iovPtr + i * 16 + 8, true)) >>> 0;
            const take = Math.min(rem, len);
            if (base && take) mirrorRange(mirror, base, take, false);
            rem -= take;
          }
        }
      }
      return true;
    }
    case 279: // memfd_create
      if (toKernel) mirrorString(mirror, a0);
      return true;
    case 64: case 68: // write / pwrite64
      if (toKernel) mirrorRange(mirror, a1, a2, true);
      return true;
    case 63: case 67: // read / pread64
      if (!toKernel && retVal > 0n) mirrorRange(mirror, a1, retVal, false);
      return true;
    case 65: case 66: case 69: case 70: { // readv / writev / preadv / pwritev (16-byte iovec64)
      const iovPtr = Number(a1) >>> 0;
      const iovCnt = Number(a2) | 0;
      if (!iovPtr || iovCnt <= 0) return true;
      if (iovCnt > MAX_VECTORS) return true; // EINVAL
      if (iovPtr + iovCnt * 16 > guest.byteLength) return false;
      const dv = new DataView(guest);
      const isWrite = (n === 66 || n === 70);
      if (toKernel) {
        mirrorRange(mirror, iovPtr, iovCnt * 16, true);
        if (isWrite) {
          for (let i = 0; i < iovCnt; ++i) {
            const base = Number(dv.getBigUint64(iovPtr + i * 16, true)) >>> 0;
            const len = Number(dv.getBigUint64(iovPtr + i * 16 + 8, true)) >>> 0;
            if (base && len) mirrorRange(mirror, base, len, true);
          }
        }
      } else if (!isWrite && retVal > 0n) {
        let rem = Number(retVal) >>> 0;
        for (let i = 0; i < iovCnt && rem > 0; ++i) {
          const base = Number(dv.getBigUint64(iovPtr + i * 16, true)) >>> 0;
          const len = Number(dv.getBigUint64(iovPtr + i * 16 + 8, true)) >>> 0;
          const take = Math.min(rem, len);
          if (base && take) mirrorRange(mirror, base, take, false);
          rem -= take;
        }
      }
      return true;
    }
    case 71: // sendfile(out_fd, in_fd, offset_ptr, count)
      if (a2) {
        if (toKernel || retVal >= 0n) mirrorRange(mirror, a2, 8, toKernel);
      }
      return true;
    case 291: // statx(dirfd, pathname, flags, mask, statxbuf)
      if (toKernel) mirrorString(mirror, a1);
      else if (retVal === 0n && a4) mirrorRange(mirror, a4, 256, false);
      return true;
    case 278: // getrandom(buf, buflen, flags)
      if (!toKernel && retVal > 0n && a0) mirrorRange(mirror, a0, retVal, false);
      return true;
    case 88: // utimensat(dirfd, pathname, times, flags)
      if (toKernel) {
        if (a1) mirrorString(mirror, a1);
        if (a2) mirrorRange(mirror, a2, 32, true);
      }
      return true;
    case 43: // statfs(path, buf)
      if (toKernel) mirrorString(mirror, a0);
      else if (retVal === 0n && a1) mirrorRange(mirror, a1, 120, false);
      return true;
    case 44: // fstatfs(fd, buf)
      if (!toKernel && retVal === 0n && a1) mirrorRange(mirror, a1, 120, false);
      return true;
    case 96: // set_tid_address
      if (toKernel && a0) mirrorRange(mirror, a0, 4, true);
      return true;
    case 98: { // futex
      const fop = Number(a1) & 0x7f;
      if (toKernel) {
        if (a0) mirrorRange(mirror, a0, 4, true);
        if ((fop === 0 || fop === 9 || fop === 6 || fop === 11) && a3) {
          mirrorRange(mirror, a3, 16, true);
        }
        if ((fop === 3 || fop === 4 || fop === 5 || fop === 11 || fop === 12) && a4) {
          mirrorRange(mirror, a4, 4, true);
        }
      } else {
        if ((fop === 6 || fop === 7 || fop === 8 || fop === 11 || fop === 12) && a0) {
          mirrorRange(mirror, a0, 4, false);
        }
        if (fop === 5 && a4) {
          mirrorRange(mirror, a4, 4, false);
        }
      }
      return true;
    }
    case 165: // getrusage
      if (!toKernel && retVal === 0n && a1) mirrorRange(mirror, a1, 144, false);
      return true;
    case 169: // gettimeofday
      if (!toKernel && retVal === 0n) {
        if (a0) mirrorRange(mirror, a0, 16, false);
        if (a1) mirrorRange(mirror, a1, 8, false);
      }
      return true;
    case 179: // sysinfo
      if (!toKernel && retVal === 0n && a0) mirrorRange(mirror, a0, 112, false);
      return true;
    case 123: // sched_getaffinity(pid, cpusetsize, mask)
      if (!toKernel && retVal > 0n && a2) mirrorRange(mirror, a2, retVal, false);
      return true;
    case 148: case 150: // getresuid / getresgid
      if (!toKernel && retVal === 0n) {
        if (a0) mirrorRange(mirror, a0, 4, false);
        if (a1) mirrorRange(mirror, a1, 4, false);
        if (a2) mirrorRange(mirror, a2, 4, false);
      }
      return true;
    case 167: { // prctl
      const opt = Number(a0) | 0;
      if (opt === 15 && toKernel && a1) mirrorRange(mirror, a1, 16, true); // PR_SET_NAME
      else if (opt === 16 && !toKernel && retVal === 0n && a1) mirrorRange(mirror, a1, 16, false); // PR_GET_NAME
      return true;
    }
    case 261: // prlimit64
      if (toKernel && a2) mirrorRange(mirror, a2, 16, true);
      if (!toKernel && retVal === 0n && a3) mirrorRange(mirror, a3, 16, false);
      return true;
    case 34: case 35: case 48: case 53: case 54: // mkdirat / unlinkat / faccessat / fchmodat / fchownat
      if (toKernel) mirrorString(mirror, a1);
      return true;
    case 36: // symlinkat(target, newdirfd, linkpath)
      if (toKernel) {
        mirrorString(mirror, a0);
        mirrorString(mirror, a2);
      }
      return true;
    case 37: // linkat(olddirfd, oldpath, newdirfd, newpath, flags)
    case 38: // renameat
    case 276: // renameat2
      if (toKernel) {
        mirrorString(mirror, a1);
        mirrorString(mirror, a3);
      }
      return true;
    case 78: // readlinkat(dirfd, pathname, buf, bufsiz)
      if (toKernel) mirrorString(mirror, a1);
      else if (retVal > 0n && a2) mirrorRange(mirror, a2, retVal, false);
      return true;
    case 49: // chdir
      if (toKernel) mirrorString(mirror, a0);
      return true;
    case 56: // openat
      if (toKernel) mirrorString(mirror, a1);
      return true;
    case 59: // pipe2
      if (!toKernel && retVal === 0n) mirrorRange(mirror, a0, 8, false);
      return true;
    case 61: // getdents64
      if (!toKernel && retVal > 0n) mirrorRange(mirror, a1, retVal, false);
      return true;
    case 17: // getcwd
      if (!toKernel && retVal > 0n) mirrorRange(mirror, a0, retVal, false);
      return true;
    case 79: // newfstatat
      if (toKernel) mirrorString(mirror, a1);
      else if (retVal === 0n) mirrorRange(mirror, a2, 128, false);
      return true;
    case 80: // fstat
      if (!toKernel && retVal === 0n) mirrorRange(mirror, a1, 128, false);
      return true;
    case 101: // nanosleep
      if (toKernel) mirrorRange(mirror, a0, 16, true);
      else if (retVal === -4n && a1) mirrorRange(mirror, a1, 16, false);
      return true;
    case 115: // clock_nanosleep
      if (toKernel && a2) mirrorRange(mirror, a2, 16, true);
      else if (retVal === -4n && a3) mirrorRange(mirror, a3, 16, false);
      return true;
    case 133: // rt_sigsuspend
      if (toKernel && a0) mirrorRange(mirror, a0, 8, true);
      return true;
    case 137: // rt_sigtimedwait(set, info, timeout, sigsetsize)
      if (toKernel) {
        if (a0) mirrorRange(mirror, a0, 8, true);
        if (a2) mirrorRange(mirror, a2, 16, true);
      } else if (retVal > 0n && a1) {
        mirrorRange(mirror, a1, 128, false);
      }
      return true;
    case 113: case 114: // clock_gettime / clock_getres
      if (!toKernel && retVal === 0n && a1) mirrorRange(mirror, a1, 16, false);
      return true;
    case 160: // uname
      if (!toKernel && retVal === 0n) mirrorRange(mirror, a0, 390, false);
      return true;
    case 220: // clone (fork: no user pointer args unless tid ptrs set)
      if (a2) mirrorRange(mirror, a2, 4, toKernel);
      if (a4) mirrorRange(mirror, a4, 4, toKernel);
      return true;
    case 134: // rt_sigaction(sig, act64, oldact64, sigsetsize)
      if (toKernel && a1) mirrorRange(mirror, a1, 32, true);
      if (!toKernel && retVal === 0n && a2) mirrorRange(mirror, a2, 32, false);
      return true;
    case 135: // rt_sigprocmask(how, set, oldset, sigsetsize)
      if (toKernel && a1) mirrorRange(mirror, a1, 8, true);
      if (!toKernel && retVal === 0n && a2) mirrorRange(mirror, a2, 8, false);
      return true;
    case 123: // sched_getaffinity(pid, cpusetsize, mask)
      if (!toKernel && retVal > 0n && a2) {
        mirrorRange(mirror, a2, retVal, false);
      }
      return true;
    case 221: { // execve(path, argv64, envp64)
      if (toKernel) {
        mirrorString(mirror, a0);
        const syncStrVec64 = vecAddr => {
          const base = Number(vecAddr) >>> 0;
          if (!base) return;
          const dv = new DataView(guest);
          const maxLen = guest.byteLength;
          let count = 0;
          while (count < 4096 && base + (count + 1) * 8 <= maxLen) {
            const ptr = Number(dv.getBigUint64(base + count * 8, true)) >>> 0;
            count++;
            if (ptr === 0) break;
            mirrorString(mirror, ptr, 131072);
          }
          if (count > 0) mirrorRange(mirror, base, count * 8, true);
        };
        syncStrVec64(a1);
        syncStrVec64(a2);
      }
      return true;
    }
    case 260: // wait4
      if (!toKernel && retVal > 0n) {
        if (a1) mirrorRange(mirror, a1, 4, false);
        if (a3) mirrorRange(mirror, a3, 144, false);
      }
      return true;
    default:
      return false;
  }
}
