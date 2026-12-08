// System calls on TCP and UDP sockets that wait and are woken (runtime/refactor/34-wasm.md, section
// 7: park and redo; refactor/06-hosts.md 6.1: the host's sockets). Prints the same lines natively
// and under the worker:
//   - recv woken by a send from another thread; cut by a signal without SA_RESTART (EINTR) and
//     with it (the call goes on and receives); SO_RCVTIMEO ends it on time although blocked signals
//     keep coming, and a signal ends it with EINTR even with SA_RESTART (Linux restarts no call
//     with a socket timeout); MSG_WAITALL gathers two sends;
//   - accept woken by a connect; cut by a signal, with and without SA_RESTART; SO_RCVTIMEO;
//   - a blocking send on a full socket, woken as a reader drains it, cut by a signal with and
//     without SA_RESTART, ended by SO_SNDTIMEO; and a large transfer drained slowly arrives whole;
//   - a blocking connect that waits for room in a full listen queue: ended by SO_SNDTIMEO
//     (EINPROGRESS), cut by a signal without SA_RESTART (EINTR), and with SA_RESTART going on until
//     the listener makes room;
//   - UDP recvfrom woken by a datagram, cut by a signal with and without SA_RESTART, and SO_RCVTIMEO.
// Every address is the loopback; ports are the kernel's choice.
#define _GNU_SOURCE
#include <errno.h>
#include <netinet/in.h>
#include <netinet/tcp.h>
#include <pthread.h>
#include <signal.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/socket.h>
#include <time.h>
#include <unistd.h>

static void pause_ms(long ms) {
    struct timespec t = {ms / 1000, (ms % 1000) * 1000000L};
    while (nanosleep(&t, &t) && errno == EINTR) {}
}

static void handler(int sig) { (void)sig; }

static void catch_alarm(int restart) {
    struct sigaction sa;
    memset(&sa, 0, sizeof(sa));
    sa.sa_handler = handler;
    sa.sa_flags = restart ? SA_RESTART : 0;
    sigaction(SIGALRM, &sa, NULL);
}

static long elapsed_ms(const struct timespec *since) {
    struct timespec now;
    clock_gettime(CLOCK_MONOTONIC, &now);
    return (now.tv_sec - since->tv_sec) * 1000 + (now.tv_nsec - since->tv_nsec) / 1000000;
}

// After `delay` ms: SIGALRM to `target` when `signal_first` (then `delay` ms more), then `length`
// bytes sent on `fd` (to `to` when it is set, for UDP).
typedef struct {
    int fd;
    long delay;
    size_t length;
    pthread_t target;
    int signal_first;
    const struct sockaddr_in *to;
} Later;

static void *later(void *arg) {
    Later *l = arg;
    pause_ms(l->delay);
    if (l->signal_first) {
        pthread_kill(l->target, SIGALRM);
        pause_ms(l->delay);
    }
    if (l->length) {
        char buffer[64];
        memset(buffer, 'x', sizeof(buffer));
        ssize_t n = l->to ? sendto(l->fd, buffer, l->length, 0, (const struct sockaddr *)l->to, sizeof(*l->to))
                          : send(l->fd, buffer, l->length, 0);
        if (n != (ssize_t)l->length) perror("later send");
    }
    return NULL;
}

static pthread_t start(Later *l) {
    pthread_t thread;
    pthread_create(&thread, NULL, later, l);
    return thread;
}

// Signals the thread blocks, every 20 ms until stopped: they must not stretch a timeout.
typedef struct {
    pthread_t target;
    _Atomic int stop;
} Kicker;

static void *kick(void *arg) {
    Kicker *k = arg;
    while (!k->stop) {
        pthread_kill(k->target, SIGUSR2);
        pause_ms(20);
    }
    return NULL;
}

static void set_timeout(int fd, int option, long ms) {
    struct timeval limit = {ms / 1000, (ms % 1000) * 1000};
    if (setsockopt(fd, SOL_SOCKET, option, &limit, sizeof(limit))) perror("setsockopt timeout");
}

