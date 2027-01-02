// Message channels between the processes of one instance (core/instance/channel.h).

#include "core/instance/channel.h"
#include "core/event/park.h"
#include "core/snapshot/snapshot.h"
#include "core/linux_errno.h"
#include "core/task/task.h"

#include <stdlib.h>
#include <string.h>

enum { HANDLE_INDEX_BITS = KERNEL_CHANNEL_HANDLE_INDEX_BITS, HANDLE_INDEX_MASK = KERNEL_CHANNEL_HANDLE_INDEX_MASK };

_Static_assert((unsigned)KERNEL_CHANNELS <= HANDLE_INDEX_MASK, "channel index fits into a handle");

// ---- Records ------------------------------------------------------------------------------------

void kernel_channel_format(KernelChannelArea *area) {
    area->magic = KERNEL_CHANNEL_AREA_MAGIC;
    area->version = KERNEL_CHANNEL_AREA_VERSION;
    area->size = (uint32_t)sizeof(*area);
}

int kernel_channel_check(const KernelChannelArea *area) {
    return area->magic == KERNEL_CHANNEL_AREA_MAGIC && area->version == KERNEL_CHANNEL_AREA_VERSION &&
                   area->size == sizeof(*area)
               ? 0
               : -LINUX_EINVAL;
}

void kernel_channels_attach(KernelChannels *channels, KernelChannelArea *area, KernelChannelPayloads *payloads,
                            KernelProcessTable *table) {
    *channels = (KernelChannels){.area = area, .payloads = payloads, .table = table};
}

void kernel_channel_lock(KernelChannels *channels) { kernel_ptable_lock_word(channels->table, &channels->area->lock); }
void kernel_channel_unlock(KernelChannels *channels) { kernel_ptable_unlock_word(&channels->area->lock); }

// The channel a handle names, or NULL when it is free or another one now.
static KernelChannel *channel_of(const KernelChannels *channels, uint32_t handle) {
    uint32_t index = (handle & HANDLE_INDEX_MASK) - 1;
    if (index >= KERNEL_CHANNELS) return NULL;
    KernelChannel *channel = &channels->area->channels[index];
    if (channel->state == KERNEL_CHANNEL_FREE || channel->generation != handle >> HANDLE_INDEX_BITS) return NULL;
    return channel;
}

void *kernel_channel_user(KernelChannels *channels, uint32_t handle) {
    KernelChannel *channel = channel_of(channels, handle);
    uint32_t index = (handle & HANDLE_INDEX_MASK) - 1;
    return channel && index < KERNEL_CHANNEL_USER_SLOTS ? channels->area->users[index] : NULL;
}

static unsigned holders_of(const KernelChannel *channel) {
    unsigned total = 0;
    for (unsigned i = 0; i < KERNEL_CHANNEL_HOLDERS; ++i) total += channel->holders[i].count;
    return total;
}

static int exclusive_receiver(const KernelChannel *channel, int32_t pid) {
    return channel && channel->state == KERNEL_CHANNEL_OPEN && !channel->receive_in &&
           channel->holders[0].pid == pid && channel->holders[0].count == 1 && holders_of(channel) == 1;
}

static inline void bump_channel_pid_seq(KernelChannelArea *area, const KernelChannel *ch) {
    if (!area || !ch) return;
    size_t cidx = (size_t)(ch - area->channels);
    if (cidx >= KERNEL_CHANNELS) return;
    uint64_t bit = UINT64_C(1) << (cidx & 63u);
    size_t word = cidx >> 6;
    for (unsigned h = 0; h < KERNEL_CHANNEL_HOLDERS; ++h) {
        int32_t pid = ch->holders[h].pid;
        if (pid > 0) {
            unsigned b = (unsigned)pid & (KERNEL_CHANNEL_PID_BUCKETS - 1);
            atomic_fetch_or_explicit(&area->pid_ready_bits[b][word], bit, memory_order_release);
            atomic_fetch_add_explicit(&area->pid_activity_seq[b], 1, memory_order_release);
        }
    }
}

static inline void set_receive_in(KernelChannelArea *area, KernelChannel *channel, uint32_t carrier) {
    uint32_t prev = channel->receive_in;
    if (!prev && carrier) ++area->in_transit_count;
    else if (prev && !carrier && area->in_transit_count) --area->in_transit_count;
    channel->receive_in = carrier;
}

static void set_slot_state(KernelChannels *channels, KernelChannelSlot *slot, uint32_t next_state) {
    uint32_t prev = slot->state;
    if (prev == next_state) return;
    size_t sidx = (size_t)(slot - channels->area->slots);
    if (prev == KERNEL_SLOT_FREE) {
        atomic_fetch_add_explicit(&channels->area->used_slots, 1, memory_order_relaxed);
        if (sidx < KERNEL_CHANNEL_SLOTS)
            channels->area->used_bitmap[sidx >> 6] |= UINT64_C(1) << (sidx & 63);
    } else if (next_state == KERNEL_SLOT_FREE) {
        atomic_fetch_sub_explicit(&channels->area->used_slots, 1, memory_order_relaxed);
        if (sidx < KERNEL_CHANNEL_SLOTS)
            channels->area->used_bitmap[sidx >> 6] &= ~(UINT64_C(1) << (sidx & 63));
        // Reuse the just-touched payload pages for the next send. A rotating
        // hint alone faults in the entire pool even at queue depth one.
        channels->area->free_hint = (uint32_t)sidx;
    }
    if (prev == KERNEL_SLOT_QUEUED || next_state == KERNEL_SLOT_QUEUED) {
        if (sidx < KERNEL_CHANNEL_SLOTS) {
            uint64_t bit = UINT64_C(1) << (sidx & 63);
            if (next_state == KERNEL_SLOT_QUEUED) channels->area->queued_bitmap[sidx >> 6] |= bit;
            else channels->area->queued_bitmap[sidx >> 6] &= ~bit;
        }
        KernelChannel *ch = channel_of(channels, slot->channel);
        if (ch) {
            if (prev == KERNEL_SLOT_QUEUED)
                atomic_fetch_sub_explicit(&ch->queued_count, 1, memory_order_release);
            if (next_state == KERNEL_SLOT_QUEUED) {
                atomic_fetch_add_explicit(&ch->queued_count, 1, memory_order_release);
                bump_channel_pid_seq(channels->area, ch);
            }
        }
        atomic_fetch_add_explicit(&channels->area->activity_seq, 1, memory_order_release);
    }
    slot->state = next_state;
}

static uint32_t handle_of(const KernelChannels *channels, const KernelChannel *channel) {
    return (channel->generation << HANDLE_INDEX_BITS) | ((uint32_t)(channel - channels->area->channels) + 1);
}

// ---- Wake-ups -----------------------------------------------------------------------------------

// At most one wake-up for each process a change concerns, sent once the lock is released.
typedef struct {
    KernelPidNotice notices[512];
    unsigned count;
    uint32_t listened; // the channel this process's listener is told of, or 0
    int space_changed, aborted;
    uint32_t send_once[1024]; // Darwin SEND_ONCE reply channels to notify after unlock
    unsigned send_once_count;
} Wakeups;

// The arrays hold the worst-case fan-out of a teardown. On an ordinary
// send or receive only a few entries are written, each in full before use.
static void wakeups_init(Wakeups *wakeups) {
    wakeups->count = 0;
    wakeups->listened = 0;
    wakeups->space_changed = 0;
    wakeups->aborted = 0;
    wakeups->send_once_count = 0;
}

static void add_send_once_notify(Wakeups *wakeups, uint32_t reply_channel) {
    if (!reply_channel) return;
    for (unsigned i = 0; i < wakeups->send_once_count; ++i)
        if (wakeups->send_once[i] == reply_channel) return;
    if (wakeups->send_once_count < sizeof(wakeups->send_once) / sizeof(wakeups->send_once[0]))
        wakeups->send_once[wakeups->send_once_count++] = reply_channel;
}

static void wake(Wakeups *wakeups, int32_t pid, int64_t host, _Atomic uint32_t *event) {
    atomic_fetch_add_explicit(event, 1, memory_order_release);
    if (wakeups->count < sizeof(wakeups->notices) / sizeof(wakeups->notices[0]))
        wakeups->notices[wakeups->count++] = (KernelPidNotice){.pid = pid, .host = host, .events = event};
}

static void wake_receivers(Wakeups *wakeups, KernelChannel *channel, uint32_t handle) {
    atomic_fetch_add_explicit(&channel->event, 1, memory_order_release);
    for (unsigned i = 0; i < KERNEL_CHANNEL_HOLDERS; ++i)
        if (channel->holders[i].count && wakeups->count < sizeof(wakeups->notices) / sizeof(wakeups->notices[0]))
            wakeups->notices[wakeups->count++] = (KernelPidNotice){
                .pid = channel->holders[i].pid, .host = channel->holders[i].host,
                .channel = handle, .events = &channel->event};
    wakeups->listened = handle;
}

static void wake_slot_waiters(Wakeups *wakeups, KernelChannelArea *area) {
    wakeups->space_changed = 1;
    atomic_fetch_add_explicit(&area->change_event, 1, memory_order_release);
    atomic_fetch_add_explicit(&area->activity_seq, 1, memory_order_release);
    atomic_fetch_add_explicit(&area->notify_seq, 1, memory_order_release);
    for (unsigned i = 0; i < KERNEL_CHANNEL_SLOT_WAITERS; ++i)
        if (area->slot_waiters[i].count && wakeups->count < sizeof(wakeups->notices) / sizeof(wakeups->notices[0]))
            wakeups->notices[wakeups->count++] =
                (KernelPidNotice){.host = area->slot_waiters[i].host, .events = &area->change_event};
}

static void unlock_and_wake(KernelChannels *channels, const Wakeups *wakeups) {
    kernel_channel_unlock(channels);
    const KernelProcessTable *table = channels->table;
    if (table->host && table->host->notify)
        for (unsigned i = 0; i < wakeups->count; ++i) table->host->notify(table->context, &wakeups->notices[i]);
    if (wakeups->listened && channels->listener) channels->listener(channels->listener_context, wakeups->listened);
    if (wakeups->space_changed && channels->space_changed)
        channels->space_changed(channels->space_context, wakeups->aborted);
    if (wakeups->send_once_count) {
        static const struct {
            uint32_t bits, size, remote_port, local_port, voucher_port, id;
            uint32_t audit[8], reply_channel, backup_name;
            uint64_t backup_guard;
            uint32_t ext_body_obj, ext_objs_obj;
        } notify = {.bits = 18u << 8, .size = 24, .id = 71};
        _Static_assert(sizeof(notify) == KERNEL_CHANNEL_SEND_ONCE_NOTIFY_BYTES,
                       "send-once loss notification wire envelope size mismatch");
        KernelChannelPart part = {&notify, sizeof(notify)};
        for (unsigned i = 0; i < wakeups->send_once_count; ++i)
            (void)kernel_channel_try_send_urgent(channels, wakeups->send_once[i], &part, 1, 0);
    }
}

