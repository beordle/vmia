// The futex of a guest whose threads run in workers of their own: they wait in Atomics.wait on the
// guest's memory, where the kernel (core/event/futex.c) sees no waiter. So every operation that wakes
// or moves those waiters is answered here; one sent on to the kernel would find nobody, and the
// waiter it was for would sleep for good (musl's pthread_cond_broadcast hands each woken waiter's
// successor to the mutex with FUTEX_REQUEUE). Atomics cannot move a waiter to another word: a
// requeued waiter is woken instead, the spurious wakeup every futex waiter allows for. The
// priority-inheritance operations, whose state is the kernel's, still go to it (null).
//
// Nor does the kernel wake one when another thread ends the program: `ended` tells, and the wait is 'ended'.
import {refreshed} from './shared_memory.mjs';

export function handleSharedFutex(guestMemory, a0, a1, a2, a3, a4 = 0n, a5 = 0n, stw = null, ended = null) {
  const addr = Number(a0) >>> 0;
  if ((addr & 3) !== 0 || addr + 4 > refreshed(guestMemory, addr + 4).buffer.byteLength) return -14n; // -EFAULT
  const op = Number(a1) | 0;
  const cmd = op & 0x7f;
  let i32 = new Int32Array(guestMemory.buffer);
  const secondWord = () => {
    const addr2 = Number(a4) >>> 0;
    return (addr2 & 3) !== 0 || addr2 + 4 > refreshed(guestMemory, addr2 + 4).buffer.byteLength ? -1 : addr2 >>> 2;
  };
  if (cmd === 0 /* FUTEX_WAIT */ || cmd === 9 /* FUTEX_WAIT_BITSET */) {
    let timeoutMs = Infinity;
    if (a3 !== 0n) {
      const tsAddr = Number(a3) >>> 0;
      if (tsAddr + 16 > refreshed(guestMemory, tsAddr + 16).buffer.byteLength) return -14n;
      const dv = new DataView(guestMemory.buffer);
      const sec = Number(dv.getBigInt64(tsAddr, true));
      const nsec = Number(dv.getBigInt64(tsAddr + 8, true));
      if (sec < 0 || nsec < 0 || nsec >= 1000000000) return -22n; // -EINVAL
      if (cmd === 9) {
        const useRealtime = (op & 0x100 /* FUTEX_CLOCK_REALTIME */) !== 0;
        const nowMs = useRealtime ? (performance.timeOrigin + performance.now()) : performance.now();
        timeoutMs = Math.max(0, sec * 1000 + nsec / 1e6 - nowMs);
      } else {
        timeoutMs = sec * 1000 + nsec / 1e6;
      }
    }
    // In slices: WebKit does not stop a worker that waits without end, nor the workers that it made.
    const deadline = performance.now() + timeoutMs, slice = stw ? 20 : 100;
    while (true) {
      if (stw && Atomics.load(stw, 0) === 1) return 'stw';
      const r = Atomics.wait(i32, addr >>> 2, Number(a2) | 0, Math.max(0, Math.min(deadline - performance.now(), slice)));
      if (r === 'not-equal') return -11n; // -EAGAIN
      if (r === 'ok') return 0n;
      if (stw && Atomics.load(stw, 0) === 1) return 'stw';
      if (performance.now() >= deadline) return -110n; // -ETIMEDOUT
      if (ended?.()) return 'ended';
    }
  }
  if (cmd === 1 /* FUTEX_WAKE */ || cmd === 10 /* FUTEX_WAKE_BITSET */) {
    const count = Math.max(0, Number(a2) | 0);
    return BigInt(Atomics.notify(i32, addr >>> 2, count));
  }
  if (cmd === 3 /* FUTEX_REQUEUE */ || cmd === 4 /* FUTEX_CMP_REQUEUE */) {
    const nrWake = Number(a2) | 0, nrRequeue = Number(a3) | 0;
    if (nrWake < 0 || nrRequeue < 0) return -22n; // -EINVAL
    if (secondWord() < 0) return -14n;
    if (cmd === 4 && Atomics.load(i32, addr >>> 2) !== (Number(a5) | 0)) return -11n; // -EAGAIN
    const woken = Atomics.notify(i32, addr >>> 2, nrWake + nrRequeue);
    // FUTEX_REQUEUE counts the waiters it woke, FUTEX_CMP_REQUEUE those it requeued as well.
    return BigInt(cmd === 3 ? Math.min(woken, nrWake) : woken);
  }
  if (cmd === 5 /* FUTEX_WAKE_OP */) {
    const word2 = secondWord();
    if (word2 < 0) return -14n;
    i32 = new Int32Array(guestMemory.buffer); // which now reaches the second word too
    const enc = Number(a5) | 0;
    const kind = (enc >>> 28) & 7, cmp = (enc >>> 24) & 15;
    let oparg = (enc << 8) >> 20;
    const cmparg = (enc << 20) >> 20;
    if (enc & (8 << 28) /* FUTEX_OP_OPARG_SHIFT */) oparg = 1 << (oparg & 31); // Linux masks a shift past 31
    if (kind > 4 || cmp > 5) return -38n; // -ENOSYS, as Linux answers an unknown one
    let old;
    switch (kind) {
      case 0: old = Atomics.exchange(i32, word2, oparg); break; // FUTEX_OP_SET
      case 1: old = Atomics.add(i32, word2, oparg); break; // FUTEX_OP_ADD
      case 2: old = Atomics.or(i32, word2, oparg); break; // FUTEX_OP_OR
      case 3: old = Atomics.and(i32, word2, ~oparg); break; // FUTEX_OP_ANDN
      default: old = Atomics.xor(i32, word2, oparg); break; // FUTEX_OP_XOR
    }
    let woken = Atomics.notify(i32, addr >>> 2, Math.max(0, Number(a2) | 0));
    const hit = [old === cmparg, old !== cmparg, old < cmparg, old <= cmparg, old > cmparg, old >= cmparg][cmp];
    if (hit) woken += Atomics.notify(i32, word2, Math.max(0, Number(a3) | 0));
    return BigInt(woken);
  }
  return null; // fall through to kernel
}
