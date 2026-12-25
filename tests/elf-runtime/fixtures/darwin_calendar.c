// Simulate a supervisor clock event without setting the machine clock.
#include "core/instance/instance.h"
#include "personality/darwin/shared.h"
#include "personality/darwin/syscall.h"
#include <assert.h>

static KernelDarwinShared shared;
static KernelDarwinHostPorts *const ports = &shared.host_ports;
static KernelChannels queues;
static unsigned locked, received;

void kernel_channel_lock(KernelChannels *channels) {
    assert(channels == &queues && !locked);
    locked = 1;
}
void kernel_channel_unlock(KernelChannels *channels) {
    assert(channels == &queues && locked);
    locked = 0;
}
int kernel_channel_try_send_urgent(KernelChannels *channels, uint32_t channel, const KernelChannelPart *parts,
                                   size_t count, uint32_t reply_channel) {
    assert(channels == &queues && !locked && count == 1 && !reply_channel);
    assert(parts->length >= sizeof(DarwinMachHeader));
    const DarwinMachHeader *header = parts->data;
    assert(header->bits == (18u << 8) && header->size == sizeof(*header));
    assert(header->id == (channel == 2 ? 951 : 950));
    static const unsigned expected[] = {1, 3, 2, 1};
    assert(received < 4 && channel == expected[received]);
    if (!received) {
        assert(!ports->calendar[0].channel && !ports->calendar[2].channel);
        ports->calendar[2].channel = 1; // re-arm during the first batch
    }
    ++received;
    return 0;
}
int main(void) {
    Instance instance = {.channels = &queues, .personality = &shared};
    ports->calendar[0].channel = 1;
    ports->calendar[1].channel = 2;
    ports->calendar[1].type = 1;
    ports->calendar[2].channel = 3;
    kernel_darwin_calendar_changed(&instance, 2);
    assert(!received);
    kernel_darwin_calendar_changed(&instance, 0);
    assert(received == 2);
    kernel_darwin_calendar_changed(&instance, 1);
    kernel_darwin_calendar_changed(&instance, 1);
    assert(received == 3);
    kernel_darwin_calendar_changed(&instance, 0);
    kernel_darwin_calendar_changed(&instance, 0);
    assert(received == 4 && !locked);
    return 0;
}
