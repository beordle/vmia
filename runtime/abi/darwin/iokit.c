#include "iokit.h"

#include <string.h>

enum { SIGNATURE = 0xd3, DICTIONARY = 0x01000000u, ARRAY = 0x02000000u, SET = 0x03000000u,
       NUMBER = 0x04000000u, SYMBOL = 0x08000000u, STRING = 0x09000000u, DATA = 0x0a000000u,
       BOOLEAN = 0x0b000000u, OBJECT = 0x0c000000u, END = 0x80000000u, LENGTH = 0x00ffffffu };

int darwin_iokit_method(const uint8_t *bytes, size_t size, DarwinIOMethod *method) {
    uint64_t address, capacity;
    return darwin_iokit_method_output(bytes, size, method, &address, &capacity) && !capacity;
}

int darwin_iokit_method_output(const uint8_t *bytes, size_t size, DarwinIOMethod *method,
                               uint64_t *address, uint64_t *capacity) {
    enum { SCALAR_MAX = 16, FIXED = 52 };
    if (size < FIXED) return 0;
    *method = (DarwinIOMethod){.scalars = bytes + 8};
    memcpy(&method->selector, bytes, 4);
    memcpy(&method->scalar_count, bytes + 4, 4);
    if (method->scalar_count > SCALAR_MAX || method->scalar_count * 8 > size - FIXED) return 0;
    size_t offset = 8 + method->scalar_count * 8;
    memcpy(&method->input_size, bytes + offset, 4);
    if (method->input_size > DARWIN_IO_INBAND_MAX) return 0;
    size_t padded = (method->input_size + 3u) & ~3u;
    if (padded != size - FIXED - method->scalar_count * 8) return 0;
    method->input = bytes + offset + 4;
    const uint8_t *tail = method->input + padded;
    uint64_t ool_in_size;
    memcpy(&ool_in_size, tail + 8, sizeof(ool_in_size));
    memcpy(address, tail + 24, sizeof(*address));
    memcpy(capacity, tail + 32, sizeof(*capacity));
    memcpy(&method->output_size, tail + 16, 4);
    memcpy(&method->output_scalars, tail + 20, 4);
    if (ool_in_size || (*capacity && (!*address || method->output_size))) return 0;
    return method->output_size <= DARWIN_IO_INBAND_MAX && method->output_scalars <= SCALAR_MAX;
}

uint32_t darwin_iokit_framebuffer_swap(const uint8_t *bytes, size_t size, uint32_t swap, uint32_t *surface) {
    // The 25A362 framework passes this 0x548-byte record to external method 5.
    // WindowServer populates additional swap metadata (timestamps, fences, flags,
    // color/layer attributes) beyond the primary swap id and layer 0 surface id.
    enum { SIZE = 0x548, SWAP = 0x98, SURFACE = 0x9c };
    if (size != SIZE) return DARWIN_IO_RETURN_BAD_ARGUMENT;
    uint32_t supplied_swap;
    memcpy(&supplied_swap, bytes + SWAP, sizeof(supplied_swap));
    if (!swap || supplied_swap != swap) return DARWIN_IO_RETURN_BAD_ARGUMENT;
    memcpy(surface, bytes + SURFACE, sizeof(*surface));
    return 0;
}

static const char *counted_string(const uint8_t *bytes, size_t count) {
    return count && memchr(bytes, 0, count) == bytes + count - 1 ? (const char *)bytes : NULL;
}

const char *darwin_iokit_read_string(const uint8_t **bytes, size_t *size, size_t max) {
    uint32_t offset, count;
    if (*size < 8) return NULL;
    memcpy(&offset, *bytes, 4);
    memcpy(&count, *bytes + 4, 4);
    if (offset || count > max || 8 + ((count + 3) & ~3u) > *size) return NULL;
    const char *name = counted_string(*bytes + 8, count);
    *bytes += 8 + ((count + 3) & ~3u);
    *size -= 8 + ((count + 3) & ~3u);
    return name;
}

const char *darwin_iokit_string(const uint8_t *bytes, size_t size, size_t max) {
    const char *name = darwin_iokit_read_string(&bytes, &size, max);
    return size ? NULL : name;
}

