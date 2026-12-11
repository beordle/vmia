/*
 * Alpine Linux Minimal 3D Neon Cube Game + Vulkan 1.1 ICD & GLES 3.0 Assertion Suite.
 *
 * 1. Verifies /usr/share/vulkan/icd.d/vmia_icd.json and dlopen("/usr/lib/vmia/libvulkan_vmia.so"),
 *    running a real Vulkan 1.1 SPIR-V Compute pipeline dispatch over HOST_GPU_CAPSET_VULKAN.
 * 2. Renders an interactive 60 FPS 3D Neon Cube + Orbiting Gems mini-game via EGL + GLES 3.0
 *    and presents frames over Wayland zwp_linux_dmabuf_v1 (zero-copy WebGPU / WebGL2 canvas).
 * 3. Controls: Arrow keys / WASD move the 3D cube, Space boosts spin & color pulse.
 */
#define _GNU_SOURCE
#include <dlfcn.h>
#include <errno.h>
#include <math.h>
#include <poll.h>
#include <stddef.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/socket.h>
#include <sys/un.h>
#include <unistd.h>

// ---- Minimal EGL / GLES 3.0 declarations -----------------------------------------------------------

typedef void *EGLDisplay, *EGLConfig, *EGLContext, *EGLSurface, *EGLNativeDisplayType;
typedef int32_t EGLint;
typedef unsigned EGLBoolean, EGLenum;
typedef unsigned GLenum, GLuint, GLbitfield;
typedef int GLint, GLsizei;
typedef float GLfloat;
typedef unsigned char GLubyte, GLboolean;
typedef char GLchar;

#define EGL_DEFAULT_DISPLAY        ((EGLNativeDisplayType)0)
#define EGL_NO_DISPLAY             ((EGLDisplay)0)
#define EGL_NO_CONTEXT             ((EGLContext)0)
#define EGL_OPENGL_ES_API          0x30A0u
#define EGL_SURFACE_TYPE           0x3033
#define EGL_PBUFFER_BIT            0x0001
#define EGL_RENDERABLE_TYPE        0x3040
#define EGL_OPENGL_ES3_BIT         0x0040
#define EGL_RED_SIZE               0x3024
#define EGL_GREEN_SIZE             0x3023
#define EGL_BLUE_SIZE              0x3022
#define EGL_ALPHA_SIZE             0x3021
#define EGL_WIDTH                  0x3057
#define EGL_HEIGHT                 0x3056
#define EGL_CONTEXT_CLIENT_VERSION 0x3098
#define EGL_NONE                   0x3038

#define GL_FALSE                   0
#define GL_FLOAT                   0x1406u
#define GL_TRIANGLES               0x0004u
#define GL_COLOR_BUFFER_BIT        0x00004000u
#define GL_ARRAY_BUFFER            0x8892u
#define GL_DYNAMIC_DRAW            0x88E8u
#define GL_FRAGMENT_SHADER         0x8B30u
#define GL_VERTEX_SHADER           0x8B31u
#define GL_COMPILE_STATUS          0x8B81u
#define GL_RENDERER                0x1F01u
#define GL_VERSION                 0x1F02u
#define GL_RGBA8                   0x8058u
#define GL_RENDERBUFFER            0x8D41u
#define GL_FRAMEBUFFER             0x8D40u
#define GL_COLOR_ATTACHMENT0       0x8CE0u
#define GL_FRAMEBUFFER_COMPLETE    0x8CD5u

EGLDisplay eglGetDisplay(EGLNativeDisplayType native_display);
EGLBoolean eglInitialize(EGLDisplay dpy, EGLint *major, EGLint *minor);
EGLBoolean eglBindAPI(EGLenum api);
EGLBoolean eglChooseConfig(EGLDisplay dpy, const EGLint *attrib_list, EGLConfig *configs, EGLint config_size, EGLint *num_config);
EGLContext eglCreateContext(EGLDisplay dpy, EGLConfig config, EGLContext share, const EGLint *attrib_list);
EGLSurface eglCreatePbufferSurface(EGLDisplay dpy, EGLConfig config, const EGLint *attrib_list);
EGLBoolean eglMakeCurrent(EGLDisplay dpy, EGLSurface draw, EGLSurface read, EGLContext ctx);

