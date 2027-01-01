#ifndef ELF_RUNTIME_HOST_POSIX_CLOUDFS_SERVERS_H
#define ELF_RUNTIME_HOST_POSIX_CLOUDFS_SERVERS_H

// The metadata engine and the object store of cloudfs at servers (core/fs/cloudfs/http_store.h), as the file
// STORE/remote names them (refactor/63-cloudfs.md, section 8). A line is a word and its value; '#' begins a
// comment:
//
//   session ID          whose state it is: letters, digits, '-', '_', '.'
//   metadata URL        the metadata proxy
//   objects URL         the bucket
//   prefix NAME         of every object's name (none: the bucket's top)
//   region NAME         for S3's signature (none: us-east-1)
//   credentials FILE    in STORE unless it begins with '/' (none: STORE/credentials)
//   proxy URL           an HTTP proxy to the https servers
//   roots FILE          the certificates to trust, instead of the host's
//
// The file of credentials has the lines access-key, secret-key, session-token and metadata-token, those that
// are needed. It is read for every request and kept nowhere, so it may be replaced at any time (by a rename,
// so that it is never half there).

#include "core/fs/cloudfs/backend.h"

typedef struct CloudfsServers CloudfsServers;

// The servers of host directory `store`: 0 with *out NULL when it names none. A negative Linux errno, with why
// in `message`.
int cloudfs_servers_open(CloudfsServers **out, const char *store, char *message, size_t capacity);

void cloudfs_servers_close(CloudfsServers *servers); // or NULL

const char *cloudfs_servers_session(const CloudfsServers *servers);
// Tells the session from every other, wherever that is kept.
void cloudfs_servers_identity(const CloudfsServers *servers, unsigned char out[CLOUDFS_DIGEST_BYTES]);
// What the last failure was, or "".
const char *cloudfs_servers_why(const CloudfsServers *servers);

// Requests of all the process's servers are made one at a time: they share the state of its cryptography.
CloudfsMetadata cloudfs_servers_metadata(CloudfsServers *servers);
CloudfsObjects cloudfs_servers_objects(CloudfsServers *servers);

// From now on a request that fails for what may pass is made again until it does not, however long that takes, rather
// than a few times. `away` hears of it: the error, each time it still fails after those few, and 0 after every
// request that was answered. NULL: a few times, as at first.
void cloudfs_servers_persist(CloudfsServers *servers, void (*away)(void *context, int error), void *context);

// Closes the connections and forgets what they shared, before a fork: neither is the child's.
void cloudfs_servers_rest(CloudfsServers *servers);

#endif
