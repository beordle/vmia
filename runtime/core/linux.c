#include "guest.h"

#include <string.h>

enum {
    LINUX_E2BIG = 7, LINUX_EBADF = 9, LINUX_EFAULT = 14,
    LINUX_EINVAL = 22, LINUX_ENAMETOOLONG = 36, LINUX_ENOSYS = 38,
};
enum { LINUX_O_CLOEXEC = 02000000, LINUX_F_DUPFD_CLOEXEC = 1030 };

static int measure_strings(size_t *remaining, size_t count, char *const strings[]) {
    for (size_t index = 0; index < count; ++index) {
        size_t length = strlen(strings[index]) + 1;
        if (length > *remaining) return -1;
        *remaining -= length;
    }
    return 0;
}

static void put_strings(GuestRegion stack, unsigned char *storage, size_t *cursor,
                        uint64_t **words, size_t count, char *const strings[]) {
    for (size_t index = 0; index < count; ++index) {
        size_t length = strlen(strings[index]) + 1;
        memcpy(storage + *cursor, strings[index], length);
        *(*words)++ = stack.start.value + *cursor;
        *cursor += length;
    }
    *(*words)++ = 0;
}

int guest_initial_stack(const ElfImage *image, GuestRegion stack, unsigned char *storage,
                        size_t page_size, GuestAddress interpreter_base, GuestAddress vdso, uint64_t hwcap,
                        const unsigned char random[16],
                        const char *execfn, size_t argc, char *const argv[],
                        size_t envc, char *const envp[], GuestAddress *sp) {
    // argc, argv, envp, and Linux auxv. Strings live above the aligned table.
    enum { AUX_WORDS = 26, AT_HWCAP = 16, AT_SYSINFO_EHDR = 33 };
    size_t fixed_words = 3 + AUX_WORDS + 2 + (vdso.value ? 2 : 0) + (hwcap ? 2 : 0);
    size_t max_words = stack.size / sizeof(uint64_t);
    if (!argc || stack.size < 16 || argc > max_words || envc > max_words - argc ||
        max_words - argc - envc < fixed_words)
        return -1;
    size_t words_size = (argc + envc + fixed_words) * sizeof(uint64_t);
    size_t random_start = (size_t)stack.size - 16;
    size_t execfn_size = strlen(execfn) + 1;
    if (execfn_size > random_start) return -1;
    size_t execfn_start = random_start - execfn_size;
    size_t args_start = execfn_start;
    if (measure_strings(&args_start, argc, argv) || measure_strings(&args_start, envc, envp) ||
        words_size > args_start)
        return -1;
    size_t table_start = (args_start - words_size) & ~(size_t)15;
    uint64_t *words = (uint64_t *)(storage + table_start);
    *words++ = argc;
    size_t cursor = args_start;
    put_strings(stack, storage, &cursor, &words, argc, argv);
    put_strings(stack, storage, &cursor, &words, envc, envp);
    memcpy(storage + execfn_start, execfn, execfn_size);
    memcpy(storage + random_start, random, 16);
    const uint64_t auxv[] = {
        3, image->phdr.value, 4, image->phentsize, 5, image->phnum, 6, page_size,
        7, interpreter_base.value, 9, image->entry.value,
        11, GUEST_DEFAULT_UID, 12, GUEST_DEFAULT_UID, 13, GUEST_DEFAULT_GID, 14, GUEST_DEFAULT_GID, 23, 0,
        25, stack.start.value + random_start, 31, stack.start.value + execfn_start,
    };
    _Static_assert(sizeof(auxv) / sizeof(auxv[0]) == AUX_WORDS, "initial auxv size");
    memcpy(words, auxv, sizeof(auxv));
    words += AUX_WORDS;
    if (hwcap) {
        *words++ = AT_HWCAP;
        *words++ = hwcap;
    }
    if (vdso.value) {
        *words++ = AT_SYSINFO_EHDR;
        *words++ = vdso.value;
    }
    *words++ = 0;
    *words = 0;
    sp->value = stack.start.value + table_start;
    return 0;
}

static uint64_t available(GuestRegion region, uint64_t address, unsigned required) {
    if ((region.permissions & required) != required || address < region.start.value) return 0;
    uint64_t displacement = address - region.start.value;
    return displacement < region.size ? region.size - displacement : 0;
}

size_t guest_memory_prefix(const GuestMemory *memory, GuestAddress start, size_t requested,
                           unsigned required) {
    uint64_t address = start.value;
    if (memory->fixed_backing && address < memory->fixed_end) {
        uint64_t limit = address < memory->fixed_start ? memory->fixed_start : memory->fixed_end;
        if (requested > limit - address) requested = (size_t)(limit - address);
    }
    size_t count = 0;
    while (count < requested) {
        uint64_t bytes = available(memory->stack, address, required);
        for (size_t index = 0; !bytes && index < memory->region_count; ++index)
            bytes = available(memory->regions[index], address, required);
        if (!bytes) break;
        if (bytes >= requested - count) return requested;
        count += (size_t)bytes;
        address += bytes;
    }
    return count;
}

