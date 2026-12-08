// Minimal host network stub for ESP32-S3 Phase 1 MVP.
// Guest loopback (127.0.0.1) and AF_UNIX work inside core/; external sockets
// return -EAFNOSUPPORT until lwIP BSD socket wiring is added in Phase 3.

#include "core/net/host_net.h"
#include "core/linux_errno.h"

static int stub_open(unsigned family, unsigned type, KernelHostSocket *out) {
    (void)family; (void)type; (void)out;
    return -LINUX_EAFNOSUPPORT;
}
static int stub_configure(KernelHostSocket s) { (void)s; return -LINUX_ENOSYS; }
static void stub_close(KernelHostSocket s) { (void)s; }
static int stub_pair(KernelHostSocket out[2]) { (void)out; return -LINUX_ENOSYS; }
static int stub_bind(KernelHostSocket s, const KernelSockaddr *a, uint32_t n) { (void)s; (void)a; (void)n; return -LINUX_ENOSYS; }
static int stub_connect(KernelHostSocket s, const KernelSockaddr *a, uint32_t n) { (void)s; (void)a; (void)n; return -LINUX_ENOSYS; }
static int stub_disconnect(KernelHostSocket s) { (void)s; return -LINUX_ENOSYS; }
static int stub_listen(KernelHostSocket s, int b) { (void)s; (void)b; return -LINUX_ENOSYS; }
static int stub_accept(KernelHostSocket s, KernelSockaddr *p, uint32_t *n, KernelHostSocket *o) {
    (void)s; (void)p; (void)n; (void)o; return -LINUX_ENOSYS;
}
static int stub_name(KernelHostSocket s, int p, unsigned f, KernelSockaddr *o, uint32_t *n) {
    (void)s; (void)p; (void)f; (void)o; (void)n; return -LINUX_ENOSYS;
}
static int stub_shutdown(KernelHostSocket s, int h) { (void)s; (void)h; return -LINUX_ENOSYS; }
static int64_t stub_send(KernelHostSocket s, const void *d, size_t n, unsigned f, const KernelSockaddr *t, uint32_t tn) {
    (void)s; (void)d; (void)n; (void)f; (void)t; (void)tn; return -LINUX_ENOSYS;
}
static int64_t stub_recv(KernelHostSocket s, void *d, size_t n, unsigned f, KernelSockaddr *fr, uint32_t *fn, KernelTimespec *ts) {
    (void)s; (void)d; (void)n; (void)f; (void)fr; (void)fn; (void)ts; return -LINUX_ENOSYS;
}
static int stub_getopt(KernelHostSocket s, int l, int n, int *v) { (void)s; (void)l; (void)n; (void)v; return -LINUX_ENOPROTOOPT; }
static int stub_setopt(KernelHostSocket s, int l, int n, int v) { (void)s; (void)l; (void)n; (void)v; return -LINUX_ENOPROTOOPT; }
static int stub_apply(KernelHostSocket s, const KernelSockApply *a) { (void)s; (void)a; return 0; }
static int stub_take_error(KernelHostSocket s) { (void)s; return 0; }
static int stub_describe(KernelHostSocket s, unsigned *f, unsigned *t, KernelSocketLinger *l) {
    (void)s; (void)f; (void)t; (void)l; return -LINUX_ENOSYS;
}
static int64_t stub_poll(KernelHostSocket s, uint32_t r) { (void)s; (void)r; return 0; }
static void stub_wait(struct KernelHostWait *w, size_t c, struct KernelThreadBlocker *b, int64_t d) {
    (void)w; (void)c; (void)b; (void)d;
}
static int stub_rcvcap(KernelHostSocket s) { (void)s; return 0; }
static int stub_linger(KernelHostSocket s, KernelSocketLinger l) { (void)s; (void)l; return 0; }
static int stub_udprcv(KernelHostSocket s, int r, int *b) { (void)s; (void)r; (void)b; return 0; }
static int stub_ts(KernelHostSocket s, int e, int d) { (void)s; (void)e; (void)d; return -LINUX_ENOPROTOOPT; }

const KernelHostNet kernel_host_net = {
    .open = stub_open,
    .configure = stub_configure,
    .close = stub_close,
    .pair = stub_pair,
    .bind = stub_bind,
    .connect = stub_connect,
    .disconnect = stub_disconnect,
    .listen = stub_listen,
    .accept = stub_accept,
    .name = stub_name,
    .shutdown = stub_shutdown,
    .send = stub_send,
    .receive = stub_recv,
    .get_option = stub_getopt,
    .set_option = stub_setopt,
    .apply = stub_apply,
    .take_error = stub_take_error,
    .describe = stub_describe,
    .poll = stub_poll,
    .wait = stub_wait,
    .receive_capacity = stub_rcvcap,
    .set_linger = stub_linger,
    .set_udp_receive_buffer = stub_udprcv,
    .set_receive_timestamp = stub_ts,
};