static const uint8_t *read_binary(const uint8_t **bytes, size_t *size, uint32_t *tag) {
    if (*size < 4) return NULL;
    memcpy(tag, *bytes, 4);
    // A number's low bits describe its integer width. Its value occupies eight bytes.
    uint32_t padded = (*tag & ~(END | LENGTH)) == NUMBER ? 8 : ((*tag & LENGTH) + 3) & ~3u;
    if (padded > *size - 4) return NULL;
    const uint8_t *value = *bytes + 4;
    *bytes += 4 + padded;
    *size -= 4 + padded;
    return value;
}

typedef struct {
    uint32_t type, width;
    uint64_t number;
    const char *symbol;
} DarwinBinaryObject;

typedef struct {
    DarwinBinaryObject items[512];
    size_t count;
} DarwinBinaryTable;

static int parse_binary_value(const uint8_t **bytes, size_t *size, int depth, DarwinBinaryTable *table,
                              uint32_t *out_tag, const DarwinBinaryObject **out_obj) {
    if (depth > 8 || *size < 4) return 0;
    uint32_t tag;
    memcpy(&tag, *bytes, 4);
    *bytes += 4;
    *size -= 4;
    if (out_tag) *out_tag = tag;
    uint32_t type = tag & ~(END | LENGTH);
    uint32_t len = tag & LENGTH;
    if (type == OBJECT) {
        if (!table) return 1;
        if (len >= table->count) return 0;
        if (out_obj) *out_obj = &table->items[len];
        return 1;
    }
    size_t slot = 0;
    if (table) {
        if (table->count >= sizeof(table->items) / sizeof(table->items[0])) return 0;
        slot = table->count++;
        table->items[slot] = (DarwinBinaryObject){.type = type};
    }
    if (type == DICTIONARY || type == ARRAY || type == SET) {
        size_t items = type == DICTIONARY ? (size_t)len * 2 : (size_t)len;
        for (size_t i = 0; i < items; ++i)
            if (!parse_binary_value(bytes, size, depth + 1, table, NULL, NULL)) return 0;
        if (out_obj) *out_obj = table ? &table->items[slot] : NULL;
        return 1;
    }
    if (type == BOOLEAN) {
        if (table) table->items[slot].number = len != 0;
        if (out_obj) *out_obj = table ? &table->items[slot] : NULL;
        return 1;
    }
    if (type == NUMBER) {
        if (*size < 8) return 0;
        if (table) {
            table->items[slot].width = len;
            memcpy(&table->items[slot].number, *bytes, 8);
        }
        *bytes += 8;
        *size -= 8;
        if (out_obj) *out_obj = table ? &table->items[slot] : NULL;
        return 1;
    }
    if (type != SYMBOL && type != STRING && type != DATA) return 0;
    size_t padded = (len + 3u) & ~3u;
    if (padded > *size) return 0;
    if (table && type == SYMBOL) table->items[slot].symbol = counted_string(*bytes, len);
    *bytes += padded;
    *size -= padded;
    if (out_obj) *out_obj = table ? &table->items[slot] : NULL;
    return 1;
}

static int skip_binary_value(const uint8_t **bytes, size_t *size, int depth, uint32_t *out_tag) {
    return parse_binary_value(bytes, size, depth, NULL, out_tag, NULL);
}

static int parse_plane_dict(const uint8_t **bytes, size_t *size, DarwinBinaryTable *table,
                            uint32_t *out_tag, DarwinSurfacePlaneLayout *plane) {
    uint32_t tag;
    if (*size < 4) return 0;
    memcpy(&tag, *bytes, 4);
    *bytes += 4;
    *size -= 4;
    if (out_tag) *out_tag = tag;
    uint32_t type = tag & ~(END | LENGTH);
    uint32_t count = tag & LENGTH;
    if (type != DICTIONARY || count > 32) return 0;
    if (table->count >= sizeof(table->items) / sizeof(table->items[0])) return 0;
    table->items[table->count++] = (DarwinBinaryObject){.type = DICTIONARY};
    *plane = (DarwinSurfacePlaneLayout){0};
    for (uint32_t i = 0; i < count; ++i) {
        uint32_t ktag, vtag;
        const DarwinBinaryObject *kobj = NULL, *vobj = NULL;
        if (!parse_binary_value(bytes, size, 1, table, &ktag, &kobj) ||
            (ktag & END) || !kobj || kobj->type != SYMBOL || !kobj->symbol)
            return 0;
        if (!parse_binary_value(bytes, size, 1, table, &vtag, &vobj) || !vobj)
            return 0;
        if ((vtag & END) != (i + 1 == count ? END : 0)) return 0;
        if (vobj->type != NUMBER) continue;
        const char *k = kobj->symbol;
        if (!strcmp(k, "IOSurfacePlaneWidth")) plane->width = (uint32_t)vobj->number;
        else if (!strcmp(k, "IOSurfacePlaneHeight")) plane->height = (uint32_t)vobj->number;
        else if (!strcmp(k, "IOSurfacePlaneBytesPerElement")) plane->bytes_per_element = (uint32_t)vobj->number;
        else if (!strcmp(k, "IOSurfacePlaneBytesPerRow")) plane->bytes_per_row = (uint32_t)vobj->number;
        else if (!strcmp(k, "IOSurfacePlaneOffset")) plane->offset = vobj->number;
        else if (!strcmp(k, "IOSurfacePlaneSize")) plane->size = vobj->number;
    }
    return 1;
}