int guest_copy_string(const GuestMemory *memory, uint64_t address, char *out, size_t capacity) {
    size_t size = guest_memory_prefix(memory, (GuestAddress){address}, capacity, GUEST_READ);
    const char *bytes = guest_memory_data(memory, address);
    const char *end = size ? memchr(bytes, 0, size) : NULL;
    if (!end) return size == capacity ? -LINUX_ENAMETOOLONG : -LINUX_EFAULT;
    memcpy(out, bytes, (size_t)(end - bytes) + 1);
    return 0;
}

int64_t linux_clock_operation(const GuestMemory *memory, GuestOperation op, const uint64_t args[6],
                              int (*sample)(uint32_t clock, int resolution, int64_t value[2])) {
    int timespec = op == GUEST_CLOCK_GETTIME || op == GUEST_CLOCK_GETRES;
    uint32_t clock = timespec ? (uint32_t)args[0] : 0; // CLOCK_REALTIME for time/gettimeofday.
    int64_t value[2];
    int error = sample(clock, op == GUEST_CLOCK_GETRES, value);
    if (error) return error;
    uint64_t output = timespec ? args[1] : args[0];
    size_t bytes = op == GUEST_TIME ? sizeof(value[0]) : sizeof(value);
    if (op == GUEST_GETTIMEOFDAY) value[1] /= 1000;
    uint64_t zone = op == GUEST_GETTIMEOFDAY ? args[1] : 0;
    const int32_t utc[2] = {0, 0};
    if ((output || op == GUEST_CLOCK_GETTIME) &&
        guest_memory_prefix(memory, (GuestAddress){output}, bytes, GUEST_WRITE) != bytes)
        return -LINUX_EFAULT;
    if (zone && guest_memory_prefix(memory, (GuestAddress){zone}, sizeof(utc), GUEST_WRITE) != sizeof(utc))
        return -LINUX_EFAULT;
    if (output) memcpy(guest_memory_data(memory, output), value, bytes);
    if (zone) memcpy(guest_memory_data(memory, zone), utc, sizeof(utc));
    return op == GUEST_TIME ? value[0] : 0;
}

int guest_copy_string_vector(const GuestMemory *memory, uint64_t address, char **vector, size_t slots,
                             char **cursor, size_t *remaining, size_t *count) {
    *count = 0;
    if (!address) return 0;
    for (size_t index = 0; index < slots; ++index) {
        uint64_t pointer;
        GuestAddress item = {address + index * sizeof(pointer)};
        if (item.value < address ||
            guest_memory_prefix(memory, item, sizeof(pointer), GUEST_READ) != sizeof(pointer))
            return -LINUX_EFAULT;
        memcpy(&pointer, guest_memory_data(memory, item.value), sizeof(pointer));
        if (!pointer) {
            *count = index;
            return 0;
        }
        if (!*remaining || index + 1 == slots) return -LINUX_E2BIG;
        int error = guest_copy_string(memory, pointer, *cursor, *remaining);
        if (error) return error == -LINUX_ENAMETOOLONG ? -LINUX_E2BIG : error;
        vector[index] = *cursor;
        size_t size = strlen(*cursor) + 1;
        *cursor += size;
        *remaining -= size;
    }
    return -LINUX_E2BIG;
}

static int64_t read_write(const GuestMemory *memory, const GuestHost *host,
                          const GuestSyscall *call, int writing) {
    int fd = (int)(uint32_t)call->args[0];
    if (!guest_fd_file(host->files, fd)) return -LINUX_EBADF;
    size_t max_count = (size_t)INT32_MAX & ~(memory->page_size - 1);
    size_t requested = call->args[2] > max_count ? max_count : (size_t)call->args[2];
    GuestAddress address = {call->args[1]};
    size_t count = requested
        ? guest_memory_prefix(memory, address, requested, writing ? GUEST_READ : GUEST_WRITE) : 0;
    if (requested && !count) return -LINUX_EFAULT;
    GuestFileDescription *file = guest_fd_acquire(host->files, fd);
    int64_t result = host->rw(*guest_file_resource(file), address, count, writing);
    guest_file_release(file);
    return result;
}