static int listener_on(struct sockaddr_in *address, int backlog) {
    *address = (struct sockaddr_in){.sin_family = AF_INET, .sin_addr.s_addr = htonl(INADDR_LOOPBACK)};
    int fd = socket(AF_INET, SOCK_STREAM, 0);
    socklen_t size = sizeof(*address);
    if (bind(fd, (struct sockaddr *)address, size) || listen(fd, backlog) ||
        getsockname(fd, (struct sockaddr *)address, &size)) {
        perror("listener");
        exit(1);
    }
    return fd;
}

// A connected pair of TCP sockets on the loopback; with `buffers`, a send buffer of the first
// and a receive buffer of the second that small, set before the connection is made.
static void tcp_pair_sized(int pair[2], int buffers) {
    struct sockaddr_in address = {.sin_family = AF_INET, .sin_addr.s_addr = htonl(INADDR_LOOPBACK)};
    int listener = socket(AF_INET, SOCK_STREAM, 0);
    if (buffers) setsockopt(listener, SOL_SOCKET, SO_RCVBUF, &buffers, sizeof(buffers));
    socklen_t size = sizeof(address);
    if (bind(listener, (struct sockaddr *)&address, size) || listen(listener, 4) ||
        getsockname(listener, (struct sockaddr *)&address, &size)) {
        perror("listener");
        exit(1);
    }
    pair[0] = socket(AF_INET, SOCK_STREAM, 0);
    if (buffers) setsockopt(pair[0], SOL_SOCKET, SO_SNDBUF, &buffers, sizeof(buffers));
    if (connect(pair[0], (struct sockaddr *)&address, sizeof(address))) {
        perror("connect");
        exit(1);
    }
    pair[1] = accept(listener, NULL, NULL);
    if (pair[1] < 0) {
        perror("accept");
        exit(1);
    }
    close(listener);
}

static void tcp_pair(int pair[2]) { tcp_pair_sized(pair, 0); }

static const char *outcome(ssize_t n, int error) {
    static char text[64];
    if (n >= 0) snprintf(text, sizeof(text), "%zd", n);
    else snprintf(text, sizeof(text), "%s", strerror(error));
    return text;
}

// Blocks SIGUSR2 (handled) while `body` runs with a kicker sending it, and reports whether the
// call took its timeout of `ms`.
typedef ssize_t (*Timed)(void *context);

static void timed(const char *what, long ms, Timed body, void *context) {
    struct sigaction quiet = {.sa_handler = handler};
    sigaction(SIGUSR2, &quiet, NULL);
    sigset_t usr2, old;
    sigemptyset(&usr2);
    sigaddset(&usr2, SIGUSR2);
    pthread_sigmask(SIG_BLOCK, &usr2, &old);
    Kicker k = {.target = pthread_self()};
    pthread_t thread;
    pthread_create(&thread, NULL, kick, &k);
    struct timespec began;
    clock_gettime(CLOCK_MONOTONIC, &began);
    ssize_t n = body(context);
    int error = n < 0 ? errno : 0;
    long took = elapsed_ms(&began);
    k.stop = 1;
    pthread_join(thread, NULL);
    pthread_sigmask(SIG_SETMASK, &old, NULL);
    printf("%s: %s, %s\n", what, outcome(n, error), took >= ms && took < ms + 900 ? "on time" : "not on time");
}

static ssize_t timed_recv(void *context) {
    char got[16];
    return recv(*(int *)context, got, sizeof(got), 0);
}

static ssize_t timed_accept(void *context) { return accept(*(int *)context, NULL, NULL); }

static ssize_t timed_send(void *context) { return send(*(int *)context, "z", 1, 0); }

// ---- TCP receive ----

