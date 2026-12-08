// gzip and DEFLATE (core/util/inflate.h). The Huffman codes are decoded canonically, from the
// number of codes of each length (RFC 1951, section 3.2.2), a bit at a time: no tables to build
// and none that a hostile stream can make wrong; fast enough for archives read once.

#include "inflate.h"

#include <stdlib.h>
#include <string.h>

enum {
    MAX_BITS = 15,     // the longest code
    MAX_LITERALS = 288, MAX_DISTANCES = 30, MAX_CODE_LENGTHS = 19,
    WINDOW = 1 << 15,  // how far back a match reaches
    INPUT = 1 << 16,
};

typedef struct {
    const ByteSource *source;
    const ByteSink *sink;
    unsigned char input[INPUT];
    size_t have, at;
    int ended;      // the source said end
    int error;      // the source's error, once seen
    uint32_t bits;  // bits not used yet, the next in the lowest
    int count;      // how many
    unsigned char window[WINDOW];
    size_t written; // bytes put in the window; the next lies at written % WINDOW
    size_t flushed; // of them, those given to the sink
    uint32_t crc;
    uint32_t size;  // of the member, modulo 2^32
} Inflate;

typedef struct {
    short count[MAX_BITS + 1]; // codes of each length
    short symbol[MAX_LITERALS]; // the symbols in canonical order
} Huffman;

// The next byte of the input, or -1 at its end (or on the source's error, in d->error).
static int next_byte(Inflate *d) {
    if (d->at == d->have) {
        if (d->ended) return -1;
        long got = d->source->read(d->source->context, d->input, sizeof(d->input));
        if (got <= 0) {
            d->ended = 1;
            if (got < 0) d->error = GZIP_READ;
            return -1;
        }
        d->have = (size_t)got;
        d->at = 0;
    }
    return d->input[d->at++];
}

// `need` bits (at most 25), the first in the lowest; GZIP_TRUNCATED when the input ends first.
static int take_bits(Inflate *d, int need, uint32_t *out) {
    while (d->count < need) {
        int byte = next_byte(d);
        if (byte < 0) return d->error ? d->error : GZIP_TRUNCATED;
        d->bits |= (uint32_t)byte << d->count;
        d->count += 8;
    }
    *out = d->bits & ((1u << need) - 1);
    d->bits >>= need;
    d->count -= need;
    return 0;
}

static int flush(Inflate *d) {
    while (d->flushed < d->written) {
        size_t at = d->flushed % WINDOW;
        size_t size = d->written - d->flushed;
        if (size > WINDOW - at) size = WINDOW - at;
        d->crc = crc32_update(d->crc, d->window + at, size);
        int error = d->sink->write(d->sink->context, d->window + at, size);
        if (error) return error;
        d->flushed += size;
    }
    return 0;
}

static int put(Inflate *d, unsigned char byte) {
    // Before a byte would overwrite one the sink has not had.
    if (d->written - d->flushed == WINDOW) {
        int error = flush(d);
        if (error) return error;
    }
    d->window[d->written++ % WINDOW] = byte;
    d->size++;
    return 0;
}

// The code lengths of `n` symbols to a canonical code. 0, or GZIP_CORRUPT for lengths that make
// more codes than there are (an incomplete code is allowed, as zlib allows it: it is never read
// past what it has).
static int build(Huffman *h, const unsigned char *lengths, int n) {
    memset(h->count, 0, sizeof(h->count));
    for (int i = 0; i < n; ++i) h->count[lengths[i]]++;
    int left = 1;
    for (int length = 1; length <= MAX_BITS; ++length) {
        left <<= 1;
        left -= h->count[length];
        if (left < 0) return GZIP_CORRUPT;
    }
    short offsets[MAX_BITS + 1];
    offsets[1] = 0;
    for (int length = 1; length < MAX_BITS; ++length) offsets[length + 1] = (short)(offsets[length] + h->count[length]);
    for (int i = 0; i < n; ++i)
        if (lengths[i]) h->symbol[offsets[lengths[i]]++] = (short)i;
    return 0;
}