static int64_t io_vectors(const GuestMemory *memory, const GuestHost *host, const uint64_t args[6], int writing) {
    enum { MAX_VECTORS = 1024 };
    int64_t (*transfer)(GuestFdResource, const GuestIOVec *, size_t) = writing ? host->writev : host->readv;
    if (!transfer) return -LINUX_ENOSYS;
    int fd = (int)(uint32_t)args[0];
    if (!guest_fd_file(host->files, fd)) return -LINUX_EBADF;
    if (args[2] > MAX_VECTORS) return -LINUX_EINVAL;
    if (!args[2]) return 0;
    GuestAddress address = {args[1]};
    size_t bytes = (size_t)args[2] * sizeof(GuestIOVec);
    if (guest_memory_prefix(memory, address, bytes, GUEST_READ) != bytes) return -LINUX_EFAULT;
    GuestIOVec vectors[MAX_VECTORS];
    memcpy(vectors, guest_memory_data(memory, address.value), bytes);
    size_t count = 0;
    size_t remaining = (size_t)INT32_MAX & ~(memory->page_size - 1);
    while (count < args[2] && remaining) {
        size_t requested = vectors[count].length > remaining ? remaining : (size_t)vectors[count].length;
        size_t valid = guest_memory_prefix(memory, vectors[count].base, requested, writing ? GUEST_READ : GUEST_WRITE);
        if (requested && !valid) {
            if (!count) return -LINUX_EFAULT;
            break;
        }
        vectors[count++].length = valid;
        remaining -= valid;
        if (valid < requested) break;
    }
    GuestFileDescription *file = guest_fd_acquire(host->files, fd);
    int64_t result = transfer(*guest_file_resource(file), vectors, count);
    guest_file_release(file);
    return result;
}

static int dup3_guest(GuestFdTable *files, const uint64_t args[6]) {
    int fd = (int)(uint32_t)args[0];
    if (args[1] >= GUEST_FD_LIMIT || !guest_fd_get(files, fd)) return -LINUX_EBADF;
    if (args[2] & ~LINUX_O_CLOEXEC) return -LINUX_EINVAL;
    unsigned flags = args[2] & LINUX_O_CLOEXEC ? GUEST_FD_CLOEXEC : 0;
    return guest_fd_dup_exact(files, fd, (int)args[1], flags);
}

static int64_t fcntl_guest(const GuestHost *host, const uint64_t args[6]) {
    int fd = (int)(uint32_t)args[0];
    switch (args[1]) {
    case 0: case LINUX_F_DUPFD_CLOEXEC:
        if (!guest_fd_get(host->files, fd)) return -LINUX_EBADF;
        if (args[2] >= GUEST_FD_LIMIT) return -LINUX_EINVAL;
        return guest_fd_dup(host->files, fd, (int)args[2],
                            args[1] == LINUX_F_DUPFD_CLOEXEC ? GUEST_FD_CLOEXEC : 0);
    case 1: return guest_fd_get_flags(host->files, fd);
    case 2: return guest_fd_set_flags(host->files, fd, (unsigned)args[2]);
    default:
        if (!guest_fd_get(host->files, fd)) return -LINUX_EBADF;
        return host->operation ? host->operation(GUEST_FCNTL, args) : -LINUX_EINVAL;
    }
}

static int64_t uname_guest(const GuestMemory *memory, GuestAddress address, const char *machine) {
    char fields[6][65] = {"Linux", "elfrun", "6.6.0", "#1", "", "local"};
    memcpy(fields[4], machine, strlen(machine) + 1);
    if (guest_memory_prefix(memory, address, sizeof(fields), GUEST_WRITE) != sizeof(fields))
        return -LINUX_EFAULT;
    memcpy(guest_memory_data(memory, address.value), fields, sizeof(fields));
    return 0;
}

static int64_t get_limit(const GuestMemory *memory, uint32_t resource, uint64_t address) {
    uint64_t limits[2];
    switch (resource) {
    case 3: // RLIMIT_STACK
        limits[0] = memory->stack.size;
        limits[1] = UINT64_MAX;
        break;
    case 7: // RLIMIT_NOFILE
        limits[0] = limits[1] = GUEST_FD_LIMIT;
        break;
    default: return -LINUX_ENOSYS;
    }
    if (guest_memory_prefix(memory, (GuestAddress){address}, sizeof(limits), GUEST_WRITE) != sizeof(limits))
        return -LINUX_EFAULT;
    memcpy(guest_memory_data(memory, address), limits, sizeof(limits));
    return 0;
}

static int64_t prlimit_guest(const GuestMemory *memory, const GuestHost *host, const uint64_t args[6]) {
    int32_t pid = (int32_t)args[0];
    if (args[2] || (pid && pid != host->operation(GUEST_GETPID, args))) return -LINUX_ENOSYS;
    return args[3] ? get_limit(memory, (uint32_t)args[1], args[3]) : -LINUX_ENOSYS;
}

static int64_t epoll_control(const GuestMemory *memory, const GuestHost *host,
                             const uint64_t args[6], size_t data_offset) {
    if (!host->events) return -LINUX_ENOSYS;
    int operation = (int)(uint32_t)args[1];
    GuestFdEvent event = {0};
    if (operation == GUEST_EVENT_ADD || operation == GUEST_EVENT_MOD) {
        size_t size = data_offset + sizeof(event.data);
        if (guest_memory_prefix(memory, (GuestAddress){args[3]}, size, GUEST_READ) != size)
            return -LINUX_EFAULT;
        const unsigned char *source = guest_memory_data(memory, args[3]);
        memcpy(&event.flags, source, sizeof(event.flags));
        memcpy(&event.data, source + data_offset, sizeof(event.data));
    }
    return host->events->control((int)(uint32_t)args[0], operation, (int)(uint32_t)args[2], event);
}

