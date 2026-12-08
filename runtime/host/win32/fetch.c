// What fetching asks of Windows (core/fetch/fetch_host.h, refactor/34-fetch.md, section 3): TCP
// connections through Winsock, the system's verifier of certificates (CertGetCertificateChain
// and the SSL policy, which knows the roots Windows fetches on demand and those a policy
// installs), and the proxy the user set for Windows (WinHTTP's reading of it). Files of roots are
// read only when SSL_CERT_FILE or SSL_CERT_DIR names some.

#include "core/fetch/fetch.h"
#include "core/fetch/fetch_host.h"
#include "host/win32/worker_options.h"

#include <winsock2.h>
#include <ws2tcpip.h>
#include <windows.h>
#include <wincrypt.h>
#include <winhttp.h>

#include <limits.h>
#include <stdarg.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <wchar.h>

enum {
    ATTEMPT_SECONDS = 10,       // one address of a name, at most
    ROOTS_FILE_MAX = 64 << 20,  // a file of roots, at most
    CHAIN_MAX = 16,
};

struct FetchSocket {
    SOCKET socket;
};

static int fail(char *message, size_t capacity, const char *format, ...) {
    if (capacity) {
        va_list arguments;
        va_start(arguments, format);
        vsnprintf(message, capacity, format, arguments);
        va_end(arguments);
    }
    return -1;
}

// Windows' words for the error `code`, without the line end.
static const char *error_text(DWORD code, char *buffer, size_t capacity) {
    DWORD length = FormatMessageA(FORMAT_MESSAGE_FROM_SYSTEM | FORMAT_MESSAGE_IGNORE_INSERTS, NULL, code, 0, buffer,
                                  (DWORD)capacity, NULL);
    while (length && (buffer[length - 1] == '\n' || buffer[length - 1] == '\r' || buffer[length - 1] == '.')) --length;
    if (!length) snprintf(buffer, capacity, "error %lu", (unsigned long)code);
    else buffer[length] = 0;
    return buffer;
}

// ---- A TCP connection

// Connects `socket` to `address` within `timeout_ms`: 0, or a Winsock error.
static int connect_within(SOCKET socket, const struct sockaddr *address, int length, long long timeout_ms) {
    u_long on = 1, off = 0;
    if (ioctlsocket(socket, FIONBIO, &on)) return WSAGetLastError();
    if (connect(socket, address, length)) {
        int error = WSAGetLastError();
        if (error != WSAEWOULDBLOCK) return error;
        fd_set writable, failed;
        FD_ZERO(&writable);
        FD_ZERO(&failed);
        FD_SET(socket, &writable);
        FD_SET(socket, &failed);
        struct timeval wait = {.tv_sec = (long)(timeout_ms / 1000), .tv_usec = (long)(timeout_ms % 1000) * 1000};
        int ready = select(0, NULL, &writable, &failed, &wait);
        if (ready == SOCKET_ERROR) return WSAGetLastError();
        if (!ready) return WSAETIMEDOUT;
        int status = 0, size = sizeof(status);
        if (getsockopt(socket, SOL_SOCKET, SO_ERROR, (char *)&status, &size)) return WSAGetLastError();
        if (status) return status;
        if (!FD_ISSET(socket, &writable)) return WSAECONNREFUSED;
    }
    if (ioctlsocket(socket, FIONBIO, &off)) return WSAGetLastError();
    return 0;
}

