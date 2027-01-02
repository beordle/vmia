#include "core/gpu/air_spirv.h"

#include <stdlib.h>
#include <string.h>

// ============================================================================
// 1. Fat (0xCAFEBABE) + MTLB Container Parser
// ============================================================================

static uint16_t rd_u16_le(const uint8_t *p) {
    return (uint16_t)p[0] | ((uint16_t)p[1] << 8);
}

static uint32_t rd_u32_le(const uint8_t *p) {
    return (uint32_t)p[0] | ((uint32_t)p[1] << 8) | ((uint32_t)p[2] << 16) | ((uint32_t)p[3] << 24);
}

static uint32_t rd_u32_be(const uint8_t *p) {
    return ((uint32_t)p[0] << 24) | ((uint32_t)p[1] << 16) | ((uint32_t)p[2] << 8) | (uint32_t)p[3];
}

static uint64_t rd_u64_le(const uint8_t *p) {
    return (uint64_t)rd_u32_le(p) | ((uint64_t)rd_u32_le(p + 4) << 32);
}

static char *air_strdup_n(const char *s, size_t n) {
    char *out = malloc(n + 1);
    if (!out) return NULL;
    if (n > 0) memcpy(out, s, n);
    out[n] = '\0';
    return out;
}

int air_mtlb_parse(AirMtlb *out, const void *data, size_t size, int copy_buf) {
    if (!out || !data || size < 0x58) return -1;
    memset(out, 0, sizeof(*out));

    const uint8_t *raw = (const uint8_t *)data;
    size_t slice_off = 0;
    size_t slice_sz = size;

    // Handle Universal / Fat Mach-O container (0xCAFEBABE) used by QuartzCore/CoreImage default.metallib.
    if (size >= 8 && raw[0] == 0xCA && raw[1] == 0xFE && raw[2] == 0xBA && raw[3] == 0xBE) {
        uint32_t nfat = rd_u32_be(raw + 4);
        if (nfat == 0 || nfat > 64 || 8 + (size_t)nfat * 20 > size) return -2;
        int found = 0;
        for (uint32_t i = 0; i < nfat; ++i) {
            const uint8_t *ent = raw + 8 + (size_t)i * 20;
            uint32_t off = rd_u32_be(ent + 8);
            uint32_t sz = rd_u32_be(ent + 12);
            if ((size_t)off + (size_t)sz <= size && sz >= 0x58 &&
                memcmp(raw + off, "MTLB", 4) == 0) {
                slice_off = off;
                slice_sz = sz;
                found = 1;
                break;
            }
        }
        if (!found) return -3;
    } else if (memcmp(raw, "MTLB", 4) != 0) {
        return -4;
    }

    const uint8_t *slice = raw + slice_off;
    if (copy_buf) {
        out->owned_buf = malloc(slice_sz);
        if (!out->owned_buf) return -5;
        memcpy(out->owned_buf, slice, slice_sz);
        slice = out->owned_buf;
    }
    out->slice = slice;
    out->slice_size = slice_sz;

    // MTLB header layout (88 bytes = 0x58):
    // 0x10: file_size, 0x18: func_list_off, 0x20: func_list_sz,
    // 0x28: pub_md_off, 0x30: pub_md_sz, 0x38: priv_md_off, 0x40: priv_md_sz,
    // 0x48: bitcode_off, 0x50: bitcode_sz
    uint64_t fl_off = rd_u64_le(slice + 0x18);
    uint64_t fl_sz = rd_u64_le(slice + 0x20);
    uint64_t bc_off = rd_u64_le(slice + 0x48);
    uint64_t bc_sz = rd_u64_le(slice + 0x50);

    if (fl_off > slice_sz || fl_sz > slice_sz - fl_off || fl_sz < 4) {
        air_mtlb_destroy(out);
        return -6;
    }
    if (bc_off > slice_sz || bc_sz > slice_sz - bc_off) {
        air_mtlb_destroy(out);
        return -7;
    }
    out->bitcode_base = bc_off;
    out->bitcode_total = bc_sz;

    const uint8_t *p = slice + fl_off;
    uint32_t count = rd_u32_le(p);
    p += 4;
    // In Apple's MTLB format, func_list_sz counts the function entries following the 4-byte count.
    size_t max_rem = slice_sz - (size_t)(p - slice);
    const uint8_t *end = p + (fl_sz <= max_rem ? fl_sz : max_rem);
    if (count > 65536) {
        air_mtlb_destroy(out);
        return -8;
    }

    if (count > 0) {
        out->funcs = calloc(count, sizeof(AirMtlbFunction));
        if (!out->funcs) {
            air_mtlb_destroy(out);
            return -9;
        }
    }

    size_t parsed = 0;
    for (uint32_t i = 0; i < count && p + 4 <= end; ++i) {
        uint32_t esz = rd_u32_le(p);
        if (esz < 4 || esz > (size_t)(end - p)) break;
        const uint8_t *eend = p + esz;
        const uint8_t *q = p + 4;
        AirMtlbFunction *fn = &out->funcs[parsed];
        fn->type = AIR_FUNC_UNKNOWN;

        while (q + 4 <= eend) {
            if (memcmp(q, "ENDT", 4) == 0) break;
            if (q + 6 > eend) break;
            uint16_t tlen = rd_u16_le(q + 4);
            const uint8_t *val = q + 6;
            if ((size_t)tlen > (size_t)(eend - val)) break;

            if (memcmp(q, "NAME", 4) == 0 && !fn->name) {
                size_t slen = tlen;
                while (slen > 0 && val[slen - 1] == '\0') --slen;
                fn->name = air_strdup_n((const char *)val, slen);
            } else if (memcmp(q, "TYPE", 4) == 0 && tlen >= 1) {
                fn->type = (AirFuncType)val[0];
            } else if (memcmp(q, "MDSZ", 4) == 0 && tlen >= 8) {
                fn->bitcode_size = rd_u64_le(val);
            } else if (memcmp(q, "OFFT", 4) == 0 && tlen >= 24) {
                // OFFT stores (pub_md_off, priv_md_off, bitcode_rel_off)
                uint64_t rel_bc = rd_u64_le(val + 16);
                fn->bitcode_offset = bc_off + rel_bc;
            } else if (memcmp(q, "VERS", 4) == 0 && tlen >= 8) {
                fn->air_major = rd_u16_le(val + 0);
                fn->air_minor = rd_u16_le(val + 2);
                fn->lang_major = rd_u16_le(val + 4);
                fn->lang_minor = rd_u16_le(val + 6);
            }
            q = val + tlen;
        }
        if (fn->name) {
            ++parsed;
        }
        p = eend;
    }
    out->func_count = parsed;
    return 0;
}

void air_mtlb_destroy(AirMtlb *lib) {
    if (!lib) return;
    if (lib->funcs) {
        for (size_t i = 0; i < lib->func_count; ++i) {
            free(lib->funcs[i].name);
        }
        free(lib->funcs);
    }
    free(lib->owned_buf);
    memset(lib, 0, sizeof(*lib));
}

const AirMtlbFunction *air_mtlb_find(const AirMtlb *lib, const char *name) {
    if (!lib || !name) return NULL;
    for (size_t i = 0; i < lib->func_count; ++i) {
        if (lib->funcs[i].name && strcmp(lib->funcs[i].name, name) == 0) {
            return &lib->funcs[i];
        }
    }
    return NULL;
}

// ============================================================================
// 2. Pure-C LLVM Bitcode (AIR) Bitstream Reader (Zero LLVM Dependency)
// ============================================================================

enum {
    BC_BLK_BLOCKINFO = 0,
    BC_BLK_MODULE = 8,
    BC_BLK_CONSTANTS = 11,
    BC_BLK_FUNCTION = 12,
    BC_BLK_METADATA = 15,
    BC_BLK_TYPE_NEW = 17,
    BC_BLK_STRTAB = 23,
};

enum {
    ABBREV_OP_FIXED = 1,
    ABBREV_OP_VBR = 2,
    ABBREV_OP_ARRAY = 3,
    ABBREV_OP_CHAR6 = 4,
    ABBREV_OP_BLOB = 5,
    ABBREV_OP_LIT = 6,
};

typedef struct {
    uint8_t kind;
    uint64_t val;
} BcAbbrevOp;

typedef struct {
    BcAbbrevOp *ops;
    uint32_t count;
} BcAbbrev;

typedef struct {
    uint32_t block_id;
    BcAbbrev *abbrevs;
    uint32_t count;
    uint32_t cap;
} BcBlockInfoEntry;

typedef struct {
    const uint8_t *buf;
    size_t nbytes;
    uint64_t bitpos;
    uint64_t nbits;
    int err;
} BcBitReader;

static uint64_t br_read(BcBitReader *br, uint32_t n) {
    if (n == 0) return 0;
    if (n > 64 || br->bitpos + n > br->nbits) {
        br->err = 1;
        br->bitpos = br->nbits;
        return 0;
    }
    uint64_t val = 0;
    uint32_t shift = 0;
    while (n > 0) {
        size_t bi = (size_t)(br->bitpos >> 3);
        uint32_t bit = (uint32_t)(br->bitpos & 7u);
        uint32_t take = 8u - bit;
        if (take > n) take = n;
        uint32_t mask = take >= 8u ? 0xffu : ((1u << take) - 1u);
        uint64_t chunk = (uint64_t)((br->buf[bi] >> bit) & mask);
        val |= chunk << shift;
        br->bitpos += take;
        shift += take;
        n -= take;
    }
    return val;
}

static uint64_t br_vbr(BcBitReader *br, uint32_t w) {
    if (w < 2 || w > 32) {
        br->err = 1;
        return 0;
    }
    uint64_t val = 0;
    uint32_t shift = 0;
    uint64_t mask = (1ull << (w - 1)) - 1ull;
    uint64_t cont = 1ull << (w - 1);
    for (int guard = 0; guard < 16; ++guard) {
        uint64_t piece = br_read(br, w);
        if (br->err) return 0;
        if (shift < 64) val |= (piece & mask) << shift;
        if ((piece & cont) == 0) return val;
        shift += w - 1;
    }
    br->err = 1;
    return 0;
}

