#ifndef VMIA_CORE_DEVICE_SLOT_H
#define VMIA_CORE_DEVICE_SLOT_H

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>
#include <string.h>

typedef enum {
    DEVICE_SLOT_ABSENT,
    DEVICE_SLOT_ATTACHED,
    DEVICE_SLOT_DRAINING,
    DEVICE_SLOT_REMOVING,
    DEVICE_SLOT_CHECKPOINT_HELD,
    DEVICE_SLOT_RECOVERING,
    DEVICE_SLOT_REATTACHING,
} DeviceSlotPhase;

// A zero-initialized slot has no device. Its owner serializes transitions,
// admission of new work, and admission of async completions.
typedef struct {
    DeviceSlotPhase phase;
    uint64_t generation;
} DeviceSlot;

#define DEVICE_SLOT_GPU_RECORD "VGP\001"
#define DEVICE_SLOT_CAMERA_RECORD "VCM\001"
enum { DEVICE_SLOT_TAG_SIZE = 4, DEVICE_SLOT_RECORD_SIZE = 12 };

static inline bool device_slot_can_attach(const DeviceSlot *slot) {
    return (slot->phase == DEVICE_SLOT_ABSENT || slot->phase == DEVICE_SLOT_REATTACHING) &&
           slot->generation < UINT64_MAX;
}

static inline uint64_t device_slot_attach(DeviceSlot *slot) {
    if (!device_slot_can_attach(slot)) return 0;
    slot->phase = DEVICE_SLOT_ATTACHED;
    return ++slot->generation;
}

static inline bool device_slot_accepts_work(const DeviceSlot *slot, uint64_t generation) {
    return slot->phase == DEVICE_SLOT_ATTACHED && slot->generation == generation;
}

static inline bool device_slot_transition(DeviceSlot *slot, uint64_t generation,
                                          DeviceSlotPhase from, DeviceSlotPhase to) {
    if (slot->phase != from || slot->generation != generation) return false;
    slot->phase = to;
    return true;
}

static inline bool device_slot_begin_remove(DeviceSlot *slot, uint64_t generation) {
    return device_slot_transition(slot, generation, DEVICE_SLOT_ATTACHED, DEVICE_SLOT_DRAINING);
}

static inline bool device_slot_drained(DeviceSlot *slot, uint64_t generation) {
    return device_slot_transition(slot, generation, DEVICE_SLOT_DRAINING, DEVICE_SLOT_REMOVING);
}

static inline bool device_slot_removed(DeviceSlot *slot, uint64_t generation) {
    return device_slot_transition(slot, generation, DEVICE_SLOT_REMOVING, DEVICE_SLOT_ABSENT);
}

static inline bool device_slot_backend_lost(DeviceSlot *slot, uint64_t generation) {
    return device_slot_transition(slot, generation, DEVICE_SLOT_ATTACHED, DEVICE_SLOT_RECOVERING);
}

static inline bool device_slot_recovery_ready(DeviceSlot *slot, uint64_t generation) {
    return device_slot_transition(slot, generation, DEVICE_SLOT_RECOVERING, DEVICE_SLOT_REATTACHING);
}

// A surprise unplug may have no replacement. The owner acknowledges this
// only after guest notifications and outstanding operations have settled.
static inline bool device_slot_loss_retired(DeviceSlot *slot, uint64_t generation) {
    return device_slot_transition(slot, generation, DEVICE_SLOT_RECOVERING, DEVICE_SLOT_ABSENT);
}

// Hold the empty slot during capture or destination construction. The record
// contains a device-specific version tag and the last little-endian generation.
static inline bool device_slot_checkpoint_begin(DeviceSlot *slot, const char *tag,
                                                 unsigned char out[DEVICE_SLOT_RECORD_SIZE]) {
    if (slot->phase != DEVICE_SLOT_ABSENT) return false;

    memcpy(out, tag, DEVICE_SLOT_TAG_SIZE);
    for (size_t i = 0; i < sizeof(slot->generation); ++i)
        out[DEVICE_SLOT_TAG_SIZE + i] = (unsigned char)(slot->generation >> (i * 8));
    slot->phase = DEVICE_SLOT_CHECKPOINT_HELD;
    return true;
}

static inline bool device_slot_checkpoint_restore(DeviceSlot *slot, const char *tag,
                                                   const unsigned char *record, size_t length) {
    if (slot->phase != DEVICE_SLOT_ABSENT || slot->generation != 0 ||
        length != DEVICE_SLOT_RECORD_SIZE || memcmp(record, tag, DEVICE_SLOT_TAG_SIZE))
        return false;

    uint64_t generation = 0;
    for (size_t i = 0; i < sizeof(generation); ++i)
        generation |= (uint64_t)record[DEVICE_SLOT_TAG_SIZE + i] << (i * 8);
    slot->generation = generation;
    slot->phase = DEVICE_SLOT_CHECKPOINT_HELD;
    return true;
}

static inline bool device_slot_checkpoint_release(DeviceSlot *slot) {
    return device_slot_transition(slot, slot->generation, DEVICE_SLOT_CHECKPOINT_HELD, DEVICE_SLOT_ABSENT);
}

#endif