uint32_t darwin_iokit_surface_layout(const uint8_t *bytes, size_t size, uint64_t page, DarwinSurfaceLayout *out) {
    enum { WIDTH, HEIGHT, ELEMENT, ROW, ALLOCATION, FORMAT, NAME, CASTING, PLANES, KEYS };
    static const char *const keys[KEYS] = {
        [WIDTH] = "IOSurfaceWidth", [HEIGHT] = "IOSurfaceHeight", [ELEMENT] = "IOSurfaceBytesPerElement",
        [ROW] = "IOSurfaceBytesPerRow", [ALLOCATION] = "IOSurfaceAllocSize", [FORMAT] = "IOSurfacePixelFormat",
        [NAME] = "IOSurfaceName", [CASTING] = "IOSurfacePixelSizeCastingAllowed",
        [PLANES] = "IOSurfacePlaneInfo",
    };
    uint32_t signature, dictionary;
    if (size < 8) return DARWIN_IO_RETURN_BAD_ARGUMENT;
    memcpy(&signature, bytes, 4);
    memcpy(&dictionary, bytes + 4, 4);
    uint32_t count = dictionary & LENGTH;
    if (signature != SIGNATURE || (dictionary & ~LENGTH) != (END | DICTIONARY) || !count)
        return DARWIN_IO_RETURN_BAD_ARGUMENT;
    if (count > 64) return DARWIN_IO_RETURN_UNSUPPORTED;
    bytes += 8;
    size -= 8;
    DarwinBinaryTable table = {.count = 1, .items = {{.type = DICTIONARY}}};
    uint64_t values[KEYS] = {0};
    values[CASTING] = 1;
    unsigned seen = 0;
    uint32_t plane_count = 0;
    DarwinSurfacePlaneLayout planes[DARWIN_SURFACE_MAX_PLANES] = {{0}};
    for (uint32_t i = 0; i < count; ++i) {
        uint32_t tag;
        const DarwinBinaryObject *key_obj = NULL, *val_obj = NULL;
        if (!parse_binary_value(&bytes, &size, 0, &table, &tag, &key_obj) ||
            (tag & END) || !key_obj || key_obj->type != SYMBOL || !key_obj->symbol)
            return DARWIN_IO_RETURN_BAD_ARGUMENT;
        const char *key = key_obj->symbol;
        unsigned field = 0;
        while (field < KEYS && strcmp(keys[field], key)) ++field;
        uint32_t end = i + 1 == count ? END : 0;
        if (field == PLANES) {
            if (seen & (1u << field)) return DARWIN_IO_RETURN_BAD_ARGUMENT;
            seen |= 1u << field;
            if (size < 4) return DARWIN_IO_RETURN_BAD_ARGUMENT;
            uint32_t atag;
            memcpy(&atag, bytes, 4);
            bytes += 4;
            size -= 4;
            uint32_t atype = atag & ~(END | LENGTH);
            uint32_t alen = atag & LENGTH;
            if (atype != ARRAY || (atag & END) != end || !alen || alen > DARWIN_SURFACE_MAX_PLANES)
                return DARWIN_IO_RETURN_BAD_ARGUMENT;
            if (table.count >= sizeof(table.items) / sizeof(table.items[0])) return DARWIN_IO_RETURN_BAD_ARGUMENT;
            table.items[table.count++] = (DarwinBinaryObject){.type = ARRAY};
            for (uint32_t p = 0; p < alen; ++p) {
                uint32_t ptag = 0;
                if (!parse_plane_dict(&bytes, &size, &table, &ptag, &planes[p]) ||
                    (ptag & END) != (p + 1 == alen ? END : 0))
                    return DARWIN_IO_RETURN_BAD_ARGUMENT;
            }
            plane_count = alen;
            continue;
        }
        if (!parse_binary_value(&bytes, &size, 0, &table, &tag, &val_obj) || (tag & END) != end || !val_obj)
            return DARWIN_IO_RETURN_BAD_ARGUMENT;
        if (field == KEYS) continue;
        if (seen & (1u << field)) return DARWIN_IO_RETURN_BAD_ARGUMENT;
        seen |= 1u << field;
        if (field == NAME) {
            if (val_obj->type != DARWIN_IO_PROPERTY_STRING) return DARWIN_IO_RETURN_BAD_ARGUMENT;
            continue;
        }
        if (field == CASTING) {
            if (val_obj->type != BOOLEAN && val_obj->type != NUMBER) return DARWIN_IO_RETURN_BAD_ARGUMENT;
            values[CASTING] = val_obj->number != 0;
            continue;
        }
        if (val_obj->type != NUMBER ||
            (val_obj->width != 8 && val_obj->width != 16 && val_obj->width != 32 && val_obj->width != 64))
            return DARWIN_IO_RETURN_BAD_ARGUMENT;
        values[field] = val_obj->number;
    }
    uint64_t planes_end = 0;
    if (plane_count) {
        uint64_t cur_off = 0;
        for (uint32_t p = 0; p < plane_count; ++p) {
            DarwinSurfacePlaneLayout *pl = &planes[p];
            if (!pl->width || pl->width > DARWIN_SURFACE_MAX_DIMENSION ||
                !pl->height || pl->height > DARWIN_SURFACE_MAX_DIMENSION)
                return DARWIN_IO_RETURN_BAD_ARGUMENT;
            if (!pl->bytes_per_element) pl->bytes_per_element = 1;
            uint64_t min_row = (uint64_t)pl->width * pl->bytes_per_element;
            if (!pl->bytes_per_row)
                pl->bytes_per_row = (uint32_t)((min_row + DARWIN_SURFACE_ROW_ALIGNMENT - 1) & ~(uint64_t)(DARWIN_SURFACE_ROW_ALIGNMENT - 1));
            if (pl->bytes_per_row < min_row || pl->bytes_per_row > DARWIN_SURFACE_MAX_ROW)
                return DARWIN_IO_RETURN_BAD_ARGUMENT;
            uint64_t min_sz = (uint64_t)pl->bytes_per_row * pl->height;
            if (!pl->size || pl->size < min_sz) pl->size = min_sz;
            if (!pl->offset && p > 0) pl->offset = cur_off;
            cur_off = pl->offset + pl->size;
            if (cur_off > planes_end) planes_end = cur_off;
        }
        if (!values[WIDTH]) values[WIDTH] = planes[0].width;
        if (!values[HEIGHT]) values[HEIGHT] = planes[0].height;
        if (!(seen & (1u << ELEMENT))) values[ELEMENT] = planes[0].bytes_per_element;
        if (!(seen & (1u << ROW))) values[ROW] = planes[0].bytes_per_row;
    }
    if (!values[ELEMENT]) values[ELEMENT] = 4;
    if (size || !values[WIDTH] || values[WIDTH] > DARWIN_SURFACE_MAX_DIMENSION ||
        !values[HEIGHT] || values[HEIGHT] > DARWIN_SURFACE_MAX_DIMENSION ||
        !values[ELEMENT] || values[ELEMENT] > UINT8_MAX || values[FORMAT] > UINT32_MAX)
        return DARWIN_IO_RETURN_BAD_ARGUMENT;
    uint64_t row = values[ROW], minimum = values[WIDTH] * values[ELEMENT];
    if (!row) row = (minimum + DARWIN_SURFACE_ROW_ALIGNMENT - 1) & ~(uint64_t)(DARWIN_SURFACE_ROW_ALIGNMENT - 1);
    if (row < minimum || row > DARWIN_SURFACE_MAX_ROW) return DARWIN_IO_RETURN_BAD_ARGUMENT;
    uint64_t size_needed = row * values[HEIGHT];
    if (planes_end > size_needed) size_needed = planes_end;
    if (!plane_count && !(seen & (1u << ELEMENT)) && !(seen & (1u << ROW)) && values[ALLOCATION] && values[ALLOCATION] < size_needed) {
        values[ELEMENT] = 1;
        minimum = values[WIDTH];
        row = (minimum + DARWIN_SURFACE_ROW_ALIGNMENT - 1) & ~(uint64_t)(DARWIN_SURFACE_ROW_ALIGNMENT - 1);
        size_needed = row * values[HEIGHT];
    }
    uint64_t allocation = values[ALLOCATION] ? values[ALLOCATION] : size_needed;
    if (allocation < size_needed && !(seen & (1u << ELEMENT)) && !(seen & (1u << ROW))) allocation = size_needed;
    if (allocation < size_needed || allocation > (uint64_t)DARWIN_SURFACE_MAX_ROW * DARWIN_SURFACE_MAX_DIMENSION)
        return DARWIN_IO_RETURN_BAD_ARGUMENT;
    *out = (DarwinSurfaceLayout){
        .width = (uint32_t)values[WIDTH], .height = (uint32_t)values[HEIGHT],
        .bytes_per_element = (uint32_t)values[ELEMENT], .bytes_per_row = (uint32_t)row,
        .pixel_format = (uint32_t)values[FORMAT], .size = (allocation + page - 1) & ~(page - 1),
        .pixel_size_casting_allowed = (uint8_t)values[CASTING],
        .plane_count = plane_count >= 2 ? plane_count : 0,
    };
    for (uint32_t p = 0; p < out->plane_count; ++p) out->planes[p] = planes[p];
    return 0;
}