static void br_align32(BcBitReader *br) {
    uint64_t rem = br->bitpos & 31ull;
    if (rem) {
        br->bitpos += 32ull - rem;
        if (br->bitpos > br->nbits) br->bitpos = br->nbits;
    }
}

static uint8_t bc_decode_char6(uint64_t v) {
    static const char kChar6[64] =
        "abcdefghijklmnopqrstuvwxyzABCDEFGHIJKLMNOPQRSTUVWXYZ0123456789._";
    return (uint8_t)kChar6[v & 63u];
}

typedef enum {
    MD_NONE = 0,
    MD_STR = 1,
    MD_VAL = 2,
    MD_NODE = 3,
} BcMdKind;

typedef struct {
    BcMdKind kind;
    char *str;
    uint32_t val_id; // for MD_VAL: module value table index
    uint32_t *elems; // for MD_NODE: 1-based metadata slot indices
    uint32_t count;
} BcMdSlot;

typedef struct {
    AirBcModule *mod;
    BcBitReader br;
    BcBlockInfoEntry *bi;
    uint32_t bi_count;
    uint32_t bi_cap;

    const uint8_t *strtab;
    size_t strtab_len;

    // Function name spans in strtab (resolved after STRTAB_BLOCK is read at end of file)
    struct {
        uint64_t off;
        uint64_t len;
    } *fn_spans;
    size_t fn_cap;

    // Type table builder state
    size_t type_cap;
    char *pending_struct_name;

    // Constants / instructions builder state
    size_t const_cap;
    uint32_t cur_const_type;
    size_t inst_cap;
    uint32_t cur_bb;
    int seen_fn_body;
    int in_fn_body;
    uint32_t fn_body_cursor;   // counts non-proto FUNCTION_BLOCKs encountered in module order
    uint32_t global_val_count; // globals + functions before module constants
    uint32_t mod_val_count;    // globals + functions + module constants
    uint32_t fn_ssa_next;      // current SSA value index inside FUNCTION_BLOCK
    uint32_t *fn_val_to_func;  // maps global value ID -> funcs[] index (UINT32_MAX if not a func)
    size_t fn_val_map_cap;

    // METADATA_BLOCK (15) slots & named nodes
    BcMdSlot *md_slots;
    size_t md_count;
    size_t md_cap;
    char *md_last_name;

    // Global variables and constant-expression bitcasts (for @__air_sampler_state*)
    struct {
        uint32_t val_id;
        uint64_t off;
        uint64_t len;
        uint32_t init_id; // 1-based value ID (0 = none)
    } globals[64];
    uint32_t global_rec_count;
    struct {
        uint32_t val_id;
        uint32_t src_val_id;
    } ce_casts[64];
    uint32_t ce_cast_count;
} BcParser;

static void bc_abbrev_free(BcAbbrev *a) {
    free(a->ops);
    a->ops = NULL;
    a->count = 0;
}

static BcBlockInfoEntry *bc_bi_get_or_add(BcParser *p, uint32_t block_id, int create) {
    for (uint32_t i = 0; i < p->bi_count; ++i) {
        if (p->bi[i].block_id == block_id) return &p->bi[i];
    }
    if (!create) return NULL;
    if (p->bi_count == p->bi_cap) {
        uint32_t ncap = p->bi_cap ? p->bi_cap * 2 : 8;
        BcBlockInfoEntry *nb = realloc(p->bi, ncap * sizeof(*nb));
        if (!nb) return NULL;
        p->bi = nb;
        p->bi_cap = ncap;
    }
    BcBlockInfoEntry *e = &p->bi[p->bi_count++];
    memset(e, 0, sizeof(*e));
    e->block_id = block_id;
    return e;
}

static int bc_push_abbrev(BcAbbrev **arr, uint32_t *count, uint32_t *cap, BcAbbrev ab) {
    if (*count == *cap) {
        uint32_t ncap = *cap ? *cap * 2 : 16;
        BcAbbrev *na = realloc(*arr, ncap * sizeof(*na));
        if (!na) {
            bc_abbrev_free(&ab);
            return -1;
        }
        memset(na + *cap, 0, (ncap - *cap) * sizeof(*na));
        *arr = na;
        *cap = ncap;
    }
    (*arr)[(*count)++] = ab;
    return 0;
}

static int bc_read_abbrev(BcBitReader *br, BcAbbrev *out) {
    memset(out, 0, sizeof(*out));
    uint64_t nops = br_vbr(br, 5);
    if (br->err || nops == 0 || nops > 256) return -1;
    out->ops = calloc((size_t)nops, sizeof(BcAbbrevOp));
    if (!out->ops) return -1;
    out->count = (uint32_t)nops;
    for (uint32_t i = 0; i < out->count; ++i) {
        uint64_t is_lit = br_read(br, 1);
        if (is_lit) {
            out->ops[i].kind = ABBREV_OP_LIT;
            out->ops[i].val = br_vbr(br, 8);
        } else {
            uint64_t enc = br_read(br, 3);
            out->ops[i].kind = (uint8_t)enc;
            if (enc == ABBREV_OP_FIXED || enc == ABBREV_OP_VBR) {
                out->ops[i].val = br_vbr(br, 5);
            }
        }
        if (br->err) {
            bc_abbrev_free(out);
            return -1;
        }
    }
    return 0;
}

static AirType *bc_add_type(BcParser *p) {
    AirBcModule *m = p->mod;
    if (m->type_count == p->type_cap) {
        size_t ncap = p->type_cap ? p->type_cap * 2 : 64;
        AirType *nt = realloc(m->types, ncap * sizeof(*nt));
        if (!nt) return NULL;
        m->types = nt;
        p->type_cap = ncap;
    }
    AirType *t = &m->types[m->type_count++];
    memset(t, 0, sizeof(*t));
    return t;
}

static void bc_handle_type_record(BcParser *p, uint32_t code, const uint64_t *v, size_t n) {
    // LLVM TYPE_BLOCK_ID_NEW codes
    switch (code) {
    case 1: // NUMENTRY
        return;
    case 2: { // VOID
        AirType *t = bc_add_type(p);
        if (t) t->kind = AIR_TY_VOID;
        break;
    }
    case 3: { // FLOAT
        AirType *t = bc_add_type(p);
        if (t) t->kind = AIR_TY_FLOAT;
        break;
    }
    case 4: { // DOUBLE
        AirType *t = bc_add_type(p);
        if (t) t->kind = AIR_TY_DOUBLE;
        break;
    }
    case 5: { // LABEL
        AirType *t = bc_add_type(p);
        if (t) t->kind = AIR_TY_LABEL;
        break;
    }
    case 6: { // OPAQUE
        AirType *t = bc_add_type(p);
        if (t) t->kind = AIR_TY_OPAQUE;
        break;
    }
    case 7: { // INTEGER [width]
        AirType *t = bc_add_type(p);
        if (t) {
            t->kind = AIR_TY_INT;
            t->bits = n >= 1 ? (uint32_t)v[0] : 32;
        }
        break;
    }
    case 8: { // POINTER [pointee, addrspace]
        AirType *t = bc_add_type(p);
        if (t) {
            t->kind = AIR_TY_PTR;
            t->elem_type = n >= 1 ? (uint32_t)v[0] : 0;
            t->bits = n >= 2 ? (uint32_t)v[1] : 0;
        }
        break;
    }
    case 10: { // HALF
        AirType *t = bc_add_type(p);
        if (t) t->kind = AIR_TY_HALF;
        break;
    }
    case 11: { // ARRAY [numelts, eltty]
        AirType *t = bc_add_type(p);
        if (t) {
            t->kind = AIR_TY_ARRAY;
            t->count = n >= 1 ? (uint32_t)v[0] : 0;
            t->elem_type = n >= 2 ? (uint32_t)v[1] : 0;
        }
        break;
    }
    case 12: { // VECTOR [numelts, eltty]
        AirType *t = bc_add_type(p);
        if (t) {
            t->kind = AIR_TY_VEC;
            t->count = n >= 1 ? (uint32_t)v[0] : 0;
            t->elem_type = n >= 2 ? (uint32_t)v[1] : 0;
        }
        break;
    }
    case 16: { // METADATA
        AirType *t = bc_add_type(p);
        if (t) t->kind = AIR_TY_METADATA;
        break;
    }
    case 18: // STRUCT_ANON [ispacked, eltty...]
    case 20: { // STRUCT_NAMED [ispacked, eltty...]
        AirType *t = bc_add_type(p);
        if (t) {
            t->kind = AIR_TY_STRUCT;
            if (code == 20 && p->pending_struct_name) {
                t->name = p->pending_struct_name;
                p->pending_struct_name = NULL;
            }
            if (n > 1) {
                t->count = (uint32_t)(n - 1);
                t->subtypes = malloc(t->count * sizeof(uint32_t));
                if (t->subtypes) {
                    for (uint32_t i = 0; i < t->count; ++i) t->subtypes[i] = (uint32_t)v[i + 1];
                } else {
                    t->count = 0;
                }
            }
        }
        break;
    }
    case 19: { // STRUCT_NAME [chars...]
        free(p->pending_struct_name);
        p->pending_struct_name = malloc(n + 1);
        if (p->pending_struct_name) {
            for (size_t i = 0; i < n; ++i) p->pending_struct_name[i] = (char)(v[i] & 0xFFu);
            p->pending_struct_name[n] = '\0';
        }
        break;
    }
    case 21: { // FUNCTION [isvararg, retty, paramty...]
        AirType *t = bc_add_type(p);
        if (t) {
            t->kind = AIR_TY_FUNC;
            t->elem_type = n >= 2 ? (uint32_t)v[1] : 0;
            if (n > 2) {
                t->count = (uint32_t)(n - 2);
                t->subtypes = malloc(t->count * sizeof(uint32_t));
                if (t->subtypes) {
                    for (uint32_t i = 0; i < t->count; ++i) t->subtypes[i] = (uint32_t)v[i + 2];
                } else {
                    t->count = 0;
                }
            }
        }
        break;
    }
    case 25: { // OPAQUE_POINTER [addrspace]
        AirType *t = bc_add_type(p);
        if (t) {
            t->kind = AIR_TY_PTR;
            t->bits = n >= 1 ? (uint32_t)v[0] : 0;
        }
        break;
    }
    default: {
        AirType *t = bc_add_type(p);
        if (t) t->kind = AIR_TY_OPAQUE;
        break;
    }
    }
}

