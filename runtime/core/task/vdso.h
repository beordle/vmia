#ifndef ELF_RUNTIME_VDSO_H
#define ELF_RUNTIME_VDSO_H

#include "core/task/clock.h"
#include "core/guest.h"
#include "core/host_sync.h"

typedef struct MmSpace MmSpace;

enum {
    VDSO_VVAR_OFFSET = 0x800,
    VDSO_CLOCK_SHIFT = 24,
    // The version of the page guest_vdso_build builds: its code (where the stubs and functions are)
    // and what its data page means. A snapshot records it (refactor/11-snapshot.md, "兼容"):
    //   0  before versions: x86-64 functions are system-call stubs only; aarch64 has the fast
    //      clock_gettime, whose data page has shift VDSO_CLOCK_SHIFT.
    //   1  x86-64 clock_gettime, gettimeofday, time and clock_getres read the data page (RDTSC,
    //      scaled by mult >> shift with shift VDSO_X86_CLOCK_SHIFT) and fall back to their stubs;
    //      the data page carries the version.
    VDSO_VERSION = 1,
    VDSO_X86_CLOCK_SHIFT = 32,
};

// The data page the guest's fast clocks read, at VDSO_VVAR_OFFSET: a seqlock (`seq` odd while the
// worker writes it). Guest-visible, and in every snapshot as the guest's memory: frozen. With
// `enabled`, the guest's monotonic time is mono_base_ns + ((counter - mono_base_cnt) * mult >> shift)
// and its realtime that plus rt_offset_ns; otherwise every call is a system call.
typedef struct {
    uint32_t seq;
    uint32_t enabled;
    uint64_t mult;
    uint64_t shift;
    uint64_t mono_base_cnt;
    uint64_t mono_base_ns;
    int64_t  rt_offset_ns;
    uint64_t freq_hz;
    uint32_t version; // VDSO_VERSION from version 1 on; 0 before (the word was reserved)
    uint32_t reserved;
} VdsoClockData;

_Static_assert(sizeof(VdsoClockData) == 64, "VdsoClockData layout");

// `trap` is the instruction the stubs use to enter the kernel. AArch64: the instruction word
// (svc #0 is 0xd4000001; engines may use their own trap). x86-64: GUEST_VDSO_X86_SYSCALL (the two
// opcode bytes, first byte in the low bits).
enum { GUEST_VDSO_X86_SYSCALL = 0x050f };
int guest_vdso_build(void *page, size_t page_size, GuestMachine machine, uint32_t trap);
// The data page of the fast clock_gettime (aarch64): the counter `base_cnt` at `freq_hz` was read
// at the host's monotonic time `mono_ns` and realtime `rt_ns`. The page shows the guest's clocks
// (core/task/clock.h).
void guest_vdso_set_clock(void *page, uint64_t freq_hz, uint64_t base_cnt,
                          uint64_t mono_ns, uint64_t rt_ns);
// IA-32's page (refactor/57-ia32.md): an ELF32 image whose functions enter the kernel with
// int $0x80 and IA-32's numbers, as Linux's vdso32 does without its fast clocks:
// __kernel_vsyscall (AT_SYSINFO, guest_vdso_ia32_entry), __kernel_sigreturn,
// __kernel_rt_sigreturn and the __vdso_ clock functions.
int guest_vdso_build_ia32(void *page, size_t page_size);
GuestAddress guest_vdso_ia32_entry(GuestAddress base);
// The restorers of IA-32's signal frames, in the page at `base`.
GuestAddress guest_vdso_ia32_sigreturn(GuestAddress base);
GuestAddress guest_vdso_ia32_rt_sigreturn(GuestAddress base);
// AArch32's vectors page, at GUEST_AARCH32_VECTORS_BASE, with arm64 Linux's kuser helpers at their
// fixed addresses (arch/arm64/kernel/kuser32.S, CONFIG_KUSER_HELPERS): __kuser_cmpxchg64 at
// 0xffff0f60, __kuser_memory_barrier at 0xffff0fa0, __kuser_cmpxchg at 0xffff0fc0, __kuser_get_tls
// at 0xffff0fe0 and their count, __kuser_helper_version, at 0xffff0ffc. Below them is what arm64
// Linux keeps in a page of its own (the sigpage), where a handler without SA_RESTORER returns
// (arch/arm64/kernel/sigreturn32.S): sigreturn in ARM at word 0 and Thumb at word 2, rt_sigreturn
// in ARM at word 3 and Thumb at word 5. A compat process has no vDSO (AT_SYSINFO_EHDR).
#define GUEST_AARCH32_VECTORS_BASE UINT64_C(0xffff0000)
enum { GUEST_AARCH32_SIGRETURN_OFFSET = 0x500 };
int guest_aarch32_vectors_build(void *page, size_t page_size);
int guest_vdso_trap(GuestAddress base, GuestMachine machine, uintptr_t pc);
GuestAddress guest_vdso_arm64_sigreturn(GuestAddress base);

