// Mach timers (mk_timer_*): a receive right whose message is made when its deadline passes. No
// host timer runs: the receive that waits on the port bounds its sleep by the deadline and looks again.

#include "personality/darwin/mach.h"
#include "core/task/clock.h"
#include "core/task/task.h"

#include <string.h>

static void darwin_timer_check(KernelTask *task, const DarwinHost *darwin,
                               DarwinPort *port, int64_t now, int64_t *deadline) {
    if (port->timer != DARWIN_TIMER_ARMED) return;
    if (port->timer_deadline > now) {
        if (*deadline < 0 || port->timer_deadline < *deadline) *deadline = port->timer_deadline;
        return;
    }
    port->timer = DARWIN_TIMER_IDLE;
    darwin_port_clear_timer_armed(kernel_darwin_state(task->process), port->slot);
    if (port->messages) return;
    enum { TIMER_MESSAGE_BODY = 3 * sizeof(uint64_t) };
    DarwinMachPacket *packet = darwin_mach_packet_alloc(kernel_darwin_state(task->process), TIMER_MESSAGE_BODY);
    if (!packet) return;
    memset(packet->body, 0, TIMER_MESSAGE_BODY);
    packet->header = (DarwinMachHeader){.bits = MACH_MOVE_SEND << 8,
                                        .size = sizeof(DarwinMachHeader) + TIMER_MESSAGE_BODY,
                                        .local_port = port->name};
    packet->audit[0] = UINT32_MAX;
    darwin_mach_enqueue(task, darwin, port, packet);
}

int64_t darwin_timer_trap(KernelTask *task, const DarwinHost *darwin,
                                  int64_t number, const uint64_t args[8]) {
    DarwinAbiState *state = kernel_darwin_state(task->process);
    if (number == -91) {
        uint32_t name = darwin_receive_port(state, 0, 1, 0);
        DarwinPort *port = kernel_darwin_receive_port(state, name);
        if (port) port->timer = DARWIN_TIMER_IDLE;
        return name;
    }
    DarwinPort *port = darwin_port(state, (uint32_t)args[0]);
    if (!port) return DARWIN_KERN_INVALID_NAME;
    if (port->kind != DARWIN_PORT_RECEIVE) return DARWIN_KERN_INVALID_RIGHT;
    if (!port->timer) return DARWIN_KERN_INVALID_ARGUMENT;
    if (number == -92) {
        darwin_mach_clear(state, darwin, port);
        darwin_port_clear(state, port);
        return DARWIN_KERN_SUCCESS;
    }
    int64_t now = kernel_clock_monotonic_ns(), deadline = -1;
    darwin_timer_check(task, darwin, port, now, &deadline);
    if (number == -94) {
        uint64_t expiration = port->timer == DARWIN_TIMER_ARMED ? port->timer_expiration : 0;
        port->timer = DARWIN_TIMER_IDLE;
        darwin_port_clear_timer_armed(state, port->slot);
        return args[1] && guest_copy_out(task->process->memory, args[1], &expiration, sizeof(expiration)) ?
               DARWIN_KERN_FAILURE : DARWIN_KERN_SUCCESS;
    }
    uint32_t timebase[2];
    if (number == -95 && args[1] > 1) return DARWIN_KERN_INVALID_ARGUMENT;
    if (!darwin->absolute_ticks || !darwin->timebase || darwin->timebase(timebase) || !timebase[1])
        return DARWIN_KERN_NOT_SUPPORTED;
    // The guest's tick counter and the core's monotonic clock can have different epochs.
    uint64_t expiration = args[number == -95 ? 2 : 1];
    uint64_t ticks = darwin->absolute_ticks();
    int64_t arm_time = kernel_clock_monotonic_ns();
    uint64_t remaining = expiration > ticks ? expiration - ticks : 0;
    __int128 ns = (__int128)remaining * timebase[0] / timebase[1] + arm_time;
    port->timer_expiration = expiration;
    port->timer_deadline = ns > INT64_MAX ? INT64_MAX : (int64_t)ns;
    port->timer = DARWIN_TIMER_ARMED;
    darwin_port_mark_timer_armed(state, port->slot);
    darwin_mach_signal_receivers(state, port);
    return DARWIN_KERN_SUCCESS;
}

int64_t darwin_mach_check_timers(KernelTask *task, const DarwinHost *darwin,
                                 DarwinPort *port, int64_t deadline) {
    if (port->kind == DARWIN_PORT_RECEIVE) {
        if (port->timer != DARWIN_TIMER_ARMED) return deadline;
        int64_t now = kernel_clock_monotonic_ns();
        darwin_timer_check(task, darwin, port, now, &deadline);
    } else if (port->members) {
        DarwinAbiState *state = kernel_darwin_state(task->process);
        if (!state->armed_timer_count) return deadline;
        size_t total_words = (state->port_slots + 63) / 64;
        if (total_words > DARWIN_PORT_WORDS) total_words = DARWIN_PORT_WORDS;
        int64_t now = -1;
        for (size_t word = 0; word < total_words; ++word) {
            for (uint64_t members = port->members[word] & state->armed_timers[word]; members; members &= members - 1) {
                DarwinPort *m = darwin_port_at(state, 64 * word + (size_t)__builtin_ctzll(members));
                if (m->timer == DARWIN_TIMER_ARMED) {
                    if (now < 0) now = kernel_clock_monotonic_ns();
                    darwin_timer_check(task, darwin, m, now, &deadline);
                }
            }
        }
    }
    return deadline;
}