// Sleeps until *event moves from `seen`: interruptibly for a task (-EINTR), else not at all.
static int sleep_on(KernelChannels *channels, _Atomic uint32_t *event, uint32_t seen, struct KernelTask *task) {
    const KernelProcessTable *table = channels->table;
    if (!table->host || !table->host->wait) {
        if (table->host && table->host->yield) table->host->yield();
        return 0;
    }
    return table->host->wait(table->context, task, event, seen);
}

static int park_wait(void *context, struct KernelTask *task, _Atomic uint32_t *event, uint32_t seen,
                     int64_t deadline_ns) {
    (void)deadline_ns;
    return sleep_on(context, event, seen, task);
}

static int32_t self_pid(const KernelChannels *channels) { return channels->table->self; }

// ---- Opening and holding ------------------------------------------------------------------------

static int64_t open_channel(KernelChannels *channels, int32_t pid, int64_t host, unsigned first, unsigned limit) {
    kernel_channel_lock(channels);
    KernelChannelArea *area = channels->area;
    unsigned index = limit;
    for (unsigned word = first >> 6; word < (limit + 63u) >> 6; ++word) {
        uint64_t free_bits = ~area->channel_used_bitmap[word];
        if (word == (first >> 6) && (first & 63u)) free_bits &= ~((UINT64_C(1) << (first & 63u)) - 1u);
        if (!free_bits) continue;
        unsigned candidate = (word << 6) + (unsigned)__builtin_ctzll(free_bits);
        if (candidate < limit) {
            index = candidate;
            break;
        }
    }
    if (index < limit) {
        KernelChannel *channel = &area->channels[index];
        uint32_t generation = (channel->generation + 1) & (UINT32_MAX >> HANDLE_INDEX_BITS);
        if (!generation) generation = 1;
        memset(channel, 0, sizeof(*channel));
        if (index < KERNEL_CHANNEL_USER_SLOTS) memset(area->users[index], 0, sizeof(area->users[index]));
        channel->generation = generation;
        channel->holders[0] = (KernelChannelHolder){.pid = pid, .count = 1, .host = host};
        area->channel_used_bitmap[index >> 6] |= UINT64_C(1) << (index & 63u);
        atomic_store_explicit(&channel->state, KERNEL_CHANNEL_OPEN, memory_order_release);
        kernel_channel_unlock(channels);
        return (int64_t)((generation << HANDLE_INDEX_BITS) | (index + 1));
    }
    kernel_channel_unlock(channels);
    return -LINUX_ENFILE;
}

int64_t kernel_channel_open(KernelChannels *channels, int32_t pid, int64_t host) {
    return open_channel(channels, pid, host, 0, KERNEL_CHANNEL_USER_SLOTS);
}

int64_t kernel_channel_open_message(KernelChannels *channels, int32_t pid, int64_t host) {
    return open_channel(channels, pid, host, KERNEL_CHANNEL_USER_SLOTS, KERNEL_CHANNELS);
}

// Names live only in this instance. Channel generations and receive-right
// lifetime determine validity, including after a worker exits unexpectedly.
static uint32_t find_binding(KernelChannels *channels, const char *name, uint32_t *available) {
    KernelChannelArea *area = channels->area;
    for (size_t i = 0; i < sizeof(area->bindings) / sizeof(area->bindings[0]); ++i) {
        uint32_t handle = area->bindings[i].handle;
        KernelChannel *ch = channel_of(channels, handle);
        if (!ch || ch->state != KERNEL_CHANNEL_OPEN) {
            if (available) *available = (uint32_t)i;
        } else if (!strcmp(area->bindings[i].name, name)) {
            return handle;
        }
    }
    return 0;
}

int kernel_channel_bind(KernelChannels *channels, uint32_t handle, const char *name) {
    KernelChannelArea *area = channels->area;
    if (!name || !*name || strlen(name) >= sizeof(area->bindings[0].name)) return -LINUX_EINVAL;
    kernel_channel_lock(channels);
    uint32_t slot = UINT32_MAX;
    KernelChannel *ch = channel_of(channels, handle);
    int error = 0;
    if (!ch || ch->state != KERNEL_CHANNEL_OPEN) error = -LINUX_EBADF;
    else if (find_binding(channels, name, &slot)) error = -LINUX_EEXIST;
    else if (slot == UINT32_MAX) error = -LINUX_ENOSPC;
    else {
        memcpy(area->bindings[slot].name, name, strlen(name) + 1);
        area->bindings[slot].handle = handle;
    }
    kernel_channel_unlock(channels);
    return error;
}

uint32_t kernel_channel_lookup(KernelChannels *channels, const char *name) {
    kernel_channel_lock(channels);
    uint32_t handle = find_binding(channels, name, NULL);
    kernel_channel_unlock(channels);
    return handle;
}

int kernel_channel_hold(KernelChannels *channels, uint32_t handle, int32_t pid, int64_t host) {
    kernel_channel_lock(channels);
    KernelChannel *channel = channel_of(channels, handle);
    if (channel && channel->receive_in) channel = NULL;
    int result = channel ? -LINUX_ENFILE : -LINUX_EBADF;
    KernelChannelHolder *empty = NULL;
    for (unsigned i = 0; channel && i < KERNEL_CHANNEL_HOLDERS; ++i) {
        KernelChannelHolder *holder = &channel->holders[i];
        if (holder->count && holder->pid == pid) {
            ++holder->count;
            holder->host = host;
            result = 0;
            break;
        }
        if (!holder->count && !empty) empty = holder;
    }
    if (result == -LINUX_ENFILE && empty) {
        *empty = (KernelChannelHolder){.pid = pid, .count = 1, .host = host};
        result = 0;
    }
    kernel_channel_unlock(channels);
    return result;
}

static void drop_slot_objects(KernelChannels *channels, KernelChannelSlot *slot) {
    while (slot->objects.count)
        kernel_object_inflight_drop(channels->objects, slot->objects.ids[--slot->objects.count]);
}

static int hold_slot_objects(KernelChannels *channels, KernelChannelSlot *slot, const KernelChannelObjects *objects) {
    if (!objects || !objects->count) return 0;
    if (!channels->objects || objects->count > KERNEL_CHANNEL_OBJECTS) return -LINUX_EINVAL;
    for (uint32_t i = 0; i < objects->count; ++i) {
        int error = kernel_object_inflight_take(channels->objects, objects->ids[i]);
        if (error) {
            drop_slot_objects(channels, slot);
            return error;
        }
        slot->objects.ids[slot->objects.count++] = objects->ids[i];
    }
    return 0;
}

// Under the channel lock so the queued holds survive until all receipts exist.
static int receive_slot_objects(KernelChannels *channels, KernelChannelSlot *slot, KernelChannelObjects *objects) {
    if (!slot->objects.count) return 0;
    if (!objects) return -LINUX_EOPNOTSUPP;
    for (uint32_t i = 0; i < slot->objects.count; ++i) {
        KernelObjectId id = slot->objects.ids[i];
        int error = kernel_object_receipt_take(channels->objects, id);
        if (error) {
            while (objects->count)
                kernel_object_receipt_drop(channels->objects, objects->ids[--objects->count]);
            return error;
        }
        objects->ids[objects->count++] = id;
    }
    drop_slot_objects(channels, slot);
    return 0;
}

static void free_if_unused(KernelChannelArea *area, KernelChannel *channel);

static int channel_in_carrier(KernelChannels *channels, uint32_t carrier, uint32_t handle) {
    while (carrier) {
        if (carrier == handle) return 1;
        KernelChannel *parent = channel_of(channels, carrier);
        carrier = parent ? parent->receive_in : 0;
    }
    return 0;
}

// Ends every call and destroys any receive ends traveling in this queue.
// Moving a receive end checks the carrier chain for cycles.
static void after_release(KernelChannels *channels, KernelChannel *channel, uint32_t handle, Wakeups *wakeups);

static void abort_locked(KernelChannels *channels, KernelChannel *channel, uint32_t handle, int shut_error,
                         Wakeups *wakeups) {
    KernelChannelArea *area = channels->area;
    if (channel->backup_sequence) {
        KernelChannel *backup = channel_of(channels, channel->receive_in);
        if (backup && backup->pending_backups) --backup->pending_backups;
        channel->backup_sequence = 0;
    }
    channel->backup = 0;
    channel->state = KERNEL_CHANNEL_ABORTED;
    int dead_watched = atomic_load_explicit(&channel->has_dead_watcher, memory_order_acquire) != 0;
    if (dead_watched) {
        wakeups->aborted = 1;
        wakeups->space_changed = 1;
        atomic_fetch_add_explicit(&area->dead_seq, 1, memory_order_release);
    }
    atomic_fetch_add_explicit(&area->notify_seq, 1, memory_order_release);
    atomic_fetch_add_explicit(&area->activity_seq, 1, memory_order_release);
    if (!channel->shut_error) channel->shut_error = shut_error;
    size_t cidx = (size_t)(channel - area->channels);
    int freed = 0;
    if (atomic_load_explicit(&area->used_slots, memory_order_relaxed) &&
        (cidx < KERNEL_CHANNEL_USER_SLOTS || atomic_load_explicit(&channel->queued_count, memory_order_relaxed))) {
        const size_t slot_words = (KERNEL_CHANNEL_SLOTS + 63u) / 64u;
        for (size_t w = 0; w < slot_words; ++w) {
            uint64_t bits = area->used_bitmap[w];
            while (bits) {
                unsigned bit = (unsigned)__builtin_ctzll(bits);
                bits &= bits - 1u;
                unsigned index = (unsigned)(w * 64u + bit);
                if (index >= KERNEL_CHANNEL_SLOTS) break;
                KernelChannelSlot *slot = &area->slots[index];
                if (slot->channel != handle) continue;
                switch (slot->state) {
                case KERNEL_SLOT_QUEUED:
                case KERNEL_SLOT_TAKEN:
                    drop_slot_objects(channels, slot);
                    if (slot->one_way || slot->abandoned) {
                        if (slot->reply_channel) {
                            add_send_once_notify(wakeups, slot->reply_channel);
                            slot->reply_channel = 0;
                        }
                        set_slot_state(channels, slot, KERNEL_SLOT_FREE);
                        freed = 1;
                    } else {
                        set_slot_state(channels, slot, KERNEL_SLOT_REPLIED);
                        slot->error = -LINUX_ENOTCONN;
                        slot->length = 0;
                        wake(wakeups, slot->sender, slot->sender_host, &slot->event);
                    }
                    break;
                default: break; // FILLING, TAKING and REPLYING finish and look again
                }
            }
        }
    }
    if (area->in_transit_count) {
        const size_t ch_words = (KERNEL_CHANNELS + 63u) / 64u;
        for (size_t w = 0; w < ch_words && area->in_transit_count; ++w) {
            uint64_t bits = area->channel_used_bitmap[w];
            while (bits) {
                unsigned bit = (unsigned)__builtin_ctzll(bits);
                bits &= bits - 1u;
                unsigned index = (unsigned)(w * 64u + bit);
                if (index >= KERNEL_CHANNELS) break;
                KernelChannel *moved = &area->channels[index];
                if (moved->receive_in != handle) continue;
                set_receive_in(area, moved, 0);
                moved->receive_owner = 0;
                moved->backup_sequence = 0;
                after_release(channels, moved, handle_of(channels, moved), wakeups);
            }
        }
    }
    channel->pending_backups = 0;
    if (freed || cidx < KERNEL_CHANNEL_USER_SLOTS)
        wake_slot_waiters(wakeups, area); // freed slots, and waits on the user's record
    if (holders_of(channel)) wake_receivers(wakeups, channel, handle);
}

