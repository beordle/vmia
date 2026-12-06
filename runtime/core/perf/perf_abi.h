#ifndef VMIA_PERF_ABI_H
#define VMIA_PERF_ABI_H

#include <stdint.h>

// Linux perf_event UAPI (include/uapi/linux/perf_event.h) shared by the tracefs descriptions and
// the event source (core/perf/perf.h).
enum {
    LINUX_PERF_TYPE_HARDWARE = 0, LINUX_PERF_TYPE_SOFTWARE = 1, LINUX_PERF_TYPE_TRACEPOINT = 2,
    LINUX_PERF_TYPE_HW_CACHE = 3, LINUX_PERF_TYPE_RAW = 4, LINUX_PERF_TYPE_BREAKPOINT = 5,
    LINUX_TRACE_SYS_ENTER = 100, LINUX_TRACE_SYS_EXIT = 101,
    LINUX_PERF_IOC_ENABLE = 0x2400, LINUX_PERF_IOC_DISABLE = 0x2401, LINUX_PERF_IOC_REFRESH = 0x2402,
    LINUX_PERF_IOC_RESET = 0x2403, LINUX_PERF_IOC_PERIOD = 0x40082404, LINUX_PERF_IOC_SET_OUTPUT = 0x2405,
    LINUX_PERF_IOC_SET_FILTER = 0x40082406, LINUX_PERF_IOC_ID = 0x80082407,
    LINUX_PERF_IOC_PAUSE_OUTPUT = 0x40042409,
    LINUX_PERF_IOC_FLAG_GROUP = 1,
    LINUX_PERF_RECORD_LOST = 2, LINUX_PERF_RECORD_SAMPLE = 9,
    LINUX_PERF_MISC_USER = 2,
};

// PERF_COUNT_SW_*: the software events' configs.
enum {
    LINUX_PERF_SW_CPU_CLOCK = 0, LINUX_PERF_SW_TASK_CLOCK = 1, LINUX_PERF_SW_PAGE_FAULTS = 2,
    LINUX_PERF_SW_CONTEXT_SWITCHES = 3, LINUX_PERF_SW_CPU_MIGRATIONS = 4, LINUX_PERF_SW_PAGE_FAULTS_MIN = 5,
    LINUX_PERF_SW_PAGE_FAULTS_MAJ = 6, LINUX_PERF_SW_ALIGNMENT_FAULTS = 7, LINUX_PERF_SW_EMULATION_FAULTS = 8,
    LINUX_PERF_SW_DUMMY = 9,
};

enum {
    LINUX_PERF_SAMPLE_IP = 1u << 0, LINUX_PERF_SAMPLE_TID = 1u << 1,
    LINUX_PERF_SAMPLE_TIME = 1u << 2, LINUX_PERF_SAMPLE_ADDR = 1u << 3,
    LINUX_PERF_SAMPLE_ID = 1u << 6, LINUX_PERF_SAMPLE_CPU = 1u << 7,
    LINUX_PERF_SAMPLE_PERIOD = 1u << 8, LINUX_PERF_SAMPLE_STREAM_ID = 1u << 9,
    LINUX_PERF_SAMPLE_RAW = 1u << 10, LINUX_PERF_SAMPLE_IDENTIFIER = 1u << 16,
};

// PERF_FORMAT_*: what read(2) of an event returns.
enum {
    LINUX_PERF_FORMAT_TOTAL_TIME_ENABLED = 1u << 0, LINUX_PERF_FORMAT_TOTAL_TIME_RUNNING = 1u << 1,
    LINUX_PERF_FORMAT_ID = 1u << 2, LINUX_PERF_FORMAT_GROUP = 1u << 3, LINUX_PERF_FORMAT_LOST = 1u << 4,
};

// The flag bits of perf_event_attr (its 64-bit word after read_format).
enum {
    LINUX_PERF_ATTR_DISABLED = 1u << 0, LINUX_PERF_ATTR_INHERIT = 1u << 1,
    LINUX_PERF_ATTR_FREQ = 1u << 10, LINUX_PERF_ATTR_ENABLE_ON_EXEC = 1u << 12,
    LINUX_PERF_ATTR_WATERMARK = 1u << 14,
    LINUX_PERF_ATTR_SAMPLE_ID_ALL = 1u << 18, LINUX_PERF_ATTR_USE_CLOCKID = 1u << 25,
    LINUX_PERF_ATTR_WRITE_BACKWARD = 1u << 27, LINUX_PERF_ATTR_AUX_OUTPUT = 1u << 31,
};
#define LINUX_PERF_ATTR_REMOVE_ON_EXEC (UINT64_C(1) << 36)
#define LINUX_PERF_ATTR_SIGTRAP (UINT64_C(1) << 37)

enum {
    LINUX_PERF_FLAG_FD_NO_GROUP = 1u << 0, LINUX_PERF_FLAG_FD_OUTPUT = 1u << 1,
    LINUX_PERF_FLAG_PID_CGROUP = 1u << 2, LINUX_PERF_FLAG_FD_CLOEXEC = 1u << 3,
};

// struct perf_event_attr as far as PERF_ATTR_SIZE_VER8 (136 bytes). Bytes a newer guest passes
// beyond it must be zero (E2BIG otherwise), as Linux checks them.
typedef struct {
    uint32_t type, size;
    uint64_t config, period, sample_type, read_format, flags;
    uint32_t wakeup_events, bp_type; // wakeup_events is wakeup_watermark with LINUX_PERF_ATTR_WATERMARK
    uint64_t config1, config2, branch_sample_type, sample_regs_user;
    uint32_t sample_stack_user;
    int32_t clockid;
    uint64_t sample_regs_intr;
    uint32_t aux_watermark;
    uint16_t sample_max_stack, reserved_2;
    uint32_t aux_sample_size, reserved_3;
    uint64_t sig_data, config3;
} LinuxPerfAttr;
_Static_assert(sizeof(LinuxPerfAttr) == 136, "perf_event_attr through PERF_ATTR_SIZE_VER8");
enum { LINUX_PERF_ATTR_SIZE_VER0 = 64 };

typedef struct {
    uint32_t type;
    uint16_t misc, size;
} LinuxPerfRecordHeader;

// The first page of a perf ring (struct perf_event_mmap_page): what this source fills in.
enum {
    LINUX_PERF_PAGE_VERSION = 0, LINUX_PERF_PAGE_COMPAT_VERSION = 4, LINUX_PERF_PAGE_TIME_ENABLED = 24,
    LINUX_PERF_PAGE_TIME_RUNNING = 32, LINUX_PERF_PAGE_CAPABILITIES = 40, LINUX_PERF_PAGE_SIZE = 72,
    LINUX_PERF_PAGE_DATA_HEAD = 1024, LINUX_PERF_PAGE_DATA_TAIL = 1032, LINUX_PERF_PAGE_DATA_OFFSET = 1040,
    LINUX_PERF_PAGE_DATA_SIZE = 1048, LINUX_PERF_PAGE_STRUCT_SIZE = 1088,
    LINUX_PERF_CAP_BIT0_IS_DEPRECATED = 1u << 1,
};

typedef struct {
    uint16_t type;
    uint8_t flags, preempt_count;
    int32_t pid; // The Linux trace_entry field is named pid and holds the calling TID.
    int64_t syscall;
    uint64_t args[6]; // sys_exit uses only args[0], for the return value.
} LinuxRawSyscall;

#endif