static void bc_record_global_val(BcParser *p, uint32_t func_idx) {
    if (p->global_val_count >= p->fn_val_map_cap) {
        size_t ncap = p->fn_val_map_cap ? p->fn_val_map_cap * 2 : 64;
        uint32_t *nm = realloc(p->fn_val_to_func, ncap * sizeof(uint32_t));
        if (!nm) return;
        p->fn_val_to_func = nm;
        p->fn_val_map_cap = ncap;
    }
    p->fn_val_to_func[p->global_val_count++] = func_idx;
    p->mod_val_count = p->global_val_count;
}

static void bc_handle_module_record(BcParser *p, uint32_t code, const uint64_t *v, size_t n) {
    AirBcModule *m = p->mod;
    if (code == 7) { // MODULE_CODE_GLOBALVAR [strtab_off, strtab_len, type, isconst, initid, ...]
        if (n >= 5 && p->global_rec_count < 64u) {
            uint32_t gi = p->global_rec_count++;
            p->globals[gi].val_id = p->global_val_count;
            p->globals[gi].off = v[0];
            p->globals[gi].len = v[1];
            p->globals[gi].init_id = (uint32_t)v[4];
        }
        bc_record_global_val(p, UINT32_MAX);
        return;
    }
    if (code == 8 && n >= 6) { // MODULE_CODE_FUNCTION [strtab_off, strtab_len, type, callingconv, isproto, linkage, ...]
        if (m->func_count == p->fn_cap) {
            size_t ncap = p->fn_cap ? p->fn_cap * 2 : 32;
            AirBcFuncDecl *nf = realloc(m->funcs, ncap * sizeof(*nf));
            void *ns = realloc(p->fn_spans, ncap * sizeof(*p->fn_spans));
            if (!nf || !ns) {
                if (nf) m->funcs = nf;
                if (ns) p->fn_spans = ns;
                return;
            }
            m->funcs = nf;
            p->fn_spans = ns;
            p->fn_cap = ncap;
        }
        size_t idx = m->func_count++;
        memset(&m->funcs[idx], 0, sizeof(m->funcs[idx]));
        p->fn_spans[idx].off = v[0];
        p->fn_spans[idx].len = v[1];
        m->funcs[idx].func_type_idx = (uint32_t)v[2];
        m->funcs[idx].is_proto = (uint8_t)(v[4] != 0);
        if (!m->funcs[idx].is_proto && m->entry_func_idx == UINT32_MAX) {
            m->entry_func_idx = (uint32_t)idx;
        }
        bc_record_global_val(p, (uint32_t)idx);
    }
}

static AirConst *bc_add_const(BcParser *p) {
    AirBcModule *m = p->mod;
    if (m->const_count == p->const_cap) {
        size_t ncap = p->const_cap ? p->const_cap * 2 : 64;
        AirConst *nc = realloc(m->consts, ncap * sizeof(*nc));
        if (!nc) return NULL;
        m->consts = nc;
        p->const_cap = ncap;
    }
    AirConst *c = &m->consts[m->const_count++];
    memset(c, 0, sizeof(*c));
    c->type_idx = p->cur_const_type;
    if (p->in_fn_body) {
        p->fn_ssa_next++;
    } else {
        p->mod_val_count++;
    }
    return c;
}

static uint32_t bc_resolve_rel_val(const BcParser *p, uint64_t rel) {
    if (rel <= p->fn_ssa_next) return (uint32_t)(p->fn_ssa_next - rel);
    return (uint32_t)rel;
}

static int bc_const_u32(const BcParser *p, uint32_t val_id, uint32_t *out) {
    if (val_id < p->global_val_count) return 0;
    uint32_t cidx = val_id - p->global_val_count;
    if (cidx >= p->mod->const_count) return 0;
    *out = (uint32_t)p->mod->consts[cidx].bits;
    return 1;
}

static BcMdSlot *bc_add_md_slot(BcParser *p) {
    if (p->md_count == p->md_cap) {
        size_t ncap = p->md_cap ? p->md_cap * 2 : 128;
        BcMdSlot *ns = realloc(p->md_slots, ncap * sizeof(*ns));
        if (!ns) return NULL;
        p->md_slots = ns;
        p->md_cap = ncap;
    }
    BcMdSlot *s = &p->md_slots[p->md_count++];
    memset(s, 0, sizeof(*s));
    return s;
}

static const BcMdSlot *bc_md_get(const BcParser *p, uint32_t idx_1based) {
    if (idx_1based == 0 || idx_1based > p->md_count) return NULL;
    return &p->md_slots[idx_1based - 1];
}

static void bc_parse_argbuf_struct_info(BcParser *p, AirBcModule *m, const AirBindingDesc *b,
                                        const BcMdSlot *struct_info_node, uint32_t base_off,
                                        uint32_t base_id, int depth) {
    if (!struct_info_node || struct_info_node->kind != MD_NODE || depth > 4) return;
    for (uint32_t k = 0; k < struct_info_node->count; ++k) {
        const BcMdSlot *el = bc_md_get(p, struct_info_node->elems[k]);
        if (!el || el->kind != MD_STR || !el->str || strcmp(el->str, "air.indirect_argument") != 0) continue;
        if (k < 5u || k + 1u >= struct_info_node->count) continue;
        uint32_t f_off = 0, f_sz = 0, f_cnt_hint = 0;
        const BcMdSlot *s_off = bc_md_get(p, struct_info_node->elems[k - 5u]);
        const BcMdSlot *s_sz = bc_md_get(p, struct_info_node->elems[k - 4u]);
        const BcMdSlot *s_cnt = bc_md_get(p, struct_info_node->elems[k - 3u]);
        const BcMdSlot *s_ty = bc_md_get(p, struct_info_node->elems[k - 2u]);
        const BcMdSlot *sub = bc_md_get(p, struct_info_node->elems[k + 1u]);
        if (!s_off || s_off->kind != MD_VAL || !bc_const_u32(p, s_off->val_id, &f_off)) continue;
        if (!s_sz || s_sz->kind != MD_VAL || !bc_const_u32(p, s_sz->val_id, &f_sz)) continue;
        if (s_cnt && s_cnt->kind == MD_VAL) (void)bc_const_u32(p, s_cnt->val_id, &f_cnt_hint);
        if (sub && sub->kind == MD_VAL && k >= 7u) {
            const BcMdSlot *s_tag = bc_md_get(p, struct_info_node->elems[k - 7u]);
            const BcMdSlot *s_nested = bc_md_get(p, struct_info_node->elems[k - 6u]);
            uint32_t sub_base_id = 0;
            if (s_tag && s_tag->kind == MD_STR && s_tag->str &&
                strcmp(s_tag->str, "air.struct_type_info") == 0 &&
                s_nested && s_nested->kind == MD_NODE &&
                bc_const_u32(p, sub->val_id, &sub_base_id)) {
                bc_parse_argbuf_struct_info(p, m, b, s_nested, base_off + f_off, base_id + sub_base_id, depth + 1);
            }
            continue;
        }
        if (!sub || sub->kind != MD_NODE) continue;
        uint8_t f_kind = AIR_ARG_CONST;
        uint8_t is_st = 0, is_cube = 0, is_depth = 0, is_arr = 0, is_3d = 0, is_u = 0, is_s = 0;
        uint32_t f_id = 0, arr_sz = 1u;
        int arr_from_total = 0;
        const char *ty_str = (s_ty && s_ty->kind == MD_STR && s_ty->str) ? s_ty->str : "";
        for (uint32_t j = 0; j < sub->count; ++j) {
            const BcMdSlot *se = bc_md_get(p, sub->elems[j]);
            if (!se || se->kind != MD_STR || !se->str) continue;
            if (strcmp(se->str, "air.texture") == 0) f_kind = AIR_ARG_TEXTURE;
            else if (strcmp(se->str, "air.sampler") == 0) f_kind = AIR_ARG_SAMPLER;
            else if (strcmp(se->str, "air.buffer") == 0) f_kind = AIR_ARG_BUFFER;
            else if (strcmp(se->str, "air.indirect_constant") == 0) f_kind = AIR_ARG_CONST;
            else if (strcmp(se->str, "air.write") == 0 || strcmp(se->str, "air.read_write") == 0) is_st = 1;
            else if (strcmp(se->str, "air.location_index") == 0 && j + 1u < sub->count) {
                const BcMdSlot *nv = bc_md_get(p, sub->elems[j + 1u]);
                if (nv && nv->kind == MD_VAL) (void)bc_const_u32(p, nv->val_id, &f_id);
                if (j + 2u < sub->count) {
                    const BcMdSlot *na = bc_md_get(p, sub->elems[j + 2u]);
                    uint32_t av = 1u;
                    if (na && na->kind == MD_VAL && bc_const_u32(p, na->val_id, &av) && av > 1u && av <= 16u) {
                        arr_sz = av;
                        arr_from_total = 1;
                    }
                }
            } else if (strcmp(se->str, "air.array_size") == 0 && j + 1u < sub->count) {
                const BcMdSlot *nv = bc_md_get(p, sub->elems[j + 1u]);
                uint32_t av = 1u;
                if (nv && nv->kind == MD_VAL && bc_const_u32(p, nv->val_id, &av) && av > 1u && av <= 16u) {
                    arr_sz = av;
                    arr_from_total = 1;
                }
            } else if (strcmp(se->str, "air.arg_type_name") == 0 && j + 1u < sub->count) {
                const BcMdSlot *ns = bc_md_get(p, sub->elems[j + 1u]);
                if (ns && ns->kind == MD_STR && ns->str) ty_str = ns->str;
            }
        }
        if (arr_sz == 1u && f_cnt_hint > 1u && f_cnt_hint <= 16u) {
            arr_sz = f_cnt_hint;
            arr_from_total = 0;
        }
        if (f_kind == AIR_ARG_TEXTURE) {
            if (strstr(ty_str, "cube")) is_cube = 1;
            if (strstr(ty_str, "depth")) is_depth = 1;
            if (strstr(ty_str, "_array")) is_arr = 1;
            if (strstr(ty_str, "3d")) is_3d = 1;
            if (strstr(ty_str, "<uint")) is_u = 1;
            if (strstr(ty_str, "<int")) is_s = 1;
        }
        uint32_t elem_sz = (arr_from_total && arr_sz > 1u && f_sz >= arr_sz) ? (f_sz / arr_sz) : f_sz;
        for (uint32_t ai = 0; ai < arr_sz && m->argbuf_field_count < 64u; ++ai) {
            AirArgBufField *af = &m->argbuf_fields[m->argbuf_field_count++];
            memset(af, 0, sizeof(*af));
            af->buf_slot = b->location_index;
            af->arg_index = b->arg_index;
            af->field_id = base_id + f_id + ai;
            af->byte_offset = base_off + f_off + ai * elem_sz;
            af->byte_size = elem_sz;
            af->kind = f_kind;
            af->is_cube = is_cube;
            af->is_depth = is_depth;
            af->is_storage = is_st;
            af->is_array = is_arr;
            af->is_3d = is_3d;
            af->is_uint = is_u;
            af->is_sint = is_s;
        }
    }
}

