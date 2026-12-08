// Whom Linux trusts, for fetching (core/fetch/fetch_host.h, host/posix/fetch.h; refactor/34-fetch.md,
// section 3): Linux has no verifier of certificates of its own, its distributions keep a file of
// trusted roots, each in its place. Its proxy is only the environment's (FetchSettings).

#include "host/posix/fetch.h"

#include "core/fetch/fetch_host.h"

#include <stdio.h>

// Where distributions keep the bundle of their trusted roots, as Go's crypto/x509 looks for it.
const char *const posix_fetch_root_files[] = {
    "/etc/ssl/certs/ca-certificates.crt",                // Debian, Ubuntu, Gentoo, Arch, Alpine
    "/etc/pki/tls/certs/ca-bundle.crt",                  // Fedora, RHEL 6
    "/etc/ssl/ca-bundle.pem",                            // openSUSE
    "/etc/pki/tls/cacert.pem",                           // OpenELEC
    "/etc/pki/ca-trust/extracted/pem/tls-ca-bundle.pem", // CentOS, RHEL 7
    "/etc/ssl/cert.pem",                                 // Alpine, Void
    NULL,
};
const char *const posix_fetch_root_directory = "/etc/ssl/certs";
const int posix_fetch_host_verifies = 0;

int fetch_trust_verify(const FetchCertificate *chain, size_t count, const char *host, char *message, size_t capacity) {
    (void)chain, (void)count, (void)host;
    snprintf(message, capacity, "Linux has no verifier of certificates: they are checked against its files of roots");
    return -1;
}

int fetch_system_proxy(const char *host, char *proxy, size_t capacity) {
    (void)host;
    if (capacity) *proxy = 0;
    return 0;
}
