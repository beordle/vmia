// The snapshot stream (core/snapshot/snapshot.h): what a writer puts reads back the same, little-endian
// whatever the host; a reader skips sections it does not know unless they are required, ignores
// the end of a record or nested record that grew, keeps a section's version, and refuses a stream that is not one, is newer, or is cut short.

#include "check.h"
#include "linux_errno.h"
#include "core/snapshot/format.h"
#include "core/snapshot/personality.h"
#include "core/snapshot/snapshot.h"
#include "personality/darwin/state.h"
#include "core/task/seccomp.h"

#include <stdlib.h>
#include <string.h>

typedef struct {
    unsigned char *data;
    size_t size;
} Stream;

static int collect(void *context, const void *data, size_t size) {
    Stream *stream = context;
    unsigned char *grown = realloc(stream->data, stream->size + size);
    if (!grown) return -LINUX_ENOMEM;
    memcpy(grown + stream->size, data, size);
    stream->data = grown;
    stream->size += size;
    return 0;
}

enum { KNOWN = 100, UNKNOWN_OPTIONAL = 101, UNKNOWN_REQUIRED = 102, DROPPED = 103 };

static Stream write_stream(int with_required) {
    Stream stream = {0};
    SnapshotWriter writer;
    snapshot_writer_init(&writer, collect, &stream);
    snapshot_begin(&writer, UNKNOWN_OPTIONAL, 0);
    snapshot_put_u64(&writer, 1);
    snapshot_end(&writer);
    snapshot_begin(&writer, DROPPED, SNAPSHOT_REQUIRED);
    snapshot_put_u32(&writer, 2);
    snapshot_cancel(&writer);
    if (with_required) {
        snapshot_begin(&writer, UNKNOWN_REQUIRED, SNAPSHOT_REQUIRED);
        snapshot_end(&writer);
    }
    // A record with a field this reader does not know at its end.
    snapshot_begin(&writer, KNOWN, SNAPSHOT_REQUIRED);
    snapshot_put_u8(&writer, 0xab);
    snapshot_put_u16(&writer, 0x1234);
    snapshot_put_u32(&writer, 0xdeadbeef);
    snapshot_put_u64(&writer, 0x0102030405060708ull);
    snapshot_put_string(&writer, "comm");
    snapshot_put_bytes(&writer, "xyz", 3);
    snapshot_put_u32(&writer, 0x77777777); // the newer writer's field
    snapshot_end(&writer);
    CHECK_EQ(snapshot_writer_finish(&writer), 0);
    snapshot_writer_release(&writer);
    return stream;
}

// Reads the stream; returns the first section type it could not take, 0 for none, or an error.
static int read_stream(const Stream *stream, int *known) {
    SnapshotReader reader, payload;
    int error = snapshot_reader_init(&reader, stream->data, stream->size);
    if (error) return error;
    uint32_t type, flags;
    int more;
    while ((more = snapshot_next(&reader, &type, &flags, &payload)) > 0) {
        if (type == DROPPED) return DROPPED;
        if (type != KNOWN) {
            if (flags & SNAPSHOT_REQUIRED) return (int)type;
            continue;
        }
        CHECK_EQ(snapshot_get_u8(&payload), 0xab);
        CHECK_EQ(snapshot_get_u16(&payload), 0x1234);
        CHECK_EQ(snapshot_get_u32(&payload), 0xdeadbeef);
        CHECK(snapshot_get_u64(&payload) == 0x0102030405060708ull);
        char text[8];
        snapshot_get_string(&payload, text, sizeof(text));
        CHECK(!strcmp(text, "comm"));
        const char *bytes = snapshot_get_view(&payload, 3);
        CHECK(bytes && !memcmp(bytes, "xyz", 3));
        CHECK_EQ(payload.error, 0);
        ++*known;
    }
    return more;
}

