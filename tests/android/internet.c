// ReDroid 10 arm64. Link against this image's system BoringSSL, use only guest CA roots.
#include <arpa/inet.h>
#include <dirent.h>
#include <netdb.h>
#include <stdio.h>
#include <string.h>
#include <unistd.h>

typedef struct ssl_ctx_st SSL_CTX;
typedef struct ssl_st SSL;
typedef struct ssl_method_st SSL_METHOD;
typedef struct X509_VERIFY_PARAM_st X509_VERIFY_PARAM;
typedef struct x509_store_ctx_st X509_STORE_CTX;
extern const SSL_METHOD *TLS_client_method(void);
extern SSL_CTX *SSL_CTX_new(const SSL_METHOD *);
extern void SSL_CTX_free(SSL_CTX *);
extern void SSL_CTX_set_verify(SSL_CTX *, int, int (*)(int, X509_STORE_CTX *));
extern int SSL_CTX_load_verify_locations(SSL_CTX *, const char *, const char *);
extern SSL *SSL_new(SSL_CTX *);
extern void SSL_free(SSL *);
extern int SSL_set_fd(SSL *, int);
extern int SSL_set_tlsext_host_name(SSL *, const char *);
extern X509_VERIFY_PARAM *SSL_get0_param(SSL *);
extern int X509_VERIFY_PARAM_set1_host(X509_VERIFY_PARAM *, const char *, size_t);
extern int SSL_connect(SSL *);
extern long SSL_get_verify_result(const SSL *);
extern const char *SSL_get_version(const SSL *);
extern int SSL_write(SSL *, const void *, int);
extern int SSL_read(SSL *, void *, int);
extern uint32_t ERR_get_error(void);
#define CHECK(x) do { if (!(x)) { fprintf(stderr, "%d: %s failed (TLS %x)\n", __LINE__, #x, ERR_get_error()); return 1; } } while (0)

int main(void) {
    // Exercise netd on behalf of a non-root caller, including AI_ADDRCONFIG.
    CHECK(!setgid(3003) && !setuid(1073));
    const char host[] = "example.com";
    const struct addrinfo hints = {.ai_family = AF_UNSPEC, .ai_socktype = SOCK_STREAM, .ai_flags = AI_ADDRCONFIG};
    struct addrinfo *answers;
    CHECK(!getaddrinfo(host, "443", &hints, &answers));
    int fd = -1;
    for (const struct addrinfo *ai = answers; ai; ai = ai->ai_next) {
        if (ai->ai_family != AF_INET) continue;
        char ip[INET_ADDRSTRLEN];
        CHECK(!getnameinfo(ai->ai_addr, ai->ai_addrlen, ip, sizeof(ip), NULL, 0, NI_NUMERICHOST));
        fprintf(stderr, "uid=%u DNS %s A %s\n", getuid(), host, ip);
        fd = socket(AF_INET, SOCK_STREAM, 0);
        CHECK(fd >= 0);
        if (!connect(fd, ai->ai_addr, ai->ai_addrlen)) break;
        perror("connect");
        close(fd);
        fd = -1;
    }
    freeaddrinfo(answers);
    CHECK(fd >= 0);
    SSL_CTX *ctx = SSL_CTX_new(TLS_client_method());
    CHECK(ctx);
    SSL_CTX_set_verify(ctx, 1, NULL);
    const char roots[] = "/system/etc/security/cacerts";
    DIR *dir = opendir(roots);
    CHECK(dir);
    for (struct dirent *ent; (ent = readdir(dir)); ) {
        if (ent->d_name[0] == '.') continue;
        char path[512];
        snprintf(path, sizeof(path), "%s/%s", roots, ent->d_name);
        CHECK(SSL_CTX_load_verify_locations(ctx, path, NULL));
    }
    closedir(dir);
    SSL *ssl = SSL_new(ctx);
    CHECK(ssl && SSL_set_fd(ssl, fd) && SSL_set_tlsext_host_name(ssl, host));
    CHECK(X509_VERIFY_PARAM_set1_host(SSL_get0_param(ssl), host, strlen(host)));
    int connected = SSL_connect(ssl);
    fprintf(stderr, "%s verify=%ld\n", SSL_get_version(ssl), SSL_get_verify_result(ssl));
    CHECK(connected == 1 && SSL_get_verify_result(ssl) == 0);
    const char request[] = "GET / HTTP/1.1\r\nHost: example.com\r\nConnection: close\r\n\r\n";
    CHECK(SSL_write(ssl, request, sizeof(request)-1) == (int)sizeof(request)-1);
    char page[32768];
    size_t used = 0;
    while (used < sizeof(page)-1) {
        int rc = SSL_read(ssl, page + used, sizeof(page)-1-used);
        if (rc <= 0) break;
        used += rc;
        page[used] = 0;
        if (strstr(page, "</html>")) break;
    }
    CHECK(used && !strncmp(page, "HTTP/1.1 200 ", 13));
    const char *body = strstr(page, "\r\n\r\n");
    CHECK(body && strstr(body, "<title>Example Domain</title>") && strstr(body, "</html>"));
    printf("HTTPS https://example.com/ 200 Example Domain (%zu bytes including headers)\n", used);
    SSL_free(ssl);
    SSL_CTX_free(ctx);
    close(fd);
    return 0;
}