static void bc_parse_air_binding_node(BcParser *p, const BcMdSlot *node, int is_output, int is_fragment) {
    AirBcModule *m = p->mod;
    if (!node || node->kind != MD_NODE || m->binding_count >= 128) return;
    AirBindingDesc b;
    memset(&b, 0, sizeof(b));
    b.arg_index = UINT32_MAX;
    int matched = 0;
    int is_indirect = 0;
    const BcMdSlot *struct_info_node = NULL;

    for (uint32_t i = 0; i < node->count; ++i) {
        const BcMdSlot *el = bc_md_get(p, node->elems[i]);
        if (!el) continue;
        if (i == 0 && !is_output && el->kind == MD_VAL) {
            uint32_t ai = 0;
            if (bc_const_u32(p, el->val_id, &ai)) b.arg_index = ai;
            continue;
        }
        if (el->kind != MD_STR || !el->str) continue;
        const char *s = el->str;
        if (strcmp(s, "air.buffer") == 0) {
            b.kind = AIR_BIND_BUFFER;
            matched = 1;
        } else if (strcmp(s, "air.indirect_buffer") == 0) {
            b.kind = AIR_BIND_BUFFER;
            matched = 1;
            is_indirect = 1;
        } else if (strcmp(s, "air.struct_type_info") == 0 && i + 1 < node->count) {
            struct_info_node = bc_md_get(p, node->elems[i + 1]);
        } else if (strcmp(s, "air.texture") == 0) {
            b.kind = AIR_BIND_TEXTURE_2D;
            matched = 1;
        } else if (strcmp(s, "air.visible_function_table") == 0) {
            b.kind = AIR_BIND_BUFFER;
            b.addr_space = 1u;
            matched = 1;
        } else if (strcmp(s, "air.sampler") == 0) {
            b.kind = AIR_BIND_SAMPLER;
            matched = 1;
        } else if (strcmp(s, "air.vertex_input") == 0 || strcmp(s, "air.stage_in") == 0) {
            b.kind = AIR_BIND_VERTEX_INPUT;
            matched = 1;
        } else if (strcmp(s, "air.vertex_output") == 0) {
            b.kind = AIR_BIND_VERTEX_OUTPUT;
            matched = 1;
        } else if (strcmp(s, "air.fragment_input") == 0) {
            b.kind = AIR_BIND_FRAGMENT_INPUT;
            matched = 1;
        } else if (strcmp(s, "air.flat") == 0) {
            b.is_flat = 1;
        } else if (strcmp(s, "air.no_perspective") == 0) {
            b.is_noperspective = 1;
        } else if (strcmp(s, "air.barycentric_coord") == 0) {
            b.kind = AIR_BIND_BARYCENTRIC_COORD;
            matched = 1;
        } else if (strcmp(s, "air.position") == 0) {
            b.kind = AIR_BIND_POSITION_OUT;
            matched = 1;
        } else if (strcmp(s, "air.point_size") == 0) {
            b.kind = AIR_BIND_POINT_SIZE_OUT;
            matched = 1;
        } else if (strcmp(s, "air.point_coord") == 0) {
            b.kind = AIR_BIND_POINT_COORD;
            matched = 1;
        } else if (strcmp(s, "air.sample_id") == 0 && !is_output) {
            b.kind = AIR_BIND_SAMPLE_ID;
            matched = 1;
        } else if (strcmp(s, "air.primitive_id") == 0 && !is_output) {
            b.kind = AIR_BIND_PRIMITIVE_ID;
            matched = 1;
        } else if (strcmp(s, "air.sample_mask") == 0) {
            b.kind = is_output ? AIR_BIND_SAMPLE_MASK_OUT : AIR_BIND_SAMPLE_MASK_IN;
            matched = 1;
        } else if (strcmp(s, "air.sample_mask_in") == 0 && !is_output) {
            b.kind = AIR_BIND_SAMPLE_MASK_IN;
            matched = 1;
        } else if (strcmp(s, "air.depth") == 0 && is_output) {
            b.kind = AIR_BIND_FRAG_DEPTH_OUT;
            matched = 1;
        } else if (strcmp(s, "air.clip_distance") == 0 && is_output) {
            b.kind = AIR_BIND_CLIP_DISTANCE_OUT;
            if (b.clip_count == 0) b.clip_count = 1;
            matched = 1;
        } else if (strcmp(s, "air.clip_distance_array_size") == 0) {
            if (i + 1 < node->count) {
                const BcMdSlot *nv = bc_md_get(p, node->elems[i + 1]);
                uint32_t cc = 0;
                if (nv && nv->kind == MD_VAL && bc_const_u32(p, nv->val_id, &cc) && cc > 0 && cc <= 8)
                    b.clip_count = (uint8_t)cc;
            }
        } else if (strcmp(s, "air.render_target_array_index") == 0) {
            b.kind = AIR_BIND_RENDER_TARGET_ARRAY_INDEX;
            matched = 1;
        } else if (strcmp(s, "air.viewport_array_index") == 0) {
            b.kind = AIR_BIND_VIEWPORT_ARRAY_INDEX;
            matched = 1;
        } else if (strcmp(s, "air.render_target") == 0) {
            b.kind = is_output ? AIR_BIND_COLOR_OUT : AIR_BIND_COLOR_IN;
            matched = 1;
            if (i + 1 < node->count) {
                const BcMdSlot *nv = bc_md_get(p, node->elems[i + 1]);
                if (nv && nv->kind == MD_VAL) (void)bc_const_u32(p, nv->val_id, &b.location_index);
            }
            if (is_output && i + 2 < node->count) {
                const BcMdSlot *nv2 = bc_md_get(p, node->elems[i + 2]);
                uint32_t dsi = 0;
                if (nv2 && nv2->kind == MD_VAL && bc_const_u32(p, nv2->val_id, &dsi) && dsi == 1u)
                    b.dual_src_index = 1u;
            }
        } else if (strcmp(s, "air.vertex_id") == 0) {
            b.kind = AIR_BIND_VERTEX_ID;
            matched = 1;
        } else if (strcmp(s, "air.instance_id") == 0) {
            b.kind = AIR_BIND_INSTANCE_ID;
            matched = 1;
        } else if (strcmp(s, "air.base_instance") == 0) {
            b.kind = AIR_BIND_BASE_INSTANCE;
            matched = 1;
        } else if (strcmp(s, "air.base_vertex") == 0) {
            b.kind = AIR_BIND_BASE_VERTEX;
            matched = 1;
        } else if (strcmp(s, "air.amplification_id") == 0) {
            b.kind = AIR_BIND_AMP_ID;
            matched = 1;
        } else if (strcmp(s, "air.position_in_patch") == 0) {
            b.kind = AIR_BIND_POSITION_IN_PATCH;
            matched = 1;
        } else if (strcmp(s, "air.patch_id") == 0) {
            b.kind = AIR_BIND_PATCH_ID;
            matched = 1;
        } else if (strcmp(s, "air.patch_control_point_input") == 0) {
            b.kind = AIR_BIND_PATCH_CP_INPUT;
            matched = 1;
        } else if (strcmp(s, "air.thread_position_in_grid") == 0) {
            b.kind = AIR_BIND_GLOBAL_INVOCATION_ID;
            matched = 1;
        } else if (strcmp(s, "air.threads_per_threadgroup") == 0) {
            b.kind = AIR_BIND_WORKGROUP_SIZE;
            matched = 1;
        } else if (strcmp(s, "air.threadgroups_per_grid") == 0) {
            b.kind = AIR_BIND_NUM_WORKGROUPS;
            matched = 1;
        } else if (strcmp(s, "air.threads_per_grid") == 0) {
            b.kind = AIR_BIND_THREADS_PER_GRID;
            matched = 1;
        } else if (strcmp(s, "air.write") == 0 && b.kind == AIR_BIND_TEXTURE_2D) {
            b.kind = AIR_BIND_STORAGE_IMAGE_2D;
        } else if (strcmp(s, "texturecube") == 0 && b.kind == AIR_BIND_TEXTURE_2D) {
            b.kind = AIR_BIND_TEXTURE_CUBE;
        } else if (strcmp(s, "air.location_index") == 0 && i + 1 < node->count) {
            const BcMdSlot *nv = bc_md_get(p, node->elems[i + 1]);
            if (nv && nv->kind == MD_VAL) (void)bc_const_u32(p, nv->val_id, &b.location_index);
        } else if (strcmp(s, "air.buffer_size") == 0 && i + 1 < node->count) {
            const BcMdSlot *nv = bc_md_get(p, node->elems[i + 1]);
            if (nv && nv->kind == MD_VAL) (void)bc_const_u32(p, nv->val_id, &b.buffer_size);
        } else if (strcmp(s, "air.address_space") == 0 && i + 1 < node->count) {
            const BcMdSlot *nv = bc_md_get(p, node->elems[i + 1]);
            if (nv && nv->kind == MD_VAL) {
                (void)bc_const_u32(p, nv->val_id, &b.addr_space);
                if (b.addr_space == 3u && b.kind == AIR_BIND_BUFFER) b.kind = AIR_BIND_THREADGROUP_MEM;
            }
        } else if (strcmp(s, "air.arg_name") == 0 && i + 1 < node->count) {
            const BcMdSlot *ns = bc_md_get(p, node->elems[i + 1]);
            if (ns && ns->kind == MD_STR && ns->str) {
                size_t len = strlen(ns->str);
                if (len >= sizeof(b.name)) len = sizeof(b.name) - 1;
                memcpy(b.name, ns->str, len);
                b.name[len] = '\0';
            }
        }
    }
    if (matched) {
        if (is_fragment && b.kind == AIR_BIND_VERTEX_OUTPUT) b.kind = AIR_BIND_COLOR_OUT;
        m->bindings[m->binding_count++] = b;
        if (is_indirect && struct_info_node && struct_info_node->kind == MD_NODE) {
            bc_parse_argbuf_struct_info(p, m, &b, struct_info_node, 0u, 0u, 0);
        }
    }
}