static void tcp_receive(void) {
    int pair[2];
    tcp_pair(pair);
    char got[64];

    Later l = {.fd = pair[1], .delay = 50, .length = 3};
    pthread_t thread = start(&l);
    ssize_t n = recv(pair[0], got, sizeof(got), 0);
    pthread_join(thread, NULL);
    printf("tcp recv woken: %zd\n", n);

    l = (Later){.fd = pair[1], .delay = 50, .length = 5};
    thread = start(&l);
    n = read(pair[0], got, sizeof(got));
    pthread_join(thread, NULL);
    printf("tcp read woken: %zd\n", n);

    for (int restart = 0; restart < 2; ++restart) {
        catch_alarm(restart);
        Later cut = {.fd = pair[1], .delay = 50, .length = 2, .target = pthread_self(), .signal_first = 1};
        thread = start(&cut);
        n = recv(pair[0], got, sizeof(got), 0);
        int error = n < 0 ? errno : 0;
        pthread_join(thread, NULL);
        if (n < 0) n = recv(pair[0], got, sizeof(got), 0);
        printf("tcp recv with a signal, %s: %s, then %zd\n", restart ? "SA_RESTART" : "no restart",
               error ? strerror(error) : "received", n);
    }

    set_timeout(pair[0], SO_RCVTIMEO, 100);
    timed("tcp recv SO_RCVTIMEO", 100, timed_recv, &pair[0]);

    // With a timeout, a signal ends the call whatever SA_RESTART says.
    catch_alarm(1);
    set_timeout(pair[0], SO_RCVTIMEO, 2000);
    Later cut = {.fd = pair[1], .delay = 50, .length = 1, .target = pthread_self(), .signal_first = 1};
    thread = start(&cut);
    ssize_t cut_short = recv(pair[0], got, sizeof(got), 0);
    int error = cut_short < 0 ? errno : 0;
    pthread_join(thread, NULL);
    n = cut_short < 0 ? recv(pair[0], got, sizeof(got), 0) : 0;
    printf("tcp recv with SO_RCVTIMEO and a signal, SA_RESTART: %s, then %zd\n", outcome(cut_short, error), n);
    set_timeout(pair[0], SO_RCVTIMEO, 0);

    // MSG_WAITALL gathers two sends, the second later.
    send(pair[1], "abcd", 4, 0);
    l = (Later){.fd = pair[1], .delay = 50, .length = 4};
    thread = start(&l);
    n = recv(pair[0], got, 8, MSG_WAITALL);
    pthread_join(thread, NULL);
    printf("tcp MSG_WAITALL: %zd %.4s\n", n, got);

    // The peer's close ends a waiting receive with 0.
    l = (Later){.fd = -1, .delay = 50};
    thread = start(&l);
    pause_ms(10);
    shutdown(pair[1], SHUT_WR);
    n = recv(pair[0], got, sizeof(got), 0);
    pthread_join(thread, NULL);
    printf("tcp recv after the peer's shutdown: %zd\n", n);
    close(pair[0]);
    close(pair[1]);
}

// ---- TCP accept ----

typedef struct {
    struct sockaddr_in address;
    long delay;
    int fd;
} Dial;

// Connects after `delay` ms; the connection stays open until the caller closes it (`fd`).
static void *dial_later(void *arg) {
    Dial *d = arg;
    pause_ms(d->delay);
    d->fd = socket(AF_INET, SOCK_STREAM, 0);
    return (void *)(intptr_t)connect(d->fd, (struct sockaddr *)&d->address, sizeof(d->address));
}

static void tcp_accept(void) {
    Dial d = {.delay = 50};
    int listener = listener_on(&d.address, 4);
    pthread_t thread;
    pthread_create(&thread, NULL, dial_later, &d);
    int accepted = accept(listener, NULL, NULL);
    void *connected;
    pthread_join(thread, &connected);
    printf("tcp accept woken: %d, connect %d\n", accepted >= 0, (int)(intptr_t)connected);
    if (accepted >= 0) close(accepted);
    close(d.fd);

    for (int restart = 0; restart < 2; ++restart) {
        catch_alarm(restart);
        Later cut = {.delay = 50, .target = pthread_self(), .signal_first = 1};
        pthread_t signaller = start(&cut);
        d.delay = 100;
        pthread_create(&thread, NULL, dial_later, &d);
        accepted = accept(listener, NULL, NULL);
        int error = accepted < 0 ? errno : 0;
        pthread_join(signaller, NULL);
        pthread_join(thread, &connected);
        if (accepted < 0) accepted = accept(listener, NULL, NULL);
        printf("tcp accept with a signal, %s: %s, then %d\n", restart ? "SA_RESTART" : "no restart",
               error ? strerror(error) : "accepted", accepted >= 0);
        if (accepted >= 0) close(accepted);
        close(d.fd);
    }

    set_timeout(listener, SO_RCVTIMEO, 100);
    timed("tcp accept SO_RCVTIMEO", 100, timed_accept, &listener);
    close(listener);
}

// ---- TCP send ----

