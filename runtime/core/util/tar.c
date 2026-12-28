// A tar archive read as a stream (core/util/tar.h).

#include "tar.h"

#include <stdlib.h>
#include <string.h>

enum { BLOCK = 512 };

typedef enum { HEADER, DATA, TEXT, PADDING, END } State;

// What an extension (a GNU long name, a pax record) says of the next entry.
typedef struct {
    char *path, *link;
    int has_size, has_uid, has_gid, has_mtime;
    uint64_t size;
    uint32_t uid, gid;
    int64_t mtime;
} Pending;

struct TarReader {
    const TarVisitor *visitor;
    int error; // once set, every call returns it
    State state;
    unsigned char block[BLOCK];
    size_t filled;
    uint64_t size;      // of the entry's data
    uint64_t remaining; // of them, not read yet
    size_t padding;     // after it, to the next block
    int deliver;        // the data go to the visitor (a file's)
    char kind;          // TEXT's: 'L', 'K', 'x' or 'g'
    char *text;
    size_t text_used;
    Pending pending;
    char *where;
};

static void clear_pending(Pending *pending) {
    free(pending->path);
    free(pending->link);
    *pending = (Pending){0};
}

static int fail(TarReader *reader, int error) { return reader->error = error; }

// A numeric field: octal digits, with spaces and NULs around them, or GNU's base-256 (the first
// byte's high bit set). 0, or TAR_CORRUPT.
static int number(const unsigned char *field, size_t length, uint64_t *out) {
    uint64_t value = 0;
    if (field[0] & 0x80) {
        if (field[0] & 0x40) return TAR_CORRUPT; // negative
        value = field[0] & 0x3f;
        for (size_t i = 1; i < length; ++i) {
            if (value >> 56) return TAR_CORRUPT;
            value = value << 8 | field[i];
        }
        *out = value;
        return 0;
    }
    size_t i = 0;
    while (i < length && (field[i] == ' ' || field[i] == 0)) ++i;
    if (i == length) {
        *out = 0;
        return 0;
    }
    for (; i < length && field[i] >= '0' && field[i] <= '7'; ++i) {
        if (value >> 61) return TAR_CORRUPT;
        value = value * 8 + (uint64_t)(field[i] - '0');
    }
    for (; i < length; ++i)
        if (field[i] != ' ' && field[i] != 0) return TAR_CORRUPT;
    *out = value;
    return 0;
}

static char *copy(const void *bytes, size_t length) {
    char *text = malloc(length + 1);
    if (text) {
        memcpy(text, bytes, length);
        text[length] = 0;
    }
    return text;
}

static size_t field_length(const unsigned char *field, size_t length) {
    const unsigned char *end = memchr(field, 0, length);
    return end ? (size_t)(end - field) : length;
}

// `path` made safe in place (core/util/tar.h). 0, or TAR_UNSAFE for one with "..".
static int make_safe(char *path) {
    char *out = path;
    const char *part = path;
    while (*part) {
        size_t length = strcspn(part, "/");
        if (length == 2 && part[0] == '.' && part[1] == '.') return TAR_UNSAFE;
        if (length && !(length == 1 && part[0] == '.')) {
            if (out != path) *out++ = '/';
            memmove(out, part, length);
            out += length;
        }
        part += length;
        while (*part == '/') ++part;
    }
    *out = 0;
    return 0;
}

