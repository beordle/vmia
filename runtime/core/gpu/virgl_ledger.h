#ifndef ELF_RUNTIME_CORE_GPU_VIRGL_LEDGER_H
#define ELF_RUNTIME_CORE_GPU_VIRGL_LEDGER_H

// What a virgl context is, from the commands the guest sent it (refactor/63-gpu-snapshot.md): each
// live object's create, and what each slot of the state holds now. Its size goes with that, not
// with how long the program ran. The ledger can give the commands that make a new context the same
// (virgl_ledger_replay), which is how a snapshot holds it: a ledger that is given a replay becomes
// equal to the one that wrote it.
//
// It follows the renderer's rules (vrend: which slots a destroyed object leaves, what a command
// clears besides what it sets), not its checks: a command the renderer refuses puts the context in
// error for good there, and the host says so. What the ledger sees for itself makes it lost.
//
// The contents of resources are not here, nor the resources: the ledger holds a reference of each
// that it names (`pin`), so that the number keeps meaning that one. It has no lock: its device's
// covers it.

#include <stddef.h>
#include <stdint.h>

typedef struct VirglLedger VirglLedger;

enum { VIRGL_VIEW_WORDS = 5 };

// What the ledgers of one device may take, and take, in bytes of recorded commands.
typedef struct {
    size_t used, most;
} VirglBudget;

typedef struct {
    void *ctx;
    // Takes a reference of `resource`: 0, or an error where the context has none of that number.
    int (*pin)(void *ctx, uint32_t resource);
    void (*unpin)(void *ctx, uint32_t resource);
    // A sampler view of `resource` was set: `view` is its create's words after the handle. Setting
    // it changes the texture itself, for every context and for good, so which one was the last is
    // the resource's to keep, not a slot's (section 3).
    void (*viewed)(void *ctx, uint32_t resource, const uint32_t view[VIRGL_VIEW_WORDS]);
    VirglBudget *budget;
} VirglLedgerOps;

// The ledger of a new context: NULL without memory.
VirglLedger *virgl_ledger_new(const VirglLedgerOps *ops);
void virgl_ledger_free(VirglLedger *ledger);

// Follows a submission of `count` words, before the host runs it. `makes_blob`: they are those that
// make a blob (HostGpu.blob_create), which are kept with the resource they make.
void virgl_ledger_submit(VirglLedger *ledger, const uint32_t *words, uint32_t count, int makes_blob);

// Whether the context is in error, as far as its commands say: nothing it is sent has an effect.
int virgl_ledger_lost(const VirglLedger *ledger);
// Why no replay makes this context again ("counts samples in a query"), or NULL. Some of it
// passes as the guest goes on, some does not.
const char *virgl_ledger_unsaved(const VirglLedger *ledger);

// The commands that make a new context what this one is, once every resource the ledger names is
// attached to it, with its contents. They may be sent in parts, split between commands. After
// the replays of all contexts each texture is set to the last view of it (`viewed`) again.
typedef struct {
    uint32_t *words;
    uint32_t count, room;
    int error; // memory ran out
} VirglWords;

// 0, or a negative errno: -ENOTSUP of a ledger that is lost or `unsaved`. The caller frees
// `out->words`.
int virgl_ledger_replay(VirglLedger *ledger, VirglWords *out);

#endif