// Fills the send side of `fd` until a nonblocking send would wait, also a while later: the peer's
// kernel may still make room for what was queued at first.
static size_t fill(int fd) {
    static char chunk[65536];
    size_t total = 0;
    for (int quiet = 0; quiet < 5;) {
        ssize_t n = send(fd, chunk, sizeof(chunk), MSG_DONTWAIT);
        if (n > 0) {
            total += (size_t)n;
            quiet = 0;
            continue;
        }
        ++quiet;
        pause_ms(50);
    }
    return total;
}

// Reads everything there is on `fd` and a little later all that came meanwhile: `delay` ms first.
typedef struct {
    int fd;
    long delay;
    size_t want; // stop after this many bytes; 0: until nothing comes for 200 ms
    size_t got;
    unsigned sum;
} Drain;

static void *drain(void *arg) {
    Drain *d = arg;
    static char buffer[65536];
    pause_ms(d->delay);
    while (!d->want || d->got < d->want) {
        size_t room = sizeof(buffer);
        if (d->want && d->want - d->got < room) room = d->want - d->got;
        ssize_t n = recv(d->fd, buffer, room, d->want ? 0 : MSG_DONTWAIT);
        if (n < 0 && errno == EAGAIN) {
            struct timespec t = {0, 200000000};
            nanosleep(&t, NULL);
            n = recv(d->fd, buffer, room, MSG_DONTWAIT);
            if (n < 0) break;
        }
        if (n <= 0) break;
        for (ssize_t i = 0; i < n; ++i) d->sum = d->sum * 31 + (unsigned char)buffer[i];
        d->got += (size_t)n;
        if (d->want) pause_ms(1);
    }
    return NULL;
}

static unsigned pattern_sum(const unsigned char *bytes, size_t length) {
    unsigned sum = 0;
    for (size_t i = 0; i < length; ++i) sum = sum * 31 + bytes[i];
    return sum;
}

static void tcp_send(void) {
    int pair[2];
    tcp_pair_sized(pair, 16384);

    // A full socket: the send waits until a reader makes room.
    fill(pair[0]);
    Drain d = {.fd = pair[1], .delay = 50};
    pthread_t thread;
    pthread_create(&thread, NULL, drain, &d);
    ssize_t n = send(pair[0], "z", 1, 0);
    pthread_join(thread, NULL);
    printf("tcp send on a full socket woken: %zd\n", n);

    for (int restart = 0; restart < 2; ++restart) {
        catch_alarm(restart);
        fill(pair[0]);
        Later cut = {.delay = 50, .target = pthread_self(), .signal_first = 1};
        pthread_t signaller = start(&cut);
        d = (Drain){.fd = pair[1], .delay = 150};
        pthread_create(&thread, NULL, drain, &d);
        n = send(pair[0], "z", 1, 0);
        int error = n < 0 ? errno : 0;
        pthread_join(signaller, NULL);
        pthread_join(thread, NULL);
        printf("tcp send with a signal, %s: %s\n", restart ? "SA_RESTART" : "no restart",
               error ? strerror(error) : "sent");
    }

    fill(pair[0]);
    set_timeout(pair[0], SO_SNDTIMEO, 100);
    timed("tcp send SO_SNDTIMEO", 100, timed_send, &pair[0]);
    set_timeout(pair[0], SO_SNDTIMEO, 0);
    d = (Drain){.fd = pair[1], .delay = 0};
    drain(&d);

    // Four MiB in blocking sends, drained slowly: all of it, in order.
    size_t big = 4 << 20;
    unsigned char *bytes = malloc(big);
    for (size_t i = 0; i < big; ++i) bytes[i] = (unsigned char)(i * 7 + i / 4096);
    d = (Drain){.fd = pair[1], .delay = 20, .want = big};
    pthread_create(&thread, NULL, drain, &d);
    size_t sent = 0;
    while (sent < big) {
        n = send(pair[0], bytes + sent, big - sent, 0);
        if (n <= 0) break;
        sent += (size_t)n;
    }
    pthread_join(thread, NULL);
    printf("tcp blocking sends of 4 MiB: sent %zu, received %zu, %s\n", sent, d.got,
           d.sum == pattern_sum(bytes, big) ? "intact" : "corrupt");
    free(bytes);
    close(pair[0]);
    close(pair[1]);
}

// ---- TCP connect ----

static void *accept_later(void *arg) {
    pause_ms(150);
    return (void *)(intptr_t)accept(*(int *)arg, NULL, NULL);
}