// A section's version rides in its flags; a nested record that grew reads as far as the reader
// knows, and the next record still follows it.
static void check_records(void) {
    Stream stream = {0};
    SnapshotWriter writer;
    snapshot_writer_init(&writer, collect, &stream);
    snapshot_begin(&writer, KNOWN, SNAPSHOT_REQUIRED | SNAPSHOT_VERSION(3));
    size_t opened = snapshot_open_record(&writer);
    snapshot_put_u32(&writer, 11);
    snapshot_put_u64(&writer, 0x99); // a field this reader does not know
    snapshot_close_record(&writer, opened);
    opened = snapshot_open_record(&writer);
    snapshot_put_u32(&writer, 22);
    snapshot_close_record(&writer, opened);
    snapshot_end(&writer);
    CHECK_EQ(snapshot_writer_finish(&writer), 0);
    snapshot_writer_release(&writer);

    SnapshotReader reader, payload, record;
    uint32_t type, flags;
    CHECK_EQ(snapshot_reader_init(&reader, stream.data, stream.size), 0);
    CHECK_EQ(snapshot_next(&reader, &type, &flags, &payload), 1);
    CHECK(flags & SNAPSHOT_REQUIRED);
    CHECK_EQ(snapshot_version_of(flags), 3);
    CHECK_EQ(snapshot_get_record(&payload, &record), 0);
    CHECK_EQ(snapshot_get_u32(&record), 11);
    CHECK(snapshot_more(&record));
    CHECK_EQ(snapshot_get_record(&payload, &record), 0);
    CHECK_EQ(snapshot_get_u32(&record), 22);
    CHECK(!snapshot_more(&record) && !snapshot_more(&payload));
    // No whole record left.
    CHECK_EQ(snapshot_get_record(&payload, &record), -LINUX_EINVAL);
    CHECK_EQ(payload.error, -LINUX_EINVAL);
    free(stream.data);
}

static void check_session_directory(void) {
    SnapshotMember member[2] = {{.pid = 1}, {.pid = 2}};
    SnapshotBuffer pieces[2] = {0};
    for (unsigned i = 0; i < 2; ++i) {
        SnapshotWriter writer;
        snapshot_writer_init(&writer, snapshot_collect, &pieces[i]);
        snapshot_begin(&writer, SNAPSHOT_PROCESS, SNAPSHOT_REQUIRED);
        snapshot_put_u32(&writer, member[i].pid);
        snapshot_end(&writer);
        if (!i) {
            snapshot_begin(&writer, SNAPSHOT_TMPFS, SNAPSHOT_REQUIRED);
            snapshot_put_string(&writer, "/dev/shm");
            snapshot_end(&writer);
        }
        for (unsigned file = 0; file < 2; ++file) {
            snapshot_begin(&writer, SNAPSHOT_FILE, SNAPSHOT_REQUIRED);
            snapshot_put_u32(&writer, file);
            snapshot_put_u64(&writer, file == 0 ? 42 : 0); // same description, then an independent one
            snapshot_put_u32(&writer, KERNEL_SNAPSHOT_FILE_PATH);
            snapshot_end(&writer);
        }
        snapshot_begin(&writer, SNAPSHOT_FILE, SNAPSHOT_REQUIRED);
        snapshot_put_u32(&writer, 2);
        snapshot_put_u64(&writer, 100 + i);
        // The reading end records no capacity (a version 0 end), the writing end does (version 1):
        // the session reads either, and writes each back as it was.
        KernelSnapshotHostPipe end = {.pipe = 0x12345678, .write_end = i, .flags = i ? KOPEN_WRONLY : KOPEN_RDONLY,
                                      .size = i ? 0 : 1, .held = "A", .capacity = i ? 65536 : 0};
        kernel_snapshot_put_host_pipe(&writer, &end);
        snapshot_end(&writer);
        CHECK_EQ(snapshot_writer_finish(&writer), 0);
        snapshot_writer_release(&writer);
        member[i].image = (SnapshotReader){.data = pieces[i].data, .size = pieces[i].size};
    }
    SnapshotBuffer output = {0};
    SnapshotWriter writer;
    snapshot_writer_init(&writer, snapshot_collect, &output);
    CHECK_EQ(snapshot_session_write(&writer, member, 2), 0);
    snapshot_writer_release(&writer);
    SnapshotSession session;
    CHECK_EQ(snapshot_session_read(output.data, output.size, &session), 1);
    CHECK_EQ(session.members, 2);
    CHECK_EQ(session.objects, 7);
    CHECK_EQ(session.object[0].type, SNAPSHOT_TMPFS);
    CHECK_EQ(session.object[4].type, SNAPSHOT_OBJECT_PIPE);
    SnapshotReader queued = session.object[4].record;
    CHECK_EQ(snapshot_get_u32(&queued), 1);
    CHECK_EQ(snapshot_get_u8(&queued), 'A');
    for (unsigned i = 0; i < 2; ++i) {
        SnapshotReader reader, record;
        uint32_t type, flags;
        CHECK_EQ(snapshot_reader_init(&reader, session.member[i].image.data, session.member[i].image.size), 0);
        CHECK_EQ(snapshot_next(&reader, &type, &flags, &record), 1);
        CHECK_EQ(type, SNAPSHOT_PROCESS);
        if (!i) {
            CHECK_EQ(snapshot_next(&reader, &type, &flags, &record), 1);
            CHECK_EQ(type, SNAPSHOT_TMPFS_REFERENCE);
            CHECK_EQ(snapshot_get_u32(&record), 1);
        }
        for (unsigned file = 0; file < 2; ++file) {
            CHECK_EQ(snapshot_next(&reader, &type, &flags, &record), 1);
            CHECK_EQ(type, SNAPSHOT_FILE_REFERENCE);
            CHECK_EQ(snapshot_get_u32(&record), file);
            CHECK_EQ(snapshot_get_u32(&record), file == 0 ? 2 : (i ? 6 : 3));
        }
        CHECK_EQ(snapshot_next(&reader, &type, &flags, &record), 1);
        CHECK_EQ(type, SNAPSHOT_FILE_REFERENCE);
        CHECK_EQ(snapshot_get_u32(&record), 2);
        uint32_t end_id = snapshot_get_u32(&record);
        CHECK_EQ(end_id, i ? 7 : 4);
        SnapshotReader saved_end = session.object[end_id - 1].record;
        uint32_t kind = snapshot_get_u32(&saved_end);
        CHECK_EQ(kernel_snapshot_kind_id(kind), KERNEL_SNAPSHOT_FILE_HOST_PIPE);
        CHECK_EQ(kernel_snapshot_kind_version(kind), i ? KERNEL_SNAPSHOT_HOST_PIPE_CAPACITY : 0);
        KernelSnapshotHostPipe end;
        CHECK_EQ(kernel_snapshot_get_host_pipe(&saved_end, kernel_snapshot_kind_version(kind), &end), 0);
        CHECK((end.pipe & (UINT64_MAX >> 1)) == 5);
        CHECK_EQ(end.size, 0);
        CHECK_EQ(end.write_end, (int)i);
        CHECK_EQ(end.capacity, i ? 65536u : 0u);
    }
    CHECK(snapshot_session_read(output.data, output.size - 1, &session) < 0);
    free(output.data);
    free(pieces[0].data);
    free(pieces[1].data);
}

