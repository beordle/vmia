# The guest's network: loopback, identity, egress

Purpose: give the guest a network of its own without a network stack of its own. Its loopback is
the instance's, not the host's (Loopback); it sees the same interfaces, addresses and names on every
host (Guest network identity); and the launcher decides, per destination, where traffic to the
outside goes (the handler, SOCKS5, DNS). The guest sees ordinary Linux sockets throughout and never
sees how its traffic leaves (a proxy, its credentials) or which host ports carry its loopback.

Code: `core/net/identity.h` (the identity, and `kernel_net_classify`: where an address is),
`core/net/loopback.h` (the instance's loopback table), `core/net/egress.h` (the egress interface,
the configured handler and its setting), `core/net/socks5.h` (the SOCKS5 client, pure),
`core/socket.c` (where they meet the host socket). Tests: `tests/core/test_loopback.c`,
`tests/core/test_net_identity.c`, `tests/core/test_egress.c`, `tests/core/test_socket_egress.c`,
`tests/linux/loopback.c`, `tests/net/`.

## Where a destination is

One function says it, `kernel_net_classify` (`core/net/identity.h`), and every path asks it:

| Class | Addresses | Goes to |
| --- | --- | --- |
| `KERNEL_NET_ANY` | `0.0.0.0`, `::` | the instance's loopback (Linux connects the unspecified address to loopback) |
| `KERNEL_NET_LOOPBACK` | `127.0.0.0/8`, `::1`, `::ffff:127.0.0.0/104` | the instance's loopback |
| `KERNEL_NET_GUEST` | eth0's `10.0.2.15` | the instance's loopback |
| `KERNEL_NET_HOST` | the gateway `10.0.2.2` | the host's own loopback, directly |
| `KERNEL_NET_OUTSIDE` | anything else, and names | egress: the instance's handler, or the host's network directly |

`kernel_net_is_local` (`egress.h`) is "not outside", so the handler never sees the first four.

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