// Frees a channel nothing holds or references any more, under the lock.
static void free_if_unused(KernelChannelArea *area, KernelChannel *channel) {
    if (!holders_of(channel) && !channel->references && !channel->receive_in) {
        size_t idx = (size_t)(channel - area->channels);
        if (idx < KERNEL_CHANNELS) area->channel_used_bitmap[idx >> 6] &= ~(UINT64_C(1) << (idx & 63u));
        channel->state = KERNEL_CHANNEL_FREE;
    }
}

// After a hold went: a channel left without receivers is aborted, then freed when unreferenced.
static void after_release(KernelChannels *channels, KernelChannel *channel, uint32_t handle, Wakeups *wakeups) {
    if (holders_of(channel) || channel->receive_in) return;
    KernelChannel *backup = channel_of(channels, channel->backup);
    if (channel->state == KERNEL_CHANNEL_OPEN && backup && backup->state == KERNEL_CHANNEL_OPEN &&
        !channel_in_carrier(channels, channel->backup, handle)) {
        uint32_t destination = channel->backup;
        // The notification itself owns the receive end until its recipient takes it.
        set_receive_in(channels->area, channel, destination);
        channel->receive_owner = 0;
        channel->backup = 0;
        channel->backup_sequence = ++channels->area->sequence;
        ++backup->pending_backups;
        bump_channel_pid_seq(channels->area, backup);
        atomic_fetch_add_explicit(&channels->area->activity_seq, 1, memory_order_release);
        wake_receivers(wakeups, backup, destination);
        return;
    }
    if (channel->state == KERNEL_CHANNEL_OPEN) abort_locked(channels, channel, handle, -LINUX_ENODEV, wakeups);
    free_if_unused(channels->area, channel);
}

void kernel_channel_release(KernelChannels *channels, uint32_t handle, int32_t pid) {
    Wakeups wakeups;
    wakeups_init(&wakeups);
    kernel_channel_lock(channels);
    KernelChannel *channel = channel_of(channels, handle);
    for (unsigned i = 0; channel && i < KERNEL_CHANNEL_HOLDERS; ++i) {
        KernelChannelHolder *holder = &channel->holders[i];
        if (holder->count && holder->pid == pid) {
            --holder->count;
            after_release(channels, channel, handle, &wakeups);
            break;
        }
    }
    unlock_and_wake(channels, &wakeups);
}

int kernel_channel_reference(KernelChannels *channels, uint32_t handle) {
    kernel_channel_lock(channels);
    KernelChannel *channel = channel_of(channels, handle);
    if (channel) ++channel->references;
    kernel_channel_unlock(channels);
    return channel ? 0 : -LINUX_EBADF;
}

void kernel_channel_unreference(KernelChannels *channels, uint32_t handle) {
    kernel_channel_lock(channels);
    KernelChannel *channel = channel_of(channels, handle);
    if (channel && channel->references) {
        --channel->references;
        free_if_unused(channels->area, channel);
    }
    kernel_channel_unlock(channels);
}

void kernel_channel_abort(KernelChannels *channels, uint32_t handle, int shut_error) {
    Wakeups wakeups;
    wakeups_init(&wakeups);
    kernel_channel_lock(channels);
    KernelChannel *channel = channel_of(channels, handle);
    if (channel) abort_locked(channels, channel, handle, shut_error, &wakeups);
    unlock_and_wake(channels, &wakeups);
}

void kernel_channel_shut(KernelChannels *channels, uint32_t handle, int shut_error) {
    Wakeups wakeups;
    wakeups_init(&wakeups);
    kernel_channel_lock(channels);
    KernelChannel *channel = channel_of(channels, handle);
    if (channel) {
        channel->shut_error = shut_error;
        wake_receivers(&wakeups, channel, handle);
    }
    unlock_and_wake(channels, &wakeups);
}

int kernel_channel_aborted(KernelChannels *channels, uint32_t handle) {
    kernel_channel_lock(channels);
    KernelChannel *channel = channel_of(channels, handle);
    int aborted = !channel || channel->state == KERNEL_CHANNEL_ABORTED;
    kernel_channel_unlock(channels);
    return aborted;
}

int kernel_channel_set_backup(KernelChannels *channels, uint32_t handle, uint32_t backup,
                              const void *message, size_t length) {
    if (handle == backup || length > KERNEL_CHANNEL_BACKUP_MAX) return -LINUX_EINVAL;
    kernel_channel_lock(channels);
    KernelChannel *channel = channel_of(channels, handle);
    KernelChannel *target = channel_of(channels, backup);
    int result = -LINUX_EINVAL;
    if (exclusive_receiver(channel, channels->table->self) &&
        (!backup || (target && target->state == KERNEL_CHANNEL_OPEN))) {
        result = channel->backup ? -LINUX_EBUSY : 0;
        if (!result && channel_in_carrier(channels, backup, handle)) result = -LINUX_EINVAL;
        if (!result && backup) {
            channel->backup = backup;
            channel->backup_length = (uint32_t)length;
            memcpy(channel->backup_message, message, length);
        }
    }
    kernel_channel_unlock(channels);
    return result;
}

void kernel_channel_listen(KernelChannels *channels, void (*listener)(void *context, uint32_t channel),
                           void *context) {
    channels->listener = listener;
    channels->listener_context = context;
}

// ---- Messages -----------------------------------------------------------------------------------

static size_t parts_length(const KernelChannelPart *parts, size_t count) {
    size_t total = 0;
    for (size_t i = 0; i < count; ++i) total += parts[i].length;
    return total;
}

static void gather(unsigned char *to, const KernelChannelPart *parts, size_t count) {
    for (size_t i = 0; i < count; ++i) {
        if (parts[i].length) memcpy(to, parts[i].data, parts[i].length);
        to += parts[i].length;
    }
}

static unsigned slot_index(const KernelChannels *channels, const KernelChannelSlot *slot) {
    return (unsigned)(slot - channels->area->slots);
}

static unsigned char *payload_of(KernelChannels *channels, const KernelChannelSlot *slot) {
    return channels->payloads->bytes[slot_index(channels, slot)];
}

// Registers this process as waiting for a free slot (`count` +1 or -1), under the lock.
static void slot_waiter(KernelChannelArea *area, int64_t host, int add) {
    for (unsigned i = 0; i < KERNEL_CHANNEL_SLOT_WAITERS; ++i)
        if (area->slot_waiters[i].count && area->slot_waiters[i].host == host) {
            area->slot_waiters[i].count += add > 0 ? 1u : (uint32_t)-1;
            return;
        }
    if (add <= 0) return;
    for (unsigned i = 0; i < KERNEL_CHANNEL_SLOT_WAITERS; ++i)
        if (!area->slot_waiters[i].count) {
            area->slot_waiters[i].host = host;
            area->slot_waiters[i].count = 1;
            return;
        }
    // More waiting processes than records: this one is woken by the others' wake-ups or yields.
}

static int64_t self_host(KernelChannels *channels) {
    KernelPidRecord record;
    return kernel_ptable_get(channels->table, self_pid(channels), &record) ? 0 : record.host;
}

// Takes a free slot for a message to `handle`, sleeping while none is free; under the lock on
// entry and on return. NULL with *error set when the channel is gone or aborted, or a signal came.
static KernelChannelSlot *take_free_slot(KernelChannels *channels, uint32_t handle, struct KernelTask *task,
                                         int nonblock, int *error) {
    KernelChannelArea *area = channels->area;
    int64_t host = 0;
    int waiting = 0;
    for (;;) {
        KernelChannel *channel = channel_of(channels, handle);
        KernelChannelSlot *found = NULL;
        if (!channel) *error = -LINUX_EBADF;
        else if (channel->state == KERNEL_CHANNEL_ABORTED) *error = -LINUX_ENOTCONN;
        else {
            unsigned start = area->free_hint % KERNEL_CHANNEL_SLOTS;
            const unsigned words = (KERNEL_CHANNEL_SLOTS + 63u) / 64u;
            unsigned start_word = start >> 6, start_bit = start & 63u;
            for (unsigned pass = 0; pass <= words && !found; ++pass) {
                unsigned w = (start_word + pass) % words;
                uint64_t free_bits = ~area->used_bitmap[w];
                if (pass == 0 && start_bit) free_bits &= ~((UINT64_C(1) << start_bit) - 1u);
                else if (pass == words) {
                    if (!start_bit) break;
                    free_bits &= (UINT64_C(1) << start_bit) - 1u;
                }
                if (!free_bits) continue;
                unsigned index = (w << 6) + (unsigned)__builtin_ctzll(free_bits);
                if (index < KERNEL_CHANNEL_SLOTS) {
                    found = &area->slots[index];
                    area->free_hint = (index + 1u) % KERNEL_CHANNEL_SLOTS;
                }
            }
            if (!found) *error = nonblock ? -LINUX_EAGAIN : 0;
        }
        if (found || *error) {
            if (waiting) slot_waiter(area, host, -1);
            return found;
        }
        if (!waiting) {
            kernel_channel_unlock(channels);
            host = self_host(channels);
            kernel_channel_lock(channels);
            slot_waiter(area, host, 1);
            waiting = 1;
            continue;
        }
        uint32_t seen = atomic_load_explicit(&area->change_event, memory_order_acquire);
        kernel_channel_unlock(channels);
        int slept = sleep_on(channels, &area->change_event, seen, task);
        kernel_channel_lock(channels);
        if (slept == -LINUX_EINTR) {
            slot_waiter(area, host, -1);
            *error = -LINUX_EINTR;
            return NULL;
        }
    }
}

// How a message is sent: a call waits for its reply, a one-way message has none, and a posted
// message has a reply that nobody waits for (it frees the slot).
enum { MESSAGE_CALL, MESSAGE_ONE_WAY, MESSAGE_POSTED };