static void bc_handle_metadata_record(BcParser *p, uint32_t code, const uint64_t *v, size_t n,
                                      const uint8_t *blob, size_t blob_len) {
    if (code == 35 && blob && n >= 2) { // METADATA_STRINGS [count, offset, blob]
        uint64_t cnt = v[0];
        uint64_t off0 = v[1];
        if (cnt > 65536 || off0 > blob_len) return;
        BcBitReader lbr = {.buf = blob, .nbytes = (size_t)off0, .bitpos = 0, .nbits = off0 * 8ull};
        uint64_t *lens = malloc((size_t)cnt * sizeof(uint64_t));
        if (!lens) return;
        for (uint64_t i = 0; i < cnt; ++i) lens[i] = br_vbr(&lbr, 6);
        size_t spos = (size_t)off0;
        for (uint64_t i = 0; i < cnt && !lbr.err; ++i) {
            if (lens[i] > blob_len - spos) break;
            BcMdSlot *s = bc_add_md_slot(p);
            if (s) {
                s->kind = MD_STR;
                s->str = air_strdup_n((const char *)(blob + spos), (size_t)lens[i]);
            }
            spos += (size_t)lens[i];
        }
        free(lens);
        return;
    }
    if (code == 1) { // METADATA_STRING_OLD
        BcMdSlot *s = bc_add_md_slot(p);
        if (s) {
            s->kind = MD_STR;
            s->str = malloc(n + 1);
            if (s->str) {
                for (size_t i = 0; i < n; ++i) s->str[i] = (char)(v[i] & 0xFFu);
                s->str[n] = '\0';
            }
        }
        return;
    }
    if (code == 2 && n >= 2) { // METADATA_VALUE [type, val_id]
        BcMdSlot *s = bc_add_md_slot(p);
        if (s) {
            s->kind = MD_VAL;
            s->val_id = (uint32_t)v[1];
        }
        return;
    }
    if (code == 3) { // METADATA_NODE [md_idx_1based...]
        BcMdSlot *s = bc_add_md_slot(p);
        if (s) {
            s->kind = MD_NODE;
            if (n > 0) {
                s->elems = malloc(n * sizeof(uint32_t));
                if (s->elems) {
                    s->count = (uint32_t)n;
                    for (size_t i = 0; i < n; ++i) s->elems[i] = (uint32_t)v[i];
                }
            }
        }
        return;
    }
    if (code == 4) { // METADATA_NAME
        free(p->md_last_name);
        if (blob && blob_len > 0) {
            p->md_last_name = air_strdup_n((const char *)blob, blob_len);
        } else {
            p->md_last_name = malloc(n + 1);
            if (p->md_last_name) {
                for (size_t i = 0; i < n; ++i) p->md_last_name[i] = (char)(v[i] & 0xFFu);
                p->md_last_name[n] = '\0';
            }
        }
        return;
    }
    if (code == 10 && p->md_last_name) { // METADATA_NAMED_NODE [md_idx_0based...]
        int is_vert = (strcmp(p->md_last_name, "air.vertex") == 0);
        int is_frag = (strcmp(p->md_last_name, "air.fragment") == 0);
        int is_kern = (strcmp(p->md_last_name, "air.kernel") == 0);
        if (is_vert || is_frag || is_kern) {
            for (size_t i = 0; i < n; ++i) {
                const BcMdSlot *entry = bc_md_get(p, (uint32_t)v[i] + 1);
                if (!entry || entry->kind != MD_NODE) continue;
                // entry = (func_val, outputs_node, inputs_node)
                if (entry->count >= 2) {
                    const BcMdSlot *outs = bc_md_get(p, entry->elems[1]);
                    if (outs && outs->kind == MD_NODE) {
                        for (uint32_t j = 0; j < outs->count; ++j) {
                            bc_parse_air_binding_node(p, bc_md_get(p, outs->elems[j]), 1, is_frag);
                        }
                    }
                }
                if (entry->count >= 3) {
                    const BcMdSlot *ins = bc_md_get(p, entry->elems[2]);
                    if (ins && ins->kind == MD_NODE) {
                        for (uint32_t j = 0; j < ins->count; ++j) {
                            bc_parse_air_binding_node(p, bc_md_get(p, ins->elems[j]), 0, is_frag);
                        }
                    }
                }
                if (is_frag) {
                    for (uint32_t k = 0; k < entry->count; ++k) {
                        const BcMdSlot *es = bc_md_get(p, entry->elems[k]);
                        if (es && es->kind == MD_STR && es->str && strcmp(es->str, "early_fragment_tests") == 0) {
                            p->mod->early_fragment_tests = 1;
                        } else if (es && es->kind == MD_NODE) {
                            for (uint32_t j = 0; j < es->count; ++j) {
                                const BcMdSlot *sub = bc_md_get(p, es->elems[j]);
                                if (sub && sub->kind == MD_STR && sub->str && strcmp(sub->str, "early_fragment_tests") == 0) {
                                    p->mod->early_fragment_tests = 1;
                                }
                            }
                        }
                    }
                }
            }
        }
        return;
    }
    if (code != 38 && code != 39 && code != 27 && code != 29) {
        (void)bc_add_md_slot(p);
    }
}

static void bc_handle_const_record(BcParser *p, uint32_t code, const uint64_t *v, size_t n) {
    if (code == 1 && n >= 1) { // CST_CODE_SETTYPE
        p->cur_const_type = (uint32_t)v[0];
        return;
    }
    AirConst *c = bc_add_const(p);
    if (!c) return;
    if (code == 2) { // CST_CODE_NULL
        c->is_null = 1;
    } else if (code == 3) { // CST_CODE_UNDEF
        c->is_undef = 1;
    } else if (code == 4 && n >= 1) { // CST_CODE_INTEGER (signed VBR: lsb=sign)
        uint64_t raw = v[0];
        c->bits = (raw & 1u) ? (uint64_t)(-(int64_t)(raw >> 1)) : (raw >> 1);
    } else if (code == 6 && n >= 1) { // CST_CODE_FLOAT
        c->is_float = 1;
        c->bits = v[0];
    } else if (code == 7 && n >= 1) { // CST_CODE_AGGREGATE [val0, val1, ...]
        uint32_t v0 = (uint32_t)v[0];
        if (v0 >= p->global_val_count) {
            uint32_t cidx = v0 - p->global_val_count;
            if (cidx < p->mod->const_count) {
                const AirConst *src = &p->mod->consts[cidx];
                c->bits = src->bits;
                c->is_float = src->is_float;
                c->vec_len = src->vec_len;
                memcpy(c->vec_bits, src->vec_bits, sizeof(c->vec_bits));
            }
        }
    } else if (code == 22 && n >= 1) { // CST_CODE_DATA [el0, el1, ...]
        c->bits = v[0];
    } else if (code == 11 && n >= 3) { // CST_CODE_CE_CAST [opcode, opty, opval]
        if (p->ce_cast_count < 64u) {
            uint32_t vid = p->in_fn_body ? (p->fn_ssa_next - 1u) : (p->mod_val_count - 1u);
            p->ce_casts[p->ce_cast_count].val_id = vid;
            p->ce_casts[p->ce_cast_count].src_val_id = (uint32_t)v[2];
            p->ce_cast_count++;
        }
    }
}

static AirInst *bc_add_inst(BcParser *p, AirOpcode op, uint32_t subop) {
    AirBcModule *m = p->mod;
    if (m->inst_count == p->inst_cap) {
        size_t ncap = p->inst_cap ? p->inst_cap * 2 : 128;
        AirInst *ni = realloc(m->insts, ncap * sizeof(*ni));
        if (!ni) return NULL;
        m->insts = ni;
        p->inst_cap = ncap;
    }
    AirInst *ins = &m->insts[m->inst_count++];
    memset(ins, 0, sizeof(*ins));
    ins->op = op;
    ins->subop = subop;
    ins->bb_idx = p->cur_bb;
    ins->ssa_id = UINT32_MAX;
    ins->callee_func_idx = UINT32_MAX;
    return ins;
}

static uint32_t bc_assign_ssa(BcParser *p, AirInst *ins) {
    uint32_t id = p->fn_ssa_next++;
    if (ins) ins->ssa_id = id;
    return id;
}