static void tcp_connect(void) {
    // A listener whose queue holds one connection: the next connect waits for room (its SYN is
    // dropped and sent again a second later).
    struct sockaddr_in address;
    int listener = listener_on(&address, 0);
    int first = socket(AF_INET, SOCK_STREAM, 0);
    if (connect(first, (struct sockaddr *)&address, sizeof(address))) perror("first connect");
    pause_ms(20);

    int client = socket(AF_INET, SOCK_STREAM, 0);
    set_timeout(client, SO_SNDTIMEO, 200);
    struct timespec began;
    clock_gettime(CLOCK_MONOTONIC, &began);
    int result = connect(client, (struct sockaddr *)&address, sizeof(address));
    int error = result ? errno : 0;
    long took = elapsed_ms(&began);
    printf("tcp connect SO_SNDTIMEO: %s, %s\n", outcome(result, error),
           took >= 200 && took < 1000 ? "on time" : "not on time");
    close(client);

    catch_alarm(0);
    client = socket(AF_INET, SOCK_STREAM, 0);
    Later cut = {.delay = 50, .target = pthread_self(), .signal_first = 1};
    pthread_t signaller = start(&cut);
    result = connect(client, (struct sockaddr *)&address, sizeof(address));
    error = result ? errno : 0;
    pthread_join(signaller, NULL);
    printf("tcp connect with a signal, no restart: %s\n", outcome(result, error));
    close(client);

    // SA_RESTART: the connect goes on, and is made once the listener has taken its first
    // connection, after the signal, and so made room.
    catch_alarm(1);
    client = socket(AF_INET, SOCK_STREAM, 0);
    cut = (Later){.delay = 50, .target = pthread_self(), .signal_first = 1};
    signaller = start(&cut);
    pthread_t taker;
    pthread_create(&taker, NULL, accept_later, &listener);
    result = connect(client, (struct sockaddr *)&address, sizeof(address));
    error = result ? errno : 0;
    pthread_join(signaller, NULL);
    void *taken;
    pthread_join(taker, &taken);
    printf("tcp connect with a signal, SA_RESTART: %s, listener took %d\n", outcome(result, error),
           (int)(intptr_t)taken >= 0);
    if ((intptr_t)taken >= 0) close((int)(intptr_t)taken);
    close(client);
    close(first);
    close(listener);
}

// ---- UDP ----

static void udp(void) {
    struct sockaddr_in address = {.sin_family = AF_INET, .sin_addr.s_addr = htonl(INADDR_LOOPBACK)};
    int receiver = socket(AF_INET, SOCK_DGRAM, 0), sender = socket(AF_INET, SOCK_DGRAM, 0);
    socklen_t size = sizeof(address);
    if (bind(receiver, (struct sockaddr *)&address, size) || getsockname(receiver, (struct sockaddr *)&address, &size)) {
        perror("udp bind");
        exit(1);
    }
    char got[64];
    Later l = {.fd = sender, .delay = 50, .length = 7, .to = &address};
    pthread_t thread = start(&l);
    ssize_t n = recvfrom(receiver, got, sizeof(got), 0, NULL, NULL);
    pthread_join(thread, NULL);
    printf("udp recvfrom woken: %zd\n", n);

    for (int restart = 0; restart < 2; ++restart) {
        catch_alarm(restart);
        Later cut = {.fd = sender, .delay = 50, .length = 3, .target = pthread_self(), .signal_first = 1,
                     .to = &address};
        thread = start(&cut);
        n = recv(receiver, got, sizeof(got), 0);
        int error = n < 0 ? errno : 0;
        pthread_join(thread, NULL);
        if (n < 0) n = recv(receiver, got, sizeof(got), 0);
        printf("udp recv with a signal, %s: %s, then %zd\n", restart ? "SA_RESTART" : "no restart",
               error ? strerror(error) : "received", n);
    }

    set_timeout(receiver, SO_RCVTIMEO, 100);
    timed("udp recv SO_RCVTIMEO", 100, timed_recv, &receiver);
    close(receiver);
    close(sender);
}

int main(void) {
    setvbuf(stdout, NULL, _IONBF, 0);
    tcp_receive();
    tcp_accept();
    tcp_send();
    tcp_connect();
    udp();
    return 0;
}