FetchSocket *fetch_socket_connect(const char *host, unsigned port, char *message, size_t capacity) {
    WSADATA data;
    int error = WSAStartup(MAKEWORD(2, 2), &data);
    char words[256];
    if (error) {
        fail(message, capacity, "Winsock cannot start: %s", error_text((DWORD)error, words, sizeof(words)));
        return NULL;
    }
    char service[8];
    snprintf(service, sizeof(service), "%u", port);
    struct addrinfo hints;
    memset(&hints, 0, sizeof(hints));
    hints.ai_family = AF_UNSPEC;
    hints.ai_socktype = SOCK_STREAM;
    hints.ai_protocol = IPPROTO_TCP;
    struct addrinfo *found = NULL;
    error = getaddrinfo(host, service, &hints, &found);
    if (error) {
        fail(message, capacity, "cannot find the address of %s: %s", host, error_text((DWORD)error, words, sizeof(words)));
        WSACleanup();
        return NULL;
    }
    ULONGLONG deadline = GetTickCount64() + FETCH_CONNECT_SECONDS * 1000ULL;
    SOCKET connected = INVALID_SOCKET;
    error = WSAETIMEDOUT;
    for (struct addrinfo *address = found; address; address = address->ai_next) {
        ULONGLONG now = GetTickCount64();
        if (now >= deadline) break;
        long long left = (long long)(deadline - now);
        SOCKET attempt = socket(address->ai_family, address->ai_socktype, address->ai_protocol);
        if (attempt == INVALID_SOCKET) {
            error = WSAGetLastError();
            continue;
        }
        error = connect_within(attempt, address->ai_addr, (int)address->ai_addrlen,
                               left < ATTEMPT_SECONDS * 1000LL ? left : ATTEMPT_SECONDS * 1000LL);
        if (!error) {
            connected = attempt;
            break;
        }
        closesocket(attempt);
    }
    freeaddrinfo(found);
    if (connected == INVALID_SOCKET) {
        fail(message, capacity, "cannot connect to %s port %u: %s", host, port, error_text((DWORD)error, words, sizeof(words)));
        WSACleanup();
        return NULL;
    }
    DWORD idle = FETCH_IDLE_SECONDS * 1000;
    (void)setsockopt(connected, SOL_SOCKET, SO_RCVTIMEO, (const char *)&idle, sizeof(idle));
    (void)setsockopt(connected, SOL_SOCKET, SO_SNDTIMEO, (const char *)&idle, sizeof(idle));
    FetchSocket *result = malloc(sizeof(*result));
    if (!result) {
        closesocket(connected);
        WSACleanup();
        fail(message, capacity, "out of memory");
        return NULL;
    }
    result->socket = connected;
    return result;
}

long fetch_socket_send(FetchSocket *socket_, const void *data, size_t size, char *message, size_t capacity) {
    int sent = send(socket_->socket, data, size > INT_MAX ? INT_MAX : (int)size, 0);
    if (sent != SOCKET_ERROR) return sent;
    int error = WSAGetLastError();
    char words[256];
    if (error == WSAETIMEDOUT) return fail(message, capacity, "nothing could be sent for %d seconds", FETCH_IDLE_SECONDS);
    return fail(message, capacity, "%s", error_text((DWORD)error, words, sizeof(words)));
}

long fetch_socket_receive(FetchSocket *socket_, void *buffer, size_t capacity, char *message, size_t message_capacity) {
    int got = recv(socket_->socket, buffer, capacity > INT_MAX ? INT_MAX : (int)capacity, 0);
    if (got != SOCKET_ERROR) return got;
    int error = WSAGetLastError();
    char words[256];
    if (error == WSAETIMEDOUT) return fail(message, message_capacity, "nothing came for %d seconds", FETCH_IDLE_SECONDS);
    return fail(message, message_capacity, "%s", error_text((DWORD)error, words, sizeof(words)));
}

void fetch_socket_close(FetchSocket *socket_) {
    if (!socket_) return;
    closesocket(socket_->socket);
    WSACleanup();
    free(socket_);
}

// ---- Trust

// Gives `add` the bytes of the file `path` (wide): 1, 0 when it is not a regular file that can be
// read (an error when `must`), -1 when `add` failed.
static int give_file(const wchar_t *path, const char *shown, FetchAddRoots add, void *context, int must, char *message,
                     size_t capacity) {
    HANDLE file = CreateFileW(path, GENERIC_READ, FILE_SHARE_READ, NULL, OPEN_EXISTING, FILE_ATTRIBUTE_NORMAL, NULL);
    LARGE_INTEGER size;
    if (file == INVALID_HANDLE_VALUE || !GetFileSizeEx(file, &size) || size.QuadPart > ROOTS_FILE_MAX) {
        if (file != INVALID_HANDLE_VALUE) CloseHandle(file);
        return must ? fail(message, capacity, "cannot read the roots %s", shown) : 0;
    }
    unsigned char *bytes = malloc(size.QuadPart ? (size_t)size.QuadPart : 1);
    DWORD got = 0;
    BOOL read = bytes && ReadFile(file, bytes, (DWORD)size.QuadPart, &got, NULL);
    CloseHandle(file);
    int result = 1;
    if (!bytes) result = fail(message, capacity, "out of memory");
    else if (!read || got != (DWORD)size.QuadPart) result = must ? fail(message, capacity, "cannot read the roots %s", shown) : 0;
    else if (add(context, bytes, got)) result = fail(message, capacity, "out of memory");
    free(bytes);
    return result;
}

