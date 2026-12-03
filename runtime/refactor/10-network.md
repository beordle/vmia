# Network egress: guest sockets, a handler per instance, SOCKS5

Purpose: decide where the guest's network traffic goes, per destination, without giving the guest
a network stack of its own. The launcher configures it per instance; the guest sees ordinary Linux
sockets and never sees how its traffic leaves (a proxy, its credentials).

Code: `core/net/egress.h` (the interface, the configured handler and its setting),
`core/net/socks5.h` (the SOCKS5 client, pure), `core/socket.c` (where the two meet the host
socket). Tests: `tests/core/test_egress.c`, `tests/core/test_socket_egress.c`, `tests/net/`.

## No network stack in the runtime

A guest `AF_INET` or `AF_INET6` socket is a host socket, as before. There is no userspace TCP/IP
stack (no TUN device, no lwIP, no smoltcp) between the guest and the host. Control happens at the
system calls that choose a destination.

Why:

- **One TCP implementation.** The host's handles retransmission, congestion control, window
  scaling, keepalive, `TCP_NODELAY`, `SO_RCVBUF` and the rest. A second stack in the runtime would
  have to match them, and every gap would be a guest-visible difference.
- **No copies on the data path.** Once a connection is made, `read` and `write` go straight to the
  host socket. A netstack would carry every byte through the worker twice.
- **The destination is all that policy needs.** Which address and port, TCP or UDP: the socket
  calls have that in hand, before any packet exists. Packet-level control adds nothing for egress
  and costs a stack.
- **Same on every host.** Windows, macOS and Linux all have BSD sockets; none of them gives an
  unprivileged process a TUN device.

What it rules out: raw sockets and ICMP (`ping`) stay unsupported (they were already), and a
policy can only act on what the socket calls see (no packet inspection, no per-segment shaping).

## The handler

`Instance.egress` (`core/instance.h`) is a `const KernelEgress *`; NULL sends every destination
directly, exactly as before this change. It belongs to the instance: every process of an instance
uses the same handler, and a fork child gets it again from the launcher's setting (Windows: the
`PART_EGRESS` part of the fork snapshot; Linux: the child is a `fork` of the worker). State a
handler builds up (a DNS map, say) therefore lives as long as the instance, not as one process. The
socket keeps only its own connection state (`SocketEgress` on the `SocketObject`).

The handler is consulted:

| Call | Transport | When |
| --- | --- | --- |
| `connect` of a TCP socket | `KERNEL_EGRESS_STREAM` | each `connect` |
| `sendto`, `sendmsg` of a UDP socket | `KERNEL_EGRESS_DATAGRAM` | each datagram with an address |
| `connect` of a UDP socket | `KERNEL_EGRESS_DATAGRAM` | sets the route its later `send`s use |

It is not consulted for loopback destinations (`127.0.0.0/8`, `::1`, IPv4-mapped loopback, and the
unspecified addresses, which Linux connects to loopback), for `AF_UNIX` sockets, nor for `bind`,
`listen` and `accept`: incoming connections stay local.

For each destination `route` answers one of:

- `KERNEL_EGRESS_DIRECT`: the plain host socket, as without a handler.
- `KERNEL_EGRESS_PROXY`: through the SOCKS5 server `route.proxy`.
- `KERNEL_EGRESS_REFUSE`: the call fails with `route.error`, a Linux errno the handler picks. The
  configured `deny` uses `ENETUNREACH`, what a host with no route outside returns (Docker's
  `--network none` does the same); a policy that wants the guest to see an administrative block
  can use `EACCES` or `EPERM`, which `connect` documents.

`route` may rewrite the destination: a proxied connection then asks the proxy for the rewritten one,
which may be a **domain name** (`KERNEL_NET_NAME`, sent as SOCKS ATYP 3), while the guest goes on
seeing its own address in `getpeername` and `recvfrom`. That is how a name-based policy works
whatever way it learned the name (below).

Both callbacks run inside system calls with the process locks held and must not block.

### Configuration

A launcher passes one setting, which `kernel_egress_parse` reads into a `KernelEgressConfig`:

```
direct                                  every destination directly (the default)
deny                                    every non-local destination refused (ENETUNREACH)
socks5://[USER[:PASSWORD]@]HOST:PORT    every non-local destination through this server
```

`HOST` is a numeric IPv4 address or a bracketed IPv6 one; `USER` and `PASSWORD` may use `%XX`
escapes. A richer handler (per-destination rules) implements `KernelEgress` itself; nothing in
`core/socket.c` assumes the configured one.