// A save's pool of cold pages, in memory or in a store of the host's (SnapshotSpool): the same stream.
enum { POOL_MEMBERS = 3, POOL_RUNS = 60, POOL_RUN = 60000 };
typedef struct {
    SnapshotColdPoolInternFn intern;
    void *context;
    unsigned char *part[64];
    uint32_t size[64], parts, reads, held, most;
    uint32_t full; // the number of parts it takes, 0: all
} PoolHost;

static void pool_set(void *host, SnapshotColdPoolInternFn intern, void *context) {
    PoolHost *self = host;
    self->intern = intern, self->context = context;
}

// Runs of bytes, half of them those of the member before.
static int pool_capture(void *host, unsigned index, uint32_t pid, SnapshotMemberRole role, SnapshotBuffer *out, char *message,
                        size_t capacity) {
    PoolHost *self = host;
    (void)role, (void)message, (void)capacity;
    static unsigned char run[POOL_RUN];
    SnapshotWriter writer;
    snapshot_writer_init(&writer, snapshot_collect, out);
    snapshot_begin(&writer, SNAPSHOT_PROCESS, SNAPSHOT_REQUIRED);
    snapshot_put_u32(&writer, pid);
    snapshot_end(&writer);
    snapshot_begin(&writer, SNAPSHOT_LAZY_TOC, SNAPSHOT_REQUIRED | SNAPSHOT_VERSION(1));
    int error = 0;
    for (uint32_t i = 0; i < POOL_RUNS && !error; ++i) {
        uint32_t number = index * POOL_RUNS / 2 + i, size = POOL_RUN - number % 7;
        for (uint32_t b = 0; b < size; ++b) run[b] = (unsigned char)(number + (b >> 8) * 31 + b);
        memcpy(run, &number, sizeof(number));
        uint64_t offset = 0;
        error = self->intern(self->context, run, size, &offset);
        snapshot_put_u64(&writer, offset);
    }
    snapshot_end(&writer);
    if (!error) error = snapshot_writer_finish(&writer);
    snapshot_writer_release(&writer);
    return error;
}