// The pax records of an 'x' header (POSIX.1-2001: "LENGTH KEY=VALUE\n" each), into the pending
// extension. Keys this reader has no use for are passed over.
static int pax_records(TarReader *reader) {
    const char *text = reader->text, *end = text + reader->text_used;
    Pending *pending = &reader->pending;
    while (text < end) {
        size_t length = 0;
        const char *at = text;
        while (at < end && *at >= '0' && *at <= '9') {
            length = length * 10 + (size_t)(*at++ - '0');
            if (length > TAR_TEXT_MAX) return TAR_CORRUPT;
        }
        // A record is at least its length, the space and the newline.
        if (at == text || at == end || *at != ' ' || length < (size_t)(at - text) + 2 ||
            length > (size_t)(end - text) || text[length - 1] != '\n')
            return TAR_CORRUPT;
        const char *key = at + 1, *record_end = text + length - 1;
        const char *equals = memchr(key, '=', (size_t)(record_end - key));
        if (!equals) return TAR_CORRUPT;
        size_t key_length = (size_t)(equals - key);
        const char *value = equals + 1;
        size_t value_length = (size_t)(record_end - value);
        char **string = NULL;
        if (key_length == 4 && !memcmp(key, "path", 4)) string = &pending->path;
        else if (key_length == 8 && !memcmp(key, "linkpath", 8)) string = &pending->link;
        if (string) {
            free(*string);
            if (!(*string = copy(value, value_length))) return TAR_NO_MEMORY;
        } else {
            // A decimal number: size, uid, gid, or mtime (whose fraction is dropped).
            int which = key_length == 4 && !memcmp(key, "size", 4)    ? 1
                        : key_length == 3 && !memcmp(key, "uid", 3)   ? 2
                        : key_length == 3 && !memcmp(key, "gid", 3)   ? 3
                        : key_length == 5 && !memcmp(key, "mtime", 5) ? 4
                                                                      : 0;
            if (which) {
                uint64_t number = 0;
                size_t i = 0;
                int negative = which == 4 && value_length && value[0] == '-';
                for (i = (size_t)negative; i < value_length && value[i] >= '0' && value[i] <= '9'; ++i) {
                    if (number > UINT64_MAX / 10 - 9) return TAR_CORRUPT;
                    number = number * 10 + (uint64_t)(value[i] - '0');
                }
                if (i == (size_t)negative || (i < value_length && !(which == 4 && value[i] == '.')))
                    return TAR_CORRUPT;
                if (which == 1) pending->size = number, pending->has_size = 1;
                else if (which == 2 && number <= UINT32_MAX) pending->uid = (uint32_t)number, pending->has_uid = 1;
                else if (which == 3 && number <= UINT32_MAX) pending->gid = (uint32_t)number, pending->has_gid = 1;
                else if (which == 4 && number <= INT64_MAX)
                    pending->mtime = negative ? -(int64_t)number : (int64_t)number, pending->has_mtime = 1;
                else return TAR_CORRUPT;
            }
        }
        text += length;
    }
    return 0;
}

// The end of an extension's text.
static int text_done(TarReader *reader) {
    size_t used = reader->text_used;
    int error = 0;
    switch (reader->kind) {
    case 'L':
    case 'K': { // a GNU long name or link, NUL-terminated within its data
        char **string = reader->kind == 'L' ? &reader->pending.path : &reader->pending.link;
        free(*string);
        const char *nul = memchr(reader->text, 0, used);
        if (!(*string = copy(reader->text, nul ? (size_t)(nul - reader->text) : used))) error = TAR_NO_MEMORY;
        break;
    }
    case 'x': error = pax_records(reader); break;
    default: break; // 'g': global records, which say nothing this reader keeps
    }
    free(reader->text);
    reader->text = NULL;
    reader->text_used = 0;
    return error;
}

static void after(TarReader *reader, uint64_t size) {
    reader->padding = (size_t)((BLOCK - size % BLOCK) % BLOCK);
    reader->state = reader->padding ? PADDING : HEADER;
}