// The next symbol of code `h`.
static int decode(Inflate *d, const Huffman *h, int *symbol) {
    int code = 0, first = 0, index = 0;
    for (int length = 1; length <= MAX_BITS; ++length) {
        uint32_t bit;
        int error = take_bits(d, 1, &bit);
        if (error) return error;
        code |= (int)bit;
        int count = h->count[length];
        if (code - count < first) {
            *symbol = h->symbol[index + (code - first)];
            return 0;
        }
        index += count;
        first += count;
        first <<= 1;
        code <<= 1;
    }
    return GZIP_CORRUPT;
}

static const short length_base[29] = {3, 4, 5, 6, 7, 8, 9, 10, 11, 13, 15, 17, 19, 23, 27, 31,
                                      35, 43, 51, 59, 67, 83, 99, 115, 131, 163, 195, 227, 258};
static const short length_extra[29] = {0, 0, 0, 0, 0, 0, 0, 0, 1, 1, 1, 1, 2, 2, 2, 2,
                                       3, 3, 3, 3, 4, 4, 4, 4, 5, 5, 5, 5, 0};
static const short distance_base[30] = {1, 2, 3, 4, 5, 7, 9, 13, 17, 25, 33, 49, 65, 97, 129,
                                        193, 257, 385, 513, 769, 1025, 1537, 2049, 3073, 4097,
                                        6145, 8193, 12289, 16385, 24577};
static const short distance_extra[30] = {0, 0, 0, 0, 1, 1, 2, 2, 3, 3, 4, 4, 5, 5, 6,
                                         6, 7, 7, 8, 8, 9, 9, 10, 10, 11, 11, 12, 12, 13, 13};

// A block's literals and matches, until its end symbol.
static int codes(Inflate *d, const Huffman *literals, const Huffman *distances) {
    for (;;) {
        int symbol, error = decode(d, literals, &symbol);
        if (error) return error;
        if (symbol < 256) {
            if ((error = put(d, (unsigned char)symbol))) return error;
            continue;
        }
        if (symbol == 256) return 0;
        symbol -= 257;
        if (symbol >= 29) return GZIP_CORRUPT;
        uint32_t extra;
        if ((error = take_bits(d, length_extra[symbol], &extra))) return error;
        size_t length = (size_t)length_base[symbol] + extra;
        if ((error = decode(d, distances, &symbol))) return error;
        if (symbol >= 30) return GZIP_CORRUPT;
        if ((error = take_bits(d, distance_extra[symbol], &extra))) return error;
        size_t distance = (size_t)distance_base[symbol] + extra;
        // Within this member's output, and within the window.
        if (distance > d->size || distance > WINDOW) return GZIP_CORRUPT;
        for (; length; --length)
            if ((error = put(d, d->window[(d->written - distance) % WINDOW]))) return error;
    }
}

static int stored(Inflate *d) {
    d->bits = 0; // to the next byte
    d->count = 0;
    uint32_t length, complement;
    int error = take_bits(d, 16, &length);
    if (!error) error = take_bits(d, 16, &complement);
    if (error) return error;
    if ((length ^ 0xffff) != complement) return GZIP_CORRUPT;
    for (; length; --length) {
        int byte = next_byte(d);
        if (byte < 0) return d->error ? d->error : GZIP_TRUNCATED;
        if ((error = put(d, (unsigned char)byte))) return error;
    }
    return 0;
}