static void bc_handle_func_record(BcParser *p, uint32_t code, const uint64_t *v, size_t n) {
    AirBcModule *m = p->mod;
    switch (code) {
    case 1: // FUNC_CODE_DECLAREBLOCKS
        if (n >= 1) m->num_bbs = (uint32_t)v[0];
        p->cur_bb = 0;
        break;
    case 2: { // FUNC_CODE_INST_BINOP [lhs, rhs, opcode, (flags)]
        if (n >= 3) {
            AirInst *ins = bc_add_inst(p, AIR_OP_BINOP, (uint32_t)v[2]);
            if (ins) {
                ins->ops[0] = bc_resolve_rel_val(p, v[0]);
                ins->ops[1] = bc_resolve_rel_val(p, v[1]);
                ins->op_count = 2;
            }
            bc_assign_ssa(p, ins);
        }
        break;
    }
    case 3: { // FUNC_CODE_INST_CAST [opval, destty, castopc]
        if (n >= 3) {
            AirInst *ins = bc_add_inst(p, AIR_OP_CAST, (uint32_t)v[2]);
            if (ins) {
                ins->ops[0] = bc_resolve_rel_val(p, v[0]);
                ins->type_idx = (uint32_t)v[1];
                ins->op_count = 1;
            }
            bc_assign_ssa(p, ins);
        }
        break;
    }
    case 4: // GEP_OLD
    case 43: { // FUNC_CODE_INST_GEP [inbounds, type, ptr, idx...]
        AirInst *ins = bc_add_inst(p, AIR_OP_GEP, 0);
        if (ins && n >= 3) {
            ins->type_idx = (uint32_t)v[1];
            uint32_t cnt = (uint32_t)(n - 2);
            if (cnt > 8) cnt = 8;
            for (uint32_t i = 0; i < cnt; ++i) ins->ops[i] = bc_resolve_rel_val(p, v[2 + i]);
            ins->op_count = cnt;
        }
        bc_assign_ssa(p, ins);
        break;
    }
    case 5: // SELECT
    case 29: { // VSELECT [op1, op2, cond]
        if (n >= 3) {
            AirInst *ins = bc_add_inst(p, AIR_OP_SELECT, 0);
            if (ins) {
                ins->ops[0] = bc_resolve_rel_val(p, v[0]);
                ins->ops[1] = bc_resolve_rel_val(p, v[1]);
                ins->ops[2] = bc_resolve_rel_val(p, v[2]);
                ins->op_count = 3;
            }
            bc_assign_ssa(p, ins);
        }
        break;
    }
    case 6: { // EXTRACTELT [vec, idx]
        if (n >= 2) {
            AirInst *ins = bc_add_inst(p, AIR_OP_EXTRACTELT, 0);
            if (ins) {
                ins->ops[0] = bc_resolve_rel_val(p, v[0]);
                ins->ops[1] = bc_resolve_rel_val(p, v[1]);
                ins->op_count = 2;
            }
            bc_assign_ssa(p, ins);
        }
        break;
    }
    case 7: { // INSERTELT [vec, elt, idx]
        if (n >= 3) {
            AirInst *ins = bc_add_inst(p, AIR_OP_INSERTELT, 0);
            if (ins) {
                ins->ops[0] = bc_resolve_rel_val(p, v[0]);
                ins->ops[1] = bc_resolve_rel_val(p, v[1]);
                ins->ops[2] = bc_resolve_rel_val(p, v[2]);
                ins->op_count = 3;
            }
            bc_assign_ssa(p, ins);
        }
        break;
    }
    case 8: { // SHUFFLEVEC [v1, v2, mask]
        if (n >= 3) {
            AirInst *ins = bc_add_inst(p, AIR_OP_SHUFFLEVEC, 0);
            if (ins) {
                ins->ops[0] = bc_resolve_rel_val(p, v[0]);
                ins->ops[1] = bc_resolve_rel_val(p, v[1]);
                ins->ops[2] = bc_resolve_rel_val(p, v[2]);
                ins->op_count = 3;
            }
            bc_assign_ssa(p, ins);
        }
        break;
    }
    case 10: { // FUNC_CODE_INST_RET [opval?]
        AirInst *ins = bc_add_inst(p, AIR_OP_RET, 0);
        if (ins && n >= 1) {
            ins->ops[0] = bc_resolve_rel_val(p, v[0]);
            ins->op_count = 1;
        }
        p->cur_bb++;
        break;
    }
    case 11: { // FUNC_CODE_INST_BR [bb] or [bb_true, bb_false, cond]
        AirInst *ins = bc_add_inst(p, AIR_OP_BR, 0);
        if (ins) {
            uint32_t cnt = n > 3 ? 3 : (uint32_t)n;
            for (uint32_t i = 0; i < cnt; ++i) ins->ops[i] = (uint32_t)v[i];
            if (cnt == 3) ins->ops[2] = bc_resolve_rel_val(p, v[2]);
            ins->op_count = cnt;
        }
        p->cur_bb++;
        break;
    }
    case 12: { // FUNC_CODE_INST_SWITCH [opty, cond, default_bb, val0, bb0, ...]
        AirInst *ins = bc_add_inst(p, AIR_OP_SWITCH, 0);
        if (ins && n >= 3) {
            ins->type_idx = (uint32_t)(v[0] & 0xFFFFu);
            ins->ops[0] = bc_resolve_rel_val(p, v[1]);
            ins->ops[1] = (uint32_t)v[2];
            ins->op_count = 2;
            if ((v[0] >> 16) == 0 && n >= 5) {
                uint32_t ncases = (uint32_t)((n - 3) / 2);
                ins->switch_vals = malloc(ncases * sizeof(uint32_t));
                ins->switch_bbs = malloc(ncases * sizeof(uint32_t));
                if (ins->switch_vals && ins->switch_bbs) {
                    uint32_t sc = 0;
                    for (uint32_t k = 0; k < ncases; ++k) {
                        uint32_t cv = 0;
                        uint32_t vid = (uint32_t)v[3 + k * 2];
                        (void)bc_const_u32(p, vid, &cv);
                        ins->switch_vals[sc] = cv;
                        ins->switch_bbs[sc] = (uint32_t)v[4 + k * 2];
                        sc++;
                    }
                    ins->switch_count = sc;
                } else {
                    free(ins->switch_vals);
                    free(ins->switch_bbs);
                    ins->switch_vals = NULL;
                    ins->switch_bbs = NULL;
                }
            }
        }
        p->cur_bb++;
        break;
    }
    case 16: { // PHI [ty, val0, bb0, val1, bb1, ...]
        AirInst *ins = bc_add_inst(p, AIR_OP_PHI, 0);
        if (ins && n >= 1) {
            ins->type_idx = (uint32_t)v[0];
            uint32_t npairs = (uint32_t)((n - 1) / 2);
            if (npairs > 0) {
                ins->phi_vals = malloc(npairs * sizeof(uint32_t));
                ins->phi_bbs = malloc(npairs * sizeof(uint32_t));
            }
            uint32_t cnt = 0, pc = 0;
            for (size_t i = 1; i + 1 < n; i += 2) {
                uint64_t raw = v[i];
                int64_t sdelta = (raw & 1u) ? -(int64_t)(raw >> 1) : (int64_t)(raw >> 1);
                int64_t abs_v = (int64_t)p->fn_ssa_next - sdelta;
                uint32_t pv = abs_v >= 0 ? (uint32_t)abs_v : 0u;
                uint32_t pbb = (uint32_t)v[i + 1];
                if (cnt + 2 <= 8) {
                    ins->ops[cnt++] = pv;
                    ins->ops[cnt++] = pbb;
                }
                if (ins->phi_vals && ins->phi_bbs && pc < npairs) {
                    ins->phi_vals[pc] = pv;
                    ins->phi_bbs[pc] = pbb;
                    pc++;
                }
            }
            ins->op_count = cnt;
            ins->phi_count = pc;
        }
        bc_assign_ssa(p, ins);
        break;
    }
    case 19: { // ALLOCA
        AirInst *ins = bc_add_inst(p, AIR_OP_ALLOCA, 0);
        if (ins && n >= 1) ins->type_idx = (uint32_t)v[0];
        bc_assign_ssa(p, ins);
        break;
    }
    case 20: { // LOAD [ptr, ty, align, vol]
        AirInst *ins = bc_add_inst(p, AIR_OP_LOAD, 0);
        if (ins && n >= 2) {
            ins->ops[0] = bc_resolve_rel_val(p, v[0]);
            ins->type_idx = (uint32_t)v[1];
            ins->op_count = 1;
        }
        bc_assign_ssa(p, ins);
        break;
    }
    case 24: // STORE_OLD
    case 44: { // STORE [ptr, val, align, vol]
        AirInst *ins = bc_add_inst(p, AIR_OP_STORE, 0);
        if (ins && n >= 2) {
            ins->ops[0] = bc_resolve_rel_val(p, v[0]);
            ins->ops[1] = bc_resolve_rel_val(p, v[1]);
            ins->op_count = 2;
        }
        break;
    }
    case 26: { // EXTRACTVAL [agg, idx...]
        AirInst *ins = bc_add_inst(p, AIR_OP_EXTRACTVAL, 0);
        if (ins && n >= 2) {
            ins->ops[0] = bc_resolve_rel_val(p, v[0]);
            ins->ops[1] = (uint32_t)v[1];
            ins->op_count = 2;
        }
        bc_assign_ssa(p, ins);
        break;
    }
    case 27: { // INSERTVAL [agg, elt, idx...]
        AirInst *ins = bc_add_inst(p, AIR_OP_INSERTVAL, 0);
        if (ins && n >= 3) {
            ins->ops[0] = bc_resolve_rel_val(p, v[0]);
            ins->ops[1] = bc_resolve_rel_val(p, v[1]);
            ins->ops[2] = (uint32_t)v[2];
            ins->op_count = 3;
        }
        bc_assign_ssa(p, ins);
        break;
    }
    case 28: { // CMP2 [lhs, rhs, pred]
        if (n >= 3) {
            AirInst *ins = bc_add_inst(p, AIR_OP_CMP, (uint32_t)v[2]);
            if (ins) {
                ins->ops[0] = bc_resolve_rel_val(p, v[0]);
                ins->ops[1] = bc_resolve_rel_val(p, v[1]);
                ins->op_count = 2;
            }
            bc_assign_ssa(p, ins);
        }
        break;
    }
    case 34: { // FUNC_CODE_INST_CALL [paramattr, ccinfo, (fmf if bit17), (fnty if bit15), fnid, args...]
        AirInst *ins = bc_add_inst(p, AIR_OP_CALL, 0);
        if (ins && n >= 3) {
            uint64_t ccinfo = v[1];
            size_t cur = 2;
            if ((ccinfo & (1ull << 17)) != 0 && cur < n) cur++; // FastMathFlags (CALL_FMF)
            uint32_t call_fty = UINT32_MAX;
            if ((ccinfo & (1ull << 15)) != 0 && cur < n) { // explicit function type (CALL_EXPLICIT_TYPE)
                call_fty = (uint32_t)v[cur++];
                ins->type_idx = call_fty;
            }
            if (cur < n) {
                uint32_t abs_callee = bc_resolve_rel_val(p, v[cur++]);
                ins->subop = abs_callee;
                if (abs_callee < p->global_val_count && p->fn_val_to_func &&
                    p->fn_val_to_func[abs_callee] < m->func_count) {
                    ins->callee_func_idx = p->fn_val_to_func[abs_callee];
                    if (call_fty == UINT32_MAX) {
                        call_fty = m->funcs[ins->callee_func_idx].func_type_idx;
                        ins->type_idx = call_fty;
                    }
                }
            }
            uint32_t cnt = 0;
            for (size_t i = cur; i < n && cnt < 8; ++i) {
                ins->ops[cnt++] = bc_resolve_rel_val(p, v[i]);
            }
            ins->op_count = cnt;
            // Only non-void calls produce an SSA value in LLVM bitcode!
            int is_void_call = 0;
            if (call_fty < m->type_count) {
                uint32_t ft = call_fty;
                if (m->types[ft].kind == AIR_TY_PTR && m->types[ft].elem_type < m->type_count)
                    ft = m->types[ft].elem_type;
                if (m->types[ft].kind == AIR_TY_FUNC && m->types[ft].elem_type < m->type_count &&
                    m->types[m->types[ft].elem_type].kind == AIR_TY_VOID) {
                    is_void_call = 1;
                }
            }
            if (!is_void_call) bc_assign_ssa(p, ins);
        }
        break;
    }
    case 56: { // FUNC_CODE_INST_UNOP [opval, opcode]
        if (n >= 2) {
            AirInst *ins = bc_add_inst(p, AIR_OP_UNOP, (uint32_t)v[1]);
            if (ins) {
                ins->ops[0] = bc_resolve_rel_val(p, v[0]);
                ins->op_count = 1;
            }
            bc_assign_ssa(p, ins);
        }
        break;
    }
    default:
        break;
    }
}