// One entry's header, whole, in reader->block.
static int header(TarReader *reader) {
    const unsigned char *h = reader->block;
    static const unsigned char zero[BLOCK];
    if (!memcmp(h, zero, BLOCK)) {
        // The end of the archive (the second zero block, and what pads the last record, follow).
        if (reader->pending.path || reader->pending.link) return TAR_TRUNCATED;
        reader->state = END;
        return 0;
    }
    uint64_t checksum, size;
    if (number(h + 148, 8, &checksum)) return TAR_CORRUPT;
    uint64_t sum = 0;
    int64_t signed_sum = 0;
    for (size_t i = 0; i < BLOCK; ++i) {
        unsigned char byte = i >= 148 && i < 156 ? ' ' : h[i];
        sum += byte;
        signed_sum += (signed char)byte;
    }
    if (checksum != sum && (int64_t)checksum != signed_sum) return TAR_CORRUPT;
    if (number(h + 124, 12, &size)) return TAR_CORRUPT;
    char type = (char)h[156];
    if (type == 'L' || type == 'K' || type == 'x' || type == 'g') {
        if (size > TAR_TEXT_MAX) return TAR_TOO_LONG;
        if (!(reader->text = malloc((size_t)size + 1))) return TAR_NO_MEMORY;
        reader->kind = type;
        reader->remaining = size;
        reader->state = TEXT;
        if (!size) {
            int error = text_done(reader);
            if (error) return error;
            reader->state = HEADER;
        }
        return 0;
    }

    Pending *pending = &reader->pending;
    char *path = pending->path, *link = pending->link;
    pending->path = pending->link = NULL;
    // The name: an extension's, else ustar's prefix and name.
    if (!path) {
        size_t name = field_length(h, 100);
        int ustar = !memcmp(h + 257, "ustar", 6); // POSIX's, whose prefix is a field
        size_t prefix = ustar ? field_length(h + 345, 155) : 0;
        if ((path = malloc(prefix + 1 + name + 1))) {
            memcpy(path, h + 345, prefix);
            if (prefix) path[prefix++] = '/';
            memcpy(path + prefix, h, name);
            path[prefix + name] = 0;
        }
    }
    if (!link && path) link = copy(h + 157, field_length(h + 157, 100));
    uint64_t mode, uid, gid, mtime, major, minor;
    int error = !path || !link ? TAR_NO_MEMORY : 0;
    if (!error && (number(h + 100, 8, &mode) || number(h + 108, 8, &uid) || number(h + 116, 8, &gid) ||
                   number(h + 136, 12, &mtime) || number(h + 329, 8, &major) || number(h + 337, 8, &minor)))
        error = TAR_CORRUPT;
    TarEntry entry = {0};
    if (!error) {
        size_t length = strlen(path);
        int slash = length && path[length - 1] == '/';
        switch (type) {
        case '0': case 0: case '7': entry.type = slash ? TAR_DIRECTORY : TAR_FILE; break;
        case '1': entry.type = TAR_HARDLINK; break;
        case '2': entry.type = TAR_SYMLINK; break;
        case '3': entry.type = TAR_CHARACTER; break;
        case '4': entry.type = TAR_BLOCK; break;
        case '5': entry.type = TAR_DIRECTORY; break;
        case '6': entry.type = TAR_FIFO; break;
        default: error = TAR_UNSUPPORTED;
        }
    }
    free(reader->where);
    reader->where = path ? copy(path, strlen(path)) : NULL;
    if (!error) error = make_safe(path);
    if (!error && entry.type == TAR_HARDLINK) error = make_safe(link);
    if (!error && ((entry.type == TAR_SYMLINK && !*link) || (entry.type == TAR_HARDLINK && !*link) ||
                   (entry.type != TAR_DIRECTORY && !*path) || uid > UINT32_MAX || gid > UINT32_MAX ||
                   major > UINT32_MAX || minor > UINT32_MAX || mtime > INT64_MAX))
        error = TAR_CORRUPT;
    if (!error) {
        entry.path = path;
        entry.link = link;
        entry.mode = (uint32_t)(mode & 07777);
        entry.uid = pending->has_uid ? pending->uid : (uint32_t)uid;
        entry.gid = pending->has_gid ? pending->gid : (uint32_t)gid;
        entry.mtime = pending->has_mtime ? pending->mtime : (int64_t)mtime;
        size = pending->has_size ? pending->size : size;
        entry.size = entry.type == TAR_FILE ? size : 0;
        entry.major = (uint32_t)major;
        entry.minor = (uint32_t)minor;
        error = reader->visitor->entry(reader->visitor->context, &entry);
    }
    free(path);
    free(link);
    clear_pending(pending);
    if (error) return error;
    // A file's data go to the visitor; any other entry's (a hard link's, in some archives) are passed over.
    reader->deliver = entry.type == TAR_FILE;
    reader->size = reader->remaining = size;
    if (size) {
        reader->state = DATA;
    } else {
        if (reader->deliver && (error = reader->visitor->end(reader->visitor->context))) return error;
        reader->state = HEADER;
    }
    return 0;
}

