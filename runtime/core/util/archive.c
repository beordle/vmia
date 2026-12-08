// The archive a root file system comes in (core/util/archive.h).

#include "archive.h"

#include "inflate.h"
#include "third_party/zstd/lib/zstd.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>

enum { PEEK = 8 }; // enough to tell the compressions apart

ArchiveCompression archive_compression(const unsigned char *bytes, size_t size) {
    static const unsigned char zstd[4] = {0x28, 0xb5, 0x2f, 0xfd};
    static const unsigned char xz[6] = {0xfd, '7', 'z', 'X', 'Z', 0};
    if (size >= 4 && !memcmp(bytes, zstd, 4)) return ARCHIVE_ZSTD;
    if (gzip_magic(bytes, size)) return ARCHIVE_GZIP;
    if ((size >= 6 && !memcmp(bytes, xz, 6)) || (size >= 3 && !memcmp(bytes, "BZh", 3))) return ARCHIVE_UNSUPPORTED;
    return ARCHIVE_NONE;
}

// The source again, with the bytes already taken from it first.
typedef struct {
    const ByteSource *source;
    unsigned char *peeked;
    size_t have, at;
} Replay;

static long replay_read(void *context, void *buffer, size_t capacity) {
    Replay *replay = context;
    if (replay->at < replay->have) {
        size_t size = replay->have - replay->at < capacity ? replay->have - replay->at : capacity;
        memcpy(buffer, replay->peeked + replay->at, size);
        replay->at += size;
        return (long)size;
    }
    return replay->source->read(replay->source->context, buffer, capacity);
}

// zstd's frames, one after the other, through `sink`. 0, the sink's value, or -1 with why.
static int zstd_read(Replay *replay, const ByteSink *sink, char *message, size_t capacity) {
    ZSTD_DStream *stream = ZSTD_createDStream();
    size_t in_size = ZSTD_DStreamInSize(), out_size = ZSTD_DStreamOutSize();
    unsigned char *in = malloc(in_size), *out = malloc(out_size);
    int status = 0;
    size_t left = 0; // 0 once a frame ended where the input does
    if (!stream || !in || !out) {
        snprintf(message, capacity, "no memory to decode zstd data");
        status = -1;
    }
    while (!status) {
        long got = replay_read(replay, in, in_size);
        if (got < 0) {
            snprintf(message, capacity, "cannot read the archive");
            status = -1;
            break;
        }
        if (!got) break;
        ZSTD_inBuffer input = {in, (size_t)got, 0};
        // Until this input is used up and the decoder holds nothing back: a full output may leave
        // decoded bytes inside it.
        ZSTD_outBuffer output;
        do {
            output = (ZSTD_outBuffer){out, out_size, 0};
            left = ZSTD_decompressStream(stream, &output, &input);
            if (ZSTD_isError(left)) {
                snprintf(message, capacity, "corrupt zstd data (%s)", ZSTD_getErrorName(left));
                status = -1;
            } else if (output.pos) {
                status = sink->write(sink->context, out, output.pos);
            }
        } while (!status && (input.pos < input.size || output.pos == output.size));
    }
    if (!status && left) {
        snprintf(message, capacity, "the zstd data ends inside a frame");
        status = -1;
    }
    ZSTD_freeDStream(stream);
    free(in);
    free(out);
    return status;
}

int archive_decompress(const ByteSource *source, const ByteSink *sink, char *message, size_t capacity) {
    if (capacity) *message = 0;
    unsigned char peeked[PEEK];
    Replay replay = {source, peeked, 0, 0};
    // The first bytes, as many as there are of PEEK.
    while (replay.have < PEEK) {
        long got = source->read(source->context, peeked + replay.have, PEEK - replay.have);
        if (got < 0) {
            snprintf(message, capacity, "cannot read the archive");
            return -1;
        }
        if (!got) break;
        replay.have += (size_t)got;
    }
    ByteSource again = {replay_read, &replay};
    switch (archive_compression(peeked, replay.have)) {
    case ARCHIVE_ZSTD: return zstd_read(&replay, sink, message, capacity);
    case ARCHIVE_GZIP: {
        int status = gzip_decode(&again, sink);
        if (status >= GZIP_READ && status <= GZIP_NOT_GZIP) {
            snprintf(message, capacity, "%s", gzip_error(status));
            status = -1;
        }
        return status;
    }
    case ARCHIVE_UNSUPPORTED:
        snprintf(message, capacity, "compressed with xz or bzip2, which vmia does not read: use zstd or gzip");
        return -1;
    case ARCHIVE_NONE: break;
    }
    unsigned char block[1 << 16];
    for (long got; (got = replay_read(&replay, block, sizeof(block)));) {
        if (got < 0) {
            snprintf(message, capacity, "cannot read the archive");
            return -1;
        }
        int status = sink->write(sink->context, block, (size_t)got);
        if (status) return status;
    }
    return 0;
}

int archive_read(const ByteSource *source, const TarVisitor *visitor, char *message, size_t capacity) {
    TarReader *reader = tar_reader_new(visitor);
    if (!reader) {
        snprintf(message, capacity, "no memory to read the archive");
        return -1;
    }
    ByteSink tar = {tar_reader_write, reader};
    int status = archive_decompress(source, &tar, message, capacity);
    // The tar reader's own errors, which came back through the decompression, said as its.
    if (status < -1 || (!status && (status = tar_reader_finish(reader)) < 0)) {
        const char *where = tar_reader_where(reader);
        if (*where) snprintf(message, capacity, "%s (at %s)", tar_error(status), where);
        else snprintf(message, capacity, "%s", tar_error(status));
        status = -1;
    }
    tar_reader_free(reader);
    return status;
}
