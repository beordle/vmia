#include "session_internal.h"

#include <errno.h>
#include <signal.h>
#include <sys/mman.h>
#include <sys/stat.h>
#include <time.h>
#include <unistd.h>

static int write_header(int fd, const SessionHeader *h) {
    const unsigned char *bytes = (const unsigned char *)h;
    size_t done = 0;
    while (done < sizeof(*h)) {
        ssize_t n = pwrite(fd, bytes + done, sizeof(*h) - done, (off_t)done);
        if (n < 0 && errno == EINTR) continue;
        if (n <= 0) return n < 0 ? errno : EIO;
        done += (size_t)n;
    }
    return 0;
}

int darwin_session_control_create(int fd, DarwinSession **out) {
    if (ftruncate(fd, sizeof(DarwinSession))) return errno;
    DarwinSession *s = mmap(NULL, sizeof(*s), PROT_READ | PROT_WRITE, MAP_SHARED, fd, 0);
    if (s == MAP_FAILED) return errno;
    pthread_mutexattr_t ma;
    pthread_condattr_t ca;
    int error = pthread_mutexattr_init(&ma);
    if (error) { munmap(s, sizeof(*s)); return error; }
    error = pthread_condattr_init(&ca);
    if (error) { pthread_mutexattr_destroy(&ma); munmap(s, sizeof(*s)); return error; }
    error = pthread_mutexattr_setpshared(&ma, PTHREAD_PROCESS_SHARED);
    if (!error) error = pthread_condattr_setpshared(&ca, PTHREAD_PROCESS_SHARED);
    if (!error) error = pthread_mutex_init(&s->lock, &ma);
    if (!error) error = pthread_cond_init(&s->changed, &ca);
    pthread_mutexattr_destroy(&ma);
    pthread_condattr_destroy(&ca);
    if (error) munmap(s, sizeof(*s));
    else *out = s;
    return error;
}

int darwin_session_control_import(int fd, DarwinSession **out) {
    struct stat status;
    if (fstat(fd, &status)) return errno;
    if (!S_ISREG(status.st_mode) || status.st_size != sizeof(DarwinSession)) return EINVAL;
    DarwinSession *s = mmap(NULL, sizeof(*s), PROT_READ | PROT_WRITE, MAP_SHARED, fd, 0);
    if (s == MAP_FAILED) return errno;
    *out = s;
    return 0;
}

void darwin_session_control_freeze(DarwinSession *s) { atomic_store_explicit(&s->freeze_requested, 1, memory_order_release); }

int darwin_session_service(DarwinSession *s, int fd, const char *tmp, const char *path, int freeze) {
    // A worker can be inside fork or pwrite. Leave the broker available while it runs.
    if (pthread_mutex_trylock(&s->lock)) return 0;
    if ((freeze || atomic_load_explicit(&s->freeze_requested, memory_order_acquire)) &&
        s->saving && s->live[0] && !session_checkpoint_begin_freeze(&s->core)) {
        atomic_store_explicit(&s->freeze, 1, memory_order_release);
        s->phase_started = clock_gettime_nsec_np(CLOCK_UPTIME_RAW);
        for (unsigned i = 0; i < s->core.workers; ++i)
            if (s->hosts[i] > 0) kill(s->hosts[i], SIGUSR2);
        pthread_cond_broadcast(&s->changed);
    }
    int error = 0;
    if (s->core.phase == SESSION_RESTORING && !s->phase_started)
        s->phase_started = clock_gettime_nsec_np(CLOCK_UPTIME_RAW);
    if ((s->core.phase == SESSION_FREEZING || s->core.phase == SESSION_RESTORING) &&
        clock_gettime_nsec_np(CLOCK_UPTIME_RAW) - s->phase_started > UINT64_C(10000000000)) {
        session_checkpoint_abort(&s->core, -ETIMEDOUT);
        atomic_store(&s->freeze, 0);
        pthread_cond_broadcast(&s->changed);
        error = ETIMEDOUT;
    }
    if (s->core.phase == SESSION_CAPTURING && s->core.reports == s->core.workers) {
        SessionHeader *h = &s->header;
        h->workers = s->core.workers;
        h->size = s->cursor;
        error = -s->core.error;
        if (!error) error = write_header(fd, h);
        if (!error && (ftruncate(fd, (off_t)h->size) || fsync(fd) || link(tmp, path))) error = errno;
        if (!error) s->published = 1;
        session_checkpoint_finish(&s->core, -error);
        atomic_store(&s->freeze, 0);
        pthread_cond_broadcast(&s->changed);
    } else if (s->core.phase == SESSION_RESTORING && s->core.reports == s->core.threads) {
        error = -session_checkpoint_finish(&s->core, 0);
        pthread_cond_broadcast(&s->changed);
    }
    if (s->core.phase == SESSION_ABORTED && !error) error = -s->core.error;
    pthread_mutex_unlock(&s->lock);
    return error;
}

void darwin_session_kill(DarwinSession *s) {
    for (unsigned i = 1; i < DARWIN_SESSION_WORKERS; ++i)
        if (s->hosts[i] > 0) kill(s->hosts[i], SIGKILL);
}

int darwin_session_saved(DarwinSession *s) { return s->published; }
int darwin_session_committed(DarwinSession *s) { return s->core.phase == SESSION_COMMITTED; }

void darwin_session_control_destroy(DarwinSession *s) { munmap(s, sizeof(*s)); }