int tar_reader_write(void *reader_, const void *data, size_t size) {
    TarReader *reader = reader_;
    const unsigned char *bytes = data;
    while (!reader->error && size) {
        size_t take = 0;
        int error = 0;
        switch (reader->state) {
        case HEADER:
            take = BLOCK - reader->filled < size ? BLOCK - reader->filled : size;
            memcpy(reader->block + reader->filled, bytes, take);
            reader->filled += take;
            if (reader->filled == BLOCK) {
                reader->filled = 0;
                error = header(reader);
            }
            break;
        case DATA:
            take = reader->remaining < size ? (size_t)reader->remaining : size;
            if (reader->deliver) error = reader->visitor->data(reader->visitor->context, bytes, take);
            reader->remaining -= take;
            if (!error && !reader->remaining) {
                if (reader->deliver) error = reader->visitor->end(reader->visitor->context);
                after(reader, reader->size);
            }
            break;
        case TEXT:
            take = reader->remaining < size ? (size_t)reader->remaining : size;
            memcpy(reader->text + reader->text_used, bytes, take);
            reader->text_used += take;
            reader->remaining -= take;
            if (!reader->remaining) {
                reader->text[reader->text_used] = 0;
                size_t length = reader->text_used;
                error = text_done(reader);
                if (!error) after(reader, length);
            }
            break;
        case PADDING:
            take = reader->padding < size ? reader->padding : size;
            reader->padding -= take;
            if (!reader->padding) reader->state = HEADER;
            break;
        case END:
            take = size; // what pads the archive's last record
            break;
        }
        if (error) return fail(reader, error);
        bytes += take;
        size -= take;
    }
    return reader->error;
}

int tar_reader_finish(TarReader *reader) {
    if (reader->error) return reader->error;
    if (reader->state == END || (reader->state == HEADER && !reader->filled && !reader->pending.path &&
                                 !reader->pending.link && !reader->pending.has_size))
        return 0;
    return fail(reader, TAR_TRUNCATED);
}

TarReader *tar_reader_new(const TarVisitor *visitor) {
    TarReader *reader = calloc(1, sizeof(*reader));
    if (reader) reader->visitor = visitor;
    return reader;
}

const char *tar_reader_where(const TarReader *reader) { return reader->where ? reader->where : ""; }

void tar_reader_free(TarReader *reader) {
    if (!reader) return;
    clear_pending(&reader->pending);
    free(reader->text);
    free(reader->where);
    free(reader);
}

const char *tar_error(int error) {
    switch (error) {
    case TAR_CORRUPT: return "not a tar archive, or a damaged one";
    case TAR_TRUNCATED: return "the tar archive ends inside an entry";
    case TAR_UNSAFE: return "a name in the tar archive reaches above its root (..)";
    case TAR_UNSUPPORTED: return "the tar archive holds an entry of a kind vmia does not know";
    case TAR_NO_MEMORY: return "no memory to read the tar archive";
    case TAR_TOO_LONG: return "a name in the tar archive is too long";
    default: return "cannot read the tar archive";
    }
}