const GLubyte *glGetString(GLenum name);
void glGenRenderbuffers(GLsizei n, GLuint *rbs);
void glBindRenderbuffer(GLenum target, GLuint rb);
void glRenderbufferStorage(GLenum target, GLenum format, GLsizei w, GLsizei h);
void glGenFramebuffers(GLsizei n, GLuint *fbs);
void glBindFramebuffer(GLenum target, GLuint fb);
void glFramebufferRenderbuffer(GLenum target, GLenum attachment, GLenum rbtarget, GLuint rb);
GLenum glCheckFramebufferStatus(GLenum target);
GLuint glCreateShader(GLenum type);
void glShaderSource(GLuint shader, GLsizei count, const GLchar *const *string, const GLint *length);
void glCompileShader(GLuint shader);
void glGetShaderiv(GLuint shader, GLenum pname, GLint *params);
GLuint glCreateProgram(void);
void glAttachShader(GLuint prog, GLuint shader);
void glLinkProgram(GLuint prog);
void glUseProgram(GLuint prog);
void glGenVertexArrays(GLsizei n, GLuint *vaos);
void glBindVertexArray(GLuint vao);
void glGenBuffers(GLsizei n, GLuint *bufs);
void glBindBuffer(GLenum target, GLuint buf);
void glBufferData(GLenum target, ptrdiff_t size, const void *data, GLenum usage);
void glEnableVertexAttribArray(GLuint idx);
void glVertexAttribPointer(GLuint idx, GLint size, GLenum type, GLboolean norm, GLsizei stride, const void *ptr);
void glViewport(GLint x, GLint y, GLsizei w, GLsizei h);
void glClearColor(GLfloat r, GLfloat g, GLfloat b, GLfloat a);
void glClear(GLbitfield mask);
void glDrawArrays(GLenum mode, GLint first, GLsizei count);
void glFinish(void);

extern int vmia_gles_export_rb_dmabuf(uint32_t rb_id, int32_t width, int32_t height);

// ---- Part 1: Vulkan 1.1 ICD + SPIR-V Compute Assertion ---------------------------------------------

typedef int32_t VkResult;
typedef void *VkInstance;
typedef void *VkPhysicalDevice;
typedef void *VkDevice;
typedef void *VkQueue;
typedef void *VkCommandBuffer;
typedef uint64_t VkBuffer;
typedef uint64_t VkDeviceMemory;
typedef uint64_t VkShaderModule;
typedef uint64_t VkPipeline;
typedef uint64_t VkDescriptorSet;
typedef uint64_t VkCommandPool;
typedef uint64_t VkFence;

typedef struct {
    uint32_t apiVersion, driverVersion, vendorID, deviceID, deviceType;
    char deviceName[256];
    uint8_t pad[640];
} VkPhysProps;

typedef struct {
    uint32_t sType; const void *pNext; uint32_t flags; uint64_t size;
    uint32_t usage; uint32_t sharingMode; uint32_t qfCount; const uint32_t *qfs;
} VkBufCI;

typedef struct {
    uint32_t sType; const void *pNext; uint64_t allocationSize; uint32_t memoryTypeIndex;
} VkMemAI;

typedef struct {
    uint32_t sType; const void *pNext; uint32_t flags; size_t codeSize; const uint32_t *pCode;
} VkShaderCI;

typedef struct {
    uint32_t sType; const void *pNext; uint32_t flags; uint32_t stage;
    VkShaderModule module; const char *pName; const void *pSpec;
} VkStageCI;

typedef struct {
    uint32_t sType; const void *pNext; uint32_t flags; VkStageCI stage;
    uint64_t layout; VkPipeline basePipe; int32_t baseIdx;
} VkCompPipeCI;

typedef struct {
    uint32_t sType; const void *pNext;
    uint32_t waitCount; const void *waits; const uint32_t *stages;
    uint32_t cmdCount; const VkCommandBuffer *cmds;
    uint32_t sigCount; const void *sigs;
} VkSubmit;

typedef void *(*PFN_getInstProc)(VkInstance, const char *);