// Messages up to this size are copied directly under the channel lock instead of
// dropping and re-acquiring the cross-process lock around a small memcpy.
enum { CHANNEL_INLINE_COPY_MAX = 4096 };

// Fills a slot with a message and queues it. Under the lock on entry; unlocked on return.
static int queue_message(KernelChannels *channels, uint32_t handle, KernelChannelSlot *slot, uint64_t id,
                         uint32_t priority, int kind, const KernelChannelPart *parts, size_t count, size_t length,
                         uint32_t reply_channel) {
    KernelChannelArea *area = channels->area;
    slot->channel = handle;
    slot->id = id;
    slot->priority = priority;
    slot->one_way = kind == MESSAGE_ONE_WAY;
    slot->sender = kind == MESSAGE_CALL ? self_pid(channels) : 0;
    slot->abandoned = kind == MESSAGE_POSTED;
    slot->error = 0;
    slot->reply_channel = reply_channel;
    slot->length = (uint32_t)length;
    int unlocked = 0;
    if (length <= CHANNEL_INLINE_COPY_MAX && kind != MESSAGE_CALL) {
        gather(payload_of(channels, slot), parts, count);
        slot->sender_host = 0;
    } else {
        set_slot_state(channels, slot, KERNEL_SLOT_FILLING);
        kernel_channel_unlock(channels);
        gather(payload_of(channels, slot), parts, count);
        int64_t host = kind == MESSAGE_CALL ? self_host(channels) : 0;
        kernel_channel_lock(channels);
        slot->sender_host = host;
        unlocked = 1;
    }
    Wakeups wakeups;
    wakeups_init(&wakeups);
    KernelChannel *channel = channel_of(channels, handle);
    int error = 0;
    if (!channel || channel->state == KERNEL_CHANNEL_ABORTED) {
        slot->reply_channel = 0;
        if (unlocked) {
            set_slot_state(channels, slot, KERNEL_SLOT_FREE);
            wake_slot_waiters(&wakeups, area);
        }
        error = channel ? -LINUX_ENOTCONN : -LINUX_EBADF;
    } else {
        if (channel->send_once_holder && channel->send_once_holder == self_pid(channels))
            channel->send_once_holder = 0;
        slot->sequence = ++area->sequence;
        if (kernel_current && kernel_current->record.log && kernel_current->record.current.abi == REC_DARWIN)
            record_ipc(kernel_current, REC_MACH_SEND, handle, slot->sequence, slot->reply_channel,
                       kernel_channel_receiver_pid(channels, handle), 0, 0, 0, 0);
        set_slot_state(channels, slot, KERNEL_SLOT_QUEUED);
        wake_receivers(&wakeups, channel, handle);
    }
    unlock_and_wake(channels, &wakeups);
    return error;
}

// A send-possible notification must use the same limits as the next send.
// Unclaimed moved channels have a tighter limit so starting daemons cannot
// exhaust the global pool while their receive rights are still in transit.
static int channel_has_send_space(const KernelChannels *channels, const KernelChannel *ch) {
    const unsigned max_per_channel = (ch && ch->receive_in) ? (KERNEL_CHANNEL_QUEUE_LIMIT < 64 ? KERNEL_CHANNEL_QUEUE_LIMIT : 64) : KERNEL_CHANNEL_QUEUE_LIMIT;
    const unsigned global_slot_reserve = KERNEL_CHANNEL_SLOTS >= 512 ? 128 :
                                         KERNEL_CHANNEL_SLOTS >= 256 ? 64 : 1;
    unsigned per_chan = ch ? atomic_load_explicit(&ch->queued_count, memory_order_relaxed) : 0;
    unsigned used = atomic_load_explicit(&channels->area->used_slots, memory_order_relaxed);
    unsigned free_slots = used < KERNEL_CHANNEL_SLOTS ? KERNEL_CHANNEL_SLOTS - used : 0;
    return per_chan < max_per_channel && free_slots > global_slot_reserve;
}

static int send_without_waiting(KernelChannels *channels, uint32_t handle, uint64_t id, uint32_t priority,
                                const KernelChannelPart *parts, size_t count, int kind, int nonblock,
                                uint32_t reply_channel, int bypass_reserve) {
    size_t length = parts_length(parts, count);
    if (length > KERNEL_CHANNEL_PAYLOAD) return -LINUX_EMSGSIZE;
    int error = 0;
    kernel_channel_lock(channels);
    if (kind == MESSAGE_ONE_WAY && nonblock && !bypass_reserve) {
        KernelChannel *ch = channel_of(channels, handle);
        if (!channel_has_send_space(channels, ch)) {
            kernel_channel_unlock(channels);
            return -LINUX_EAGAIN;
        }
    }
    KernelChannelSlot *slot = take_free_slot(channels, handle, NULL, nonblock, &error);
    if (!slot) {
        kernel_channel_unlock(channels);
        return error;
    }
    return queue_message(channels, handle, slot, id, priority, kind, parts, count, length, reply_channel);
}

int kernel_channel_send(KernelChannels *channels, uint32_t handle, uint64_t id, uint32_t priority,
                        const KernelChannelPart *parts, size_t count) {
    return send_without_waiting(channels, handle, id, priority, parts, count, MESSAGE_ONE_WAY, 0, 0, 0);
}

int kernel_channel_try_send(KernelChannels *channels, uint32_t handle, const KernelChannelPart *parts, size_t count) {
    return send_without_waiting(channels, handle, 0, 0, parts, count, MESSAGE_ONE_WAY, 1, 0, 0);
}

int kernel_channel_try_send_reply(KernelChannels *channels, uint32_t handle, const KernelChannelPart *parts,
                                  size_t count, uint32_t reply_channel) {
    return send_without_waiting(channels, handle, 0, 0, parts, count, MESSAGE_ONE_WAY, 1, reply_channel, 0);
}

int kernel_channel_try_send_urgent(KernelChannels *channels, uint32_t handle, const KernelChannelPart *parts,
                                   size_t count, uint32_t reply_channel) {
    return send_without_waiting(channels, handle, 0, 0, parts, count, MESSAGE_ONE_WAY, 1, reply_channel, 1);
}

int kernel_channel_post(KernelChannels *channels, uint32_t handle, uint64_t id, uint32_t priority,
                        const KernelChannelPart *parts, size_t count) {
    return send_without_waiting(channels, handle, id, priority, parts, count, MESSAGE_POSTED, 0, 0, 0);
}

int64_t kernel_channel_call(KernelChannels *channels, uint32_t handle, uint64_t id, uint32_t priority,
                            const KernelChannelPart *parts, size_t count, void *reply, size_t capacity,
                            struct KernelTask *task, const KernelChannelCall *call) {
    size_t length = parts_length(parts, count);
    if (length > KERNEL_CHANNEL_PAYLOAD) return -LINUX_EMSGSIZE;
    int error = 0;
    kernel_channel_lock(channels);
    KernelChannelSlot *slot = take_free_slot(channels, handle, task, 0, &error);
    if (!slot) {
        kernel_channel_unlock(channels);
        return error;
    }
    error = queue_message(channels, handle, slot, id, priority, MESSAGE_CALL, parts, count, length, 0);
    if (error) return error;

    int interrupted = 0;
    kernel_channel_lock(channels);
    for (;;) {
        if (slot->state == KERNEL_SLOT_REPLIED) break;
        uint32_t seen = atomic_load_explicit(&slot->event, memory_order_acquire);
        kernel_channel_unlock(channels);
        int slept = sleep_on(channels, &slot->event, seen, interrupted ? NULL : task);
        kernel_channel_lock(channels);
        if (slept != -LINUX_EINTR || slot->state == KERNEL_SLOT_REPLIED) continue;
        if (slot->state == KERNEL_SLOT_QUEUED) {
            // Not received yet: withdrawn, as Linux takes back a request the daemon has not read.
            Wakeups wakeups;
            wakeups_init(&wakeups);
            set_slot_state(channels, slot, KERNEL_SLOT_FREE);
            wake_slot_waiters(&wakeups, channels->area);
            unlock_and_wake(channels, &wakeups);
            return -LINUX_EINTR;
        }
        // Received: the receiver hears of the signal, and the call waits for its answer.
        interrupted = 1;
        if (call && call->interrupted) {
            kernel_channel_unlock(channels);
            call->interrupted(call->context, id);
            kernel_channel_lock(channels);
        }
    }
    int64_t result = slot->error ? slot->error : (int64_t)slot->length;
    set_slot_state(channels, slot, KERNEL_SLOT_TAKING); // ours until the copy is done
    kernel_channel_unlock(channels);
    if (result > 0 && reply) memcpy(reply, payload_of(channels, slot), (size_t)result < capacity ? (size_t)result : capacity);
    Wakeups wakeups;
    wakeups_init(&wakeups);
    kernel_channel_lock(channels);
    set_slot_state(channels, slot, KERNEL_SLOT_FREE);
    wake_slot_waiters(&wakeups, channels->area);
    unlock_and_wake(channels, &wakeups);
    return result;
}

// The next message of a channel: highest priority, then oldest. Under the lock.
static KernelChannelSlot *next_queued(KernelChannels *channels, uint32_t handle) {
    KernelChannel *ch = channel_of(channels, handle);
    unsigned queued = ch ? atomic_load_explicit(&ch->queued_count, memory_order_relaxed) : 0;
    if (!queued) return NULL;
    KernelChannelArea *area = channels->area;
    KernelChannelSlot *best = NULL;
    unsigned seen = 0;
    const size_t words = (KERNEL_CHANNEL_SLOTS + 63) / 64;
    for (size_t w = 0; w < words && seen < queued; ++w) {
        uint64_t bits = area->queued_bitmap[w];
        while (bits) {
            unsigned bit = (unsigned)__builtin_ctzll(bits);
            bits &= bits - 1;
            unsigned index = (unsigned)((w << 6) | bit);
            if (index >= KERNEL_CHANNEL_SLOTS) break;
            KernelChannelSlot *slot = &area->slots[index];
            if (slot->state != KERNEL_SLOT_QUEUED || slot->channel != handle) continue;
            ++seen;
            if (!best || slot->priority > best->priority ||
                (slot->priority == best->priority && slot->sequence < best->sequence))
                best = slot;
        }
    }
    return best;
}