static int bc_parse_block(BcParser *p, uint32_t block_id, uint32_t abbrev_w, int depth) {
    if (depth > 8 || abbrev_w == 0 || abbrev_w > 24) return -1;
    BcAbbrev *abbrevs = NULL;
    uint32_t ab_count = 0, ab_cap = 0;
    uint64_t *vals = NULL;
    size_t vals_cap = 0;

    // Inherit BLOCKINFO abbrevs for this block_id.
    BcBlockInfoEntry *bie = bc_bi_get_or_add(p, block_id, 0);
    if (bie) {
        for (uint32_t i = 0; i < bie->count; ++i) {
            BcAbbrev cp = {0};
            cp.count = bie->abbrevs[i].count;
            cp.ops = malloc(cp.count * sizeof(BcAbbrevOp));
            if (!cp.ops) goto fail;
            memcpy(cp.ops, bie->abbrevs[i].ops, cp.count * sizeof(BcAbbrevOp));
            if (bc_push_abbrev(&abbrevs, &ab_count, &ab_cap, cp) != 0) goto fail;
        }
    }

    uint32_t cur_bi_bid = UINT32_MAX;

    while (!p->br.err && p->br.bitpos < p->br.nbits) {
        uint64_t aid = br_read(&p->br, abbrev_w);
        if (p->br.err) break;
        if (aid == 0) { // END_BLOCK
            br_align32(&p->br);
            break;
        }
        if (aid == 1) { // ENTER_SUBBLOCK
            uint32_t sid = (uint32_t)br_vbr(&p->br, 8);
            uint32_t saw = (uint32_t)br_vbr(&p->br, 4);
            br_align32(&p->br);
            uint64_t slen_words = br_read(&p->br, 32);
            uint64_t slen_bits = slen_words * 32ull;
            if (p->br.err || slen_bits > p->br.nbits - p->br.bitpos) goto fail;
            uint64_t send = p->br.bitpos + slen_bits;
            int want_fn = 0;
            uint32_t this_fn_idx = UINT32_MAX;
            if (sid == BC_BLK_FUNCTION) {
                uint32_t def_ord = p->fn_body_cursor++;
                uint32_t seen_defs = 0;
                uint32_t best_fn = UINT32_MAX;
                uint32_t best_argc = 0;
                for (size_t fi = 0; fi < p->mod->func_count; ++fi) {
                    if (p->mod->funcs[fi].is_proto) continue;
                    if (seen_defs == def_ord) this_fn_idx = (uint32_t)fi;
                    uint32_t fty = p->mod->funcs[fi].func_type_idx;
                    if (fty < p->mod->type_count && p->mod->types[fty].kind == AIR_TY_PTR)
                        fty = p->mod->types[fty].elem_type;
                    uint32_t ac = (fty < p->mod->type_count && p->mod->types[fty].kind == AIR_TY_FUNC)
                                      ? p->mod->types[fty].count : 0;
                    if (best_fn == UINT32_MAX || ac > best_argc) {
                        best_fn = (uint32_t)fi;
                        best_argc = ac;
                    }
                    seen_defs++;
                }
                if (!p->seen_fn_body && this_fn_idx != UINT32_MAX && this_fn_idx == best_fn) {
                    want_fn = 1;
                    p->mod->entry_func_idx = this_fn_idx;
                }
            }
            int parse_it = (sid == BC_BLK_BLOCKINFO || sid == BC_BLK_MODULE ||
                            sid == BC_BLK_TYPE_NEW || sid == BC_BLK_CONSTANTS ||
                            sid == BC_BLK_METADATA || sid == BC_BLK_STRTAB || want_fn);
            if (parse_it) {
                if (sid == BC_BLK_FUNCTION) {
                    p->seen_fn_body = 1;
                    p->in_fn_body = 1;
                    uint32_t argc = 0;
                    if (p->mod->entry_func_idx < p->mod->func_count) {
                        uint32_t fty = p->mod->funcs[p->mod->entry_func_idx].func_type_idx;
                        if (fty < p->mod->type_count && p->mod->types[fty].kind == AIR_TY_PTR) {
                            fty = p->mod->types[fty].elem_type;
                        }
                        if (fty < p->mod->type_count && p->mod->types[fty].kind == AIR_TY_FUNC) {
                            argc = p->mod->types[fty].count;
                            p->mod->ret_type_idx = p->mod->types[fty].elem_type;
                            for (uint32_t ai = 0; ai < argc && ai < 128; ++ai) {
                                p->mod->param_types[ai] = p->mod->types[fty].subtypes[ai];
                            }
                        }
                    }
                    p->mod->global_val_base = p->global_val_count;
                    p->mod->func_arg_count = argc;
                    p->fn_ssa_next = p->mod_val_count + argc;
                }
                uint64_t saved_nbits = p->br.nbits;
                p->br.nbits = send;
                int rc = bc_parse_block(p, sid, saw, depth + 1);
                p->br.nbits = saved_nbits;
                if (sid == BC_BLK_FUNCTION) p->in_fn_body = 0;
                if (rc != 0) goto fail;
            }
            p->br.bitpos = send;
            continue;
        }
        if (aid == 2) { // DEFINE_ABBREV
            BcAbbrev ab = {0};
            if (bc_read_abbrev(&p->br, &ab) != 0) goto fail;
            if (block_id == BC_BLK_BLOCKINFO && cur_bi_bid != UINT32_MAX) {
                BcBlockInfoEntry *e = bc_bi_get_or_add(p, cur_bi_bid, 1);
                if (!e || bc_push_abbrev(&e->abbrevs, &e->count, &e->cap, ab) != 0) goto fail;
            } else {
                if (bc_push_abbrev(&abbrevs, &ab_count, &ab_cap, ab) != 0) goto fail;
            }
            continue;
        }

        uint32_t rec_code = 0;
        size_t nvals = 0;
        const uint8_t *blob = NULL;
        size_t blob_len = 0;

        if (aid == 3) { // UNABBREV_RECORD
            rec_code = (uint32_t)br_vbr(&p->br, 6);
            uint64_t nops = br_vbr(&p->br, 6);
            if (p->br.err || nops > 65536) goto fail;
            if (nops > vals_cap) {
                uint64_t *nv = realloc(vals, (size_t)nops * sizeof(uint64_t));
                if (!nv) goto fail;
                vals = nv;
                vals_cap = (size_t)nops;
            }
            for (uint64_t i = 0; i < nops; ++i) vals[i] = br_vbr(&p->br, 6);
            nvals = (size_t)nops;
        } else {
            uint64_t idx = aid - 4;
            if (!abbrevs || idx >= ab_count) goto fail;
            const BcAbbrev *ab = &abbrevs[idx];
            uint32_t op_count = ab->count;
            for (uint32_t i = 0; i < op_count; ++i) {
                uint8_t k = ab->ops[i].kind;
                uint64_t arg = ab->ops[i].val;
                if (k == ABBREV_OP_ARRAY) {
                    if (i + 1 >= ab->count) goto fail;
                    uint8_t ek = ab->ops[++i].kind;
                    uint64_t earg = ab->ops[i].val;
                    uint64_t alen = br_vbr(&p->br, 6);
                    if (p->br.err || alen > 1048576) goto fail;
                    if (nvals + (size_t)alen > vals_cap) {
                        size_t ncap = nvals + (size_t)alen + 32;
                        uint64_t *nv = realloc(vals, ncap * sizeof(uint64_t));
                        if (!nv) goto fail;
                        vals = nv;
                        vals_cap = ncap;
                    }
                    for (uint64_t j = 0; j < alen; ++j) {
                        if (ek == ABBREV_OP_FIXED) vals[nvals++] = br_read(&p->br, (uint32_t)earg);
                        else if (ek == ABBREV_OP_VBR) vals[nvals++] = br_vbr(&p->br, (uint32_t)earg);
                        else if (ek == ABBREV_OP_CHAR6) vals[nvals++] = bc_decode_char6(br_read(&p->br, 6));
                        else vals[nvals++] = 0;
                    }
                    continue;
                }
                if (k == ABBREV_OP_BLOB) {
                    uint64_t blen = br_vbr(&p->br, 6);
                    br_align32(&p->br);
                    size_t boff = (size_t)(p->br.bitpos >> 3);
                    if (p->br.err || blen > p->br.nbytes - boff) goto fail;
                    blob = p->br.buf + boff;
                    blob_len = (size_t)blen;
                    p->br.bitpos += blen * 8ull;
                    br_align32(&p->br);
                    continue;
                }
                if (nvals + 1 > vals_cap) {
                    size_t ncap = vals_cap ? vals_cap * 2 : 32;
                    uint64_t *nv = realloc(vals, ncap * sizeof(uint64_t));
                    if (!nv) goto fail;
                    vals = nv;
                    vals_cap = ncap;
                }
                if (k == ABBREV_OP_LIT) vals[nvals++] = arg;
                else if (k == ABBREV_OP_FIXED) vals[nvals++] = br_read(&p->br, (uint32_t)arg);
                else if (k == ABBREV_OP_VBR) vals[nvals++] = br_vbr(&p->br, (uint32_t)arg);
                else if (k == ABBREV_OP_CHAR6) vals[nvals++] = bc_decode_char6(br_read(&p->br, 6));
            }
            if (nvals == 0) continue;
            rec_code = (uint32_t)vals[0];
            // Shift values down by 1 so vals[0..] matches UNABBREV_RECORD operands
            if (nvals > 1) memmove(vals, vals + 1, (nvals - 1) * sizeof(uint64_t));
            nvals -= 1;
        }

        if (block_id == BC_BLK_BLOCKINFO && rec_code == 1 && nvals >= 1) {
            cur_bi_bid = (uint32_t)vals[0];
        } else if (block_id == BC_BLK_STRTAB && rec_code == 1 && blob) {
            p->strtab = blob;
            p->strtab_len = blob_len;
        } else if (block_id == BC_BLK_TYPE_NEW) {
            bc_handle_type_record(p, rec_code, vals, nvals);
        } else if (block_id == BC_BLK_MODULE) {
            bc_handle_module_record(p, rec_code, vals, nvals);
        } else if (block_id == BC_BLK_CONSTANTS) {
            bc_handle_const_record(p, rec_code, vals, nvals);
        } else if (block_id == BC_BLK_METADATA) {
            bc_handle_metadata_record(p, rec_code, vals, nvals, blob, blob_len);
        } else if (block_id == BC_BLK_FUNCTION) {
            bc_handle_func_record(p, rec_code, vals, nvals);
        }
    }

    free(vals);
    for (uint32_t i = 0; i < ab_count; ++i) bc_abbrev_free(&abbrevs[i]);
    free(abbrevs);
    return p->br.err ? -1 : 0;

fail:
    free(vals);
    for (uint32_t i = 0; i < ab_count; ++i) bc_abbrev_free(&abbrevs[i]);
    free(abbrevs);
    return -1;
}