- Linux worker: `ELFRUN_EGRESS`. The worker reads it, overwrites the value in its own memory and
  removes it from the environment before the guest starts, so the guest's `environ` and
  `/proc/self/environ` never hold it.
- Windows launcher: `elfrun run --egress SETTING`, passed to the worker in the options section
  (`windows/worker_options.c`), not on a command line.
- macOS: not wired yet (see the limits).

A setting the worker cannot read stops it before the guest runs (status 125).

**Credentials.** The username and password are in the worker's memory, which on the in-process
engines is the guest's address space too: a guest that reads arbitrary host memory could find them.
They are not in any guest-visible file, environment variable, argument or socket option. A proxy
whose credentials must not be exposed to the guest at all needs an out-of-process proxy (a
`localhost` relay that adds them) or an engine that isolates host memory.

## SOCKS5 (RFC 1928, RFC 1929)

`core/net/socks5.h` is a pure byte state machine: `kernel_socks5_output` says what to send,
`kernel_socks5_input` how many bytes to read next. It never reads past the reply, so the first
byte of the application's data stays in the host socket. Methods offered: no authentication, and
username/password when the setting has a username.

### TCP CONNECT

The connection is made on the guest socket's own host socket: it connects to the server and the
handshake runs on it. When the server reports success the socket is a plain host socket again and
data never passes through the kernel.

- **Blocking `connect`** waits for the handshake as for a connection, with the process locks
  dropped (`GuestSockets.unlock`/`lock`). A signal the thread must take ends the wait with
  `EINTR`; as on Linux, the connection goes on and a later `connect` returns `EALREADY`, then
  `EISCONN`.
- **Nonblocking `connect`** returns `EINPROGRESS`. `poll`, `select` and `epoll` report the socket
  neither readable nor writable until the server answered; then writable, with `SO_ERROR` set to
  the result. The handshake advances whenever the socket is polled or `SO_ERROR` is read
  (`guest_socket_poll`), and readers of the host socket wait for the events the handshake needs
  (`guest_socket_wait_events`, used by `core/epoll.c` and `host/posix/host_events.c`).
- `read`/`write` before the connection is made: `EAGAIN` on a nonblocking socket, a wait on a
  blocking one; after a failure `ENOTCONN` (`EPIPE` for a write), as on Linux.
- `getpeername` returns the destination the guest asked for, `ENOTCONN` until the connection is
  made. `getsockname` is the host's (the local end of the connection to the server).
- **Reply codes** become the errno a direct connection would give:

  | SOCKS reply | errno |
  | --- | --- |
  | 1 general failure | `ECONNREFUSED` |
  | 2 not allowed by ruleset | `EACCES` |
  | 3 network unreachable | `ENETUNREACH` |
  | 4 host unreachable | `EHOSTUNREACH` |
  | 5 connection refused | `ECONNREFUSED` |
  | 6 TTL expired | `ETIMEDOUT` |
  | 7 command not supported | `EOPNOTSUPP` |
  | 8 address type not supported | `EAFNOSUPPORT` |
  | no acceptable method, authentication failed | `EACCES` |
  | malformed reply | `EPROTO` |
  | server closed the connection | `ECONNRESET` |
  | server unreachable | the host's `connect` error |

- After a failure the host socket is shut down; the next `connect` takes a new one (a host socket
  that connected once cannot connect again), which loses options the guest had set on the old one.

### UDP ASSOCIATE

The first proxied datagram (or a `connect` the handler routes through the proxy) makes the
association: a TCP control connection to the server and an `UDP ASSOCIATE` request, sent from the
socket's own address (it is bound to the wildcard address first if it has none). The relay address
is the server's reply, or the server's own address when the reply has the unspecified address.

- Proxied datagrams go to the relay with the SOCKS5 UDP header (RSV, FRAG 0, destination) in front;
  received ones are unwrapped and come from the address in their header (`recvfrom`,
  `recvmsg.msg_name`). Fragments (FRAG ≠ 0) and malformed datagrams are dropped, as RFC 1928 lets a
  client that does not reassemble do.
- A UDP socket `connect`ed through the handler sends to that destination and receives only from it,
  and `getpeername` returns it: Linux's semantics. (`connect` to `AF_UNSPEC`, which dissolves the
  peer on Linux, fails with `EAFNOSUPPORT` for every socket, as it did before.)