// ---- The clock keeper of an x86-64 page (version 1) -----------------------------------------
//
// The worker keeps the data page current, as Linux's timekeeping keeps its vvar page, so that the
// guest's clock_gettime (CLOCK_REALTIME, _MONOTONIC, _BOOTTIME and the two _COARSE clocks),
// gettimeofday, time and clock_getres never leave guest code. The page shows the counter the
// guest's RDTSC reads in translated code (GuestVdsoCounter) as the guest's clocks (core/task/clock.h):
// at each refresh the keeper samples the counter against the host's monotonic and realtime clocks,
// measures the counter's rate over the longest span it has (or takes the exact rate it was given)
// and writes base, rate and realtime offset under the seqlock. A refresh never takes the guest's
// monotonic time back: it continues from where the old parameters put it, steps forward to the
// host's time when it lags, and runs slower until the host catches up when it is ahead.
//
// Refreshes happen at the guest's system calls (guest_vdso_clock_tick), once the last one is
// older than its interval: 1 ms at first, up to 64 ms as the measured span grows, as the host's
// coarse clock tells it (host_clock_coarse_ns: one cheap read per system call, late by at most
// its tick). A guest that
// makes no system call for long keeps the last rate, which is the host's average rate over the
// span measured: its clocks stay monotonic, and drift from the host's at most by that rate's error
// (the measurement's jitter of tens of nanoseconds over the span: about 10 parts per million when
// the guest went quiet after a few milliseconds, under one over a span of seconds) plus the host's
// own NTP slewing since; the next system call corrects it.
//
// Until the rate is known (2 ms after the first sample, or at once for an exact rate) and while a
// snapshot is written, the page is off and every call is a system call. A snapshot thus carries
// the page off: any build that restores it (and an older one, which keeps no page) gives correct
// time, and this one turns it on again after measuring the new host's counter.

// The worker's counter (once, before the first attach).
void guest_vdso_clock_setup(const GuestVdsoCounter *counter);
// The process's x86-64 vDSO page is at `base` in `space`, which `lock` (the process's
// KernelLocks.mm) guards and whose host changes its access to write it (MmHost.protect);
// `version` is the page's (a restored page: what the snapshot recorded). Only a VDSO_VERSION page
// is kept; another, or none, leaves the keeper without a page. A page that is on (a fork child's
// copy of its parent's) gives the keeper the parameters to continue from.
void guest_vdso_clock_attach(const MmSpace *space, KernelRwLock *lock, GuestAddress base, uint32_t version);
// At a guest system call, before it takes any lock: refreshes the page when due, or when the
// instance's wall clock was set since (KernelClockWall.generation, core/task/clock.h).
void guest_vdso_clock_tick(void);
// The instance's wall clock was set by this process: the page shows it before the call returns,
// unless the address space is busy (then at the next system call, as every other process's).
void guest_vdso_clock_changed(void);
// In the child of a host fork, on the thread that forked: a refresh another thread of the parent
// was in the middle of is no longer.
void guest_vdso_clock_forked(void);
// The memory `memory` goes while its host process goes on (a guest process that ended alone,
// refactor/22-single-process.md, section 15): the keeper lets go of its page when it is there. The
// keeper is the host process's, one page at a time: the pages of the host process's other guest
// processes are not refreshed (their clocks run on from the parameters they have).
void guest_vdso_clock_detach(const GuestMemory *memory);
// Snapshots (core/snapshot/snapshot.c): the page off while the frozen process is written, and on again at
// the next refresh once it goes on. The page kept and its version, for the snapshot to record
// (0 and 0 without one).
void guest_vdso_clock_suspend(void);
void guest_vdso_clock_resume(void);
GuestAddress guest_vdso_clock_page(uint32_t *version);

#endif