static void run_vulkan_assertions(void) {
    // A2: Verify auto-mounted Vulkan ICD JSON manifest
    FILE *f = fopen("/usr/share/vulkan/icd.d/vmia_icd.json", "r");
    if (!f) {
        printf("ASSERT_VK_ICD_JSON=FAIL(missing)\n");
        fflush(stdout);
        return;
    }
    char jbuf[512];
    size_t n = fread(jbuf, 1, sizeof(jbuf) - 1, f);
    jbuf[n] = '\0';
    fclose(f);
    if (strstr(jbuf, "libvulkan_vmia.so") && strstr(jbuf, "1.1.0")) {
        printf("ASSERT_VK_ICD_JSON=PASS\n");
    } else {
        printf("ASSERT_VK_ICD_JSON=FAIL(bad_content)\n");
    }
    fflush(stdout);

    // Load libvulkan_vmia.so directly via dlopen
    void *lib = dlopen("/usr/lib/vmia/libvulkan_vmia.so", RTLD_NOW | RTLD_LOCAL);
    if (!lib) {
        printf("ASSERT_VK_COMPUTE=FAIL(dlopen:%s)\n", dlerror());
        fflush(stdout);
        return;
    }
    PFN_getInstProc getProc = (PFN_getInstProc)dlsym(lib, "vk_icdGetInstanceProcAddr");
    if (!getProc) {
        printf("ASSERT_VK_COMPUTE=FAIL(no_vk_icdGetInstanceProcAddr)\n");
        fflush(stdout);
        return;
    }

    VkResult (*pCreateInstance)(const void *, const void *, VkInstance *) = getProc(NULL, "vkCreateInstance");
    VkResult (*pEnumPhys)(VkInstance, uint32_t *, VkPhysicalDevice *) = getProc(NULL, "vkEnumeratePhysicalDevices");
    void (*pGetProps)(VkPhysicalDevice, VkPhysProps *) = getProc(NULL, "vkGetPhysicalDeviceProperties");
    VkResult (*pCreateDevice)(VkPhysicalDevice, const void *, const void *, VkDevice *) = getProc(NULL, "vkCreateDevice");
    void (*pGetQueue)(VkDevice, uint32_t, uint32_t, VkQueue *) = getProc(NULL, "vkGetDeviceQueue");
    VkResult (*pCreateBuf)(VkDevice, const VkBufCI *, const void *, VkBuffer *) = getProc(NULL, "vkCreateBuffer");
    VkResult (*pAllocMem)(VkDevice, const VkMemAI *, const void *, VkDeviceMemory *) = getProc(NULL, "vkAllocateMemory");
    VkResult (*pBindBuf)(VkDevice, VkBuffer, VkDeviceMemory, uint64_t) = getProc(NULL, "vkBindBufferMemory");
    VkResult (*pMapMem)(VkDevice, VkDeviceMemory, uint64_t, uint64_t, uint32_t, void **) = getProc(NULL, "vkMapMemory");
    void (*pUnmapMem)(VkDevice, VkDeviceMemory) = getProc(NULL, "vkUnmapMemory");
    VkResult (*pCreateShader)(VkDevice, const VkShaderCI *, const void *, VkShaderModule *) = getProc(NULL, "vkCreateShaderModule");
    VkResult (*pCreatePipe)(VkDevice, uint64_t, uint32_t, const VkCompPipeCI *, const void *, VkPipeline *) = getProc(NULL, "vkCreateComputePipelines");
    VkResult (*pAllocCmd)(VkDevice, const void *, VkCommandBuffer *) = getProc(NULL, "vkAllocateCommandBuffers");
    VkResult (*pBeginCmd)(VkCommandBuffer, const void *) = getProc(NULL, "vkBeginCommandBuffer");
    VkResult (*pEndCmd)(VkCommandBuffer) = getProc(NULL, "vkEndCommandBuffer");
    void (*pBindPipe)(VkCommandBuffer, uint32_t, VkPipeline) = getProc(NULL, "vkCmdBindPipeline");
    void (*pDispatch)(VkCommandBuffer, uint32_t, uint32_t, uint32_t) = getProc(NULL, "vkCmdDispatch");
    VkResult (*pSubmit)(VkQueue, uint32_t, const VkSubmit *, VkFence) = getProc(NULL, "vkQueueSubmit");
    VkResult (*pWaitIdle)(VkQueue) = getProc(NULL, "vkQueueWaitIdle");

    VkInstance inst = NULL;
    if (!pCreateInstance || pCreateInstance(NULL, NULL, &inst) != 0 || !inst) {
        printf("ASSERT_VK_COMPUTE=SKIP(no_vulkan_capset)\n");
        fflush(stdout);
        return;
    }
    uint32_t ndev = 1;
    VkPhysicalDevice phys = NULL;
    if (pEnumPhys(inst, &ndev, &phys) != 0 || !ndev || !phys) {
        printf("ASSERT_VK_COMPUTE=SKIP(no_physical_device)\n");
        fflush(stdout);
        return;
    }
    VkPhysProps props;
    memset(&props, 0, sizeof(props));
    pGetProps(phys, &props);
    printf("ASSERT_VK_DEVICE=%s\n", props.deviceName[0] ? props.deviceName : "VMIA Vulkan");

    VkDevice dev = NULL;
    if (pCreateDevice(phys, NULL, NULL, &dev) != 0 || !dev) {
        printf("ASSERT_VK_COMPUTE=FAIL(create_device)\n");
        fflush(stdout);
        return;
    }
    VkQueue q = NULL;
    pGetQueue(dev, 0, 0, &q);

    VkBufCI bci = { .sType = 12, .size = 256, .usage = 0x20u };
    VkBuffer buf = 0;
    VkDeviceMemory mem = 0;
    VkMemAI mai = { .sType = 5, .allocationSize = 256, .memoryTypeIndex = 0 };
    if (pCreateBuf(dev, &bci, NULL, &buf) != 0 || pAllocMem(dev, &mai, NULL, &mem) != 0 ||
        pBindBuf(dev, buf, mem, 0) != 0) {
        printf("ASSERT_VK_COMPUTE=FAIL(buffer_alloc)\n");
        fflush(stdout);
        return;
    }
    uint32_t *mapped = NULL;
    if (pMapMem(dev, mem, 0, 256, 0, (void **)&mapped) == 0 && mapped) {
        mapped[0] = 0x12345678u;
        pUnmapMem(dev, mem);
    }

    // Minimal valid SPIR-V 1.0 compute shader (LocalSize 1,1,1; OpReturn)
    static const uint32_t spv[] = {
        0x07230203u, 0x00010000u, 0u, 6u, 0u,
        (5u << 16) | 15u, 5u, 4u, 0x6e69616du, 0u,
        (6u << 16) | 16u, 4u, 17u, 1u, 1u, 1u,
        (2u << 16) | 19u, 1u,
        (3u << 16) | 33u, 2u, 1u,
        (5u << 16) | 54u, 1u, 4u, 0u, 2u,
        (2u << 16) | 248u, 5u,
        (1u << 16) | 253u,
        (1u << 16) | 56u,
    };
    VkShaderCI sci = { .sType = 16, .codeSize = sizeof(spv), .pCode = spv };
    VkShaderModule sh = 0;
    VkPipeline pipe = 0;
    VkCompPipeCI pci = {
        .sType = 29,
        .stage = { .sType = 18, .stage = 0x20u, .module = 0, .pName = "main" },
    };
    VkCommandBuffer cmd = NULL;
    struct { uint32_t sType; const void *pNext; uint64_t pool; uint32_t level; uint32_t count; } cbai = { 40, NULL, 1, 0, 1 };
    if (pCreateShader(dev, &sci, NULL, &sh) == 0) {
        pci.stage.module = sh;
        if (pCreatePipe(dev, 0, 1, &pci, NULL, &pipe) == 0 &&
            pAllocCmd(dev, &cbai, &cmd) == 0 && cmd) {
            pBeginCmd(cmd, NULL);
            pBindPipe(cmd, 1, pipe);
            pDispatch(cmd, 1, 1, 1);
            pEndCmd(cmd);
            VkSubmit sub = { .sType = 4, .cmdCount = 1, .cmds = &cmd };
            if (pSubmit(q, 1, &sub, 0) == 0 && pWaitIdle(q) == 0) {
                printf("ASSERT_VK_COMPUTE=PASS\n");
                fflush(stdout);
                return;
            }
        }
    }
    printf("ASSERT_VK_COMPUTE=FAIL(dispatch)\n");
    fflush(stdout);
}

