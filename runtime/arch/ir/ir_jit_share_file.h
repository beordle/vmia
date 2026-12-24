#ifndef ELF_RUNTIME_ARCH_IR_IR_JIT_SHARE_FILE_H
#define ELF_RUNTIME_ARCH_IR_IR_JIT_SHARE_FILE_H

// The file an instance keeps its shared translations in for later instances (ir_jit_share.h;
// refactor/30-persistent-translations.md, section 14), as bytes: this unit reads one as what it is,
// input of unknown origin. Every offset and count it follows is checked against the file's size
// first, and nothing it returns points outside the bytes it was given. It knows the blocks only as
// sizes; ir_jit_share.c makes them blocks again.
//
// The layout, in the order it is written (one pass, nothing rewritten):
//
//   head    IrJitShareFileHead: the format's version and the build that wrote it
//   blobs   one for each block, 8-aligned: IrJitShareBlobHead (its key, its sizes and a checksum of
//           the rest), then the block's record packed (ir_jit_share_pack), the guest code it was
//           made from, and its host code, each free of where it was in memory. The blobs of the
//           blocks the writing instance used come first, in the order it first used them.
//   table   an IrJitShareFileEntry for each blob, in their order: where it is, the hash of its
//           key, how often it was taken and for how many saves it was not
//   index   32-bit slots, a power of two of them: the number of a table entry plus one, or 0;
//           an entry is in the first free slot from its hash on
//   tail    IrJitShareFileTail, the file's last bytes: where the parts are. A file cut short has
//           no tail and is no file.
//
// A file is taken by mapping it: opening one reads its head and tail, and a block costs the pages
// of its index slot, its table entry and its blob when it is first wanted.
//
// Knows no host OS headers (`tools/check_layout.sh`).

#include <stddef.h>
#include <stdint.h>

#define IR_JIT_SHARE_DISK_MAGIC UINT64_C(0x31434a4961696d76) // "vmiaIJC1"
#define IR_JIT_SHARE_TAIL_MAGIC UINT64_C(0x444e454a4961696d) // "miaIJEND"
// 18: a 16-byte store from the state copied as two 8-byte halves (refactor/56-host-emit.md, section 7);
// blobs found through an index and taken one at a time; records packed; kept by use
// (refactor/30-persistent-translations.md, section 14)
// 19: no XOR between a comparison and the uses of its flags (refactor/56-host-emit.md, "条件标志"):
// translations kept from before took the wrong side of such a condition
// 20: AArch32's blocks are movable and found without their pc
// 21: a Darwin guest's accesses at its own addresses (flavor bit 63; refactor/56-host-emit.md, section 7)
#define IR_JIT_SHARE_DISK_VERSION 21u

enum {
    IR_JIT_SHARE_HOST_AARCH64 = 1u,
    IR_JIT_SHARE_HOST_X86_64 = 2u,
    // The most a block may be made of: what a file says beyond these is not a block.
    IR_JIT_SHARE_MAX_INSNS = 4096u,
    IR_JIT_SHARE_MAX_OPS = 65536u,
    IR_JIT_SHARE_MAX_ORIG = 65536u,
    IR_JIT_SHARE_MAX_RELOCS = 512u,
    IR_JIT_SHARE_MAX_CODE = 1024u * 1024u,
    // How far from its hash's slot an entry may be in the index: the writer leaves out an entry it
    // could only put further, and a reader looks no further.
    IR_JIT_SHARE_MAX_PROBES = 256u,
};

// Exact identity of the worker binary that produced a persistent cache file (e.g. dev, ino,
// size, mtime_ns, ctime_ns). Any rebuild or binary change automatically invalidates stale caches.
typedef struct IrJitShareBuildId {
    uint64_t words[5];
} IrJitShareBuildId;

typedef struct IrJitShareKey {
    uint64_t dev;
    uint64_t ino;
    uint64_t file_size;
    uint64_t mtime_ns;
    uint64_t ctime_ns;
    uint64_t file_offset;
    uint64_t pc;
    uint64_t flavor;
} IrJitShareKey;

typedef struct IrJitShareFileHead {
    uint64_t magic;    // IR_JIT_SHARE_DISK_MAGIC
    uint64_t reserved; // 0
    uint32_t version;  // IR_JIT_SHARE_DISK_VERSION
    uint32_t host_arch; // IR_JIT_SHARE_HOST_*
    IrJitShareBuildId build;
} IrJitShareFileHead;

typedef struct IrJitShareFileTail {
    uint64_t magic;       // IR_JIT_SHARE_TAIL_MAGIC
    uint64_t total_bytes; // the file's size
    uint64_t blobs_bytes; // the blobs, which follow the head
    uint64_t hot_bytes;   // the first of them: the blocks the writing instance used
    uint64_t table_off;   // `count` entries
    uint64_t index_off;   // `index_slots` slots
    uint32_t count;
    uint32_t hot_count;
    uint32_t index_slots;
    uint32_t entry_bytes; // the writer's sizeof(IrJitSharedEntry), IrBlock and IrOp: a record
    uint32_t block_bytes; // unpacks into them
    uint32_t op_bytes;
    uint32_t links;       // the link slots its blocks use (ir_jit_share_take_links)
    uint32_t reserved;
    uint64_t check;       // ir_jit_share_check of the head, then of the tail before this field
    uint64_t pad[5];
} IrJitShareFileTail;

