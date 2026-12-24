// The file an instance keeps its IR JIT's shared translations in (arch/ir/ir_jit_share_file.h): a
// later instance maps it and follows its tail, its index, its table and its blobs' sizes, all of
// them bytes anyone may have written.
//
// The input: a file. It is read as it is, and once more with its tail's size and check made right
// (and the build and the sizes its own head and tail say), so that the fuzzer gets past them to the
// table, the index and the blobs. Every blob the reader gives must lie in the input with all its
// parts, its packed record must unpack within its bytes, and what unpacks must pack again to the
// same words; a key the index leads to must be the key that was asked for.

#include "fuzz.h"
#include "arch/ir/ir_jit_share_file.h"

#include <string.h>

static void walk(const uint8_t *image, size_t size, const IrJitShareFileShape *shape,
                 const IrJitShareBuildId *build) {
    IrJitShareFile file;
    if (ir_jit_share_file_open(&file, image, size, build, shape) != 0) return;
    FUZZ_ASSERT(file.count != 0 && file.hot_count <= file.count);
    FUZZ_ASSERT(file.blobs >= image && file.blobs_bytes <= size - (size_t)(file.blobs - image));
    FUZZ_ASSERT((const uint8_t *)(file.table + file.count) <= image + size);
    FUZZ_ASSERT((const uint8_t *)(file.index + file.index_mask) < image + size);
    // What a record unpacks to, for a block and an operation of at most these sizes.
    size_t block = shape->block_bytes <= 4096u ? shape->block_bytes & ~(size_t)7u : 4096u;
    size_t op = shape->op_bytes <= 256u ? shape->op_bytes & ~(size_t)7u : 256u;
    uint32_t most = file.count < 2048u ? file.count : 2048u;
    for (uint32_t at = 0; at < most; ++at) {
        for (int checked = 0; checked < 2; ++checked) {
            const IrJitShareBlobHead *head = ir_jit_share_file_blob(&file, at, checked);
            if (!head) continue;
            const uint8_t *start = (const uint8_t *)head;
            FUZZ_ASSERT(start >= file.blobs && head->blob_bytes <= file.blobs_bytes - (size_t)(start - file.blobs));
            FUZZ_ASSERT((uint64_t)sizeof(*head) + head->packed_bytes + head->orig_len + head->code_bytes <=
                        head->blob_bytes);
            uint32_t found = ir_jit_share_file_find(&file, ir_jit_share_key_hash(&head->key), &head->key);
            if (found != UINT32_MAX) {
                const IrJitShareBlobHead *other = ir_jit_share_file_blob(&file, found, 0);
                FUZZ_ASSERT(other && !memcmp(&other->key, &head->key, sizeof(head->key)));
            }
            if (checked) continue;
            size_t words = (block + (size_t)head->ninsns * 8u + (size_t)head->nops * op) / 8u + head->nrelocs;
            if (words > 65536u) continue;
            uint64_t *record = malloc((words ? words : 1u) * 8u);
            uint8_t *again = malloc(ir_jit_share_pack_bound(words) + 1u);
            uint64_t *back = malloc((words ? words : 1u) * 8u);
            if (record && again && back) {
                const uint8_t *packed = start + sizeof(*head), *end = packed + head->packed_bytes;
                const uint8_t *rest = ir_jit_share_unpack(packed, end, record, words);
                if (rest) {
                    FUZZ_ASSERT(rest >= packed && rest <= end);
                    size_t bytes = ir_jit_share_pack(record, words, again, ir_jit_share_pack_bound(words));
                    FUZZ_ASSERT(bytes != SIZE_MAX && bytes <= (size_t)(rest - packed));
                    FUZZ_ASSERT(ir_jit_share_unpack(again, again + bytes, back, words) == again + bytes);
                    FUZZ_ASSERT(!memcmp(record, back, words * 8u));
                }
            }
            free(record);
            free(again);
            free(back);
        }
    }
    // A key no blob has leads nowhere, whatever the index says.
    IrJitShareKey none;
    memset(&none, 0xa5, sizeof(none));
    uint32_t found = ir_jit_share_file_find(&file, ir_jit_share_key_hash(&none), &none);
    if (found != UINT32_MAX) {
        const IrJitShareBlobHead *other = ir_jit_share_file_blob(&file, found, 0);
        FUZZ_ASSERT(other && !memcmp(&other->key, &none, sizeof(none)));
    }
}

int LLVMFuzzerTestOneInput(const uint8_t *data, size_t size) {
    // A copy of exactly the input's size, 8-aligned as a mapping is: a read past it is reported.
    uint8_t *image = malloc(size ? size : 1u);
    if (!image) return 0;
    memcpy(image, data, size);
    IrJitShareBuildId build = {.words = {1, 2, 3, 4, 5}};
    IrJitShareFileShape shape = {.host_arch = IR_JIT_SHARE_HOST_X86_64, .entry_bytes = 384, .block_bytes = 256,
                                 .op_bytes = 32};
    walk(image, size, &shape, &build);
    if (size >= sizeof(IrJitShareFileHead) + sizeof(IrJitShareFileTail)) {
        IrJitShareFileHead head;
        IrJitShareFileTail tail;
        memcpy(&head, image, sizeof(head));
        memcpy(&tail, image + size - sizeof(tail), sizeof(tail));
        tail.total_bytes = size;
        tail.check = ir_jit_share_tail_check(&head, &tail);
        memcpy(image + size - sizeof(tail), &tail, sizeof(tail));
        shape = (IrJitShareFileShape){.host_arch = head.host_arch, .entry_bytes = tail.entry_bytes,
                                      .block_bytes = tail.block_bytes, .op_bytes = tail.op_bytes};
        walk(image, size, &shape, &head.build);
    }
    free(image);
    return 0;
}