static int read_prop_match_value(const uint8_t **bytes, size_t *size, const char *pkey, int is_end,
                                 DarwinIOMatch *match) {
    if (strlen(pkey) >= DARWIN_IO_NAME_MAX || *size < 4 || match->prop_count >= DARWIN_IO_PROP_MATCH_MAX) return 0;
    uint32_t vtag;
    memcpy(&vtag, *bytes, 4);
    if ((vtag & END) != (is_end ? END : 0)) return 0;
    uint32_t vtype = vtag & ~(END | LENGTH);
    uint32_t vlen = vtag & LENGTH;
    DarwinIOPropMatch *pm = &match->props[match->prop_count];
    *pm = (DarwinIOPropMatch){0};
    memcpy(pm->key, pkey, strlen(pkey) + 1);
    if (vtype == BOOLEAN) {
        *bytes += 4;
        *size -= 4;
        pm->type = DARWIN_IO_PROPERTY_BOOL;
        pm->number = vlen != 0;
        match->prop_count++;
        return 1;
    }
    if (vtype == NUMBER && *size >= 12) {
        uint64_t val = 0;
        memcpy(&val, *bytes + 4, 8);
        *bytes += 12;
        *size -= 12;
        pm->type = DARWIN_IO_PROPERTY_NUMBER;
        pm->number = val;
        match->prop_count++;
        return 1;
    }
    if (vtype == STRING && vlen > 0 && vlen < DARWIN_IO_NAME_MAX) {
        size_t padded = (vlen + 3u) & ~(size_t)3u;
        if (*size < 4 + padded || memchr(*bytes + 4, 0, vlen)) return 0;
        pm->type = DARWIN_IO_PROPERTY_STRING;
        memcpy(pm->string, *bytes + 4, vlen);
        *bytes += 4 + padded;
        *size -= 4 + padded;
        match->prop_count++;
        return 1;
    }
    return 0;
}

