#ifndef VMIA_PERF_ABI_H
#define VMIA_PERF_ABI_H

#include <stdint.h>

// Linux perf_event UAPI shared by the tracefs descriptions and the runtime event producer.
enum {
    LINUX_PERF_TYPE_SOFTWARE = 1, LINUX_PERF_TYPE_TRACEPOINT = 2,
    LINUX_PERF_SW_DUMMY = 9,
    LINUX_TRACE_SYS_ENTER = 100, LINUX_TRACE_SYS_EXIT = 101,
    LINUX_PERF_IOC_ENABLE = 0x2400, LINUX_PERF_IOC_DISABLE = 0x2401,
    LINUX_PERF_IOC_RESET = 0x2403, LINUX_PERF_IOC_SET_OUTPUT = 0x2405,
    LINUX_PERF_IOC_SET_FILTER = 0x40082406, LINUX_PERF_IOC_ID = 0x80082407,
    LINUX_PERF_RECORD_LOST = 2, LINUX_PERF_RECORD_SAMPLE = 9,
    LINUX_PERF_MISC_USER = 2,
};

enum {
    LINUX_PERF_SAMPLE_IP = 1u << 0, LINUX_PERF_SAMPLE_TID = 1u << 1,
    LINUX_PERF_SAMPLE_TIME = 1u << 2, LINUX_PERF_SAMPLE_ADDR = 1u << 3,
    LINUX_PERF_SAMPLE_ID = 1u << 6, LINUX_PERF_SAMPLE_CPU = 1u << 7,
    LINUX_PERF_SAMPLE_PERIOD = 1u << 8, LINUX_PERF_SAMPLE_STREAM_ID = 1u << 9,
    LINUX_PERF_SAMPLE_RAW = 1u << 10, LINUX_PERF_SAMPLE_IDENTIFIER = 1u << 16,
};

enum {
    LINUX_PERF_ATTR_DISABLED = 1u << 0, LINUX_PERF_ATTR_INHERIT = 1u << 1,
    LINUX_PERF_ATTR_FREQ = 1u << 10, LINUX_PERF_ATTR_ENABLE_ON_EXEC = 1u << 12,
    LINUX_PERF_ATTR_SAMPLE_ID_ALL = 1u << 18, LINUX_PERF_ATTR_WRITE_BACKWARD = 1u << 27,
    LINUX_PERF_FLAG_FD_CLOEXEC = 1u << 3,
};

typedef struct {
    uint32_t type, size;
    uint64_t config, period, sample_type, read_format, flags;
    uint32_t wakeup_events, bp_type;
    uint64_t config1;
} LinuxPerfAttrPrefix;

typedef struct {
    uint32_t type;
    uint16_t misc, size;
} LinuxPerfRecordHeader;

typedef struct {
    uint16_t type;
    uint8_t flags, preempt_count;
    int32_t pid; // The Linux trace_entry field is named pid and holds the calling TID.
    int64_t syscall;
    uint64_t args[6]; // sys_exit uses only args[0], for the return value.
} LinuxRawSyscall;

#endif