// Insert a one-way message in a free slot while the transfer holds the area lock.
static void queue_move_message(KernelChannels *channels, KernelChannelSlot *slot, uint32_t handle,
                               KernelChannelMessage message) {
    slot->channel = handle;
    slot->id = slot->priority = 0;
    slot->one_way = 1;
    slot->sender = slot->sender_host = 0;
    slot->abandoned = slot->error = 0;
    slot->reply_channel = message.reply_channel;
    slot->length = (uint32_t)parts_length(message.parts, message.count);
    gather(payload_of(channels, slot), message.parts, message.count);
    slot->sequence = ++channels->area->sequence;
    if (kernel_current && kernel_current->record.log && kernel_current->record.current.abi == REC_DARWIN)
        record_ipc(kernel_current, REC_MACH_SEND, handle, slot->sequence, slot->reply_channel,
                   kernel_channel_receiver_pid(channels, handle), 0, 0, 0, 0);
    set_slot_state(channels, slot, KERNEL_SLOT_QUEUED);
}

static void move_queue_after_prefix(KernelChannelArea *area, uint32_t handle, uint64_t previous_sequence) {
    const size_t words = sizeof(area->queued_bitmap) / sizeof(area->queued_bitmap[0]);
    for (;;) {
        KernelChannelSlot *oldest = NULL;
        for (size_t w = 0; w < words; ++w) {
            uint64_t bits = area->queued_bitmap[w];
            while (bits) {
                unsigned bit = (unsigned)__builtin_ctzll(bits);
                bits &= bits - 1;
                unsigned i = (unsigned)((w << 6) | bit);
                if (i >= KERNEL_CHANNEL_SLOTS) break;
                KernelChannelSlot *slot = &area->slots[i];
                if (slot->state == KERNEL_SLOT_QUEUED && slot->channel == handle &&
                    slot->sequence <= previous_sequence && (!oldest || slot->sequence < oldest->sequence))
                    oldest = slot;
            }
        }
        if (!oldest) break;
        oldest->sequence = ++area->sequence;
    }
}

int kernel_channel_send_moves(KernelChannels *channels, uint32_t carrier, KernelChannelMessage message,
                              const KernelChannelMove *moves, size_t count) {
    if (count > KERNEL_CHANNELS) return -LINUX_EINVAL;
    size_t needed = 1;
    if (parts_length(message.parts, message.count) > KERNEL_CHANNEL_PAYLOAD) return -LINUX_EMSGSIZE;
    for (size_t i = 0; i < count; ++i) {
        if (moves[i].count > KERNEL_CHANNEL_SLOTS - needed) return -LINUX_EAGAIN;
        needed += moves[i].count;
        for (size_t j = 0; j < moves[i].count; ++j)
            if (parts_length(moves[i].prefix[j].parts, moves[i].prefix[j].count) > KERNEL_CHANNEL_PAYLOAD)
                return -LINUX_EMSGSIZE;
    }

    kernel_channel_lock(channels);
    KernelChannel *destination = channel_of(channels, carrier);
    int error = !destination || destination->state != KERNEL_CHANNEL_OPEN ? -LINUX_ENOTCONN : 0;
    int32_t pid = self_pid(channels);
    for (size_t i = 0; !error && i < count; ++i) {
        uint32_t handle = moves[i].channel;
        if (!exclusive_receiver(channel_of(channels, handle), pid)) error = -LINUX_EPERM;
        for (size_t j = 0; !error && j < i; ++j)
            if (moves[j].channel == handle) error = -LINUX_EINVAL;
        if (!error && channel_in_carrier(channels, carrier, handle)) error = -LINUX_EINVAL;
    }
    KernelChannelArea *area = channels->area;
    KernelChannelSlot *slots[KERNEL_CHANNEL_SLOTS];
    size_t used = 0;
    const size_t slot_words = sizeof(area->used_bitmap) / sizeof(area->used_bitmap[0]);
    for (size_t w = 0; !error && used < needed && w < slot_words; ++w) {
        uint64_t free_bits = ~area->used_bitmap[w];
        while (free_bits && used < needed) {
            unsigned bit = (unsigned)__builtin_ctzll(free_bits);
            free_bits &= free_bits - 1;
            unsigned i = (unsigned)((w << 6) | bit);
            if (i >= KERNEL_CHANNEL_SLOTS) break;
            slots[used++] = &area->slots[i];
        }
    }
    if (error || used != needed) {
        kernel_channel_unlock(channels);
        return error ? error : -LINUX_EAGAIN;
    }
    size_t staged = 0;
    for (size_t i = 0; !error && i < count; ++i)
        for (size_t j = 0; !error && j < moves[i].count; ++j)
            error = hold_slot_objects(channels, slots[staged++], moves[i].prefix[j].objects);
    if (!error) error = hold_slot_objects(channels, slots[staged++], message.objects);
    if (error) {
        while (staged) drop_slot_objects(channels, slots[--staged]);
        kernel_channel_unlock(channels);
        return error;
    }
    used = 0;
    for (size_t i = 0; i < count; ++i) {
        const KernelChannelMove *move = &moves[i];
        KernelChannel *channel = channel_of(channels, move->channel);
        const uint64_t previous_sequence = area->sequence;
        for (size_t j = 0; j < move->count; ++j)
            queue_move_message(channels, slots[used++], move->channel, move->prefix[j]);
        if (move->count) {
            move_queue_after_prefix(area, move->channel, previous_sequence);
            for (unsigned k = 0; k < KERNEL_CHANNELS; ++k) {
                KernelChannel *staged = &area->channels[k];
                if (staged->receive_in == move->channel && staged->receive_owner == pid)
                    staged->receive_owner = 0;
            }
        }
        channel->holders[0] = (KernelChannelHolder){0};
        set_receive_in(area, channel, carrier);
        channel->receive_owner = 0;
    }
    queue_move_message(channels, slots[used], carrier, message);
    if (destination->send_once_holder && destination->send_once_holder == pid)
        destination->send_once_holder = 0;
    Wakeups wakeups;
    wakeups_init(&wakeups);
    wake_receivers(&wakeups, destination, carrier);
    unlock_and_wake(channels, &wakeups);
    return 0;
}

void kernel_channel_stage_moves(KernelChannels *channels, uint32_t carrier, const uint32_t *handles, size_t count) {
    if (!channels || !carrier || !handles || !count) return;
    int32_t pid = self_pid(channels);
    kernel_channel_lock(channels);
    if (exclusive_receiver(channel_of(channels, carrier), pid)) {
        for (size_t i = 0; i < count; ++i) {
            KernelChannel *channel = channel_of(channels, handles[i]);
            if (channel && channel->receive_in == carrier && channel->state == KERNEL_CHANNEL_OPEN)
                channel->receive_owner = pid;
        }
    }
    kernel_channel_unlock(channels);
}

int kernel_channel_claim_moves(KernelChannels *channels, uint32_t carrier, const uint32_t *handles, size_t count) {
    int32_t pid = self_pid(channels);
    int64_t host = self_host(channels);
    kernel_channel_lock(channels);
    int error = exclusive_receiver(channel_of(channels, carrier), pid) ? 0 : -LINUX_EPERM;
    for (size_t i = 0; !error && i < count; ++i) {
        KernelChannel *channel = channel_of(channels, handles[i]);
        if (!channel || channel->receive_in != carrier || channel->state != KERNEL_CHANNEL_OPEN)
            error = -LINUX_EBADF;
    }
    if (!error) {
        for (size_t i = 0; i < count; ++i) {
            KernelChannel *channel = channel_of(channels, handles[i]);
            set_receive_in(channels->area, channel, 0);
            channel->receive_owner = 0;
            channel->holders[0] = (KernelChannelHolder){.pid = pid, .count = 1, .host = host};
        }
    }
    kernel_channel_unlock(channels);
    return error;
}

void kernel_channel_discard_move(KernelChannels *channels, uint32_t carrier, uint32_t handle) {
    Wakeups wakeups;
    wakeups_init(&wakeups);
    kernel_channel_lock(channels);
    KernelChannel *channel = channel_of(channels, handle);
    int32_t pid = self_pid(channels);
    if (channel && channel->receive_in == carrier &&
        (channel->receive_owner == pid || exclusive_receiver(channel_of(channels, carrier), pid))) {
        if (channel->backup_sequence) {
            KernelChannel *carrier_ch = channel_of(channels, carrier);
            if (carrier_ch && carrier_ch->pending_backups) --carrier_ch->pending_backups;
            channel->backup_sequence = 0;
        }
        set_receive_in(channels->area, channel, 0);
        channel->receive_owner = 0;
        after_release(channels, channel, handle, &wakeups);
    }
    unlock_and_wake(channels, &wakeups);
}