- Datagrams the handler sends directly use the host socket as usual, so one socket may mix both.
- Closing the socket closes the control connection, which ends the association on the server.
- The association is made synchronously, also on a nonblocking socket: the first `sendto` waits for
  the handshake (with the locks dropped). A UDP send that returned `EAGAIN` until the association
  was made would surprise programs that expect UDP sends never to block.

### BIND

Not supported: `listen` and `accept` stay local; a guest server is reachable only from the host
(or through the host's own port forwarding).

## DNS

`KernelEgress.dns_query` is the hook. Every UDP datagram a guest sends to port 53 reaches it first,
including one to a loopback name server (a `127.0.0.53` stub in `resolv.conf`) and one on a socket
the handler would send directly. It answers in one of three ways:

- with a reply, which the socket receives as if the name server had sent it (the next `recvfrom`
  returns it from `server`; the socket polls readable);
- with 0: the datagram is routed like any other (`route`, then direct, proxy or refuse);
- with a negative errno, which the send fails with.

A query over TCP (`connect` to port 53) is routed by `route` like any connection.

The interface does not prescribe how names are resolved. The hook sees the queries; `route` sees
every destination and may rewrite it to a name; the proxy connection carries an address or a name.
Strategies that fit this shape, interchangeably, and none of which is built in:

- **Forward through the proxy.** Leave the query alone (`dns_query` returns 0) and route port 53
  through the proxy: UDP queries over UDP ASSOCIATE, TCP queries over CONNECT, to the guest's own
  name server or one the handler substitutes (by rewriting the destination). Resolution happens
  where the traffic exits.
- **DNS over HTTPS or TLS.** Answer the query from an upstream DoH/DoT resolver. The hook must not
  block, so this needs an answer the handler already has or an asynchronous completion (a later
  extension of the hook: the socket already queues answers).
- **Static hosts map, allow and deny lists.** Answer known names from a table, `NXDOMAIN` or
  `REFUSED` for denied ones, and let the rest through.
- **Real addresses with an address-to-name memo.** Let the query resolve normally, read the answer
  on its way back, and remember which name each address came from; `route` then decides by name
  for a later `connect` to that address, and may hand the proxy the name.
- **Synthetic addresses.** Answer each name with an address from a reserved pool and remember the
  pair; `route` maps the address back to the name, and the proxy resolves it.

The memo and the pool are instance state, held by the handler, so every process of the instance
agrees on them.

## Snapshots and restore

A proxied connection is host socket state plus a handshake on it; neither survives a snapshot
restore. The rule for when sockets are carried across a restore: a proxied TCP socket reports
`ECONNRESET` on its next use (what a peer that went away gives), and a UDP socket with an
association makes a new one on its next proxied datagram. Today no worker carries sockets across a
restore: a Windows fork child's sockets are closed (`90-known-defects.md`, threads and processes),
and a Linux fork child shares the parent's host sockets, so a proxied connection simply continues.
The handler itself is instance state and comes back with the instance.

## Limits

- No BIND (`listen`, `accept` stay local); no raw sockets, no ICMP.
- Proxied connections do not survive a snapshot restore (`ECONNRESET`).
- The SOCKS5 server is given by a numeric address; a name in the setting is refused.
- An IPv6 SOCKS5 server cannot serve an `AF_INET` socket (the host socket that connects to it is
  IPv4): such a connect fails with `EAFNOSUPPORT`. The relay of a UDP association likewise has to
  be of a family the socket can reach.
- UDP associations are made synchronously (above). FRAG ≠ 0 datagrams are dropped.
- A failed proxied TCP connection replaces the host socket; options set before are lost.
- The DNS hook sees UDP queries only; a TCP query cannot be answered locally yet, only routed.
- The configured handler has no `dns_query`; the hook is the extension point.
- The Linux worker has no `AF_UNIX` sockets (its `GuestSockets` has no `local_path`).
- macOS is not wired: its event layer (kqueue, `macos/`) waits on host descriptors without
  `guest_socket_poll`, so readiness would not follow the handshake. It needs the same two calls
  `host/posix/host_events.c` uses before the setting can be accepted there.
- The Windows ARM64 worker has no `Instance` and no egress yet.
- Windows: the AppContainer the launcher runs the guest in needs `--network` to reach anything,
  and blocks loopback, so a SOCKS5 server on `127.0.0.1` is unreachable from a contained worker;
  use a server on another address, or the engine-test build, which runs without a container.
- The credentials live in the worker's memory, which an in-process engine shares with the guest
  (above).