static int64_t epoll_wait_guest(const GuestMemory *memory, const GuestHost *host,
                                const uint64_t args[6], size_t data_offset, int masked) {
    if (!host->events) return -LINUX_ENOSYS;
    int set_mask = masked && args[4];
    uint64_t mask = 0;
    if (set_mask) {
        if (args[5] != sizeof(mask)) return -LINUX_EINVAL;
        if (!host->exchange_signal_mask) return -LINUX_ENOSYS;
        if (guest_memory_prefix(memory, (GuestAddress){args[4]}, sizeof(mask), GUEST_READ) != sizeof(mask))
            return -LINUX_EFAULT;
        memcpy(&mask, guest_memory_data(memory, args[4]), sizeof(mask));
    }
    size_t size = data_offset + sizeof(uint64_t);
    int limit = (int)(uint32_t)args[2];
    if (limit <= 0 || (size_t)limit > INT32_MAX / size) return -LINUX_EINVAL;
    if (limit > GUEST_FD_LIMIT) limit = GUEST_FD_LIMIT;
    GuestAddress address = {args[1]};
    if (guest_memory_prefix(memory, address, size, GUEST_WRITE) != size) return -LINUX_EFAULT;
    GuestFdEvent events[GUEST_FD_LIMIT];
    uint64_t previous = set_mask ? host->exchange_signal_mask(mask) : 0;
    int64_t count = host->events->wait((int)(uint32_t)args[0], events, (size_t)limit,
                                        (int)(uint32_t)args[3]);
    if (set_mask) host->exchange_signal_mask(previous);
    if (count <= 0) return count;
    // The host wait can release the FD and memory locks. Check the output again.
    if (guest_memory_prefix(memory, address, (size_t)count * size, GUEST_WRITE) != (size_t)count * size)
        return -LINUX_EFAULT;
    unsigned char *output = guest_memory_data(memory, address.value);
    for (int64_t index = 0; index < count; ++index, output += size) {
        memset(output, 0, size);
        memcpy(output, &events[index].flags, sizeof(events[index].flags));
        memcpy(output + data_offset, &events[index].data, sizeof(events[index].data));
    }
    return count;
}

static int64_t poll_guest(const GuestMemory *memory, const GuestHost *host,
                          const uint64_t args[6], int precise) {
    int64_t remaining = -1;
    int64_t timeout[2];
    GuestAddress time_address = {0};
    if (precise) {
        if (args[3]) return args[4] == sizeof(uint64_t) ? -LINUX_ENOSYS : -LINUX_EINVAL;
        time_address.value = args[2];
        if (time_address.value) {
            if (guest_memory_prefix(memory, time_address, sizeof(timeout), GUEST_READ) != sizeof(timeout))
                return -LINUX_EFAULT;
            memcpy(timeout, guest_memory_data(memory, time_address.value), sizeof(timeout));
            if (timeout[0] < 0 || timeout[1] < 0 || timeout[1] >= 1000000000) return -LINUX_EINVAL;
            remaining = timeout[0] > (INT64_MAX - timeout[1]) / 1000000000 ?
                INT64_MAX : timeout[0] * 1000000000 + timeout[1];
        }
    } else if ((int32_t)args[2] >= 0) {
        remaining = (int64_t)(int32_t)args[2] * 1000000;
    }
    if (!host->events || !host->events->poll)
        return remaining == 0 ? host->operation(GUEST_POLL_NOW, args) : -LINUX_ENOSYS;

    _Static_assert(sizeof(GuestPollFd) == 8, "Linux pollfd layout");
    uint32_t count = (uint32_t)args[1];
    if (count > GUEST_FD_LIMIT) return -LINUX_EINVAL;
    GuestAddress address = {args[0]};
    size_t bytes = count * sizeof(GuestPollFd);
    GuestPollFd fds[GUEST_FD_LIMIT];
    if (bytes) {
        if (guest_memory_prefix(memory, address, bytes, GUEST_READ) != bytes) return -LINUX_EFAULT;
        memcpy(fds, guest_memory_data(memory, address.value), bytes);
    }
    int64_t result = host->events->poll(fds, count, &remaining);
    if (result >= 0 && bytes) {
        if (guest_memory_prefix(memory, address, bytes, GUEST_WRITE) != bytes) {
            result = -LINUX_EFAULT;
        } else {
            unsigned char *output = guest_memory_data(memory, address.value);
            for (uint32_t index = 0; index < count; ++index, output += sizeof(GuestPollFd))
                memcpy(output + offsetof(GuestPollFd, revents), &fds[index].revents, sizeof(fds[index].revents));
        }
    }
    if (time_address.value && (timeout[0] || timeout[1]) &&
        guest_memory_prefix(memory, time_address, sizeof(timeout), GUEST_WRITE) == sizeof(timeout)) {
        timeout[0] = remaining / 1000000000;
        timeout[1] = remaining % 1000000000;
        memcpy(guest_memory_data(memory, time_address.value), timeout, sizeof(timeout));
    }
    return result;
}

