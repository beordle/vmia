// A guest that draws with virgl command streams of its own (../core/virgl_stream.h): random ones, on contexts of
// /dev/dri/renderD128. Half way it says HALF and waits for a line, where web_restore.mjs saves the page's session and
// loads it again; at the end it prints what every texture holds. No Mesa: what a stream left behind is what is tested.
//
//   guest_stream SEED CONTEXTS COMMANDS

#include "../core/virgl_stream.h"

#include <drm/virtgpu_drm.h>
#include <fcntl.h>
#include <stdio.h>
#include <sys/ioctl.h>
#include <sys/mman.h>
#include <unistd.h>

enum { RESOURCES = RANDOM_TEXTURES + RANDOM_BUFFERS, SIDE = 64, LEVELS = 4, BYTES = 1 << 16, CONTEXTS_MAX = 8, CAPS = 352 * 4 };

typedef struct {
    int file;
    uint32_t handles[RESOURCES];
    uint8_t *bytes[RESOURCES];
    Random random;
} Context;

static Context contexts[CONTEXTS_MAX];

static void ask(int file, unsigned long request, void *argument, const char *what) {
    if (ioctl(file, request, argument)) {
        perror(what);
        exit(1);
    }
}

static void settle(Context *context, int resource) {
    struct drm_virtgpu_3d_wait wait = {.handle = context->handles[resource]};
    ask(context->file, DRM_IOCTL_VIRTGPU_WAIT, &wait, "WAIT");
}

// Every level of a texture, one after the other in its backing, or a buffer.
static void transfer(Context *context, int resource, int from_host) {
    uint32_t offset = 0, texture = resource < RANDOM_TEXTURES;
    for (uint32_t level = 0; level < (texture ? LEVELS : 1); ++level) {
        uint32_t side = SIDE >> level;
        struct drm_virtgpu_3d_box box = {.w = texture ? side : BYTES, .h = texture ? side : 1, .d = 1};
        if (from_host) {
            struct drm_virtgpu_3d_transfer_from_host get = {.bo_handle = context->handles[resource], .box = box, .level = level,
                                                            .offset = offset, .stride = texture ? side * 4 : 0};
            ask(context->file, DRM_IOCTL_VIRTGPU_TRANSFER_FROM_HOST, &get, "TRANSFER_FROM_HOST");
        } else {
            struct drm_virtgpu_3d_transfer_to_host put = {.bo_handle = context->handles[resource], .box = box, .level = level,
                                                          .offset = offset, .stride = texture ? side * 4 : 0};
            ask(context->file, DRM_IOCTL_VIRTGPU_TRANSFER_TO_HOST, &put, "TRANSFER_TO_HOST");
        }
        offset += side * side * 4;
    }
    settle(context, resource);
}