static int give_named_file(const char *path, FetchAddRoots add, void *context, char *message, size_t capacity) {
    wchar_t *wide = windows_wide_from_utf8(path);
    if (!wide) return fail(message, capacity, "out of memory");
    int result = give_file(wide, path, add, context, 1, message, capacity);
    free(wide);
    return result;
}

static int give_directory(const char *path, FetchAddRoots add, void *context, char *message, size_t capacity) {
    wchar_t *wide = windows_wide_from_utf8(path);
    if (!wide) return fail(message, capacity, "out of memory");
    size_t length = wcslen(wide);
    wchar_t *pattern = malloc((length + 3) * sizeof(wchar_t));
    if (!pattern) {
        free(wide);
        return fail(message, capacity, "out of memory");
    }
    swprintf(pattern, length + 3, L"%ls\\*", wide);
    WIN32_FIND_DATAW entry;
    HANDLE search = FindFirstFileW(pattern, &entry);
    free(pattern);
    if (search == INVALID_HANDLE_VALUE) {
        free(wide);
        return fail(message, capacity, "cannot read the roots %s", path);
    }
    int given = 0;
    do {
        if (entry.cFileName[0] == L'.' || (entry.dwFileAttributes & FILE_ATTRIBUTE_DIRECTORY)) continue;
        size_t name = wcslen(entry.cFileName);
        wchar_t *file = malloc((length + name + 2) * sizeof(wchar_t));
        if (!file) {
            given = fail(message, capacity, "out of memory");
            break;
        }
        swprintf(file, length + name + 2, L"%ls\\%ls", wide, entry.cFileName);
        int status = give_file(file, path, add, context, 0, message, capacity);
        free(file);
        if (status < 0) {
            given = -1;
            break;
        }
        given += status;
    } while (FindNextFileW(search, &entry));
    FindClose(search);
    free(wide);
    return given;
}

int fetch_trust_roots(const char *file, const char *directory, FetchAddRoots add, void *context, char *message,
                      size_t capacity) {
    if (!file && !directory) return 0; // Windows' own verifier judges
    int given = 0;
    if (file) {
        int status = give_named_file(file, add, context, message, capacity);
        if (status < 0) return -1;
        given += status;
    }
    if (directory) {
        int status = give_directory(directory, add, context, message, capacity);
        if (status < 0) return -1;
        given += status;
    }
    if (!given) return fail(message, capacity, "there are no files of roots in %s", directory);
    return given;
}