GuestSyscallResult linux_aarch64_syscall(const GuestMemory *memory, const GuestHost *host,
                                       const GuestSyscall *call) {
    switch (call->number) {
    case 17: return (GuestSyscallResult){.value = host->operation(GUEST_GETCWD, call->args)};
    case 19: return (GuestSyscallResult){.value = host->events
        ? host->events->counter((uint32_t)call->args[0], (uint32_t)call->args[1]) : -LINUX_ENOSYS};
    case 20: return (GuestSyscallResult){.value = host->events
        ? host->events->create((uint32_t)call->args[0]) : -LINUX_ENOSYS};
    case 21: return (GuestSyscallResult){.value = epoll_control(memory, host, call->args, 8)};
    case 22: return (GuestSyscallResult){.value = epoll_wait_guest(memory, host, call->args, 8, 1)};
    case 23: return (GuestSyscallResult){.value = guest_fd_dup(host->files, (int)(uint32_t)call->args[0], 0, 0)};
    case 24: return (GuestSyscallResult){.value = dup3_guest(host->files, call->args)};
    case 25: return (GuestSyscallResult){.value = fcntl_guest(host, call->args)};
    case 29: return (GuestSyscallResult){.value = host->operation(GUEST_IOCTL, call->args)};
    case 34: return (GuestSyscallResult){.value = host->operation(GUEST_MKDIRAT, call->args)};
    case 35: return (GuestSyscallResult){.value = host->operation(GUEST_UNLINKAT, call->args)};
    case 36: return (GuestSyscallResult){.value = host->operation(GUEST_SYMLINKAT, call->args)};
    case 38: return (GuestSyscallResult){.value = host->operation(GUEST_RENAMEAT,
        (const uint64_t[6]){call->args[0], call->args[1], call->args[2], call->args[3]})};
    case 46: return (GuestSyscallResult){.value = host->operation(GUEST_FTRUNCATE, call->args)};
    case 48: return (GuestSyscallResult){.value = host->operation(GUEST_ACCESSAT,
        (const uint64_t[6]){call->args[0], call->args[1], call->args[2]})};
    case 49: return (GuestSyscallResult){.value = host->operation(GUEST_CHDIR, call->args)};
    case 50: return (GuestSyscallResult){.value = host->operation(GUEST_FCHDIR, call->args)};
    case 52: return (GuestSyscallResult){.value = host->operation(GUEST_FCHMOD, call->args)};
    case 53: return (GuestSyscallResult){.value = host->operation(GUEST_FCHMODAT, call->args)};
    case 56: return (GuestSyscallResult){.value = host->operation(GUEST_OPENAT, call->args)};
    case 57: return (GuestSyscallResult){.value = guest_fd_close(host->files, (int)(uint32_t)call->args[0])};
    case 59: return (GuestSyscallResult){.value = host->operation(GUEST_PIPE, call->args)};
    case 61: return (GuestSyscallResult){.value = host->operation(GUEST_GETDENTS, call->args)};
    case 62: return (GuestSyscallResult){.value = host->operation(GUEST_LSEEK, call->args)};
    case 63: return (GuestSyscallResult){.value = read_write(memory, host, call, 0)};
    case 64: return (GuestSyscallResult){.value = read_write(memory, host, call, 1)};
    case 65: return (GuestSyscallResult){.value = io_vectors(memory, host, call->args, 0)};
    case 66: return (GuestSyscallResult){.value = io_vectors(memory, host, call->args, 1)};
    case 73: return (GuestSyscallResult){.value = poll_guest(memory, host, call->args, 1)};
    case 78: return (GuestSyscallResult){.value = host->operation(GUEST_READLINKAT, call->args)};
    case 79: return (GuestSyscallResult){.value = host->operation(GUEST_STATAT, call->args)};
    case 80: return (GuestSyscallResult){.value = host->operation(GUEST_FSTAT, call->args)};
    case 82: case 83: return (GuestSyscallResult){.value = host->operation(GUEST_FSYNC, call->args)};
    case 85: return (GuestSyscallResult){.value = host->operation(GUEST_TIMERFD_CREATE, call->args)};
    case 86: return (GuestSyscallResult){.value = host->operation(GUEST_TIMERFD_SET, call->args)};
    case 87: return (GuestSyscallResult){.value = host->operation(GUEST_TIMERFD_GET, call->args)};
    case 88: return (GuestSyscallResult){.value = host->operation(GUEST_UTIMENSAT, call->args)};
    case 93: case 94:
        return (GuestSyscallResult){.value = call->args[0] & 255, .exited = 1};
    case 96: return (GuestSyscallResult){.value = host->operation(GUEST_SET_TID_ADDRESS, call->args)};
    case 98: return (GuestSyscallResult){.value = host->operation(GUEST_FUTEX, call->args)};
    case 101: return (GuestSyscallResult){.value = host->operation(GUEST_NANOSLEEP, call->args)};
    case 113: return (GuestSyscallResult){.value = host->operation(GUEST_CLOCK_GETTIME, call->args)};
    case 114: return (GuestSyscallResult){.value = host->operation(GUEST_CLOCK_GETRES, call->args)};
    case 115: return (GuestSyscallResult){.value = host->operation(GUEST_CLOCK_NANOSLEEP, call->args)};
    case 124: return (GuestSyscallResult){.value = host->operation(GUEST_YIELD, call->args)};
    case 134: return (GuestSyscallResult){.value = host->operation(GUEST_SIGACTION, call->args)};
    case 135: return (GuestSyscallResult){.value = host->operation(GUEST_SIGMASK, call->args)};
    case 154: return (GuestSyscallResult){.value = host->operation(GUEST_SETPGID, call->args)};
    case 155: return (GuestSyscallResult){.value = host->operation(GUEST_GETPGID, call->args)};
    case 156: return (GuestSyscallResult){.value = host->operation(GUEST_GETSID, call->args)};
    case 157: return (GuestSyscallResult){.value = host->operation(GUEST_SETSID, call->args)};
    case 160: return (GuestSyscallResult){.value = uname_guest(memory, (GuestAddress){call->args[0]}, "aarch64")};
    case 169: return (GuestSyscallResult){.value = host->operation(GUEST_GETTIMEOFDAY, call->args)};
    case 163: return (GuestSyscallResult){.value = get_limit(memory, (uint32_t)call->args[0], call->args[1])};
    case 166: return (GuestSyscallResult){.value = host->operation(GUEST_UMASK, call->args)};
    case 172: return (GuestSyscallResult){.value = host->operation(GUEST_GETPID, call->args)};
    case 174: case 175: return (GuestSyscallResult){.value = GUEST_DEFAULT_UID};
    case 176: case 177: return (GuestSyscallResult){.value = GUEST_DEFAULT_GID};
    case 173: return (GuestSyscallResult){.value = host->operation(GUEST_GETPPID, call->args)};
    case 178: return (GuestSyscallResult){.value = host->operation(GUEST_GETTID, call->args)};
    case 198: return (GuestSyscallResult){.value = host->operation(GUEST_SOCKET, call->args)};
    case 199: return (GuestSyscallResult){.value = host->operation(GUEST_SOCKETPAIR, call->args)};
    case 200: return (GuestSyscallResult){.value = host->operation(GUEST_BIND, call->args)};
    case 201: return (GuestSyscallResult){.value = host->operation(GUEST_LISTEN, call->args)};
    case 202: return (GuestSyscallResult){.value = host->operation(GUEST_ACCEPT4,
        (const uint64_t[6]){call->args[0], call->args[1], call->args[2]})};
    case 203: return (GuestSyscallResult){.value = host->operation(GUEST_CONNECT, call->args)};
    case 204: return (GuestSyscallResult){.value = host->operation(GUEST_GETSOCKNAME, call->args)};
    case 205: return (GuestSyscallResult){.value = host->operation(GUEST_GETPEERNAME, call->args)};
    case 206: return (GuestSyscallResult){.value = host->operation(GUEST_SENDTO, call->args)};
    case 207: return (GuestSyscallResult){.value = host->operation(GUEST_RECVFROM, call->args)};
    case 208: return (GuestSyscallResult){.value = host->operation(GUEST_SETSOCKOPT, call->args)};
    case 209: return (GuestSyscallResult){.value = host->operation(GUEST_GETSOCKOPT, call->args)};
    case 210: return (GuestSyscallResult){.value = host->operation(GUEST_SHUTDOWN, call->args)};
    case 211: return (GuestSyscallResult){.value = host->operation(GUEST_SENDMSG, call->args)};
    case 212: return (GuestSyscallResult){.value = host->operation(GUEST_RECVMSG, call->args)};
    case 214: return (GuestSyscallResult){.value = host->operation(GUEST_BRK, call->args)};
    case 215: return (GuestSyscallResult){.value = host->operation(GUEST_MUNMAP, call->args)};
    case 220: return (GuestSyscallResult){.value = host->operation(GUEST_FORK, call->args)};
    case 221: return (GuestSyscallResult){.value = host->operation(GUEST_EXECVE, call->args)};
    case 222: return (GuestSyscallResult){.value = host->operation(GUEST_MMAP, call->args)};
    case 226: return (GuestSyscallResult){.value = host->operation(GUEST_MPROTECT, call->args)};
    case 233: return (GuestSyscallResult){.value = host->operation(GUEST_MADVISE, call->args)};
    case 242: return (GuestSyscallResult){.value = host->operation(GUEST_ACCEPT4, call->args)};
    case 260: return (GuestSyscallResult){.value = host->operation(GUEST_WAIT, call->args)};
    case 261: return (GuestSyscallResult){.value = prlimit_guest(memory, host, call->args)};
    case 276: return (GuestSyscallResult){.value = host->operation(GUEST_RENAMEAT, call->args)};
    case 278: return (GuestSyscallResult){.value = host->operation(GUEST_GETRANDOM, call->args)};
    case 279: return (GuestSyscallResult){.value = host->operation(GUEST_MEMFD_CREATE, call->args)};
    case 291: return (GuestSyscallResult){.value = host->operation(GUEST_STATX, call->args)};
    case 439: return (GuestSyscallResult){.value = host->operation(GUEST_ACCESSAT, call->args)};
    default:
        return (GuestSyscallResult){.value = -LINUX_ENOSYS};
    }
}