static int64_t receive_message(KernelChannels *channels, uint32_t handle, void *buffer, size_t capacity,
                               int nonblock, struct KernelTask *task, KernelChannelObjects *objects, uint64_t *sequence) {
    if (sequence) *sequence = 0;
    if (objects) objects->count = 0;
    kernel_channel_lock(channels);
    for (;;) {
        KernelChannel *channel = channel_of(channels, handle);
        if (!channel) {
            kernel_channel_unlock(channels);
            return -LINUX_ENODEV;
        }
        if (channel->receive_in) {
            kernel_channel_unlock(channels);
            return -LINUX_EAGAIN;
        }
        KernelChannelSlot *slot = next_queued(channels, handle);
        if (channel->pending_backups && exclusive_receiver(channel, self_pid(channels))) {
            // Backup messages take no ordinary slots and share the carrier's arrival order.
            KernelChannel *pending = NULL;
            uint64_t sequence = slot ? slot->sequence : UINT64_MAX;
            const size_t ch_words = sizeof(channels->area->channel_used_bitmap) /
                                    sizeof(channels->area->channel_used_bitmap[0]);
            for (size_t w = 0; w < ch_words; ++w) {
                uint64_t bits = channels->area->channel_used_bitmap[w];
                while (bits) {
                    unsigned bit = (unsigned)__builtin_ctzll(bits);
                    bits &= bits - 1;
                    unsigned i = (unsigned)((w << 6) | bit);
                    if (i >= KERNEL_CHANNELS) break;
                    KernelChannel *candidate = &channels->area->channels[i];
                    if (candidate->receive_in == handle && candidate->backup_sequence &&
                        candidate->backup_sequence < sequence) {
                        pending = candidate;
                        sequence = pending->backup_sequence;
                    }
                }
            }
            if (pending) {
                size_t length = pending->backup_length;
                if (length <= capacity) {
                    memcpy(buffer, pending->backup_message, length);
                    pending->backup_sequence = 0;
                    --channel->pending_backups;
                }
                kernel_channel_unlock(channels);
                return length <= capacity ? (int64_t)length : -LINUX_EMSGSIZE;
            }
        }
        if (slot) {
            Wakeups wakeups;
            wakeups_init(&wakeups);
            if (slot->objects.count && !exclusive_receiver(channel, self_pid(channels))) {
                kernel_channel_unlock(channels);
                return -LINUX_EPERM;
            }
            if (slot->length > capacity) {
                drop_slot_objects(channels, slot);
                // As Linux: the request fails with EIO, the read with EINVAL.
                if (slot->one_way || slot->abandoned) {
                    set_slot_state(channels, slot, KERNEL_SLOT_FREE);
                    wake_slot_waiters(&wakeups, channels->area);
                } else {
                    set_slot_state(channels, slot, KERNEL_SLOT_REPLIED);
                    slot->error = -LINUX_EIO;
                    wake(&wakeups, slot->sender, slot->sender_host, &slot->event);
                }
                unlock_and_wake(channels, &wakeups);
                return -LINUX_EINVAL;
            }
            size_t length = slot->length;
            if (slot->objects.count) {
                int error = receive_slot_objects(channels, slot, objects);
                if (error) {
                    kernel_channel_unlock(channels);
                    return error;
                }
                // Attached messages are one-way. Consume their slot without leaving
                // queued references owned by a worker that might exit during the copy.
                memcpy(buffer, payload_of(channels, slot), length);
            } else if (length <= CHANNEL_INLINE_COPY_MAX) {
                memcpy(buffer, payload_of(channels, slot), length);
            } else {
                set_slot_state(channels, slot, KERNEL_SLOT_TAKING);
                kernel_channel_unlock(channels);
                memcpy(buffer, payload_of(channels, slot), length);
                kernel_channel_lock(channels);
                // Re-resolve handle after unlock: channel may have been aborted, freed, or reused.
                channel = channel_of(channels, handle);
            }
            if (sequence) *sequence = slot->sequence;
            int aborted = !channel || channel->state == KERNEL_CHANNEL_ABORTED;
            // A posted message (abandoned from the start) waits for its reply like a call, unless
            // the channel was aborted meanwhile.
            if (slot->one_way || (slot->abandoned && aborted)) {
                if (slot->reply_channel) {
                    KernelChannel *rch = channel_of(channels, slot->reply_channel);
                    if (rch && rch->state == KERNEL_CHANNEL_OPEN) rch->send_once_holder = self_pid(channels);
                    slot->reply_channel = 0;
                }
                set_slot_state(channels, slot, KERNEL_SLOT_FREE);
                wake_slot_waiters(&wakeups, channels->area);
            } else if (aborted) {
                set_slot_state(channels, slot, KERNEL_SLOT_REPLIED);
                slot->error = -LINUX_ENOTCONN;
                wake(&wakeups, slot->sender, slot->sender_host, &slot->event);
            } else {
                set_slot_state(channels, slot, KERNEL_SLOT_TAKEN);
            }
            unlock_and_wake(channels, &wakeups);
            return (int64_t)length;
        }
        if (channel->shut_error) {
            int error = channel->shut_error;
            kernel_channel_unlock(channels);
            return error;
        }
        if (nonblock) {
            kernel_channel_unlock(channels);
            return -LINUX_EAGAIN;
        }
        uint32_t seen = atomic_load_explicit(&channel->event, memory_order_acquire);
        kernel_channel_unlock(channels);
        // A FUSE daemon may keep this read blocked indefinitely. On an M:N
        // engine, park its guest thread so it does not consume a vCPU worker.
        if (task && kernel_park_may(task))
            return kernel_park_hold_word(task, park_wait, channels, &channel->event, seen, -1);
        int slept = sleep_on(channels, &channel->event, seen, task);
        kernel_channel_lock(channels);
        if (slept == -LINUX_EINTR) {
            kernel_channel_unlock(channels);
            return -LINUX_EINTR;
        }
    }
}

int64_t kernel_channel_receive(KernelChannels *channels, uint32_t handle, void *buffer, size_t capacity,
                               int nonblock, struct KernelTask *task) {
    return receive_message(channels, handle, buffer, capacity, nonblock, task, NULL, NULL);
}

int64_t kernel_channel_receive_objects(KernelChannels *channels, uint32_t handle, void *buffer, size_t capacity,
                                       struct KernelTask *task, KernelChannelObjects *objects) {
    return receive_message(channels, handle, buffer, capacity, 1, task, objects, NULL);
}

int64_t kernel_channel_receive_tracked(KernelChannels *channels, uint32_t handle, void *buffer, size_t capacity,
                                       struct KernelTask *task, KernelChannelObjects *objects, uint64_t *sequence) {
    return receive_message(channels, handle, buffer, capacity, 1, task, objects, sequence);
}

int kernel_channel_reply(KernelChannels *channels, uint32_t handle, uint64_t id, const KernelChannelPart *parts,
                         size_t count) {
    size_t length = parts_length(parts, count);
    if (length > KERNEL_CHANNEL_PAYLOAD) return -LINUX_EINVAL;
    kernel_channel_lock(channels);
    KernelChannelSlot *slot = NULL;
    const size_t slot_words = (KERNEL_CHANNEL_SLOTS + 63u) / 64u;
    for (size_t w = 0; w < slot_words && !slot; ++w) {
        uint64_t bits = channels->area->used_bitmap[w];
        while (bits) {
            unsigned bit = (unsigned)__builtin_ctzll(bits);
            bits &= bits - 1u;
            unsigned index = (unsigned)(w * 64u + bit);
            if (index >= KERNEL_CHANNEL_SLOTS) break;
            KernelChannelSlot *candidate = &channels->area->slots[index];
            if (candidate->state == KERNEL_SLOT_TAKEN && candidate->channel == handle && candidate->id == id) {
                slot = candidate;
                break;
            }
        }
    }
    if (!slot) {
        kernel_channel_unlock(channels);
        return -LINUX_ENOENT;
    }
    set_slot_state(channels, slot, KERNEL_SLOT_REPLYING);
    kernel_channel_unlock(channels);
    gather(payload_of(channels, slot), parts, count);
    Wakeups wakeups;
    wakeups_init(&wakeups);
    kernel_channel_lock(channels);
    if (slot->abandoned) {
        set_slot_state(channels, slot, KERNEL_SLOT_FREE);
        wake_slot_waiters(&wakeups, channels->area);
    } else {
        set_slot_state(channels, slot, KERNEL_SLOT_REPLIED);
        slot->length = (uint32_t)length;
        wake(&wakeups, slot->sender, slot->sender_host, &slot->event);
    }
    unlock_and_wake(channels, &wakeups);
    return 0;
}

void kernel_channel_user_changed(KernelChannels *channels) {
    Wakeups wakeups;
    wakeups_init(&wakeups);
    wake_slot_waiters(&wakeups, channels->area);
    unlock_and_wake(channels, &wakeups);
}

int kernel_channel_wait_user(KernelChannels *channels, uint32_t handle, int (*ready)(const void *user),
                             struct KernelTask *task) {
    KernelChannelArea *area = channels->area;
    int64_t host = self_host(channels);
    int registered = 0, result;
    kernel_channel_lock(channels);
    for (;;) {
        KernelChannel *channel = channel_of(channels, handle);
        if (!channel) { result = -LINUX_EBADF; break; }
        if (channel->state == KERNEL_CHANNEL_ABORTED) { result = -LINUX_ENOTCONN; break; }
        const void *user = kernel_channel_user(channels, handle);
        if (!user) { result = -LINUX_EINVAL; break; }
        if (ready(user)) { result = 0; break; }
        if (!registered) {
            slot_waiter(area, host, 1);
            registered = 1;
        }
        uint32_t seen = atomic_load_explicit(&area->change_event, memory_order_acquire);
        kernel_channel_unlock(channels);
        int slept = sleep_on(channels, &area->change_event, seen, task);
        kernel_channel_lock(channels);
        if (slept == -LINUX_EINTR) { result = -LINUX_EINTR; break; }
    }
    if (registered) slot_waiter(area, host, -1);
    kernel_channel_unlock(channels);
    return result;
}

int kernel_channel_may_receive(KernelChannels *channels, uint32_t handle) {
    uint32_t index = (handle & HANDLE_INDEX_MASK) - 1;
    if (index < KERNEL_CHANNELS) {
        KernelChannel *ch = &channels->area->channels[index];
        if (atomic_load_explicit(&ch->state, memory_order_acquire) == KERNEL_CHANNEL_OPEN &&
            ch->generation == (handle >> HANDLE_INDEX_BITS) &&
            !atomic_load_explicit(&ch->queued_count, memory_order_acquire) &&
            !ch->pending_backups && !ch->shut_error && !ch->receive_in)
            return 0;
    }
    return 1;
}

int kernel_channel_ready(KernelChannels *channels, uint32_t handle) {
    if (!kernel_channel_may_receive(channels, handle)) return 0;
    kernel_channel_lock(channels);
    KernelChannel *channel = channel_of(channels, handle);
    int ready = !channel || (!channel->receive_in &&
                             (channel->shut_error || channel->pending_backups ||
                              atomic_load_explicit(&channel->queued_count, memory_order_relaxed) > 0));
    kernel_channel_unlock(channels);
    return ready;
}

int kernel_channel_is_dead(KernelChannels *channels, uint32_t handle) {
    if (!channels || !handle) return 1;
    uint32_t index = (handle & HANDLE_INDEX_MASK) - 1;
    if (index >= KERNEL_CHANNELS) return 1;
    KernelChannel *ch = &channels->area->channels[index];
    uint32_t st = atomic_load_explicit(&ch->state, memory_order_acquire);
    return st != KERNEL_CHANNEL_OPEN || ch->generation != (handle >> HANDLE_INDEX_BITS) || ch->shut_error != 0;
}

void kernel_channel_sender_add(KernelChannels *channels, uint32_t handle) {
    if (!channels || !handle) return;
    kernel_channel_lock(channels);
    KernelChannel *ch = channel_of(channels, handle);
    if (ch && ch->state == KERNEL_CHANNEL_OPEN) {
        atomic_fetch_add_explicit(&ch->make_send_count, 1, memory_order_relaxed);
        atomic_fetch_add_explicit(&ch->send_count, 1, memory_order_release);
    }
    kernel_channel_unlock(channels);
}

void kernel_channel_sender_drop(KernelChannels *channels, uint32_t handle) {
    if (!channels || !handle) return;
    Wakeups wakeups;
    wakeups_init(&wakeups);
    kernel_channel_lock(channels);
    KernelChannel *ch = channel_of(channels, handle);
    if (ch && ch->state == KERNEL_CHANNEL_OPEN) {
        uint32_t cur = atomic_load_explicit(&ch->send_count, memory_order_relaxed);
        if (cur > 0) {
            atomic_store_explicit(&ch->send_count, cur - 1, memory_order_release);
            if (cur == 1) {
                bump_channel_pid_seq(channels->area, ch);
                atomic_fetch_add_explicit(&channels->area->activity_seq, 1, memory_order_release);
                wake_receivers(&wakeups, ch, handle);
            }
        }
    }
    unlock_and_wake(channels, &wakeups);
}

