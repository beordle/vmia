// The snapshot stream (core/snapshot/snapshot.h): what a writer puts reads back the same, little-endian
// whatever the host; a reader skips sections it does not know unless they are required, ignores
// the end of a record or nested record that grew, keeps a section's version, and refuses a stream that is not one, is newer, or is cut short.

#include "check.h"
#include "errno_map.h"
#include "core/snapshot/snapshot.h"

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

int main(void) {
    check_records();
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

    // A newer format, and bytes that are not a snapshot.
    stream.data[8] = SNAPSHOT_FORMAT + 1;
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