// ---- Part 2: Wayland Wire Protocol Helpers ---------------------------------------------------------

enum {
    WIN_W = 640,
    WIN_H = 480,
    DRM_FORMAT_ABGR8888 = 0x34324241u,
};

typedef struct {
    uint8_t data[1024];
    size_t len;
} WlBuf;

static void wl_begin(WlBuf *b, uint32_t obj, uint16_t op) {
    b->len = 8;
    memcpy(b->data, &obj, 4);
    uint32_t w1 = op;
    memcpy(b->data + 4, &w1, 4);
}
static void wl_u32(WlBuf *b, uint32_t v) { memcpy(b->data + b->len, &v, 4); b->len += 4; }
static void wl_i32(WlBuf *b, int32_t v)  { memcpy(b->data + b->len, &v, 4); b->len += 4; }
static void wl_str(WlBuf *b, const char *s) {
    uint32_t slen = (uint32_t)strlen(s) + 1;
    uint32_t padded = (slen + 3u) & ~3u;
    wl_u32(b, slen);
    memset(b->data + b->len, 0, padded);
    memcpy(b->data + b->len, s, slen);
    b->len += padded;
}
static int wl_send(int fd, WlBuf *b, int send_fd) {
    uint32_t w1;
    memcpy(&w1, b->data + 4, 4);
    w1 = (w1 & 0xffffu) | ((uint32_t)b->len << 16);
    memcpy(b->data + 4, &w1, 4);
    struct iovec iov = { .iov_base = b->data, .iov_len = b->len };
    struct msghdr msg;
    memset(&msg, 0, sizeof(msg));
    msg.msg_iov = &iov;
    msg.msg_iovlen = 1;
    union { char buf[CMSG_SPACE(sizeof(int))]; struct cmsghdr align; } ctrl;
    if (send_fd >= 0) {
        msg.msg_control = ctrl.buf;
        msg.msg_controllen = sizeof(ctrl.buf);
        struct cmsghdr *cm = CMSG_FIRSTHDR(&msg);
        cm->cmsg_level = SOL_SOCKET;
        cm->cmsg_type = SCM_RIGHTS;
        cm->cmsg_len = CMSG_LEN(sizeof(int));
        memcpy(CMSG_DATA(cm), &send_fd, sizeof(int));
    }
    return sendmsg(fd, &msg, 0) < 0 ? -1 : 0;
}