int darwin_iokit_match(const uint8_t *bytes, size_t size, DarwinIOMatch *match, int flat_properties) {
    uint32_t signature, dictionary;
    if (size < 8) return 0;
    memcpy(&signature, bytes, 4);
    memcpy(&dictionary, bytes + 4, 4);
    uint32_t count = dictionary & LENGTH;
    if (signature != SIGNATURE || (dictionary & ~LENGTH) != (END | DICTIONARY) || !count || count > 32) return 0;
    bytes += 8;
    size -= 8;
    *match = (DarwinIOMatch){0};
    for (uint32_t i = 0; i < count; ++i) {
        uint32_t tag;
        const uint8_t *symbol = read_binary(&bytes, &size, &tag);
        if (!symbol || (tag & ~LENGTH) != SYMBOL) return 0;
        const char *key = counted_string(symbol, tag & LENGTH);
        if (!key) return 0;
        if (!strcmp(key, "IOPropertyMatch")) {
            const uint8_t *saved_bytes = bytes;
            size_t saved_size = size;
            if (size < 4) return 0;
            uint32_t dtag;
            memcpy(&dtag, bytes, 4);
            uint32_t dcount = dtag & LENGTH;
            if ((dtag & ~(END | LENGTH)) == DICTIONARY && (dtag & END) == (i + 1 == count ? END : 0) &&
                match->prop_count + dcount <= DARWIN_IO_PROP_MATCH_MAX) {
                bytes += 4;
                size -= 4;
                int ok = 1;
                for (uint32_t j = 0; j < dcount; ++j) {
                    uint32_t ktag;
                    const uint8_t *ksym = read_binary(&bytes, &size, &ktag);
                    if (!ksym || (ktag & ~LENGTH) != SYMBOL) { ok = 0; break; }
                    const char *pkey = counted_string(ksym, ktag & LENGTH);
                    if (!pkey || !read_prop_match_value(&bytes, &size, pkey, j + 1 == dcount, match)) { ok = 0; break; }
                }
                if (ok) continue;
            }
            bytes = saved_bytes;
            size = saved_size;
            if (!skip_binary_value(&bytes, &size, 0, &tag)) return 0;
            if ((tag & END) != (i + 1 == count ? END : 0)) return 0;
            match->unmatched = 1;
            continue;
        }
        if (!strcmp(key, "IORegistryEntryID")) {
            const uint8_t *saved_bytes = bytes;
            size_t saved_size = size;
            if (size >= 12) {
                uint32_t vtag;
                memcpy(&vtag, bytes, 4);
                if ((vtag & ~(END | LENGTH)) == NUMBER && (vtag & END) == (i + 1 == count ? END : 0)) {
                    uint64_t id = 0;
                    memcpy(&id, bytes + 4, 8);
                    bytes += 12;
                    size -= 12;
                    match->entry_id = id;
                    continue;
                }
            }
            bytes = saved_bytes;
            size = saved_size;
            if (!skip_binary_value(&bytes, &size, 0, &tag)) return 0;
            if ((tag & END) != (i + 1 == count ? END : 0)) return 0;
            match->unmatched = 1;
            continue;
        }
        char *output = NULL;
        if (!strcmp(key, "IOProviderClass")) output = match->provider_class;
        else if (!strcmp(key, "IOResourceMatch")) output = match->resource;
        else if (!strcmp(key, "IOPropertyExistsMatch")) output = match->property_exists;
        else if (!strcmp(key, "IONameMatch")) output = match->name;
        if (!output) {
            // IOBSDNameMatching emits a top-level BSD Name property, without
            // an IOPropertyMatch dictionary or an IOProviderClass constraint.
            if (flat_properties || !strcmp(key, "BSD Name")) {
                const uint8_t *saved_bytes = bytes;
                size_t saved_size = size;
                if (read_prop_match_value(&bytes, &size, key, i + 1 == count, match)) continue;
                bytes = saved_bytes;
                size = saved_size;
            }
            if (!skip_binary_value(&bytes, &size, 0, &tag)) return 0;
            if ((tag & END) != (i + 1 == count ? END : 0)) return 0;
            match->unmatched = 1;
            continue;
        }
        if (*output) return 0;
        const uint8_t *saved_bytes = bytes;
        size_t saved_size = size;
        const uint8_t *value = read_binary(&bytes, &size, &tag);
        uint32_t expected = DARWIN_IO_PROPERTY_STRING | (i + 1 == count ? END : 0);
        uint32_t length = tag & LENGTH;
        if (!value || (tag & ~LENGTH) != expected || !length ||
            length >= DARWIN_IO_NAME_MAX || memchr(value, 0, length)) {
            bytes = saved_bytes;
            size = saved_size;
            if (!skip_binary_value(&bytes, &size, 0, &tag)) return 0;
            if ((tag & END) != (i + 1 == count ? END : 0)) return 0;
            match->unmatched = 1;
            continue;
        }
        memcpy(output, value, length);
    }
    return size == 0;
}