static void open_context(Context *context, uint32_t seed) {
    context->file = open("/dev/dri/renderD128", O_RDWR | O_CLOEXEC);
    if (context->file < 0) {
        perror("/dev/dri/renderD128");
        exit(77);
    }
    struct drm_virtgpu_context_set_param param = {VIRTGPU_CONTEXT_PARAM_CAPSET_ID, 2};
    struct drm_virtgpu_context_init init = {.num_params = 1, .ctx_set_params = (uintptr_t)&param};
    ask(context->file, DRM_IOCTL_VIRTGPU_CONTEXT_INIT, &init, "CONTEXT_INIT");
    context->random = (Random){.seed = seed * 2654435761u | 1, .viewports = 1};
    Random fill = {.seed = seed * 40503u | 1};
    for (int i = 0; i < RESOURCES; ++i) {
        int texture = i < RANDOM_TEXTURES;
        struct drm_virtgpu_resource_create make = {
            .target = texture ? 2 : 0, .format = texture ? 67 : 64, .bind = texture ? 2 | 8 : 16, .width = texture ? SIDE : BYTES,
            .height = texture ? SIDE : 1, .depth = 1, .array_size = 1, .last_level = texture ? LEVELS - 1 : 0, .size = BYTES};
        ask(context->file, DRM_IOCTL_VIRTGPU_RESOURCE_CREATE, &make, "RESOURCE_CREATE");
        if (!i) context->random.first = make.res_handle - 1;
        if (make.res_handle != context->random.first + 1 + (uint32_t)i) {
            fprintf(stderr, "resource %u is not the next\n", make.res_handle);
            exit(1);
        }
        context->handles[i] = make.bo_handle;
        struct drm_virtgpu_map map = {.handle = make.bo_handle};
        ask(context->file, DRM_IOCTL_VIRTGPU_MAP, &map, "MAP");
        context->bytes[i] = mmap(NULL, BYTES, PROT_READ | PROT_WRITE, MAP_SHARED, context->file, (off_t)map.offset);
        if (context->bytes[i] == MAP_FAILED) {
            perror("mmap");
            exit(1);
        }
        for (uint32_t at = 0; at < BYTES; at += 4) {
            float value = (float)random_of(&fill, 2000) / 1000 - 1;
            uint32_t word = random_of(&fill, UINT32_MAX), indices = random_of(&fill, 100) << 16 | random_of(&fill, 100);
            if (i == RESOURCES - 1) word = indices; // one buffer that is good for indices
            else if (!texture) memcpy(&word, &value, 4);
            memcpy(context->bytes[i] + at, &word, 4);
        }
        transfer(context, i, 0);
    }
}

static uint32_t digest(const uint8_t *bytes, size_t size) {
    uint32_t sum = 2166136261u;
    for (size_t i = 0; i < size; ++i) sum = (sum ^ bytes[i]) * 16777619u;
    return sum;
}

static void run(uint32_t count, uint32_t commands, Random *order) {
    static Stream stream;
    for (uint32_t i = 0; i < commands; ++i) {
        Context *context = &contexts[random_of(order, count)];
        stream.count = 0;
        for (int more = 0; more < 8; ++more) {
            if (!random_of(&context->random, 4)) random_draw(&context->random, &stream);
            else random_command(&context->random, &stream);
        }
        struct drm_virtgpu_execbuffer submit = {.size = stream.count * 4, .command = (uintptr_t)stream.words, .fence_fd = -1};
        ask(context->file, DRM_IOCTL_VIRTGPU_EXECBUFFER, &submit, "EXECBUFFER");
    }
}

// What the textures hold, and what the driver is told of the GPU.
static void say(const char *when, uint32_t count) {
    static uint8_t caps[CAPS];
    struct drm_virtgpu_get_caps get = {.cap_set_id = 2, .cap_set_ver = 2, .addr = (uintptr_t)caps, .size = CAPS};
    ask(contexts[0].file, DRM_IOCTL_VIRTGPU_GET_CAPS, &get, "GET_CAPS");
    printf("%s caps %08x\n", when, digest(caps, CAPS));
    for (uint32_t c = 0; c < count; ++c) {
        printf("%s %u:", when, c);
        for (int i = 0; i < RANDOM_TEXTURES; ++i) {
            memset(contexts[c].bytes[i], 0xa5, BYTES);
            transfer(&contexts[c], i, 1);
            printf(" %08x", digest(contexts[c].bytes[i], BYTES));
        }
        printf("\n");
    }
}

int main(int argc, char **argv) {
    uint32_t seed = argc > 1 ? (uint32_t)atoi(argv[1]) : 1, count = argc > 2 ? (uint32_t)atoi(argv[2]) : 4;
    uint32_t commands = argc > 3 ? (uint32_t)atoi(argv[3]) : 60;
    if (!count || count > CONTEXTS_MAX) return 2;
    Random order = {.seed = seed * 7919u | 1};
    for (uint32_t c = 0; c < count; ++c) open_context(&contexts[c], seed * CONTEXTS_MAX + c);
    say("new", count);
    run(count, commands, &order);
    say("half", count);
    printf("HALF\n");
    fflush(stdout);
    if (getchar() == EOF) return 1;
    run(count, commands, &order);
    say("end", count);
    printf("DONE\n");
    return 0;
}
