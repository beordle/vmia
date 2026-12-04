/* Link with Cocoa file transfer sources, macOS instance_control.c and ipc.c,
 * and the Cocoa, QuartzCore, IOSurface and ImageIO frameworks. */
#pragma clang diagnostic push
#pragma clang diagnostic ignored "-Wnullability-completeness"
#include "../../runtime/legacy/gui/cocoa/display_cocoa.m"
#pragma clang diagnostic pop

#include <assert.h>

static void complete_read(void *ctx) {
    unsigned *completions = ctx;
    ++*completions;
}

static HostWindowFrame frame_with_pixel(const uint32_t *pixel) {
    return (HostWindowFrame){.pixels = pixel, .width = 1, .height = 1, .stride = 4, .scale = 1,
        .surface = {.width = 1, .height = 1}, .geometry = {.width = 1, .height = 1},
        .has_alpha = 1};
}

static void expect_frame(CocoaDisplay *d, uint32_t window, uint32_t pixel) {
    VmiaFrameSlot *slot = frame_slot(d, window);
    assert(slot && slot->ready && !slot->job);
    assert(IOSurfaceLock(slot->ready, kIOSurfaceLockReadOnly, NULL) == kIOReturnSuccess);
    assert(*(const uint32_t *)IOSurfaceGetBaseAddress(slot->ready) == pixel);
    assert(IOSurfaceUnlock(slot->ready, kIOSurfaceLockReadOnly, NULL) == kIOReturnSuccess);
}

int main(void) {
    @autoreleasepool {
        CocoaDisplay *d = calloc(1, sizeof(*d));
        assert(d && pthread_mutex_init(&d->frame_lock, NULL) == 0);
        d->frame_queue = dispatch_queue_create("vmia.frame-queue-test", DISPATCH_QUEUE_SERIAL);
        dispatch_suspend(d->frame_queue);
        const uint32_t pixels[] = {0xff010203u, 0xff040506u, 0xff070809u, 0xff0a0b0cu};
        unsigned completed[] = {0, 0, 0, 0};
        IOSurfaceRef child = create_bgra_iosurface(1, 1);
        assert(child);
        HostSurfaceLayer layer = {.frame = child};
        HostSurfaceTree tree = {.layers = &layer, .count = 1};
        hal_win_queue_frame(d, 4, frame_with_pixel(&pixels[0]), &tree, complete_read, &completed[0]);
        hal_win_queue_frame(d, 5, frame_with_pixel(&pixels[1]), NULL, complete_read, &completed[1]);
        hal_win_queue_frame(d, 4, frame_with_pixel(&pixels[2]), NULL, complete_read, &completed[2]);
        assert(completed[0] == 1 && completed[1] == 0 && completed[2] == 0);
        dispatch_resume(d->frame_queue);
        hal_drain_frames(d);
        assert(completed[0] == 1 && completed[1] == 1 && completed[2] == 1);
        expect_frame(d, 4, pixels[2]);
        expect_frame(d, 5, pixels[1]);
        VmiaSubsurfaceTree *pending = frame_slot(d, 4)->pending_tree;
        assert(pending && pending->count == 1 && pending->layers[0].frame == child);
        CFRelease(child);

        dispatch_suspend(d->frame_queue);
        hal_win_queue_frame(d, 6, frame_with_pixel(&pixels[3]), NULL, complete_read, &completed[3]);
        hal_win_destroy(d, 6);
        assert(completed[3] == 1 && !frame_slot(d, 6));
        dispatch_resume(d->frame_queue);
        hal_drain_frames(d);
        assert(completed[3] == 1 && !frame_slot(d, 6));

        IOSurfaceRef native = create_bgra_iosurface(1, 1);
        assert(native);
        HostWindowFrame direct = frame_with_pixel(NULL);
        direct.native_surface = native;
        unsigned direct_completed = 0;
        hal_win_queue_frame(d, 7, direct, NULL, complete_read, &direct_completed);
        hal_drain_frames(d);
        VmiaFrameSlot *direct_slot = frame_slot(d, 7);
        assert(direct_completed == 1 && direct_slot && direct_slot->ready == native && direct_slot->pending_native);
        CFRelease(native);

        for (int i = 0; i < VMIA_MAX_FRAME_SLOTS; ++i)
            assert(!release_frame_slot_locked(&d->slots[i]));
        d->frame_queue = nil;
        pthread_mutex_destroy(&d->frame_lock);
        free(d);
    }
    puts("Cocoa frame queue keeps the latest pending frame per window and cancels closed windows");
}