int fetch_trust_verify(const FetchCertificate *chain, size_t count, const char *host, char *message, size_t capacity) {
    if (!count) return fail(message, capacity, "the server sent no certificate");
    if (count > CHAIN_MAX) count = CHAIN_MAX;
    HCERTSTORE store = CertOpenStore(CERT_STORE_PROV_MEMORY, 0, 0, CERT_STORE_CREATE_NEW_FLAG, NULL);
    wchar_t *name = windows_wide_from_utf8(host);
    PCCERT_CONTEXT leaf = NULL;
    PCCERT_CHAIN_CONTEXT built = NULL;
    char words[256];
    int result = -1;
    if (!store || !name) {
        fail(message, capacity, "out of memory");
        goto done;
    }
    // The server's certificate, and the others it sent, which the chain may be built through.
    for (size_t i = 0; i < count; ++i) {
        if (chain[i].size > MAXDWORD ||
            !CertAddEncodedCertificateToStore(store, X509_ASN_ENCODING | PKCS_7_ASN_ENCODING, chain[i].der,
                                              (DWORD)chain[i].size, CERT_STORE_ADD_ALWAYS, i ? NULL : &leaf)) {
            if (!i) {
                fail(message, capacity, "the server's certificate cannot be read: %s",
                     error_text(GetLastError(), words, sizeof(words)));
                goto done;
            }
        }
    }
    LPSTR usages[] = {szOID_PKIX_KP_SERVER_AUTH};
    CERT_CHAIN_PARA parameters;
    memset(&parameters, 0, sizeof(parameters));
    parameters.cbSize = sizeof(parameters);
    parameters.RequestedUsage.dwType = USAGE_MATCH_TYPE_AND;
    parameters.RequestedUsage.Usage.cUsageIdentifier = 1;
    parameters.RequestedUsage.Usage.rgpszUsageIdentifier = usages;
    // Revocation is not asked online, as browsers do not: certificates are short-lived.
    if (!CertGetCertificateChain(NULL, leaf, NULL, store, &parameters, 0, NULL, &built)) {
        fail(message, capacity, "no chain could be built: %s", error_text(GetLastError(), words, sizeof(words)));
        goto done;
    }
    SSL_EXTRA_CERT_CHAIN_POLICY_PARA server;
    memset(&server, 0, sizeof(server));
    server.cbSize = sizeof(server);
    server.dwAuthType = AUTHTYPE_SERVER;
    server.pwszServerName = name;
    CERT_CHAIN_POLICY_PARA policy;
    memset(&policy, 0, sizeof(policy));
    policy.cbSize = sizeof(policy);
    policy.pvExtraPolicyPara = &server;
    CERT_CHAIN_POLICY_STATUS status;
    memset(&status, 0, sizeof(status));
    status.cbSize = sizeof(status);
    if (!CertVerifyCertificateChainPolicy(CERT_CHAIN_POLICY_SSL, built, &policy, &status)) {
        fail(message, capacity, "the chain could not be checked: %s", error_text(GetLastError(), words, sizeof(words)));
        goto done;
    }
    if (status.dwError) {
        fail(message, capacity, "%s", error_text(status.dwError, words, sizeof(words)));
        goto done;
    }
    result = 0;
done:
    if (built) CertFreeCertificateChain(built);
    if (leaf) CertFreeCertificateContext(leaf);
    if (store) CertCloseStore(store, 0);
    free(name);
    return result;
}

// ---- The user's proxy

// Whether WinHTTP's bypass list `bypass` ("*.example.com;<local>;10.*") names `host`.
static int bypassed(const char *bypass, const char *host) {
    char list[2048];
    size_t n = 0;
    int local = 0;
    for (const char *p = bypass; *p && n + 1 < sizeof(list); ++p) {
        if (!strncmp(p, "<local>", 7)) {
            local = 1;
            p += 6;
            continue;
        }
        list[n++] = *p == ';' ? ',' : *p;
    }
    list[n] = 0;
    if (local && !strchr(host, '.') && !strchr(host, ':')) return 1;
    return fetch_no_proxy_matches(list, host);
}

int fetch_system_proxy(const char *host, char *proxy, size_t capacity) {
    if (!capacity) return -1;
    *proxy = 0;
    WINHTTP_CURRENT_USER_IE_PROXY_CONFIG config;
    memset(&config, 0, sizeof(config));
    if (!WinHttpGetIEProxyConfigForCurrentUser(&config)) return 0;
    char *servers = config.lpszProxy ? windows_utf8_from_wide(config.lpszProxy) : NULL;
    char *bypass = config.lpszProxyBypass ? windows_utf8_from_wide(config.lpszProxyBypass) : NULL;
    // A script (PAC) or detection is not followed: only a proxy named in the settings.
    int result = 0;
    if (servers && !(bypass && bypassed(bypass, host))) {
        // "host:port", or "scheme=host:port" entries separated by ';' or spaces: https's, else
        // the one for every scheme.
        char chosen[512] = "";
        for (char *entry = strtok(servers, "; "); entry; entry = strtok(NULL, "; ")) {
            char *equals = strchr(entry, '=');
            if (!equals && !*chosen) snprintf(chosen, sizeof(chosen), "%s", entry);
            else if (equals && !strncmp(entry, "https=", 6)) snprintf(chosen, sizeof(chosen), "%s", equals + 1);
        }
        if (*chosen) {
            int written = strstr(chosen, "://") ? snprintf(proxy, capacity, "%s", chosen)
                                                : snprintf(proxy, capacity, "http://%s", chosen);
            if (written < 0 || (size_t)written >= capacity) *proxy = 0, result = -1;
        }
    }
    free(servers);
    free(bypass);
    if (config.lpszAutoConfigUrl) GlobalFree(config.lpszAutoConfigUrl);
    if (config.lpszProxy) GlobalFree(config.lpszProxy);
    if (config.lpszProxyBypass) GlobalFree(config.lpszProxyBypass);
    return result;
}