int air_bc_parse(AirBcModule *out, const void *bc_data, size_t bc_size) {
    if (!out || !bc_data || bc_size < 8) return -1;
    memset(out, 0, sizeof(*out));
    out->entry_func_idx = UINT32_MAX;

    const uint8_t *raw = (const uint8_t *)bc_data;
    size_t len = bc_size;

    // Unwrap 20-byte LLVM Bitcode Wrapper (0x0B17C0DE) if present.
    if (len >= 20 && rd_u32_le(raw) == 0x0B17C0DEu) {
        uint32_t off = rd_u32_le(raw + 8);
        uint32_t sz = rd_u32_le(raw + 12);
        if ((size_t)off > len || (size_t)sz > len - (size_t)off) return -2;
        raw += off;
        len = sz;
    }
    if (len < 8 || raw[0] != 'B' || raw[1] != 'C' || raw[2] != 0xC0 || raw[3] != 0xDE) {
        return -3;
    }

    BcParser p;
    memset(&p, 0, sizeof(p));
    p.mod = out;
    p.br.buf = raw;
    p.br.nbytes = len;
    p.br.bitpos = 32;
    p.br.nbits = (uint64_t)len * 8ull;

    int rc = 0;
    while (!p.br.err && p.br.bitpos + 2 <= p.br.nbits) {
        uint64_t aid = br_read(&p.br, 2);
        if (aid != 1) break;
        uint32_t sid = (uint32_t)br_vbr(&p.br, 8);
        uint32_t saw = (uint32_t)br_vbr(&p.br, 4);
        br_align32(&p.br);
        uint64_t slen_bits = br_read(&p.br, 32) * 32ull;
        if (p.br.err || slen_bits > p.br.nbits - p.br.bitpos) {
            rc = -4;
            break;
        }
        uint64_t send = p.br.bitpos + slen_bits;
        if (sid == BC_BLK_BLOCKINFO || sid == BC_BLK_MODULE || sid == BC_BLK_STRTAB) {
            uint64_t saved = p.br.nbits;
            p.br.nbits = send;
            rc = bc_parse_block(&p, sid, saw, 0);
            p.br.nbits = saved;
            if (rc != 0) break;
        }
        p.br.bitpos = send;
    }

    // Resolve function names and @__air_sampler_state* inline samplers from STRTAB_BLOCK.
    if (rc == 0 && p.strtab) {
        if (p.fn_spans) {
            for (size_t i = 0; i < out->func_count; ++i) {
                uint64_t off = p.fn_spans[i].off;
                uint64_t flen = p.fn_spans[i].len;
                if (off <= p.strtab_len && flen <= p.strtab_len - off) {
                    out->funcs[i].name = air_strdup_n((const char *)(p.strtab + off), (size_t)flen);
                    if (out->funcs[i].name) {
                        if (strncmp(out->funcs[i].name, "air.", 4) == 0) out->air_intrinsic_count++;
                        else if (strncmp(out->funcs[i].name, "llvm.", 5) == 0) out->llvm_intrinsic_count++;
                    }
                }
            }
        }
        for (uint32_t gi = 0; gi < p.global_rec_count; ++gi) {
            uint64_t off = p.globals[gi].off;
            uint64_t glen = p.globals[gi].len;
            if (off <= p.strtab_len && glen <= p.strtab_len - off &&
                glen >= 19u && memcmp(p.strtab + off, "__air_sampler_state", 19u) == 0) {
                uint64_t sbits = 0;
                if (p.globals[gi].init_id > 0) {
                    uint32_t iv = p.globals[gi].init_id - 1u;
                    if (iv >= p.global_val_count) {
                        uint32_t cidx = iv - p.global_val_count;
                        if (cidx < out->const_count) sbits = out->consts[cidx].bits;
                    }
                }
                if (out->inline_sampler_count < 32u) {
                    out->inline_sampler_ssas[out->inline_sampler_count] = p.globals[gi].val_id;
                    out->inline_sampler_bits[out->inline_sampler_count] = sbits;
                    out->inline_sampler_count++;
                }
                for (uint32_t ci = 0; ci < p.ce_cast_count; ++ci) {
                    if (p.ce_casts[ci].src_val_id == p.globals[gi].val_id && out->inline_sampler_count < 32u) {
                        out->inline_sampler_ssas[out->inline_sampler_count] = p.ce_casts[ci].val_id;
                        out->inline_sampler_bits[out->inline_sampler_count] = sbits;
                        out->inline_sampler_count++;
                    }
                }
            }
        }
    }

    // Cleanup temporary parser structures.
    for (uint32_t i = 0; i < p.bi_count; ++i) {
        for (uint32_t j = 0; j < p.bi[i].count; ++j) bc_abbrev_free(&p.bi[i].abbrevs[j]);
        free(p.bi[i].abbrevs);
    }
    free(p.bi);
    free(p.fn_spans);
    free(p.pending_struct_name);
    free(p.fn_val_to_func);
    for (size_t i = 0; i < p.md_count; ++i) {
        free(p.md_slots[i].str);
        free(p.md_slots[i].elems);
    }
    free(p.md_slots);
    free(p.md_last_name);

    if (rc != 0) {
        air_bc_destroy(out);
        return rc;
    }
    air_vk_assign_varying_locations(out->bindings, out->binding_count);
    return 0;
}

void air_bc_destroy(AirBcModule *mod) {
    if (!mod) return;
    if (mod->types) {
        for (size_t i = 0; i < mod->type_count; ++i) {
            free(mod->types[i].subtypes);
            free(mod->types[i].name);
        }
        free(mod->types);
    }
    if (mod->funcs) {
        for (size_t i = 0; i < mod->func_count; ++i) free(mod->funcs[i].name);
        free(mod->funcs);
    }
    free(mod->consts);
    for (uint32_t k = 0; k < mod->const_arr_count && k < 16u; ++k) {
        free(mod->const_arr_data[k]);
    }
    if (mod->insts) {
        for (size_t i = 0; i < mod->inst_count; ++i) {
            free(mod->insts[i].switch_vals);
            free(mod->insts[i].switch_bbs);
            free(mod->insts[i].phi_vals);
            free(mod->insts[i].phi_bbs);
        }
        free(mod->insts);
    }
    memset(mod, 0, sizeof(*mod));
}