GuestSyscallResult linux_x86_64_syscall(const GuestMemory *memory, const GuestHost *host,
                                      const GuestSyscall *call) {
    const uint64_t *args = call->args;
    switch (call->number) {
    case 0: return (GuestSyscallResult){.value = read_write(memory, host, call, 0)};
    case 1: return (GuestSyscallResult){.value = read_write(memory, host, call, 1)};
    case 2: return (GuestSyscallResult){.value = host->operation(GUEST_OPENAT,
        (const uint64_t[6]){(uint64_t)-100, args[0], args[1], args[2]})};
    case 3: return (GuestSyscallResult){.value = guest_fd_close(host->files, (int)(uint32_t)call->args[0])};
    case 4: case 6: return (GuestSyscallResult){.value = host->operation(GUEST_STATAT,
        (const uint64_t[6]){(uint64_t)-100, args[0], args[1], call->number == 6 ? 0x100 : 0})};
    case 5: return (GuestSyscallResult){.value = host->operation(GUEST_FSTAT, args)};
    case 7: return (GuestSyscallResult){.value = poll_guest(memory, host, args, 0)};
    case 8: return (GuestSyscallResult){.value = host->operation(GUEST_LSEEK, args)};
    case 9: return (GuestSyscallResult){.value = host->operation(GUEST_MMAP, call->args)};
    case 10: return (GuestSyscallResult){.value = host->operation(GUEST_MPROTECT, call->args)};
    case 11: return (GuestSyscallResult){.value = host->operation(GUEST_MUNMAP, call->args)};
    case 12: return (GuestSyscallResult){.value = host->operation(GUEST_BRK, call->args)};
    case 13: return (GuestSyscallResult){.value = host->operation(GUEST_SIGACTION, args)};
    case 14: return (GuestSyscallResult){.value = host->operation(GUEST_SIGMASK, call->args)};
    case 16: return (GuestSyscallResult){.value = host->operation(GUEST_IOCTL, args)};
    case 19: return (GuestSyscallResult){.value = io_vectors(memory, host, call->args, 0)};
    case 20: return (GuestSyscallResult){.value = io_vectors(memory, host, call->args, 1)};
    case 21: return (GuestSyscallResult){.value = host->operation(GUEST_ACCESSAT,
        (const uint64_t[6]){(uint64_t)-100, args[0], args[1]})};
    case 22: return (GuestSyscallResult){.value = host->operation(GUEST_PIPE, (const uint64_t[6]){args[0]})};
    case 24: return (GuestSyscallResult){.value = host->operation(GUEST_YIELD, call->args)};
    case 28: return (GuestSyscallResult){.value = host->operation(GUEST_MADVISE, args)};
    case 32: return (GuestSyscallResult){.value = guest_fd_dup(host->files, (int)(uint32_t)call->args[0], 0, 0)};
    case 35: return (GuestSyscallResult){.value = host->operation(GUEST_NANOSLEEP, args)};
    case 39: return (GuestSyscallResult){.value = host->operation(GUEST_GETPID, call->args)};
    case 41: return (GuestSyscallResult){.value = host->operation(GUEST_SOCKET, args)};
    case 42: return (GuestSyscallResult){.value = host->operation(GUEST_CONNECT, args)};
    case 43: return (GuestSyscallResult){.value = host->operation(GUEST_ACCEPT4,
        (const uint64_t[6]){args[0], args[1], args[2]})};
    case 44: return (GuestSyscallResult){.value = host->operation(GUEST_SENDTO, args)};
    case 45: return (GuestSyscallResult){.value = host->operation(GUEST_RECVFROM, args)};
    case 46: return (GuestSyscallResult){.value = host->operation(GUEST_SENDMSG, args)};
    case 47: return (GuestSyscallResult){.value = host->operation(GUEST_RECVMSG, args)};
    case 48: return (GuestSyscallResult){.value = host->operation(GUEST_SHUTDOWN, args)};
    case 49: return (GuestSyscallResult){.value = host->operation(GUEST_BIND, args)};
    case 50: return (GuestSyscallResult){.value = host->operation(GUEST_LISTEN, args)};
    case 51: return (GuestSyscallResult){.value = host->operation(GUEST_GETSOCKNAME, args)};
    case 52: return (GuestSyscallResult){.value = host->operation(GUEST_GETPEERNAME, args)};
    case 54: return (GuestSyscallResult){.value = host->operation(GUEST_SETSOCKOPT, args)};
    case 55: return (GuestSyscallResult){.value = host->operation(GUEST_GETSOCKOPT, args)};
    case 56: return (GuestSyscallResult){.value = host->operation(GUEST_CLONE_THREAD, call->args)};
    case 59: return (GuestSyscallResult){.value = host->operation(GUEST_EXECVE, call->args)};
    case 60: return (GuestSyscallResult){.value = call->args[0] & 255, .exited = GUEST_EXIT_THREAD};
    case 63: return (GuestSyscallResult){.value = uname_guest(memory, (GuestAddress){call->args[0]}, "x86_64")};
    case 72: return (GuestSyscallResult){.value = fcntl_guest(host, call->args)};
    case 79: return (GuestSyscallResult){.value = host->operation(GUEST_GETCWD, args)};
    case 96: return (GuestSyscallResult){.value = host->operation(GUEST_GETTIMEOFDAY, args)};
    case 97: return (GuestSyscallResult){.value = get_limit(memory, (uint32_t)args[0], args[1])};
    case 102: case 107: return (GuestSyscallResult){.value = GUEST_DEFAULT_UID};
    case 104: case 108: return (GuestSyscallResult){.value = GUEST_DEFAULT_GID};
    case 105: return (GuestSyscallResult){.value = (uint32_t)args[0] == GUEST_DEFAULT_UID ? 0 : -1};
    case 106: return (GuestSyscallResult){.value = (uint32_t)args[0] == GUEST_DEFAULT_GID ? 0 : -1};
    case 109: return (GuestSyscallResult){.value = host->operation(GUEST_SETPGID, args)};
    case 111: return (GuestSyscallResult){.value = host->operation(GUEST_GETPGID, (const uint64_t[6]){0})};
    case 112: return (GuestSyscallResult){.value = host->operation(GUEST_SETSID, args)};
    case 121: return (GuestSyscallResult){.value = host->operation(GUEST_GETPGID, args)};
    case 124: return (GuestSyscallResult){.value = host->operation(GUEST_GETSID, args)};
    case 158: return (GuestSyscallResult){.value = host->operation(GUEST_ARCH_PRCTL, call->args)};
    case 186: return (GuestSyscallResult){.value = host->operation(GUEST_GETTID, call->args)};
    case 201: return (GuestSyscallResult){.value = host->operation(GUEST_TIME, args)};
    case 202: return (GuestSyscallResult){.value = host->operation(GUEST_FUTEX, call->args)};
    case 213:
        if (!host->events) return (GuestSyscallResult){.value = -LINUX_ENOSYS};
        if ((int)(uint32_t)call->args[0] <= 0) return (GuestSyscallResult){.value = -LINUX_EINVAL};
        return (GuestSyscallResult){.value = host->events->create(0)};
    case 217: return (GuestSyscallResult){.value = host->operation(GUEST_GETDENTS, args)};
    case 218: return (GuestSyscallResult){.value = host->operation(GUEST_SET_TID_ADDRESS, call->args)};
    case 228: return (GuestSyscallResult){.value = host->operation(GUEST_CLOCK_GETTIME, args)};
    case 229: return (GuestSyscallResult){.value = host->operation(GUEST_CLOCK_GETRES, args)};
    case 230: return (GuestSyscallResult){.value = host->operation(GUEST_CLOCK_NANOSLEEP, args)};
    case 231: return (GuestSyscallResult){.value = call->args[0] & 255, .exited = GUEST_EXIT_PROCESS};
    case 232: return (GuestSyscallResult){.value = epoll_wait_guest(memory, host, call->args, 4, 0)};
    case 233: return (GuestSyscallResult){.value = epoll_control(memory, host, call->args, 4)};
    case 257: return (GuestSyscallResult){.value = host->operation(GUEST_OPENAT, args)};
    case 262: return (GuestSyscallResult){.value = host->operation(GUEST_STATAT, args)};
    case 269: return (GuestSyscallResult){.value = host->operation(GUEST_ACCESSAT, args)};
    case 271: return (GuestSyscallResult){.value = poll_guest(memory, host, args, 1)};
    case 281: return (GuestSyscallResult){.value = epoll_wait_guest(memory, host, call->args, 4, 1)};
    case 284: return (GuestSyscallResult){.value = host->events
        ? host->events->counter((uint32_t)call->args[0], 0) : -LINUX_ENOSYS};
    case 288: return (GuestSyscallResult){.value = host->operation(GUEST_ACCEPT4, args)};
    case 290: return (GuestSyscallResult){.value = host->events
        ? host->events->counter((uint32_t)call->args[0], (uint32_t)call->args[1]) : -LINUX_ENOSYS};
    case 291: return (GuestSyscallResult){.value = host->events
        ? host->events->create((uint32_t)call->args[0]) : -LINUX_ENOSYS};
    case 292: return (GuestSyscallResult){.value = dup3_guest(host->files, call->args)};
    case 293: return (GuestSyscallResult){.value = host->operation(GUEST_PIPE, args)};
    case 302: return (GuestSyscallResult){.value = prlimit_guest(memory, host, args)};
    case 318: return (GuestSyscallResult){.value = host->operation(GUEST_GETRANDOM, args)};
    default: return (GuestSyscallResult){.value = -LINUX_ENOSYS};
    }
}