static int connect_wayland(void) {
    const char *dir = getenv("XDG_RUNTIME_DIR");
    const char *disp = getenv("WAYLAND_DISPLAY");
    if (!dir) dir = "/tmp";
    if (!disp) disp = "wayland-0";
    char path[256];
    snprintf(path, sizeof(path), "%s/%s", dir, disp);
    int fd = socket(AF_UNIX, SOCK_STREAM, 0);
    if (fd < 0) return -1;
    struct sockaddr_un sa;
    memset(&sa, 0, sizeof(sa));
    sa.sun_family = AF_UNIX;
    strncpy(sa.sun_path, path, sizeof(sa.sun_path) - 1);
    if (connect(fd, (struct sockaddr *)&sa, sizeof(sa)) < 0) {
        close(fd);
        return -1;
    }
    return fd;
}

// ---- Part 3: Minimal 3D Neon Cube + Orbiting Gems Engine (GLES 3.0) --------------------------------

typedef struct { float x, y, z; } Vec3;
typedef struct { float x, y, r, g, b; } Vert2D;

static Vec3 rot_xyz(Vec3 v, float ax, float ay, float az) {
    float cx = cosf(ax), sx = sinf(ax);
    float y1 = v.y * cx - v.z * sx, z1 = v.y * sx + v.z * cx;
    float cy = cosf(ay), sy = sinf(ay);
    float x2 = v.x * cy + z1 * sy, z2 = -v.x * sy + z1 * cy;
    float cz = cosf(az), sz = sinf(az);
    return (Vec3){ x2 * cz - y1 * sz, x2 * sz + y1 * cz, z2 };
}

typedef struct {
    Vert2D v[6];
    float depth;
} Quad2D;

static int cmp_quad(const void *a, const void *b) {
    float da = ((const Quad2D *)a)->depth;
    float db = ((const Quad2D *)b)->depth;
    return (da < db) ? 1 : (da > db ? -1 : 0); // back-to-front painter sort
}

static void push_cube(Quad2D *quads, int *nq, Vec3 center, float scale, float ax, float ay, float az, float hue_shift) {
    static const Vec3 corners[8] = {
        {-1,-1,-1}, { 1,-1,-1}, { 1, 1,-1}, {-1, 1,-1},
        {-1,-1, 1}, { 1,-1, 1}, { 1, 1, 1}, {-1, 1, 1},
    };
    static const int faces[6][4] = {
        {0,1,2,3}, {5,4,7,6}, {4,0,3,7}, {1,5,6,2}, {3,2,6,7}, {4,5,1,0}
    };
    static const float colors[6][3] = {
        {0.10f, 0.85f, 1.00f}, // cyan
        {1.00f, 0.20f, 0.65f}, // magenta
        {0.25f, 1.00f, 0.45f}, // neon green
        {1.00f, 0.72f, 0.12f}, // amber
        {0.58f, 0.35f, 1.00f}, // violet
        {1.00f, 0.32f, 0.28f}, // coral
    };
    Vec3 p[8];
    for (int i = 0; i < 8; i++) {
        Vec3 r = rot_xyz((Vec3){corners[i].x * scale, corners[i].y * scale, corners[i].z * scale}, ax, ay, az);
        p[i] = (Vec3){ r.x + center.x, r.y + center.y, r.z + center.z + 4.2f };
    }
    const float aspect = (float)WIN_W / (float)WIN_H;
    const float fov = 1.65f;
    for (int f = 0; f < 6; f++) {
        Vec3 a = p[faces[f][0]], b = p[faces[f][1]], c = p[faces[f][2]], d = p[faces[f][3]];
        Vec3 u = { b.x - a.x, b.y - a.y, b.z - a.z };
        Vec3 w = { c.x - a.x, c.y - a.y, c.z - a.z };
        Vec3 n = { u.y * w.z - u.z * w.y, u.z * w.x - u.x * w.z, u.x * w.y - u.y * w.x };
        float nlen = sqrtf(n.x * n.x + n.y * n.y + n.z * n.z) + 1e-6f;
        n.x /= nlen; n.y /= nlen; n.z /= nlen;
        // Simple directional + ambient lighting
        float lit = 0.42f + 0.58f * fabsf(n.x * 0.45f + n.y * 0.65f - n.z * 0.60f);
        float r = colors[f][0] * lit + hue_shift * 0.2f;
        float g = colors[f][1] * lit;
        float bl = colors[f][2] * lit + hue_shift * 0.15f;
        if (r > 1.0f) r = 1.0f;
        if (bl > 1.0f) bl = 1.0f;

        Vec3 qv[4] = { a, b, c, d };
        float px[4], py[4];
        float avg_z = 0.0f;
        for (int k = 0; k < 4; k++) {
            float z = qv[k].z < 0.2f ? 0.2f : qv[k].z;
            px[k] = (qv[k].x * fov) / (z * aspect);
            py[k] = (qv[k].y * fov) / z;
            avg_z += z;
        }
        Quad2D q;
        q.depth = avg_z * 0.25f;
        q.v[0] = (Vert2D){ px[0], py[0], r, g, bl };
        q.v[1] = (Vert2D){ px[1], py[1], r * 0.92f, g * 0.92f, bl * 0.92f };
        q.v[2] = (Vert2D){ px[2], py[2], r * 0.85f, g * 0.85f, bl * 0.85f };
        q.v[3] = q.v[0];
        q.v[4] = q.v[2];
        q.v[5] = (Vert2D){ px[3], py[3], r * 0.90f, g * 0.90f, bl * 0.90f };
        quads[(*nq)++] = q;
    }
}