static int pool_keep(void *context, const void *data, uint32_t size) {
    PoolHost *self = context;
    if (self->full && self->parts == self->full) return -LINUX_ENOSPC;
    CHECK(self->parts < 64);
    self->part[self->parts] = malloc(size);
    memcpy(self->part[self->parts], data, size);
    self->size[self->parts++] = size;
    if (++self->held > self->most) self->most = self->held;
    return 0;
}
static int pool_read(void *context, uint32_t part, uint32_t offset, void *data, uint32_t size) {
    PoolHost *self = context;
    CHECK(part < self->parts && self->part[part] && offset + size <= self->size[part]);
    memcpy(data, self->part[part] + offset, size);
    ++self->reads;
    return 0;
}
static void pool_drop(void *context, uint32_t part) {
    PoolHost *self = context;
    CHECK(self->part[part] != NULL);
    free(self->part[part]);
    self->part[part] = NULL, --self->held;
}

static void check_cold_pool_spool(void) {
    const uint32_t pids[POOL_MEMBERS] = {1, 2, 3};
    char message[256];
    PoolHost here = {0}, there = {0}, full = {.full = 2};
    KernelSnapshotSessionSaveOps ops = {.capture_member = pool_capture, .set_cold_pool = pool_set};
    SnapshotBuffer in_memory = {0}, spooled = {0}, none = {0};
    CHECK_EQ(kernel_snapshot_session_save(snapshot_collect, &in_memory, pids, POOL_MEMBERS, &ops, &here, message, sizeof(message)), 0);
    const SnapshotSpool spool = {&there, pool_keep, pool_read, pool_drop};
    ops.spool = &spool;
    CHECK_EQ(kernel_snapshot_session_save(snapshot_collect, &spooled, pids, POOL_MEMBERS, &ops, &there, message, sizeof(message)), 0);
    CHECK(there.parts > 5 && there.reads > there.parts); // all but the last chunk, and what the next member had too
    CHECK_EQ(there.held, 0);
    CHECK_EQ(in_memory.size, spooled.size);
    CHECK(!memcmp(in_memory.data, spooled.data, spooled.size));
    SnapshotSession session;
    CHECK_EQ(snapshot_session_read(spooled.data, spooled.size, &session), 1);
    CHECK(session.cold_pool_size > 100 * (POOL_RUN - 7) && session.cold_pool_size < 125 * POOL_RUN); // each once
    const SnapshotSpool small = {&full, pool_keep, pool_read, pool_drop};
    ops.spool = &small;
    CHECK_EQ(kernel_snapshot_session_save(snapshot_collect, &none, pids, POOL_MEMBERS, &ops, &full, message, sizeof(message)), -LINUX_ENOSPC);
    for (uint32_t i = 0; i < full.parts; ++i) free(full.part[i]);
    free(in_memory.data);
    free(spooled.data);
    free(none.data);
}