static int fixed(Inflate *d) {
    // The fixed code (RFC 1951, section 3.2.6), made again for each such block: they are short.
    Huffman literals, distances;
    unsigned char lengths[MAX_LITERALS];
    int i = 0;
    for (; i < 144; ++i) lengths[i] = 8;
    for (; i < 256; ++i) lengths[i] = 9;
    for (; i < 280; ++i) lengths[i] = 7;
    for (; i < MAX_LITERALS; ++i) lengths[i] = 8;
    build(&literals, lengths, MAX_LITERALS);
    for (i = 0; i < MAX_DISTANCES; ++i) lengths[i] = 5;
    build(&distances, lengths, MAX_DISTANCES);
    return codes(d, &literals, &distances);
}

static int dynamic(Inflate *d) {
    static const unsigned char order[MAX_CODE_LENGTHS] = {16, 17, 18, 0, 8, 7, 9, 6, 10, 5, 11, 4, 12, 3, 13, 2, 14, 1, 15};
    uint32_t nlen, ndist, ncode;
    int error = take_bits(d, 5, &nlen);
    if (!error) error = take_bits(d, 5, &ndist);
    if (!error) error = take_bits(d, 4, &ncode);
    if (error) return error;
    nlen += 257, ndist += 1, ncode += 4;
    if (nlen > 286 || ndist > MAX_DISTANCES) return GZIP_CORRUPT;
    unsigned char lengths[MAX_LITERALS + MAX_DISTANCES] = {0};
    for (uint32_t i = 0; i < ncode; ++i) {
        uint32_t length;
        if ((error = take_bits(d, 3, &length))) return error;
        lengths[order[i]] = (unsigned char)length;
    }
    Huffman lencode, literals, distances;
    if ((error = build(&lencode, lengths, MAX_CODE_LENGTHS))) return error;
    memset(lengths, 0, MAX_CODE_LENGTHS);
    for (uint32_t i = 0; i < nlen + ndist;) {
        int symbol;
        if ((error = decode(d, &lencode, &symbol))) return error;
        if (symbol < 16) {
            lengths[i++] = (unsigned char)symbol;
            continue;
        }
        unsigned char repeated = 0;
        uint32_t times;
        if (symbol == 16) {
            if (!i) return GZIP_CORRUPT;
            repeated = lengths[i - 1];
            error = take_bits(d, 2, &times), times += 3;
        } else if (symbol == 17) {
            error = take_bits(d, 3, &times), times += 3;
        } else {
            error = take_bits(d, 7, &times), times += 11;
        }
        if (error) return error;
        if (i + times > nlen + ndist) return GZIP_CORRUPT;
        while (times--) lengths[i++] = repeated;
    }
    if (!lengths[256]) return GZIP_CORRUPT; // a block that cannot end
    if ((error = build(&literals, lengths, (int)nlen)) || (error = build(&distances, lengths + nlen, (int)ndist)))
        return error;
    return codes(d, &literals, &distances);
}

static int deflate_member(Inflate *d) {
    for (uint32_t last = 0; !last;) {
        uint32_t type;
        int error = take_bits(d, 1, &last);
        if (!error) error = take_bits(d, 2, &type);
        if (error) return error;
        switch (type) {
        case 0: error = stored(d); break;
        case 1: error = fixed(d); break;
        case 2: error = dynamic(d); break;
        default: return GZIP_CORRUPT;
        }
        if (error) return error;
    }
    return flush(d);
}

// `n` bytes of the input, little-endian, to the next byte boundary first.
static int take_le(Inflate *d, int n, uint32_t *out) {
    *out = 0;
    for (int i = 0; i < n; ++i) {
        int byte = next_byte(d);
        if (byte < 0) return d->error ? d->error : GZIP_TRUNCATED;
        *out |= (uint32_t)byte << (8 * i);
    }
    return 0;
}

// Past a NUL-terminated field of the header.
static int skip_string(Inflate *d) {
    for (;;) {
        int byte = next_byte(d);
        if (byte < 0) return d->error ? d->error : GZIP_TRUNCATED;
        if (!byte) return 0;
    }
}

enum { FHCRC = 2, FEXTRA = 4, FNAME = 8, FCOMMENT = 16 };