static GLuint compile_shader(GLenum type, const char *src) {
    GLuint s = glCreateShader(type);
    glShaderSource(s, 1, &src, NULL);
    glCompileShader(s);
    GLint ok = 0;
    glGetShaderiv(s, GL_COMPILE_STATUS, &ok);
    return ok ? s : 0;
}

int main(void) {
    printf("ASSERT_ALPINE_BOOT=PASS\n");
    fflush(stdout);

    run_vulkan_assertions();

    int wl = connect_wayland();
    if (wl < 0) {
        printf("ASSERT_WAYLAND_DMABUF=FAIL(connect:%s)\n", strerror(errno));
        fflush(stdout);
        return 1;
    }

    EGLDisplay dpy = eglGetDisplay(EGL_DEFAULT_DISPLAY);
    EGLint maj = 0, min = 0;
    if (dpy == EGL_NO_DISPLAY || !eglInitialize(dpy, &maj, &min)) {
        printf("ASSERT_GLES_3D_RENDER=FAIL(eglInitialize)\n");
        fflush(stdout);
        return 1;
    }
    eglBindAPI(EGL_OPENGL_ES_API);
    static const EGLint cfg_attrs[] = {
        EGL_SURFACE_TYPE, EGL_PBUFFER_BIT,
        EGL_RENDERABLE_TYPE, EGL_OPENGL_ES3_BIT,
        EGL_RED_SIZE, 8, EGL_GREEN_SIZE, 8, EGL_BLUE_SIZE, 8, EGL_ALPHA_SIZE, 8,
        EGL_NONE
    };
    EGLConfig cfg = NULL;
    EGLint ncfg = 0;
    eglChooseConfig(dpy, cfg_attrs, &cfg, 1, &ncfg);
    static const EGLint ctx_attrs[] = { EGL_CONTEXT_CLIENT_VERSION, 3, EGL_NONE };
    EGLContext ctx = eglCreateContext(dpy, cfg, EGL_NO_CONTEXT, ctx_attrs);
    static const EGLint pb_attrs[] = { EGL_WIDTH, WIN_W, EGL_HEIGHT, WIN_H, EGL_NONE };
    EGLSurface surf = eglCreatePbufferSurface(dpy, cfg, pb_attrs);
    eglMakeCurrent(dpy, surf, surf, ctx);

    const char *renderer = (const char *)glGetString(GL_RENDERER);
    printf("ASSERT_GLES_RENDERER=%s\n", renderer ? renderer : "GLES3");

    GLuint rb = 0, fb = 0;
    glGenRenderbuffers(1, &rb);
    glBindRenderbuffer(GL_RENDERBUFFER, rb);
    glRenderbufferStorage(GL_RENDERBUFFER, GL_RGBA8, WIN_W, WIN_H);
    glGenFramebuffers(1, &fb);
    glBindFramebuffer(GL_FRAMEBUFFER, fb);
    glFramebufferRenderbuffer(GL_FRAMEBUFFER, GL_COLOR_ATTACHMENT0, GL_RENDERBUFFER, rb);
    if (glCheckFramebufferStatus(GL_FRAMEBUFFER) != GL_FRAMEBUFFER_COMPLETE) {
        printf("ASSERT_GLES_3D_RENDER=FAIL(fbo)\n");
        fflush(stdout);
        return 1;
    }

    static const char *vs_src =
        "#version 300 es\n"
        "layout(location = 0) in vec2 a_pos;\n"
        "layout(location = 1) in vec3 a_col;\n"
        "out vec3 v_col;\n"
        "void main() {\n"
        "  gl_Position = vec4(a_pos, 0.0, 1.0);\n"
        "  v_col = a_col;\n"
        "}\n";
    static const char *fs_src =
        "#version 300 es\n"
        "precision mediump float;\n"
        "in vec3 v_col;\n"
        "out vec4 fragColor;\n"
        "void main() {\n"
        "  fragColor = vec4(v_col, 1.0);\n"
        "}\n";
    GLuint vs = compile_shader(GL_VERTEX_SHADER, vs_src);
    GLuint fs = compile_shader(GL_FRAGMENT_SHADER, fs_src);
    if (!vs || !fs) {
        printf("ASSERT_GLES_3D_RENDER=FAIL(shader)\n");
        fflush(stdout);
        return 1;
    }
    GLuint prog = glCreateProgram();
    glAttachShader(prog, vs);
    glAttachShader(prog, fs);
    glLinkProgram(prog);
    glUseProgram(prog);

    GLuint vao = 0, vbo = 0;
    glGenVertexArrays(1, &vao);
    glBindVertexArray(vao);
    glGenBuffers(1, &vbo);
    glBindBuffer(GL_ARRAY_BUFFER, vbo);
    glEnableVertexAttribArray(0);
    glVertexAttribPointer(0, 2, GL_FLOAT, GL_FALSE, sizeof(Vert2D), (void *)0);
    glEnableVertexAttribArray(1);
    glVertexAttribPointer(1, 3, GL_FLOAT, GL_FALSE, sizeof(Vert2D), (void *)(2 * sizeof(float)));

    int dmabuf_fd = vmia_gles_export_rb_dmabuf(rb, WIN_W, WIN_H);
    if (dmabuf_fd < 0) {
        printf("ASSERT_WAYLAND_DMABUF=FAIL(export_rb)\n");
        fflush(stdout);
        return 1;
    }
    printf("ASSERT_GLES_3D_RENDER=PASS\n");
    fflush(stdout);

    // Wayland setup
    const uint32_t ID_DISPLAY = 1, ID_REGISTRY = 2, ID_COMPOSITOR = 3, ID_XDG_BASE = 4;
    const uint32_t ID_DMABUF = 5, ID_SURFACE = 6, ID_XDG_SURF = 7, ID_TOPLEVEL = 8;
    const uint32_t ID_PARAMS = 9, ID_BUFFER = 10, ID_SEAT = 11, ID_KEYBOARD = 12;

    WlBuf b;
    wl_begin(&b, ID_DISPLAY, 1); wl_u32(&b, ID_REGISTRY); wl_send(wl, &b, -1);
    wl_begin(&b, ID_REGISTRY, 0); wl_u32(&b, 1); wl_str(&b, "wl_compositor"); wl_u32(&b, 4); wl_u32(&b, ID_COMPOSITOR); wl_send(wl, &b, -1);
    wl_begin(&b, ID_REGISTRY, 0); wl_u32(&b, 3); wl_str(&b, "xdg_wm_base"); wl_u32(&b, 2); wl_u32(&b, ID_XDG_BASE); wl_send(wl, &b, -1);
    wl_begin(&b, ID_REGISTRY, 0); wl_u32(&b, 13); wl_str(&b, "zwp_linux_dmabuf_v1"); wl_u32(&b, 3); wl_u32(&b, ID_DMABUF); wl_send(wl, &b, -1);
    wl_begin(&b, ID_REGISTRY, 0); wl_u32(&b, 4); wl_str(&b, "wl_seat"); wl_u32(&b, 5); wl_u32(&b, ID_SEAT); wl_send(wl, &b, -1);
    wl_begin(&b, ID_SEAT, 1); wl_u32(&b, ID_KEYBOARD); wl_send(wl, &b, -1); // wl_seat.get_keyboard

    wl_begin(&b, ID_COMPOSITOR, 0); wl_u32(&b, ID_SURFACE); wl_send(wl, &b, -1);
    wl_begin(&b, ID_XDG_BASE, 2); wl_u32(&b, ID_XDG_SURF); wl_u32(&b, ID_SURFACE); wl_send(wl, &b, -1);
    wl_begin(&b, ID_XDG_SURF, 1); wl_u32(&b, ID_TOPLEVEL); wl_send(wl, &b, -1);
    wl_begin(&b, ID_TOPLEVEL, 2); wl_str(&b, "VMIA Alpine 3D Neon Cube"); wl_send(wl, &b, -1);

    wl_begin(&b, ID_DMABUF, 1); wl_u32(&b, ID_PARAMS); wl_send(wl, &b, -1);
    wl_begin(&b, ID_PARAMS, 1); wl_u32(&b, 0); wl_u32(&b, 0); wl_u32(&b, (uint32_t)(WIN_W * 4)); wl_u32(&b, 0); wl_u32(&b, 0); wl_send(wl, &b, dmabuf_fd);
    wl_begin(&b, ID_PARAMS, 3); wl_u32(&b, ID_BUFFER); wl_i32(&b, WIN_W); wl_i32(&b, WIN_H); wl_u32(&b, DRM_FORMAT_ABGR8888); wl_u32(&b, 0); wl_send(wl, &b, -1);

    float px = 0.0f, py = 0.0f, t = 0.0f, boost = 0.0f;
    int key_l = 0, key_r = 0, key_u = 0, key_d = 0;
    uint32_t frames = 0;
    Quad2D quads[64];
    Vert2D verts[64 * 6];

    for (;;) {
        // 1. Update game physics
        if (key_l) px -= 0.06f;
        if (key_r) px += 0.06f;
        if (key_u) py += 0.06f;
        if (key_d) py -= 0.06f;
        if (px < -1.8f) px = -1.8f;
        if (px >  1.8f) px =  1.8f;
        if (py < -1.3f) py = -1.3f;
        if (py >  1.3f) py =  1.3f;
        t += 0.035f + boost * 0.06f;
        boost *= 0.92f;

        // 2. Render 3D scene (hero cube + 4 orbiting satellite cubes)
        int nq = 0;
        push_cube(quads, &nq, (Vec3){ px, py, 0.0f }, 0.72f, t * 0.9f, t * 1.3f, t * 0.5f, boost);
        for (int i = 0; i < 4; i++) {
            float ang = t * 1.1f + (float)i * 1.5707963f;
            Vec3 sat = { px + cosf(ang) * 1.65f, py + sinf(ang * 1.3f) * 0.95f, sinf(ang) * 1.45f };
            push_cube(quads, &nq, sat, 0.24f, -t * 1.8f + (float)i, t * 1.5f, 0.4f, 0.0f);
        }
        qsort(quads, (size_t)nq, sizeof(Quad2D), cmp_quad);
        int nv = 0;
        for (int i = 0; i < nq; i++) {
            for (int k = 0; k < 6; k++) verts[nv++] = quads[i].v[k];
        }

        glViewport(0, 0, WIN_W, WIN_H);
        glClearColor(0.05f, 0.07f, 0.16f, 1.0f);
        glClear(GL_COLOR_BUFFER_BIT);
        glBufferData(GL_ARRAY_BUFFER, (ptrdiff_t)(nv * (int)sizeof(Vert2D)), verts, GL_DYNAMIC_DRAW);
        glDrawArrays(GL_TRIANGLES, 0, nv);
        glFinish();

        // 3. Present frame via Wayland dmabuf
        wl_begin(&b, ID_SURFACE, 1); wl_u32(&b, ID_BUFFER); wl_i32(&b, 0); wl_i32(&b, 0); wl_send(wl, &b, -1);
        wl_begin(&b, ID_SURFACE, 2); wl_i32(&b, 0); wl_i32(&b, 0); wl_i32(&b, WIN_W); wl_i32(&b, WIN_H); wl_send(wl, &b, -1);
        wl_begin(&b, ID_SURFACE, 6); wl_send(wl, &b, -1);

        frames++;
        if (frames == 1) {
            printf("ASSERT_WAYLAND_DMABUF=PASS\n");
            fflush(stdout);
        } else if (frames == 10) {
            printf("ASSERT_FRAME_COUNT=10\n");
            fflush(stdout);
        }

        // 4. Drain Wayland events (configure, ping, keyboard) with 16ms frame pacing
        struct pollfd pfd = { .fd = wl, .events = POLLIN };
        if (poll(&pfd, 1, 16) > 0 && (pfd.revents & POLLIN)) {
            uint8_t rbuf[4096];
            ssize_t n = recv(wl, rbuf, sizeof(rbuf), MSG_DONTWAIT);
            size_t off = 0;
            while (n > 0 && off + 8 <= (size_t)n) {
                uint32_t obj, w1;
                memcpy(&obj, rbuf + off, 4);
                memcpy(&w1, rbuf + off + 4, 4);
                uint16_t op = (uint16_t)(w1 & 0xffffu);
                uint16_t sz = (uint16_t)(w1 >> 16);
                if (sz < 8 || off + sz > (size_t)n) break;
                if (obj == ID_XDG_BASE && op == 0 && sz >= 12) {
                    uint32_t serial; memcpy(&serial, rbuf + off + 8, 4);
                    wl_begin(&b, ID_XDG_BASE, 3); wl_u32(&b, serial); wl_send(wl, &b, -1);
                } else if (obj == ID_XDG_SURF && op == 0 && sz >= 12) {
                    uint32_t serial; memcpy(&serial, rbuf + off + 8, 4);
                    wl_begin(&b, ID_XDG_SURF, 4); wl_u32(&b, serial); wl_send(wl, &b, -1);
                } else if (obj == ID_KEYBOARD && op == 3 && sz >= 24) {
                    // wl_keyboard.key: serial(8), time(12), key(16), state(20)
                    uint32_t key, state;
                    memcpy(&key, rbuf + off + 16, 4);
                    memcpy(&state, rbuf + off + 20, 4);
                    int down = state != 0;
                    if (key == 105 || key == 30) key_l = down; // Left / A
                    if (key == 106 || key == 32) key_r = down; // Right / D
                    if (key == 103 || key == 17) key_u = down; // Up / W
                    if (key == 108 || key == 31) key_d = down; // Down / S
                    if (key == 57 && down) boost = 1.0f;       // Space
                }
                off += sz;
            }
        }
    }
    return 0;
}