It is not consulted for destinations that are not outside (above: loopback, the unspecified
addresses, the guest's own address and the gateway), for `AF_UNIX` sockets, nor for `bind`, `listen`
and `accept`: incoming connections come only from the instance and from published ports (Loopback).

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

Not supported: `listen` and `accept` stay local; a guest server is reachable from the host only at
a port the instance publishes (Loopback).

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

## Loopback

The guest's `127.0.0.0/8` and `::1` are the instance's own, as a network namespace's are: two
processes of an instance talk over them, a host process cannot reach them, and two instances each
have every port. The same holds for the wildcard and for eth0's address, `10.0.2.15`, which only the
instance has (Guest network identity). There is still no stack: the data path is the host's.

### Transport

A guest TCP or UDP socket on one of these addresses is a host socket on the host's loopback
(`127.0.0.1`, or `::1` for an IPv6 name the host can carry), bound to a port the host picks. The
instance's table (`core/net/loopback.h`, `KernelLoopbackTable`) holds, for each such socket, its
guest name (address and port, the protocol, `SO_REUSEADDR`, `SO_REUSEPORT`, `IPV6_V6ONLY`, whether
it listens) and the host address that carries it. `core/socket.c` turns guest names into host
addresses on the way in and back on the way out:

| Call | What the table does |
| --- | --- |
| `bind` | reserves the guest name (`EADDRINUSE` by Linux's rules: wildcards overlap addresses, the IPv6 wildcard overlaps IPv4 unless `IPV6_V6ONLY`, sharing needs `SO_REUSEPORT` on both, or `SO_REUSEADDR` on both and no listener); port 0 takes the next free one of `32768-60999` |
| `listen` | marks the name listening (`EADDRINUSE` when another listener holds it) |
| `connect` (TCP) | finds the listener of the destination, an exact address before a wildcard; `ECONNREFUSED` for none; an unbound socket first takes an ephemeral port, as Linux autobinds |
| `connect` (UDP) | records the guest peer; each `send` looks it up again, so the peer may bind later |
| `sendto`, `sendmsg` | the destination's host address; a datagram to a guest port nobody holds is dropped, as Linux drops one to a closed port |
| `accept`, `recvfrom`, `recvmsg` | the host peer must be a socket of the instance (`KERNEL_LOOPBACK_PEER`) or come to a published port; any other is closed or dropped. The guest sees its peer's guest name |
| `getsockname`, `getpeername` | the guest names |
| close | frees the name |

Everything else is the host socket's own: `read`, `write`, `shutdown`, `SO_ERROR`, nonblocking
`connect` with `EINPROGRESS`, and readiness in `poll`, `select` and `epoll`. `SO_REUSEADDR`,
`SO_REUSEPORT` and `IPV6_V6ONLY` are kept as the guest's and not set on the host socket (an IPv6
host socket stays dual-stack), since the table applies them. A host TCP listener does get
`SO_REUSEADDR` on POSIX hosts, so connections it accepted, left in `TIME_WAIT`, do not hold its host
port.

A TCP socket bound to a guest address binds its host socket there and then, so `listen` and
`connect` find it. If it then connects outside, it leaves the instance (`loopback_leave`): a new
host socket takes its place (`dup2` on POSIX, a handle swap on Windows) and its name is freed.
A UDP socket bound to the wildcard or to eth0's address binds the host's wildcard address, so the
same socket can also send outside; a datagram from outside then reaches it as from any host.

### Ownership and sharing

The table is `KSCOPE_INSTANCE` state, reached through `Instance.loopback` (`core/instance.h`) like
`local_bind`; `kernel_loopback_apply` does the work. Process identity stays the process table's
(07-instance.md); the two only share where they live. The table holds no pointers, so it is kept
beside the process table in the memory every process of the instance maps, `KernelInstanceShared`
(`core/instance.h`, `core/instance_local.c`), with a lock word of its own. That word is taken as
the process table takes its lock (`kernel_ptable_lock_word`): held under the guest pid, only while
the table changes and never across a host call, and taken over from a holder whose host process
is gone.

- **Linux worker**: every guest process is a host process. The shared state is the
  `MAP_SHARED | MAP_ANONYMOUS` mapping the first worker makes before the guest starts, which
  `fork` passes on.
- **Windows x64 worker**: the shared state is the section a fork child inherits
  (`windows/children.c`), so parent and child are one loopback network, as on Linux. The child's
  sockets do not come with it (`90-known-defects.md`), but the names its parent's sockets hold stay
  the parent's, and the child reaches the parent's listeners by them.
- **macOS** has no `KernelLocalInstance`; there the guest's loopback is still the host's.

A name lasts until its host socket is gone. A socket may be shared after `fork`, so close frees the
name only when no host socket holds its host address any more (`host_name_free`, which binds the
address to find out; a TCP client's name is freed at once, its host port being its own). A process
that ends without closing leaves names whose host addresses are free: `bind` checks the name in its
way before it gives `EADDRINUSE`, and a full table is swept.

### Published ports

A launcher may publish ports, as `docker run -p` does: `[ADDRESS:]HOST_PORT:GUEST_PORT[/tcp|/udp]`
(`kernel_loopback_parse_publish`; the address defaults to `0.0.0.0`). The Linux worker takes a
comma-separated list in `ELFRUN_PUBLISH`; a setting it cannot use stops it before the guest runs
(status 125). The Windows launcher has no option for it yet.

A guest socket that binds a published guest port on an address the host reaches (the wildcard or
eth0's address, not `127.0.0.1`, as with Docker) binds its host socket at the published host
address itself, so a host client connects straight to the guest's socket: no relay and no copy. Its
connections come from the gateway, `10.0.2.2`, with the host client's port. Only these ports admit
peers that are not the instance's.

### The gateway

`10.0.2.2` is the host, as in QEMU's user network: a `connect` or `sendto` to it goes to the host's
`127.0.0.1` at the same port, directly, never through the handler. `getpeername` reports
`10.0.2.2`. A UDP socket that sent to the gateway admits datagrams from the host's loopback as from
`10.0.2.2`. This is how a guest reaches a service on the host now that its own `127.0.0.1` is not
the host's.

### /proc/net and /dev/net/tun

`/proc/net/tcp` and `tcp6` list the instance's listening sockets by their guest names (state `0A`),
`udp` and `udp6` its bound UDP sockets (`07`); established connections are not listed. `/dev/net/tun`
exists (character device 10:200) and opening it fails with `ENODEV`: there is no device that hands
the guest packets, and the host's own `/dev/net/tun` is never reached.

## Guest network identity

The guest sees one network identity, the same on every host and in every instance
(`kernel_net_identity`, `core/net/identity.h`), so a program, or a snapshot of one, finds the
network it was set up with wherever it runs. Nothing of the host's interfaces, addresses or name
shows through.

| | Value |
| --- | --- |
| host name | `elfrun` (domain name `(none)`) |
| `lo`, index 1 | `127.0.0.1/8`, `::1/128`, MTU 65536, `LOOPBACK,UP,RUNNING` |
| `eth0`, index 2 | `10.0.2.15/24`, broadcast `10.0.2.255`, MAC `02:00:00:00:00:01`, MTU 1500, `BROADCAST,MULTICAST,UP,RUNNING`; no IPv6 address |
| routes | default via `10.0.2.2` on `eth0`; `10.0.2.0/24` on `eth0`, source `10.0.2.15` |
| name servers | `8.8.8.8`, `1.1.1.1` |

Every way the kernel tells the guest about its network answers from that one table:

- netlink `RTM_GETLINK`, `RTM_GETADDR`, `RTM_GETROUTE` (`core/netlink.c`): what `ip`, `getifaddrs`
  and `if_nameindex` read;
- the interface ioctls on any socket (`SIOCGIFNAME`, `SIOCGIFCONF`, `SIOCGIFFLAGS`, `SIOCGIFADDR`,
  `SIOCGIFDSTADDR`, `SIOCGIFBRDADDR`, `SIOCGIFNETMASK`, `SIOCGIFMETRIC`, `SIOCGIFMTU`,
  `SIOCGIFHWADDR`, `SIOCGIFINDEX`, `SIOCGIFTXQLEN`, `SIOCGIFMAP`; setting flags is `EPERM`): what
  `ifconfig` reads;
- `/proc/net/dev`, `route`, `if_inet6`, `/proc/sys/kernel/hostname` and `domainname`;
- `/sys/class/net/<interface>/` (`address`, `addr_len`, `broadcast`, `carrier`, `flags`,
  `ifindex`, `mtu`, `operstate`, `type`);
- `uname` (node and domain name);
- `/etc/hosts` (`localhost`, and `elfrun` at `10.0.2.15`), `/etc/hostname` and `/etc/resolv.conf`,
  mounted read-only over the root file system's as a container runtime does
  (`KERNEL_VFS_MOUNT_IDENTITY`: the Linux and Windows workers; macOS keeps its root's);
- the names `core/socket.c` reports for sockets.

Socket addresses follow it. A socket bound to `10.0.2.15` is in the instance's loopback network
(above): its host socket is on the host's loopback, and only the instance and published ports
reach it, as only the guest's own machine reaches its eth0 address. A socket that connects outside
reports `10.0.2.15` as its own address, with the host's port, whatever host address carries it
(an IPv6 one reports `::`, since eth0 has no IPv6 address). Its peer is the real destination.

DNS is consistent with the hook: the name servers of `resolv.conf` are outside addresses, so a
query to them is an ordinary UDP datagram to port 53, which reaches `KernelEgress.dns_query` first
and is then routed like any other. A guest that names a loopback name server reaches it too, and
the hook sees that query before the instance's loopback does; left alone, it goes to the instance's
socket on that port, or is dropped when there is none.

## Snapshots and restore

A proxied connection is host socket state plus a handshake on it; neither survives a snapshot
restore. The rule for when sockets are carried across a restore: a proxied TCP socket reports
`ECONNRESET` on its next use (what a peer that went away gives), and a UDP socket with an
association makes a new one on its next proxied datagram. Today no worker carries sockets across a
restore: a Windows fork child's sockets are closed (`90-known-defects.md`, threads and processes),
and a Linux fork child shares the parent's host sockets, so a proxied connection simply continues.
The handler itself is instance state and comes back with the instance.

## Limits

Loopback and identity:

- macOS has no loopback table, so its guest loopback is the host's and the identity's addresses
  are not its sockets'. The Windows ARM64 worker has no instance either.
- Windows has no `SO_EXCLUSIVEADDRUSE` probe: a TCP name whose host port is in `TIME_WAIT` stays
  taken until the host frees it.
- A socket that leaves the instance (a TCP socket bound to a guest address, then connected outside)
  takes a new host socket: options set on the host socket before are lost, and its local port is
  the host's.
- A guest IPv6 loopback name needs a host with IPv6.
- `/proc/net/tcp` lists listeners only; established and `TIME_WAIT` connections are not shown.
- `sethostname` is not routed to the identity; the identity is fixed at build time, the same in
  every instance.
- Published ports: the Linux worker only, TCP and UDP, at most 32 per instance; the guest port
  must be bound on the wildcard or `10.0.2.15`.
- The gateway reaches the host's IPv4 loopback only.

Egress:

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
