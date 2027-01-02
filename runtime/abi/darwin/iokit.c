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

typedef struct {
    uint32_t type, width;
    uint64_t number;
    const char *text;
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
    if (table && type == STRING) {
        table->items[slot].width = len;
        table->items[slot].text = (const char *)*bytes;
    }
    if (table && type == SYMBOL) {
        table->items[slot].text = counted_string(*bytes, len);
        table->items[slot].width = len ? len - 1 : 0;
    }
    *bytes += padded;
    *size -= padded;
    if (out_obj) *out_obj = table ? &table->items[slot] : NULL;
    return 1;
}

static int parse_plane_dict(const uint8_t **bytes, size_t *size, DarwinBinaryTable *table,
                            uint32_t *out_tag, DarwinSurfacePlaneLayout *plane,
                            uint32_t *out_elem_w, uint32_t *out_elem_h) {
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
    if (out_elem_w) *out_elem_w = 1;
    if (out_elem_h) *out_elem_h = 1;
    for (uint32_t i = 0; i < count; ++i) {
        uint32_t ktag, vtag;
        const DarwinBinaryObject *kobj = NULL, *vobj = NULL;
        if (!parse_binary_value(bytes, size, 1, table, &ktag, &kobj) ||
            (ktag & END) || !kobj || kobj->type != SYMBOL || !kobj->text)
            return 0;
        if (!parse_binary_value(bytes, size, 1, table, &vtag, &vobj) || !vobj)
            return 0;
        if ((vtag & END) != (i + 1 == count ? END : 0)) return 0;
        if (vobj->type != NUMBER) continue;
        const char *k = kobj->text;
        if (!strcmp(k, "IOSurfacePlaneWidth")) plane->width = (uint32_t)vobj->number;
        else if (!strcmp(k, "IOSurfacePlaneHeight")) plane->height = (uint32_t)vobj->number;
        else if (!strcmp(k, "IOSurfacePlaneBytesPerElement")) plane->bytes_per_element = (uint32_t)vobj->number;
        else if (!strcmp(k, "IOSurfacePlaneBytesPerRow")) plane->bytes_per_row = (uint32_t)vobj->number;
        else if (!strcmp(k, "IOSurfacePlaneOffset")) plane->offset = vobj->number;
        else if (!strcmp(k, "IOSurfacePlaneSize")) plane->size = vobj->number;
        else if (!strcmp(k, "IOSurfacePlaneElementWidth") && out_elem_w && vobj->number)
            *out_elem_w = (uint32_t)vobj->number;
        else if (!strcmp(k, "IOSurfacePlaneElementHeight") && out_elem_h && vobj->number)
            *out_elem_h = (uint32_t)vobj->number;
    }
    return 1;
}

