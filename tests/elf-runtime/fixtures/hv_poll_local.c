// A connected loopback stream has an instance wait queue, even when the
// worker's stdin is readable. No host descriptor should wake an idle read.
#include <arpa/inet.h>
#include <assert.h>
#include <poll.h>
#include <sys/select.h>
#include <unistd.h>

int main(void) {
    int listener = socket(AF_INET, SOCK_STREAM, 0);
    int client = socket(AF_INET, SOCK_STREAM, 0);
    assert(listener >= 0 && client >= 0);
    struct sockaddr_in addr = {.sin_family = AF_INET, .sin_addr.s_addr = htonl(INADDR_LOOPBACK)};
    socklen_t len = sizeof(addr);
    assert(!bind(listener, (struct sockaddr *)&addr, len));
    assert(!listen(listener, 1));
    assert(!getsockname(listener, (struct sockaddr *)&addr, &len));
    assert(!connect(client, (struct sockaddr *)&addr, len));
    int peer = accept(listener, NULL, NULL);
    assert(peer >= 0 && peer < FD_SETSIZE);
    fd_set reads;
    FD_ZERO(&reads);
    FD_SET(peer, &reads);
    struct timespec delay = {.tv_nsec = 80000000};
    assert(pselect(peer + 1, &reads, NULL, NULL, &delay, NULL) == 0);
    assert(!FD_ISSET(peer, &reads));
    assert(write(client, "x", 1) == 1);
    struct pollfd p = {.fd = peer, .events = POLLIN};
    assert(poll(&p, 1, 1000) == 1 && (p.revents & POLLIN));
    char byte;
    assert(read(peer, &byte, 1) == 1 && byte == 'x');
    close(peer);
    close(client);
    close(listener);
    return 0;
}
