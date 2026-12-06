#define _GNU_SOURCE
#include <errno.h>
#include <stddef.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/socket.h>
#include <sys/un.h>
#include <unistd.h>

static void require(int condition, const char *check) {
    if (!condition) {
        fprintf(stderr, "%s failed (errno %d)\n", check, errno);
        exit(1);
    }
}

static int open_socket(int type) {
    int fd = socket(AF_UNIX, type | SOCK_NONBLOCK | SOCK_CLOEXEC, 0);
    require(fd >= 0, "open AF_UNIX socket");
    return fd;
}

static void check_listener(int client, int listener, const struct sockaddr *addr, socklen_t size, char byte) {
    require(connect(client, addr, size) == 0, "connect to listener of matching type");
    require(send(client, &byte, 1, 0) == 1, "send to matching listener");
    int accepted = accept(listener, NULL, NULL);
    require(accepted >= 0, "accept on matching listener");
    char received = 0;
    require(recv(accepted, &received, 1, MSG_DONTWAIT) == 1 && received == byte, "receive on matching listener");
    close(accepted);
}

int main(void) {
    char dir[] = "/tmp/vmia-unix-type.XXXXXX";
    require(mkdtemp(dir) != NULL, "create temporary directory");
    struct sockaddr_un named = {.sun_family = AF_UNIX};
    struct sockaddr_un abstract = {.sun_family = AF_UNIX};
    const struct sockaddr *path = (const struct sockaddr *)&named;
    const struct sockaddr *name = (const struct sockaddr *)&abstract;
    int path_len = snprintf(named.sun_path, sizeof(named.sun_path), "%s/socket", dir);
    require(path_len > 0 && (size_t)path_len < sizeof(named.sun_path), "encode pathname address");
    memcpy(abstract.sun_path + 1, dir, strlen(dir));
    socklen_t path_size = offsetof(struct sockaddr_un, sun_path) + path_len + 1;
    socklen_t name_size = offsetof(struct sockaddr_un, sun_path) + 1 + strlen(dir);

    int stream = open_socket(SOCK_STREAM), seq = open_socket(SOCK_SEQPACKET), dgram = open_socket(SOCK_DGRAM);
    int stream_client = open_socket(SOCK_STREAM), seq_client = open_socket(SOCK_SEQPACKET);
    int dgram_client = open_socket(SOCK_DGRAM);
    require(bind(stream, name, name_size) == 0 && listen(stream, 2) == 0, "listen on abstract stream address");
    require(bind(stream_client, name, name_size) == -1 && errno == EADDRINUSE, "abstract same-type bind conflicts");
    require(connect(seq_client, name, name_size) == -1 && errno == ECONNREFUSED, "abstract seqpacket lookup misses stream");
    require(connect(dgram_client, name, name_size) == -1 && errno == ECONNREFUSED, "abstract dgram connect misses stream");
    require(sendto(dgram_client, "d", 1, 0, name, name_size) == -1 && errno == ECONNREFUSED,
            "abstract dgram sendto misses stream");

    require(bind(seq, name, name_size) == 0 && listen(seq, 2) == 0, "bind same abstract name as seqpacket");
    require(bind(dgram, name, name_size) == 0, "bind same abstract name as dgram");
    check_listener(stream_client, stream, name, name_size, 's');
    check_listener(seq_client, seq, name, name_size, 'q');
    require(sendto(dgram_client, "d", 1, 0, name, name_size) == 1, "route abstract dgram by type");
    char byte = 0;
    require(recv(dgram, &byte, 1, 0) == 1 && byte == 'd', "receive datagram on matching endpoint");
    close(seq);
    close(seq_client);
    seq_client = open_socket(SOCK_SEQPACKET);
    require(connect(seq_client, name, name_size) == -1 && errno == ECONNREFUSED, "closed type disappears from abstract lookup");
    require(connect(dgram_client, name, name_size) == 0 && send(dgram_client, "c", 1, 0) == 1,
            "another type retains the abstract name");
    require(recv(dgram, &byte, 1, 0) == 1 && byte == 'c', "receive connected datagram after closing another type");

    close(stream);
    close(stream_client);
    stream = open_socket(SOCK_STREAM);
    stream_client = open_socket(SOCK_STREAM);
    require(bind(stream, path, path_size) == 0 && listen(stream, 2) == 0, "listen on pathname stream address");
    require(bind(seq_client, path, path_size) == -1 && errno == EADDRINUSE, "pathname bind conflicts across types");
    require(connect(seq_client, path, path_size) == -1 && errno == EPROTOTYPE, "pathname lookup detects incompatible type");
    require(sendto(dgram_client, "d", 1, 0, path, path_size) == -1 && errno == EPROTOTYPE,
            "pathname datagram sendto detects incompatible type");
    check_listener(stream_client, stream, path, path_size, 'p');
    close(stream);
    close(stream_client);
    close(seq_client);
    close(dgram);
    close(dgram_client);
    require(unlink(named.sun_path) == 0 && rmdir(dir) == 0, "remove pathname address");
    puts("AF_UNIX abstract names route by socket type and pathname names keep inode identity");
    return 0;
}