int kernel_channel_no_senders(const KernelChannels *channels, uint32_t handle, uint32_t *mscount) {
    if (!channels || !handle) return 0;
    uint32_t index = (handle & HANDLE_INDEX_MASK) - 1;
    if (index >= KERNEL_CHANNELS) return 0;
    const KernelChannel *ch = &channels->area->channels[index];
    if (atomic_load_explicit(&ch->state, memory_order_acquire) != KERNEL_CHANNEL_OPEN ||
        ch->generation != (handle >> HANDLE_INDEX_BITS)) return 0;
    uint32_t made = atomic_load_explicit(&ch->make_send_count, memory_order_acquire);
    if (!made) return 0;
    if (atomic_load_explicit(&ch->send_count, memory_order_acquire) != 0) return 0;
    if (mscount) *mscount = made;
    return 1;
}

uint64_t kernel_channels_activity_seq(const KernelChannels *channels) {
    return channels && channels->area
               ? atomic_load_explicit(&channels->area->activity_seq, memory_order_acquire)
               : 0;
}

uint64_t kernel_channels_pid_activity_seq(const KernelChannels *channels, int32_t pid) {
    if (!channels || !channels->area || pid <= 0) return 0;
    return atomic_load_explicit(
        &channels->area->pid_activity_seq[(unsigned)pid & (KERNEL_CHANNEL_PID_BUCKETS - 1)],
        memory_order_acquire);
}

uint64_t kernel_channels_pid_ready_word(const KernelChannels *channels, int32_t pid, size_t word) {
    if (!channels || !channels->area || pid <= 0 || word >= KERNEL_CHANNEL_WORDS) return 0;
    return atomic_load_explicit(
        &channels->area->pid_ready_bits[(unsigned)pid & (KERNEL_CHANNEL_PID_BUCKETS - 1)][word],
        memory_order_acquire);
}

void kernel_channels_pid_ready_clear(KernelChannels *channels, int32_t pid, size_t cidx) {
    if (!channels || !channels->area || pid <= 0 || cidx >= KERNEL_CHANNELS) return;
    unsigned b = (unsigned)pid & (KERNEL_CHANNEL_PID_BUCKETS - 1);
    atomic_fetch_and_explicit(&channels->area->pid_ready_bits[b][cidx >> 6], ~(UINT64_C(1) << (cidx & 63u)),
                              memory_order_acq_rel);
}

void kernel_channels_pid_ready_set(KernelChannels *channels, int32_t pid, size_t cidx) {
    if (!channels || !channels->area || pid <= 0 || cidx >= KERNEL_CHANNELS) return;
    unsigned b = (unsigned)pid & (KERNEL_CHANNEL_PID_BUCKETS - 1);
    atomic_fetch_or_explicit(&channels->area->pid_ready_bits[b][cidx >> 6], UINT64_C(1) << (cidx & 63u),
                             memory_order_release);
}

uint64_t kernel_channels_notify_seq(const KernelChannels *channels) {
    return channels && channels->area
               ? atomic_load_explicit(&channels->area->notify_seq, memory_order_acquire)
               : 0;
}

uint64_t kernel_channels_dead_seq(const KernelChannels *channels) {
    return channels && channels->area
               ? atomic_load_explicit(&channels->area->dead_seq, memory_order_acquire)
               : 0;
}

void kernel_channel_mark_dead_watch(KernelChannels *channels, uint32_t handle) {
    if (!channels || !channels->area || !handle) return;
    uint32_t index = (handle & HANDLE_INDEX_MASK) - 1;
    if (index >= KERNEL_CHANNELS) return;
    KernelChannel *ch = &channels->area->channels[index];
    if (ch->generation == (handle >> HANDLE_INDEX_BITS))
        atomic_store_explicit(&ch->has_dead_watcher, 1, memory_order_release);
}

int32_t kernel_channel_receiver_pid(const KernelChannels *channels, uint32_t handle) {
    if (!channels || !channels->area || !handle) return 0;
    uint32_t index = (handle & HANDLE_INDEX_MASK) - 1;
    if (index >= KERNEL_CHANNELS) return 0;
    const KernelChannel *ch = &channels->area->channels[index];
    if (ch->generation != (handle >> HANDLE_INDEX_BITS)) return 0;
    return ch->holders[0].count > 0 ? ch->holders[0].pid : 0;
}

void kernel_channel_debug_info(const KernelChannels *channels, uint32_t handle, uint32_t *state,
                               uint32_t *receive_in, int32_t *receive_owner, uint32_t *queued,
                               int32_t *send_once_holder) {
    if (state) *state = 0;
    if (receive_in) *receive_in = 0;
    if (receive_owner) *receive_owner = 0;
    if (queued) *queued = 0;
    if (send_once_holder) *send_once_holder = 0;
    if (!channels || !channels->area || !handle) return;
    uint32_t index = (handle & HANDLE_INDEX_MASK) - 1;
    if (index >= KERNEL_CHANNELS) return;
    const KernelChannel *ch = &channels->area->channels[index];
    if (ch->generation != (handle >> HANDLE_INDEX_BITS)) {
        if (state) *state = 99; // stale generation
        return;
    }
    if (state) *state = atomic_load_explicit(&ch->state, memory_order_relaxed);
    if (receive_in) *receive_in = ch->receive_in;
    if (receive_owner) *receive_owner = ch->receive_owner;
    if (queued) *queued = atomic_load_explicit(&ch->queued_count, memory_order_relaxed);
    if (send_once_holder) *send_once_holder = ch->send_once_holder;
}

int kernel_channel_held_by(const KernelChannels *channels, uint32_t handle, int32_t pid) {
    return pid > 0 && kernel_channel_receiver_pid(channels, handle) == pid;
}

void kernel_channels_rebind_host(KernelChannels *channels, int32_t pid, int64_t new_host) {
    if (!channels || !channels->area || pid <= 0 || new_host <= 0) return;
    KernelChannelArea *area = channels->area;
    kernel_channel_lock(channels);
    for (unsigned i = 0; i < KERNEL_CHANNELS; ++i) {
        KernelChannel *ch = &area->channels[i];
        if (atomic_load_explicit(&ch->state, memory_order_relaxed) == KERNEL_CHANNEL_FREE) continue;
        for (unsigned h = 0; h < KERNEL_CHANNEL_HOLDERS; ++h) {
            if (ch->holders[h].pid == pid && ch->holders[h].count > 0)
                ch->holders[h].host = new_host;
        }
    }
    for (unsigned i = 0; i < KERNEL_CHANNEL_SLOTS; ++i) {
        KernelChannelSlot *slot = &area->slots[i];
        if (slot->state != KERNEL_SLOT_FREE && slot->sender == pid)
            slot->sender_host = new_host;
    }
    kernel_channel_unlock(channels);
}

void kernel_channels_snapshot_save(SnapshotWriter *out, const KernelChannels *channels) {
    if (!out || !channels || !channels->area) return;
    const KernelChannelArea *area = channels->area;
    snapshot_begin(out, SNAPSHOT_CHANNELS, SNAPSHOT_REQUIRED | SNAPSHOT_VERSION(2));
    snapshot_put_u64(out, area->sequence);
    uint32_t active_ch = 0;
    for (unsigned i = 0; i < KERNEL_CHANNELS; ++i)
        if (atomic_load_explicit(&area->channels[i].state, memory_order_relaxed) != KERNEL_CHANNEL_FREE)
            ++active_ch;
    snapshot_put_u32(out, active_ch);
    for (unsigned i = 0; i < KERNEL_CHANNELS; ++i) {
        const KernelChannel *ch = &area->channels[i];
        uint32_t st = atomic_load_explicit(&ch->state, memory_order_relaxed);
        if (st == KERNEL_CHANNEL_FREE) continue;
        snapshot_put_u32(out, i);
        snapshot_put_u32(out, st);
        snapshot_put_u32(out, ch->generation);
        snapshot_put_u32(out, atomic_load_explicit(&ch->queued_count, memory_order_relaxed));
        snapshot_put_u32(out, atomic_load_explicit(&ch->send_count, memory_order_relaxed));
        snapshot_put_u32(out, atomic_load_explicit(&ch->make_send_count, memory_order_relaxed));
        snapshot_put_u32(out, ch->references);
        snapshot_put_u32(out, (uint32_t)ch->shut_error);
        snapshot_put_u32(out, ch->receive_in);
        snapshot_put_u32(out, ch->backup);
        snapshot_put_u32(out, ch->backup_length);
        snapshot_put_u32(out, ch->pending_backups);
        snapshot_put_u64(out, ch->backup_sequence);
        if (ch->backup_length && ch->backup_length <= KERNEL_CHANNEL_BACKUP_MAX)
            snapshot_put_bytes(out, ch->backup_message, ch->backup_length);
        uint32_t hcount = 0;
        for (unsigned h = 0; h < KERNEL_CHANNEL_HOLDERS; ++h)
            if (ch->holders[h].pid > 0 && ch->holders[h].count > 0) ++hcount;
        snapshot_put_u32(out, hcount);
        for (unsigned h = 0; h < KERNEL_CHANNEL_HOLDERS; ++h) {
            if (ch->holders[h].pid > 0 && ch->holders[h].count > 0) {
                snapshot_put_u32(out, h);
                snapshot_put_u32(out, (uint32_t)ch->holders[h].pid);
                snapshot_put_u32(out, ch->holders[h].count);
            }
        }
    }
    uint32_t active_slots = 0;
    for (unsigned i = 0; i < KERNEL_CHANNEL_SLOTS; ++i)
        if (area->slots[i].state != KERNEL_SLOT_FREE) ++active_slots;
    snapshot_put_u32(out, active_slots);
    for (unsigned i = 0; i < KERNEL_CHANNEL_SLOTS; ++i) {
        const KernelChannelSlot *s = &area->slots[i];
        if (s->state == KERNEL_SLOT_FREE) continue;
        snapshot_put_u32(out, i);
        snapshot_put_u32(out, s->state);
        snapshot_put_u32(out, s->channel);
        snapshot_put_u64(out, s->id);
        snapshot_put_u64(out, s->sequence);
        snapshot_put_u32(out, s->priority);
        snapshot_put_u32(out, s->one_way);
        snapshot_put_u32(out, (uint32_t)s->sender);
        snapshot_put_u32(out, s->abandoned);
        snapshot_put_u32(out, s->length);
        snapshot_put_u32(out, (uint32_t)s->error);
        if (channels->payloads && s->length && s->length <= KERNEL_CHANNEL_PAYLOAD)
            snapshot_put_bytes(out, channels->payloads->bytes[i], s->length);
    }
    for (size_t i = 0; i < sizeof(area->bindings) / sizeof(area->bindings[0]); ++i) {
        uint32_t handle = area->bindings[i].handle;
        KernelChannel *bound = channel_of(channels, handle);
        if (!bound || bound->state != KERNEL_CHANNEL_OPEN) continue;
        snapshot_put_u32(out, handle);
        snapshot_put_bytes(out, area->bindings[i].name, sizeof(area->bindings[i].name));
    }
    snapshot_end(out);
}