static void check_seccomp_snapshot(void) {
    // Roundtrip a 2-instruction BPF filter (LD_ABS 0 -> RET_K ALLOW) via kernel_seccomp_snapshot_*.
    KernelTask src = {0}, dst = {0};
    SnapshotBuffer empty = {0};
    SnapshotWriter w0;
    snapshot_writer_init(&w0, snapshot_collect, &empty);
    snapshot_begin(&w0, KNOWN, 0);
    kernel_seccomp_snapshot_save(&src, &w0);
    snapshot_end(&w0);
    CHECK_EQ(snapshot_writer_finish(&w0), 0);
    snapshot_writer_release(&w0);
    SnapshotReader r0, p0;
    uint32_t t0, f0;
    CHECK_EQ(snapshot_reader_init(&r0, empty.data, empty.size), 0);
    CHECK_EQ(snapshot_next(&r0, &t0, &f0, &p0), 1);
    CHECK_EQ(kernel_seccomp_snapshot_restore(&dst, &p0), 0);
    CHECK_EQ(kernel_seccomp_mode(&dst), 0);
    free(empty.data);

    // Manually encode a valid 2-insn filter (LD_ABS nr, RET_K ERRNO|1) and verify restore + save + restore.
    SnapshotBuffer encoded = {0};
    SnapshotWriter w1;
    snapshot_writer_init(&w1, snapshot_collect, &encoded);
    snapshot_begin(&w1, KNOWN, 0);
    snapshot_put_u32(&w1, 1);     // 1 filter
    snapshot_put_u16(&w1, 2);     // 2 insns
    snapshot_put_u16(&w1, 0x20);  // LD_ABS
    snapshot_put_u8(&w1, 0);
    snapshot_put_u8(&w1, 0);
    snapshot_put_u32(&w1, 0);     // offset 0 (nr)
    snapshot_put_u16(&w1, 0x06);  // RET_K
    snapshot_put_u8(&w1, 0);
    snapshot_put_u8(&w1, 0);
    snapshot_put_u32(&w1, 0x00050001u); // SECCOMP_RET_ERRNO | EPERM
    snapshot_end(&w1);
    CHECK_EQ(snapshot_writer_finish(&w1), 0);
    snapshot_writer_release(&w1);

    SnapshotReader r1, p1;
    CHECK_EQ(snapshot_reader_init(&r1, encoded.data, encoded.size), 0);
    CHECK_EQ(snapshot_next(&r1, &t0, &f0, &p1), 1);
    CHECK_EQ(kernel_seccomp_snapshot_restore(&src, &p1), 0);
    CHECK_EQ(kernel_seccomp_mode(&src), 2);
    free(encoded.data);

    // Save from src and restore into dst, then verify seccomp_check rejects with -EPERM.
    SnapshotBuffer rt = {0};
    SnapshotWriter w2;
    snapshot_writer_init(&w2, snapshot_collect, &rt);
    snapshot_begin(&w2, KNOWN, 0);
    kernel_seccomp_snapshot_save(&src, &w2);
    snapshot_end(&w2);
    CHECK_EQ(snapshot_writer_finish(&w2), 0);
    snapshot_writer_release(&w2);

    SnapshotReader r2, p2;
    CHECK_EQ(snapshot_reader_init(&r2, rt.data, rt.size), 0);
    CHECK_EQ(snapshot_next(&r2, &t0, &f0, &p2), 1);
    CHECK_EQ(kernel_seccomp_snapshot_restore(&dst, &p2), 0);
    CHECK_EQ(kernel_seccomp_mode(&dst), 2);
    GuestSyscall call = {.number = 39};
    GuestSyscallResult res = {0};
    CHECK_EQ(kernel_seccomp_check(&dst, GUEST_X86_64, &call, &res), 1);
    CHECK_EQ(res.value, -LINUX_EPERM);
    free(rt.data);

    kernel_seccomp_clear(&src);
    kernel_seccomp_clear(&dst);
}

// A worker without a personality's table (core/snapshot/personality.h) refuses its program before
// writing any record.
static void check_missing_personality(void) {
    KernelProcess *process = calloc(1, sizeof(*process));
    DarwinAbiState *state = calloc(1, sizeof(*state));
    CHECK(process && state);
    if (!process || !state) {
        free(state);
        free(process);
        return;
    }
    process->personality = &kernel_darwin_personality;
    process->personality_state = state;
    state->active = 1;
    KernelSnapshotSave save = {.process = process};
    Stream stream = {0};
    SnapshotWriter writer;
    snapshot_writer_init(&writer, collect, &stream);
    size_t header_size = stream.size;
    CHECK_EQ(kernel_snapshot_save(&save, &writer), -LINUX_ENOTSUP);
    CHECK(strstr(save.message, kernel_darwin_personality.name) != NULL);
    CHECK_EQ(stream.size, header_size);
    snapshot_writer_release(&writer);
    free(stream.data);
    free(state);
    free(process);
}