static int write_binary(uint8_t **bytes, size_t *capacity, uint32_t tag, const void *data, size_t length) {
    if (length > LENGTH) return 0;
    size_t padded = (length + 3) & ~(size_t)3;
    if (*capacity < 4 + padded) return 0;
    memcpy(*bytes, &tag, 4);
    if (length) memcpy(*bytes + 4, data, length);
    memset(*bytes + 4 + length, 0, padded - length);
    *bytes += 4 + padded;
    *capacity -= 4 + padded;
    return 1;
}

size_t darwin_iokit_properties(uint8_t *bytes, size_t capacity, const DarwinIOProperty *properties,
                               size_t count, int dictionary) {
    size_t remaining = capacity;
    if ((!dictionary && count != 1) || count > LENGTH ||
        !write_binary(&bytes, &remaining, SIGNATURE, NULL, 0)) return 0;
    if (dictionary && !write_binary(&bytes, &remaining, END | DICTIONARY | (uint32_t)count, NULL, 0)) return 0;
    for (size_t i = 0; i < count; ++i) {
        const DarwinIOProperty *property = &properties[i];
        if (dictionary) {
            size_t length = strlen(property->key) + 1;
            if (!write_binary(&bytes, &remaining, SYMBOL | (uint32_t)length, property->key, length)) return 0;
        }
        if (property->type == DARWIN_IO_PROPERTY_ARRAY) {
            const DarwinIOProperty *items = property->value;
            uint32_t item_count = property->size;
            if (!write_binary(&bytes, &remaining, ARRAY | item_count | (i + 1 == count ? END : 0), NULL, 0))
                return 0;
            for (uint32_t k = 0; k < item_count; ++k) {
                uint32_t end_bit = (k + 1 == item_count ? END : 0);
                if (items[k].type == DARWIN_IO_PROPERTY_DICT) {
                    const DarwinIOProperty *sub = items[k].value;
                    uint32_t sub_count = items[k].size;
                    if (!write_binary(&bytes, &remaining, DICTIONARY | sub_count | end_bit, NULL, 0))
                        return 0;
                    for (uint32_t j = 0; j < sub_count; ++j) {
                        size_t slen = strlen(sub[j].key) + 1;
                        if (!write_binary(&bytes, &remaining, SYMBOL | (uint32_t)slen, sub[j].key, slen)) return 0;
                        uint32_t stag_len = sub[j].type == NUMBER ? 64u : sub[j].size;
                        uint32_t stag = sub[j].type | stag_len | (j + 1 == sub_count ? END : 0);
                        if (!write_binary(&bytes, &remaining, stag, sub[j].value, sub[j].size)) return 0;
                    }
                } else {
                    uint32_t itag_len = items[k].type == NUMBER ? 64u : items[k].size;
                    uint32_t itag = items[k].type | itag_len | end_bit;
                    if (!write_binary(&bytes, &remaining, itag, items[k].value, items[k].size)) return 0;
                }
            }
            continue;
        }
        if (property->type == DARWIN_IO_PROPERTY_DICT) {
            const DarwinIOProperty *sub = property->value;
            uint32_t sub_count = property->size;
            if (!write_binary(&bytes, &remaining, DICTIONARY | sub_count | (i + 1 == count ? END : 0), NULL, 0))
                return 0;
            for (uint32_t j = 0; j < sub_count; ++j) {
                size_t slen = strlen(sub[j].key) + 1;
                if (!write_binary(&bytes, &remaining, SYMBOL | (uint32_t)slen, sub[j].key, slen)) return 0;
                uint32_t stag_len = sub[j].type == NUMBER ? 64u : sub[j].size;
                uint32_t stag = sub[j].type | stag_len | (j + 1 == sub_count ? END : 0);
                if (!write_binary(&bytes, &remaining, stag, sub[j].value, sub[j].size)) return 0;
            }
            continue;
        }
        if (property->type == DARWIN_IO_PROPERTY_BOOL) {
            uint32_t bval = property->value && *(const uint64_t *)property->value ? 1u : 0u;
            uint32_t tag = BOOLEAN | bval | (i + 1 == count ? END : 0);
            if (!write_binary(&bytes, &remaining, tag, NULL, 0)) return 0;
            continue;
        }
        uint32_t tag_len = property->type == NUMBER ? 64u : property->size;
        uint32_t tag = property->type | tag_len | (i + 1 == count ? END : 0);
        if (!write_binary(&bytes, &remaining, tag, property->value, property->size)) return 0;
    }
    return capacity - remaining;
}