int kernel_channels_snapshot_restore(SnapshotReader *in, KernelChannels *channels) {
    if (!in || !channels || !channels->area) return 0;
    KernelChannelArea *area = channels->area;
    area->sequence = snapshot_get_u64(in);
    uint32_t active_ch = snapshot_get_u32(in);
    if (active_ch > KERNEL_CHANNELS) return -LINUX_EINVAL;
    memset(area->channel_used_bitmap, 0, sizeof(area->channel_used_bitmap));
    area->in_transit_count = 0;
    for (uint32_t n = 0; n < active_ch; ++n) {
        uint32_t idx = snapshot_get_u32(in);
        if (idx >= KERNEL_CHANNELS || in->error) return -LINUX_EINVAL;
        KernelChannel *ch = &area->channels[idx];
        memset(ch, 0, sizeof(*ch));
        uint32_t ch_state = snapshot_get_u32(in);
        atomic_store_explicit(&ch->state, ch_state, memory_order_relaxed);
        if (ch_state != KERNEL_CHANNEL_FREE) area->channel_used_bitmap[idx >> 6] |= UINT64_C(1) << (idx & 63u);
        ch->generation = snapshot_get_u32(in);
        atomic_store_explicit(&ch->queued_count, snapshot_get_u32(in), memory_order_relaxed);
        atomic_store_explicit(&ch->send_count, snapshot_get_u32(in), memory_order_relaxed);
        atomic_store_explicit(&ch->make_send_count, snapshot_get_u32(in), memory_order_relaxed);
        ch->references = snapshot_get_u32(in);
        ch->shut_error = (int32_t)snapshot_get_u32(in);
        ch->receive_in = snapshot_get_u32(in);
        if (ch->receive_in) ++area->in_transit_count;
        ch->backup = snapshot_get_u32(in);
        ch->backup_length = snapshot_get_u32(in);
        ch->pending_backups = snapshot_get_u32(in);
        ch->backup_sequence = snapshot_get_u64(in);
        if (ch->backup_length > KERNEL_CHANNEL_BACKUP_MAX) return -LINUX_EINVAL;
        if (ch->backup_length) snapshot_get_bytes(in, ch->backup_message, ch->backup_length);
        uint32_t hcount = snapshot_get_u32(in);
        if (hcount > KERNEL_CHANNEL_HOLDERS) return -LINUX_EINVAL;
        for (uint32_t hi = 0; hi < hcount; ++hi) {
            uint32_t slot = snapshot_get_u32(in);
            if (slot >= KERNEL_CHANNEL_HOLDERS || in->error) return -LINUX_EINVAL;
            ch->holders[slot].pid = (int32_t)snapshot_get_u32(in);
            ch->holders[slot].count = snapshot_get_u32(in);
            ch->holders[slot].host = 0; // rebound on member restore barrier
        }
    }
    uint32_t active_slots = snapshot_get_u32(in);
    if (active_slots > KERNEL_CHANNEL_SLOTS) return -LINUX_EINVAL;
    atomic_store_explicit(&area->used_slots, active_slots, memory_order_relaxed);
    memset(area->queued_bitmap, 0, sizeof(area->queued_bitmap));
    memset(area->used_bitmap, 0, sizeof(area->used_bitmap));
    area->free_hint = 0;
    for (uint32_t n = 0; n < active_slots; ++n) {
        uint32_t idx = snapshot_get_u32(in);
        if (idx >= KERNEL_CHANNEL_SLOTS || in->error) return -LINUX_EINVAL;
        KernelChannelSlot *s = &area->slots[idx];
        memset(s, 0, sizeof(*s));
        s->state = snapshot_get_u32(in);
        if (s->state != KERNEL_SLOT_FREE) area->used_bitmap[idx >> 6] |= UINT64_C(1) << (idx & 63u);
        if (s->state == KERNEL_SLOT_QUEUED) area->queued_bitmap[idx >> 6] |= UINT64_C(1) << (idx & 63);
        s->channel = snapshot_get_u32(in);
        s->id = snapshot_get_u64(in);
        s->sequence = snapshot_get_u64(in);
        s->priority = snapshot_get_u32(in);
        s->one_way = snapshot_get_u32(in);
        s->sender = (int32_t)snapshot_get_u32(in);
        s->abandoned = snapshot_get_u32(in);
        s->length = snapshot_get_u32(in);
        s->error = (int32_t)snapshot_get_u32(in);
        if (s->length > KERNEL_CHANNEL_PAYLOAD) return -LINUX_EINVAL;
        if (s->length && channels->payloads)
            snapshot_get_bytes(in, channels->payloads->bytes[idx], s->length);
        else if (s->length) {
            uint8_t discard[256];
            uint32_t rem = s->length;
            while (rem && !in->error) {
                uint32_t n = rem < sizeof(discard) ? rem : (uint32_t)sizeof(discard);
                snapshot_get_bytes(in, discard, n);
                rem -= n;
            }
        }
    }
    // Older sections have no named channels after the slots.
    memset(area->bindings, 0, sizeof(area->bindings));
    while (!in->error && in->position < in->size) {
        uint32_t handle = snapshot_get_u32(in);
        char name[sizeof(area->bindings[0].name)];
        snapshot_get_bytes(in, name, sizeof(name));
        if (in->error || !memchr(name, 0, sizeof(name)) || kernel_channel_bind(channels, handle, name))
            return -LINUX_EINVAL;
    }
    atomic_fetch_add_explicit(&area->activity_seq, 1, memory_order_release);
    atomic_fetch_add_explicit(&area->notify_seq, 1, memory_order_release);
    atomic_fetch_add_explicit(&area->dead_seq, 1, memory_order_release);
    for (unsigned b = 0; b < KERNEL_CHANNEL_PID_BUCKETS; ++b) {
        for (size_t w = 0; w < KERNEL_CHANNEL_WORDS; ++w)
            atomic_store_explicit(&area->pid_ready_bits[b][w], area->channel_used_bitmap[w], memory_order_relaxed);
        atomic_fetch_add_explicit(&area->pid_activity_seq[b], 1, memory_order_release);
    }
    return in->error;
}

int kernel_channel_can_send(const KernelChannels *channels, uint32_t handle) {
    if (!channels || !handle) return 1;
    uint32_t index = (handle & HANDLE_INDEX_MASK) - 1;
    if (index >= KERNEL_CHANNELS) return 0;
    const KernelChannel *ch = &channels->area->channels[index];
    if (atomic_load_explicit(&ch->state, memory_order_acquire) != KERNEL_CHANNEL_OPEN ||
        ch->generation != (handle >> HANDLE_INDEX_BITS))
        return 0;
    return channel_has_send_space(channels, ch);
}

void kernel_channel_process_gone(KernelChannels *channels, int32_t pid, int64_t host) {
    if (pid <= 0) return;
    Wakeups *wakeups = malloc(sizeof(*wakeups));
    if (!wakeups) return;
    wakeups_init(wakeups);
    kernel_channel_lock(channels);
    KernelChannelArea *area = channels->area;
    int freed = 0;
    const unsigned slot_words = (unsigned)(sizeof(area->used_bitmap) / sizeof(area->used_bitmap[0]));
    for (unsigned w = 0; w < slot_words; ++w) {
        uint64_t bits = area->used_bitmap[w];
        while (bits) {
            unsigned bit = (unsigned)__builtin_ctzll(bits);
            bits &= bits - 1;
            unsigned index = w * 64u + bit;
            if (index >= KERNEL_CHANNEL_SLOTS) break;
            KernelChannelSlot *slot = &area->slots[index];
            if (slot->state == KERNEL_SLOT_FREE || slot->one_way || slot->sender != pid) continue;
            if (slot->state == KERNEL_SLOT_QUEUED || slot->state == KERNEL_SLOT_REPLIED) {
                set_slot_state(channels, slot, KERNEL_SLOT_FREE);
                freed = 1;
            } else {
                slot->abandoned = 1;
            }
            slot->sender = 0;
        }
    }
    for (unsigned i = 0; i < KERNEL_CHANNEL_SLOT_WAITERS; ++i)
        if (area->slot_waiters[i].count && area->slot_waiters[i].host == host) area->slot_waiters[i].count = 0;
    if (freed) wake_slot_waiters(wakeups, area);
    const unsigned ch_words = (unsigned)(sizeof(area->channel_used_bitmap) / sizeof(area->channel_used_bitmap[0]));
    for (unsigned w = 0; w < ch_words; ++w) {
        uint64_t bits = area->channel_used_bitmap[w];
        while (bits) {
            unsigned bit = (unsigned)__builtin_ctzll(bits);
            bits &= bits - 1;
            unsigned index = w * 64u + bit;
            if (index >= KERNEL_CHANNELS) break;
            KernelChannel *channel = &area->channels[index];
            if (channel->state == KERNEL_CHANNEL_FREE) continue;
            uint32_t handle = (channel->generation << HANDLE_INDEX_BITS) | (index + 1);
            if (channel->state == KERNEL_CHANNEL_OPEN && channel->send_once_holder == pid) {
                channel->send_once_holder = 0;
                add_send_once_notify(wakeups, handle);
            }
            for (unsigned i = 0; i < KERNEL_CHANNEL_HOLDERS; ++i) {
                KernelChannelHolder *holder = &channel->holders[i];
                if (holder->count && holder->pid == pid) {
                    holder->count = 0;
                    after_release(channels, channel, handle, wakeups);
                }
            }
        }
    }
    if (area->in_transit_count) {
        for (unsigned w = 0; w < ch_words && area->in_transit_count; ++w) {
            uint64_t bits = area->channel_used_bitmap[w];
            while (bits) {
                unsigned bit = (unsigned)__builtin_ctzll(bits);
                bits &= bits - 1;
                unsigned index = w * 64u + bit;
                if (index >= KERNEL_CHANNELS) break;
                KernelChannel *channel = &area->channels[index];
                if (channel->state != KERNEL_CHANNEL_OPEN || !channel->receive_in || channel->receive_owner != pid)
                    continue;
                uint32_t handle = (channel->generation << HANDLE_INDEX_BITS) | (index + 1);
                if (channel->backup_sequence) {
                    KernelChannel *carrier_ch = channel_of(channels, channel->receive_in);
                    if (carrier_ch && carrier_ch->pending_backups) --carrier_ch->pending_backups;
                    channel->backup_sequence = 0;
                }
                set_receive_in(area, channel, 0);
                channel->receive_owner = 0;
                after_release(channels, channel, handle, wakeups);
            }
        }
    }
    unlock_and_wake(channels, wakeups);
    free(wakeups);
}