// A mapping that holds a segment of the shared cache is cut where the segment begins and ends.
static void check_cache_pieces(void) {
    KernelProcess *process = calloc(1, sizeof(*process));
    DarwinAbiState *state = calloc(1, sizeof(*state));
    GuestMemory *memory = calloc(1, sizeof(*memory));
    CHECK(process && state && memory);
    if (process && state && memory) {
        process->personality_state = state;
        MmSpace space = {.memory = memory};
        KernelSnapshotSave save = {.process = process, .memory = &space};
        GuestRegion region = {.start = {0x10000}, .size = 0x8000, .permissions = GUEST_READ | GUEST_WRITE};
        KernelSnapshotPiece piece;
        CHECK(!kernel_darwin_snapshot.piece(&save, region, 0x10000, &piece));
        DarwinCacheBacking *cache = kernel_darwin_cache_backing_new(process);
        *cache = (DarwinCacheBacking){.guest_start = 0x12000, .size = 0x3000, .file_offset = 0x4000, .writable = 1,
                                      .path = "/cache"};
        const struct { uint64_t from, end, offset; int kind; } expected[] = {
            {0x10000, 0x12000, 0, REGION_MEMORY},
            {0x12000, 0x15000, 0x4000, REGION_RW_FILE_REBASED},
            {0x15000, 0x18000, 0, REGION_MEMORY},
        };
        for (size_t i = 0; i < sizeof(expected) / sizeof(expected[0]); ++i) {
            CHECK_EQ(kernel_darwin_snapshot.piece(&save, region, expected[i].from, &piece), 1);
            CHECK_EQ(piece.end, expected[i].end);
            CHECK_EQ(piece.kind, expected[i].kind);
            CHECK_EQ(piece.has_pages, 1);
            if (piece.kind != REGION_MEMORY) CHECK_EQ(piece.offset, expected[i].offset);
        }
        // Read-only memory is not the writable segment; a read-only segment has no pages to write.
        region.permissions = GUEST_READ;
        CHECK(!kernel_darwin_snapshot.piece(&save, region, 0x10000, &piece));
        cache->writable = 0;
        CHECK_EQ(kernel_darwin_snapshot.piece(&save, region, 0x12000, &piece), 1);
        CHECK_EQ(piece.kind, REGION_RO_FILE);
        CHECK_EQ(piece.has_pages, 0);
    }
    free(memory);
    free(state);
    free(process);
}

// The sections of a mapping's bytes are of version 1 where the mapping allows no access (their bytes
// are written there, opened meanwhile): this reader reads both, and a reader of version 0 refuses
// version 1 rather than write into memory that allows nothing (core/snapshot/snapshot.c, begin_pages).
static void check_page_versions(void) {
    const uint32_t kinds[] = {SNAPSHOT_PAGES, SNAPSHOT_PAGES_COMPRESSED, SNAPSHOT_PACK_PAGES};
    for (size_t i = 0; i < sizeof(kinds) / sizeof(kinds[0]); ++i) {
        CHECK(snapshot_section_supported(kinds[i], SNAPSHOT_REQUIRED));
        CHECK(snapshot_section_supported(kinds[i], SNAPSHOT_REQUIRED | SNAPSHOT_VERSION(1)));
        CHECK(!snapshot_section_supported(kinds[i], SNAPSHOT_REQUIRED | SNAPSHOT_VERSION(2)));
    }
}

int main(void) {
    check_page_versions();
    check_missing_personality();
    check_cache_pieces();
    check_records();
    check_session_directory();
    check_cold_pool_spool();
    check_seccomp_snapshot();
    Stream stream = write_stream(0);
    // The stream's own header, then the first section's, all little-endian.
    CHECK(stream.size > 32 && !memcmp(stream.data, "VMIASNAP", 8));
    CHECK(stream.data[8] == SNAPSHOT_FORMAT && !stream.data[9] && !stream.data[10] && !stream.data[11]);
    CHECK(stream.data[16] == UNKNOWN_OPTIONAL && stream.data[24] == 8 && stream.data[32] == 1);

    int known = 0;
    CHECK_EQ(read_stream(&stream, &known), 0);
    CHECK_EQ(known, 1);

    // Cut short anywhere, it is refused, never read as complete.
    for (size_t size = 0; size < stream.size; ++size) {
        Stream cut = {stream.data, size};
        known = 0;
        int result = read_stream(&cut, &known);
        CHECK(result < 0);
    }

    // Other format versions and bytes that are not a snapshot.
    stream.data[8] = SNAPSHOT_FORMAT + 1;
    CHECK_EQ(read_stream(&stream, &known), -LINUX_ENOTSUP);
    stream.data[8] = SNAPSHOT_FORMAT - 1;
    CHECK_EQ(read_stream(&stream, &known), -LINUX_ENOTSUP);
    stream.data[8] = SNAPSHOT_FORMAT;
    stream.data[0] = 'X';
    CHECK_EQ(read_stream(&stream, &known), -LINUX_EINVAL);
    free(stream.data);

    // A required section this reader does not know stops it.
    stream = write_stream(1);
    known = 0;
    CHECK_EQ(read_stream(&stream, &known), UNKNOWN_REQUIRED);
    free(stream.data);

    // Reading past a payload's end yields zeros and marks it truncated.
    unsigned char two[2] = {1, 2};
    SnapshotReader short_payload = {two, sizeof(two), 0, 0};
    CHECK_EQ(snapshot_get_u32(&short_payload), 0);
    CHECK_EQ(short_payload.error, -LINUX_EINVAL);
    return check_result();
}
