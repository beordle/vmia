#define _GNU_SOURCE
#include <errno.h>
#include <stddef.h>
#include <stdio.h>
#include <stdlib.h>
#include <sys/socket.h>
#include <sys/un.h>
#include <unistd.h>

static void require(int condition, const char *check) {
    if (!condition) {
        fprintf(stderr, "%s (errno %d)\n", check, errno);
        exit(1);
    }
}

static void check_credentials(int fd, const struct ucred *expected, const char *state) {
    struct ucred actual;
    socklen_t size = sizeof(actual);
    require(getsockopt(fd, SOL_SOCKET, SO_PEERCRED, &actual, &size) == 0 && size == sizeof(actual),
            "read complete SO_PEERCRED value");
    if (actual.pid != expected->pid || actual.uid != expected->uid || actual.gid != expected->gid) {
        fprintf(stderr, "%s: pid=%ld uid=%lu gid=%lu\n", state, (long)actual.pid,
                (unsigned long)actual.uid, (unsigned long)actual.gid);
        exit(1);
    }
}

static void check_type(int type, const struct ucred *self) {
    const struct ucred unset = {.pid = 0, .uid = (uid_t)-1, .gid = (gid_t)-1};
    int pair[2];
    require(socketpair(AF_UNIX, type, 0, pair) == 0, "create socketpair");
    check_credentials(pair[0], self, "socketpair first endpoint");
    check_credentials(pair[1], self, "socketpair second endpoint");
    close(pair[1]);
    check_credentials(pair[0], self, "socketpair after peer close");
    close(pair[0]);

    struct sockaddr_un address = {.sun_family = AF_UNIX};
    int length = snprintf(address.sun_path + 1, sizeof(address.sun_path) - 1,
                          "vmia-peercred-%ld-%d", (long)getpid(), type);
    require(length > 0 && (size_t)length < sizeof(address.sun_path) - 1, "encode abstract address");
    const struct sockaddr *name = (const struct sockaddr *)&address;
    socklen_t size = offsetof(struct sockaddr_un, sun_path) + 1 + length;
    int server = socket(AF_UNIX, type, 0), client = socket(AF_UNIX, type, 0);
    require(server >= 0 && client >= 0, "create named sockets");
    check_credentials(server, &unset, "new server socket");
    check_credentials(client, &unset, "new client socket");
    require(bind(server, name, size) == 0, "bind server socket");
    check_credentials(server, &unset, "bound server socket");
    if (type == SOCK_DGRAM) {
        require(connect(client, name, size) == 0, "connect datagram socket");
        check_credentials(client, &unset, "datagram named destination");
        check_credentials(server, &unset, "datagram server after connect");
    } else {
        require(listen(server, 1) == 0, "listen on server socket");
        check_credentials(server, self, "listener credentials");
        require(connect(client, name, size) == 0, "connect to listener");
        check_credentials(client, self, "connected client credentials");
        int accepted = accept(server, NULL, NULL);
        require(accepted >= 0, "accept connection");
        check_credentials(accepted, self, "accepted socket credentials");
        close(client);
        client = -1;
        check_credentials(accepted, self, "accepted socket after peer close");
        close(accepted);
    }
    if (client >= 0) close(client);
    close(server);
}

int main(void) {
    const struct ucred self = {.pid = getpid(), .uid = geteuid(), .gid = getegid()};
    check_type(SOCK_STREAM, &self);
    check_type(SOCK_SEQPACKET, &self);
    check_type(SOCK_DGRAM, &self);
    puts("AF_UNIX SO_PEERCRED reports unset and captured identities by endpoint state");
    return 0;
}
