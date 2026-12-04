#ifndef ELF_RUNTIME_FIXED_AOT_H
#define ELF_RUNTIME_FIXED_AOT_H

#include "../core/guest.h"
#include <stdbool.h>
#include <unicorn/unicorn.h>

typedef struct FixedAot FixedAot;
typedef struct FixedAotLoop FixedAotLoop;

enum { FIXED_AOT_LOOP_LIMIT = 256 };

FixedAot *fixed_aot_compile(const GuestMemory *memory, uc_engine *cpu, int pack_fd);
int fixed_aot_write_pack(const FixedAot *aot, const GuestMemory *memory, int fd);
size_t fixed_aot_entries(const FixedAot *aot, uint64_t *entries, size_t capacity);
bool fixed_aot_has_entry(const FixedAot *aot, uint64_t pc);
void fixed_aot_destroy(FixedAot *aot);
const FixedAotLoop *fixed_aot_find(const FixedAot *aot, const GuestMemory *memory, uc_engine *cpu, uint64_t pc,
                                  unsigned *blocks);
uc_err fixed_aot_run(FixedAot *aot, const FixedAotLoop *loop, const GuestMemory *memory, uc_engine *cpu,
                     uint64_t pc, unsigned budget, unsigned *blocks);
void fixed_aot_invalidate(FixedAot *aot, uint64_t start, uint64_t size);
void fixed_aot_report(const FixedAot *aot, int fd);

#endif