uint32_t darwin_iokit_surface_layout(const uint8_t *bytes, size_t size, uint64_t page, DarwinSurfaceLayout *out) {
    enum { WIDTH, HEIGHT, ELEMENT, ELEM_WIDTH, ELEM_HEIGHT, ROW, ALLOCATION, FORMAT, NAME, CASTING, PLANES,
           ADDRESS, WINDOW_ID, SCALE, SCREEN_X, SCREEN_Y, POPUP_PARENT, POPUP_X, POPUP_Y, KEYS };
    static const char *const keys[KEYS] = {
        [WIDTH] = "IOSurfaceWidth", [HEIGHT] = "IOSurfaceHeight", [ELEMENT] = "IOSurfaceBytesPerElement",
        [ELEM_WIDTH] = "IOSurfaceElementWidth", [ELEM_HEIGHT] = "IOSurfaceElementHeight",
        [ROW] = "IOSurfaceBytesPerRow", [ALLOCATION] = "IOSurfaceAllocSize", [FORMAT] = "IOSurfacePixelFormat",
        [NAME] = "IOSurfaceName", [CASTING] = "IOSurfacePixelSizeCastingAllowed",
        [PLANES] = "IOSurfacePlaneInfo", [ADDRESS] = "IOSurfaceAddress",
        [WINDOW_ID] = "VMIAWindowID", [SCALE] = "VMIAScale", [SCREEN_X] = "VMIAScreenX", [SCREEN_Y] = "VMIAScreenY",
        [POPUP_PARENT] = "VMIAPopupParent", [POPUP_X] = "VMIAPopupX", [POPUP_Y] = "VMIAPopupY",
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
    uint32_t plane_ew[DARWIN_SURFACE_MAX_PLANES] = {0};
    uint32_t plane_eh[DARWIN_SURFACE_MAX_PLANES] = {0};
    for (uint32_t i = 0; i < count; ++i) {
        uint32_t tag;
        const DarwinBinaryObject *key_obj = NULL, *val_obj = NULL;
        if (!parse_binary_value(&bytes, &size, 0, &table, &tag, &key_obj) ||
            (tag & END) || !key_obj || key_obj->type != SYMBOL || !key_obj->text)
            return DARWIN_IO_RETURN_BAD_ARGUMENT;
        const char *key = key_obj->text;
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
                if (!parse_plane_dict(&bytes, &size, &table, &ptag, &planes[p], &plane_ew[p], &plane_eh[p]) ||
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
            if (val_obj->type != STRING && val_obj->type != SYMBOL) return DARWIN_IO_RETURN_BAD_ARGUMENT;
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
            uint64_t ew = plane_ew[p] ? plane_ew[p] : 1;
            uint64_t eh = plane_eh[p] ? plane_eh[p] : 1;
            uint64_t min_row = (((uint64_t)pl->width + ew - 1) / ew) * pl->bytes_per_element;
            if (!pl->bytes_per_row)
                pl->bytes_per_row = (uint32_t)((min_row + DARWIN_SURFACE_ROW_ALIGNMENT - 1) & ~(uint64_t)(DARWIN_SURFACE_ROW_ALIGNMENT - 1));
            if (pl->bytes_per_row < min_row || pl->bytes_per_row > DARWIN_SURFACE_MAX_ROW)
                return DARWIN_IO_RETURN_BAD_ARGUMENT;
            uint64_t min_sz = (uint64_t)pl->bytes_per_row * (((uint64_t)pl->height + eh - 1) / eh);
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
    uint64_t ew = values[ELEM_WIDTH] ? values[ELEM_WIDTH] : 1;
    uint64_t eh = values[ELEM_HEIGHT] ? values[ELEM_HEIGHT] : 1;
    uint64_t row = values[ROW], minimum = ((values[WIDTH] + ew - 1) / ew) * values[ELEMENT];
    if (!row) row = (minimum + DARWIN_SURFACE_ROW_ALIGNMENT - 1) & ~(uint64_t)(DARWIN_SURFACE_ROW_ALIGNMENT - 1);
    if (row < minimum || row > DARWIN_SURFACE_MAX_ROW) return DARWIN_IO_RETURN_BAD_ARGUMENT;
    uint64_t size_needed = row * ((values[HEIGHT] + eh - 1) / eh);
    if (planes_end > size_needed) size_needed = planes_end;
    if (!plane_count && !(seen & (1u << ELEMENT)) && !(seen & (1u << ROW)) && values[ALLOCATION] && values[ALLOCATION] < size_needed) {
        values[ELEMENT] = 1;
        minimum = values[WIDTH];
        row = (minimum + DARWIN_SURFACE_ROW_ALIGNMENT - 1) & ~(uint64_t)(DARWIN_SURFACE_ROW_ALIGNMENT - 1);
        size_needed = row * values[HEIGHT];
    }
    uint64_t allocation = values[ALLOCATION] ? values[ALLOCATION] : size_needed;
    if (allocation < size_needed && (plane_count || (!(seen & (1u << ELEMENT)) && !(seen & (1u << ROW)))))
        allocation = size_needed;
    if (allocation < size_needed || allocation > (uint64_t)DARWIN_SURFACE_MAX_ROW * DARWIN_SURFACE_MAX_DIMENSION)
        return DARWIN_IO_RETURN_BAD_ARGUMENT;
    *out = (DarwinSurfaceLayout){
        .width = (uint32_t)values[WIDTH], .height = (uint32_t)values[HEIGHT],
        .bytes_per_element = (uint32_t)values[ELEMENT], .bytes_per_row = (uint32_t)row,
        .pixel_format = (uint32_t)values[FORMAT], .size = (allocation + page - 1) & ~(page - 1),
        .address = values[ADDRESS], .alloc_size = allocation,
        .pixel_size_casting_allowed = (uint8_t)values[CASTING],
        .window_id = (uint32_t)values[WINDOW_ID],
        .scale = (uint32_t)values[SCALE],
        .screen_x = (int32_t)values[SCREEN_X],
        .screen_y = (int32_t)values[SCREEN_Y],
        .popup_parent_wid = (uint32_t)values[POPUP_PARENT],
        .popup_x = (int32_t)values[POPUP_X],
        .popup_y = (int32_t)values[POPUP_Y],
        .plane_count = plane_count >= 2 ? plane_count : 0,
    };
    for (uint32_t p = 0; p < out->plane_count; ++p) out->planes[p] = planes[p];
    return 0;
}

static int match_string(const DarwinBinaryObject *value, char *out) {
    if ((value->type != STRING && value->type != SYMBOL) || !value->text ||
        !value->width || value->width >= DARWIN_IO_NAME_MAX ||
        memchr(value->text, 0, value->width)) return 0;
    memcpy(out, value->text, value->width);
    out[value->width] = 0;
    return 1;
}

static int match_property(DarwinIOSelector *selector, const char *key, const DarwinBinaryObject *value) {
    if (strlen(key) >= DARWIN_IO_NAME_MAX || selector->prop_count >= DARWIN_IO_PROP_MATCH_MAX) return 0;
    DarwinIOPropMatch *pm = &selector->props[selector->prop_count];
    if (value->type == STRING || value->type == SYMBOL) {
        if (!match_string(value, pm->string)) return 0;
    } else if (value->type == BOOLEAN || value->type == NUMBER) {
        pm->number = value->number;
    } else return 0;
    memcpy(pm->key, key, strlen(key) + 1);
    pm->type = value->type == SYMBOL ? STRING : value->type;
    ++selector->prop_count;
    return 1;
}

// The serializer can reuse the IOProviderClass symbol from the outer dictionary
// in IOParentMatch. All dictionaries in a query share one object index space.
static int match_dictionary(const uint8_t **bytes, size_t *size, DarwinBinaryTable *table,
                            DarwinIOSelector *selector, DarwinIOSelector *parent, uint32_t end,
                            int properties_only, int flat_properties) {
    uint32_t tag;
    if (*size < 4 || table->count >= sizeof(table->items) / sizeof(table->items[0])) return 0;
    memcpy(&tag, *bytes, 4);
    uint32_t count = tag & LENGTH;
    if ((tag & ~LENGTH) != (DICTIONARY | end) || count > 32) return 0;
    *bytes += 4;
    *size -= 4;
    table->items[table->count++] = (DarwinBinaryObject){.type = DICTIONARY};
    if (!properties_only && !count) return 0;
    for (uint32_t i = 0; i < count; ++i) {
        const DarwinBinaryObject *key_obj, *value;
        if (!parse_binary_value(bytes, size, 0, table, &tag, &key_obj) ||
            (tag & END) || key_obj->type != SYMBOL || !key_obj->text || *size < 4) return 0;
        const char *key = key_obj->text;
        uint32_t last = i + 1 == count ? END : 0;
        memcpy(&tag, *bytes, 4);
        if (!properties_only && (tag & ~(LENGTH | END)) == DICTIONARY) {
            if (!strcmp(key, "IOPropertyMatch")) {
                if (!match_dictionary(bytes, size, table, selector, NULL, last, 1, 0)) return 0;
                continue;
            }
            if (parent && !strcmp(key, "IOParentMatch")) {
                if (parent->present || !match_dictionary(bytes, size, table, parent, NULL, last, 0, 0)) return 0;
                parent->present = 1;
                continue;
            }
        }
        if (!parse_binary_value(bytes, size, 0, table, &tag, &value) || (tag & END) != last) return 0;
        if (properties_only) {
            if (!match_property(selector, key, value)) selector->unmatched = 1;
            continue;
        }
        if (!strcmp(key, "IORegistryEntryID")) {
            if (value->type != NUMBER) selector->unmatched = 1;
            else selector->entry_id = value->number;
            continue;
        }
        char *output = NULL;
        if (!strcmp(key, "IOProviderClass")) output = selector->provider_class;
        else if (!strcmp(key, "IOResourceMatch")) output = selector->resource;
        else if (!strcmp(key, "IOPropertyExistsMatch")) output = selector->property_exists;
        else if (!strcmp(key, "IONameMatch")) output = selector->name;
        if (output) {
            if (*output) return 0;
            if (!match_string(value, output)) selector->unmatched = 1;
        } else if ((!flat_properties && strcmp(key, "BSD Name")) || !match_property(selector, key, value)) {
            selector->unmatched = 1;
        }
    }
    return 1;
}

int darwin_iokit_match(const uint8_t *bytes, size_t size, DarwinIOMatch *match, int flat_properties) {
    uint32_t signature;
    if (size < 8) return 0;
    memcpy(&signature, bytes, 4);
    if (signature != SIGNATURE) return 0;
    bytes += 4;
    size -= 4;
    *match = (DarwinIOMatch){0};
    DarwinBinaryTable table;
    table.count = 0;
    return match_dictionary(&bytes, &size, &table, &match->service, &match->parent, END, 0, flat_properties) && !size;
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

static int write_binary_property(uint8_t **bytes, size_t *remaining, const DarwinIOProperty *property,
                                 uint32_t end_bit) {
    if (property->type == NUMBER) {
        if (property->size > sizeof(uint64_t)) return 0;
        uint64_t value = 0;
        if (property->value && property->size) memcpy(&value, property->value, property->size);
        return write_binary(bytes, remaining, NUMBER | 64u | end_bit, &value, sizeof(value));
    }
    return write_binary(bytes, remaining, property->type | property->size | end_bit, property->value, property->size);
}

static int write_binary_dict(uint8_t **bytes, size_t *remaining, const DarwinIOProperty *sub, uint32_t sub_count,
                             uint32_t end_bit) {
    if (!write_binary(bytes, remaining, DICTIONARY | sub_count | end_bit, NULL, 0)) return 0;
    for (uint32_t j = 0; j < sub_count; ++j) {
        size_t slen = strlen(sub[j].key) + 1;
        if (!write_binary(bytes, remaining, SYMBOL | (uint32_t)slen, sub[j].key, slen)) return 0;
        if (!write_binary_property(bytes, remaining, &sub[j], j + 1 == sub_count ? END : 0)) return 0;
    }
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
        uint32_t end_bit = (i + 1 == count ? END : 0);
        if (dictionary) {
            size_t length = strlen(property->key) + 1;
            if (!write_binary(&bytes, &remaining, SYMBOL | (uint32_t)length, property->key, length)) return 0;
        }
        if (property->type == DARWIN_IO_PROPERTY_ARRAY) {
            const DarwinIOProperty *items = property->value;
            uint32_t item_count = property->size;
            if (!write_binary(&bytes, &remaining, ARRAY | item_count | end_bit, NULL, 0)) return 0;
            for (uint32_t k = 0; k < item_count; ++k) {
                uint32_t item_end = (k + 1 == item_count ? END : 0);
                if (items[k].type == DARWIN_IO_PROPERTY_DICT) {
                    if (!write_binary_dict(&bytes, &remaining, items[k].value, items[k].size, item_end)) return 0;
                } else if (!write_binary_property(&bytes, &remaining, &items[k], item_end)) {
                    return 0;
                }
            }
            continue;
        }
        if (property->type == DARWIN_IO_PROPERTY_DICT) {
            if (!write_binary_dict(&bytes, &remaining, property->value, property->size, end_bit)) return 0;
            continue;
        }
        if (property->type == DARWIN_IO_PROPERTY_BOOL) {
            uint32_t bval = property->value && *(const uint64_t *)property->value ? 1u : 0u;
            if (!write_binary(&bytes, &remaining, BOOLEAN | bval | end_bit, NULL, 0)) return 0;
            continue;
        }
        if (!write_binary_property(&bytes, &remaining, property, end_bit)) return 0;
    }
    return capacity - remaining;
}