// A member's header, its first byte (0x1f) read already.
static int header(Inflate *d) {
    uint32_t rest, extra;
    int error = take_le(d, 3, &rest);
    if (error) return error;
    if ((rest & 0xff) != 0x8b || ((rest >> 8) & 0xff) != 8) return GZIP_NOT_GZIP;
    unsigned flags = (rest >> 16) & 0xff;
    if (flags & 0xe0) return GZIP_CORRUPT;
    if ((error = take_le(d, 4, &extra)) || (error = take_le(d, 2, &extra))) return error; // time, flags, OS
    if (flags & FEXTRA) {
        if ((error = take_le(d, 2, &extra))) return error;
        for (; extra; --extra)
            if (next_byte(d) < 0) return d->error ? d->error : GZIP_TRUNCATED;
    }
    if ((flags & FNAME) && (error = skip_string(d))) return error;
    if ((flags & FCOMMENT) && (error = skip_string(d))) return error;
    if ((flags & FHCRC) && (error = take_le(d, 2, &extra))) return error;
    return 0;
}

int gzip_magic(const unsigned char *bytes, size_t size) { return size >= 2 && bytes[0] == 0x1f && bytes[1] == 0x8b; }

int gzip_decode(const ByteSource *source, const ByteSink *sink) {
    // The state is about 100 KiB: on the heap, not on a caller's stack.
    Inflate *d = malloc(sizeof(*d));
    if (!d) return GZIP_NO_MEMORY;
    memset(d, 0, sizeof(*d) - sizeof(d->window));
    d->source = source;
    d->sink = sink;
    int error = 0, members = 0;
    for (;;) {
        int first = next_byte(d);
        if (first < 0) {
            error = d->error ? d->error : members ? 0 : GZIP_NOT_GZIP;
            break;
        }
        if (first != 0x1f) {
            error = members ? GZIP_CORRUPT : GZIP_NOT_GZIP;
            break;
        }
        if ((error = header(d))) break;
        d->bits = 0, d->count = 0, d->crc = 0, d->size = 0, d->written = d->flushed = 0;
        if ((error = deflate_member(d))) break;
        d->bits = 0, d->count = 0; // the trailer starts on a byte
        uint32_t crc, size;
        if ((error = take_le(d, 4, &crc)) || (error = take_le(d, 4, &size))) break;
        if (crc != d->crc || size != d->size) {
            error = GZIP_CHECK;
            break;
        }
        members++;
    }
    free(d);
    return error;
}

const char *gzip_error(int error) {
    switch (error) {
    case GZIP_NOT_GZIP: return "not gzip";
    case GZIP_CORRUPT: return "corrupt gzip data";
    case GZIP_TRUNCATED: return "the gzip data ends early";
    case GZIP_CHECK: return "the gzip data does not match its checksum";
    case GZIP_NO_MEMORY: return "no memory to decode gzip data";
    case GZIP_READ: return "cannot read the archive";
    default: return "cannot read the gzip data";
    }
}

uint32_t crc32_update(uint32_t crc, const void *data, size_t size) {
    // Four bits at a time, from the CRC of each nibble (polynomial 0xedb88320, reflected).
    static const uint32_t nibble[16] = {
        0x00000000, 0x1db71064, 0x3b6e20c8, 0x26d930ac, 0x76dc4190, 0x6b6b51f4, 0x4db26158, 0x5005713c,
        0xedb88320, 0xf00f9344, 0xd6d6a3e8, 0xcb61b38c, 0x9b64c2b0, 0x86d3d2d4, 0xa00ae278, 0xbdbdf21c,
    };
    const unsigned char *bytes = data;
    crc = ~crc;
    while (size--) {
        crc ^= *bytes++;
        crc = nibble[crc & 15] ^ (crc >> 4);
        crc = nibble[crc & 15] ^ (crc >> 4);
    }
    return ~crc;
}