typedef struct IrJitShareFileEntry {
    uint64_t key_hash;   // ir_jit_share_key_hash of the blob's key
    uint32_t blob;       // where the blob starts, in units of 8 bytes from the first blob
    uint32_t blob_bytes; // 0: the entry has no blob (the writer could not make it)
    uint32_t uses;       // how often the writing instance took the block, when it last did
    uint16_t age;        // the saves since an instance used it: 0 for the hot ones
    uint16_t taken;      // 1: an instance took it from a file, so it serves more than the run that
                         // made it; 0: only its maker used it
} IrJitShareFileEntry;

typedef struct IrJitShareBlobHead {
    IrJitShareKey key;
    uint64_t check;        // ir_jit_share_blob_check: of the key and of the blob after this field
    uint32_t blob_bytes;   // the whole blob: its table entry's
    uint32_t packed_bytes; // the packed record, which follows this head
    uint32_t ninsns;       // what the record unpacks to: the block, ninsns addresses, nops
    uint32_t nops;         // operations, then nrelocs relocations
    uint32_t orig_len;     // the guest code, after the packed record
    uint32_t nrelocs;
    uint32_t code_bytes;   // the host code, after the guest code
    uint32_t reserved;
} IrJitShareBlobHead;

_Static_assert(sizeof(IrJitShareFileHead) == 64, "IrJitShareFileHead must be 64 bytes");
_Static_assert(sizeof(IrJitShareFileTail) == 128, "IrJitShareFileTail must be 128 bytes");
_Static_assert(sizeof(IrJitShareFileEntry) == 24, "IrJitShareFileEntry must be 24 bytes");
_Static_assert(sizeof(IrJitShareBlobHead) == 104, "IrJitShareBlobHead must be 104 bytes");

// A file that was opened: its parts, each within `image`.
typedef struct IrJitShareFile {
    const uint8_t *image;
    size_t bytes;
    const uint8_t *blobs;
    uint64_t blobs_bytes;
    uint64_t hot_bytes;
    const IrJitShareFileEntry *table;
    const uint32_t *index;
    uint32_t count;
    uint32_t hot_count;
    uint32_t index_mask;
    uint32_t links;
} IrJitShareFile;

// What the writer and a reader must agree on besides the format's version.
typedef struct IrJitShareFileShape {
    uint32_t host_arch;
    uint32_t entry_bytes, block_bytes, op_bytes;
} IrJitShareFileShape;

uint64_t ir_jit_share_check(uint64_t seed, const void *data, size_t len);
uint64_t ir_jit_share_key_hash(const IrJitShareKey *key);
// The check of a whole blob (`head` and the blob_bytes it says, which the caller knows are there):
// of its key and of what follows its check.
uint64_t ir_jit_share_blob_check(const IrJitShareBlobHead *head);
// The check of a tail with the head it closes.
uint64_t ir_jit_share_tail_check(const IrJitShareFileHead *head, const IrJitShareFileTail *tail);

// Opens `image` (8-aligned, `bytes` long, unchanged while `file` is used) as a file of `build` and
// `shape`: 0, or -1 for anything else (another version or build, a file cut short, parts that do
// not lie in it).
int ir_jit_share_file_open(IrJitShareFile *file, const void *image, size_t bytes, const IrJitShareBuildId *build,
                           const IrJitShareFileShape *shape);

// The blob of table entry `at`, its sizes within it and within the format's limits, or NULL. With
// `checked`, its bytes are also the ones its writer summed.
const IrJitShareBlobHead *ir_jit_share_file_blob(const IrJitShareFile *file, uint32_t at, int checked);

// The table entry whose blob has `key` (`hash`: its ir_jit_share_key_hash), or UINT32_MAX.
uint32_t ir_jit_share_file_find(const IrJitShareFile *file, uint64_t hash, const IrJitShareKey *key);

// Packs `nwords` 64-bit words into `out`: each as a byte that says which of its bytes are not zero
// and those bytes; a zero word's byte is followed by how many more zero words follow it (at most
// 255). The bytes written, at most ir_jit_share_pack_bound(nwords), or SIZE_MAX when `cap` is less
// than they take.
static inline size_t ir_jit_share_pack_bound(size_t nwords) { return nwords * 9u; }
size_t ir_jit_share_pack(const void *words, size_t nwords, uint8_t *out, size_t cap);
// Unpacks `nwords` words from [in, end) into `out`: where the next packed word is, or NULL when
// the input ends first or is not what ir_jit_share_pack writes.
const uint8_t *ir_jit_share_unpack(const uint8_t *in, const uint8_t *end, void *out, size_t nwords);

#endif
