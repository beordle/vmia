# The guest's network: loopback, identity, egress

Purpose: give the guest a network of its own without a network stack of its own. Its loopback is
the instance's, not the host's (Loopback); it sees the same interfaces, addresses and names on every
host (Guest network identity); and the launcher decides, per destination, where traffic to the
outside goes (the handler, SOCKS5, DNS). The guest sees ordinary Linux sockets throughout and never
sees how its traffic leaves (a proxy, its credentials) or which host ports carry its loopback.

Code: `core/net/identity.h` (the identity, and `kernel_net_classify`: where an address is),
`core/net/loopback.h` (the instance's loopback table), `core/net/egress.h` (the egress interface,
the configured handler and its setting), `core/net/socks5.h` (the SOCKS5 client, pure),
`core/net/dns.h` (the DNS strategies and their rules), `core/net/dns_wire.h` (DNS messages),
`core/net/dns_map.h` (fake-ip's table of names), `core/net/socket.c` (where they meet the host socket).
Tests: `tests/core/test_loopback.c`, `tests/core/test_net_identity.c`, `tests/core/test_egress.c`,
`tests/core/test_dns.c`, `tests/core/test_socket_egress.c`, `tests/core/test_instance.c`,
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

**An IPv4 address on an `AF_INET6` datagram socket** is its IPv4-mapped address
(`::ffff:a.b.c.d`), as Linux's `udpv6_pre_connect`/`__ip6_datagram_connect` and `udpv6_sendmsg`
take it: `udp6_mapped_peer` (`core/net/socket.c`) rewrites the destination of `connect`, `sendto`
and `sendmsg` before anything else looks at it, so the class above, the loopback table, egress and
the host socket all see the mapped address. A socket with `IPV6_V6ONLY` refuses it, `connect` with
`EAFNOSUPPORT` and a send with `ENETUNREACH`, as Linux does; the option is the guest name's on the
instance's loopback (`loopback_option`) and the host socket's elsewhere. A stream socket does not
take one (`tcp_v6_connect`: the address is shorter than any IPv6 one, `EINVAL`). glibc's
`getaddrinfo` sorts its answers by connecting one `AF_INET6` datagram socket to each (RFC 6724
source selection); the worker refused IPv4 addresses there with `EINVAL`, so every IPv4 answer was
"unusable" and sorted after the IPv6 ones even on a host with no IPv6 route. Test:
`tests/linux/udp6_mapped.c` (check L), which says it skipped on a host with no IPv6 sockets (this
project's containers); what `getsockname` of such a socket connected to the loopback returns is
90-known-defects.md's ("A connected UDP socket's address on the loopback"). Run on a Linux host
only; the Windows and macOS workers share the code and were compiled only.

## No network stack in the runtime

External `AF_INET` and `AF_INET6` connections use host sockets. The instance handles local
connections on its own transport (see [38-loopback](38-loopback.md)). There is no userspace TCP/IP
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

UDP `recvmmsg` uses the same guest batch loop as AF_UNIX and calls the UDP receive path for each
entry. Address translation, datagram truncation and synthetic DNS replies follow `recvmsg`.
An error deferred by a partial batch lives in the open description's shared socket state,
where reads and `SO_ERROR` can consume it even after a process handoff.
UDP keeps `SO_RCVLOWAT` in that description for `getsockopt`. Readiness and receives remain
datagram-based even when a packet is smaller than the configured value.

TCP `sendmsg` gathers guest vectors for the host stream transfer. `recvfrom`, `recvmsg` and
`recvmmsg` track the requested receive length independently of each host window. A consuming
read checks the next writable span of the guest vectors and copies the received bytes before
waiting again. A mapping change can end the read at its committed prefix without consuming
bytes for the inaccessible destination. `MSG_WAITALL` continues until the requested count,
EOF, an error or a nonblocking retry. A peek copies the final view without advancing the
host queue. A plain stream read can consume queued bytes before a deferred error.
TCP `read` and `readv` enter the same receive loop through the open description's guest-vector
read operation. Core validates the address ranges of all imported iovecs, including empty
entries. The stream loop checks writable mappings as it copies incoming bytes.

The shared TCP description tracks whether `connect` has reported success to the guest.
Poll can observe the transport's completion before the application checks `SO_ERROR` or
retries `connect`. A successful retry reports completion once, even through an alias.
A zero-length TCP receive checks data, EOF or an error with a non-consuming host probe.
A zero-length file `read` or `readv` completes before entering the receive loop.

When the instance loopback table has no matching TCP listener, core completes a nonblocking
connection attempt with a refusal held in the open description. The first `connect` returns
`EINPROGRESS`; poll and epoll report the completion. `SO_ERROR`, stream I/O, or a `connect`
retry can consume `ECONNREFUSED` once. Reads see EOF after consumption until a `connect` retry
acknowledges the failed attempt and returns `ECONNABORTED`. An acknowledged attempt leaves
the description ready for a new connection. `connect(AF_UNSPEC)` can end the failed attempt
explicitly. A refusal that has yet to be read remains available once, and subsequent reads on
the disconnected socket report `ENOTCONN`. A new connection can begin immediately.

A private TCP bind takes a guest address lease owned by the open description. Core binds the
host socket when it starts listening or finds a listener for an outgoing connection. A refusal
before that point releases the lease even when another process holds the description.
`getsockname` can still report the old address. Published ports bind the host at `bind` time.
File aliases and socket settings stay with the description.

TCP `recvfrom` and `recvmsg` use the same stream receive loop for `MSG_TRUNC`. The receive
counts bytes without copying payload into guest memory. `MSG_PEEK` preserves the queue, and
`MSG_CTRUNC` on input does not affect payload copying. `recvmsg` can still return ancillary
information such as `TCP_INQ` after a truncating read. A zero-length truncating read observes
the same readiness, EOF and errors without consuming data.

Truncating reads keep the Linux receive count separate from the size of the temporary buffer.
A consuming read can reuse the buffer across host reads, and a peek sizes its native read from
the queued bytes. A `WAITALL` peek checks the queue once more after observing the end of the
stream, since data and FIN can arrive after the preceding peek.

TCP stores `SO_RCVLOWAT` in the shared socket description. A regular blocking read targets the
smaller of the threshold and the requested length. `MSG_WAITALL`, nonblocking I/O, timeouts,
and EOF still determine when a read can finish. A sleeping receive wakes at the queue threshold,
even if a partially copied read needs fewer additional bytes. Both local readiness and the
cross-process relay apply the same threshold to the host queue and continue to report EOF below
it. The relay can sample the threshold without taking the description lock. The macOS ARM64
instance promotes the socket description before a native fork. Both macOS ARM64 launch modes use the core poll and epoll implementation. The
instance provides shared descriptions and the cross-process readiness relay.

`SO_DOMAIN` and `SO_PROTOCOL` read the Linux identity of the open socket. Internet
descriptions already carry the guest family and transport type. AF_UNIX has protocol zero,
and netlink supplies the protocol selected when the socket was created.

`SO_LINGER` belongs to the shared open socket description. Core handles the Linux
two-integer ABI and keeps the timeout when the option is disabled. The TCP host adapter
applies linger to the native socket. Closing one alias leaves the connection open, and
the last native close applies the host's graceful or abortive close behavior. Winsock can
report an abortive close before exposing bytes that were already queued. Matching Linux's
read ordering on that provider would require retaining unread bytes before the reset,
with a receive queue shared by all holders of the open description.

Winsock also keeps reporting a reset after Linux would have consumed the socket error.
The host adapter peeks without reading the queue. Core remembers an observed peer FIN
and reports the reset error once per open description, including through `SO_ERROR`.
After FIN, reads keep returning EOF and a reset is reported as `EPIPE` to a write or
`SO_ERROR`. Once the error has been reported, the terminal hangup remains visible.

Darwin TCP sampling adds native read interest for hangup, including when the guest
requests only implicit errors. On hangup the host adapter uses a non-consuming peek,
with `EVFILT_READ` as a fallback when queued data hides the error from the peek. Core
uses the same socket readiness filter for local waits and the instance relay. If a
native read consumes the reset while completing a short guest read, core keeps it
pending in the shared description until the guest takes it. The same state preserves
the pending error when a Darwin read consumes it at EOF after FIN.
When Darwin processes FIN and the subsequent reset between observations, core can
see only the reset. The gVisor close-then-send cases can return `ECONNRESET` in that
window.

Each instance stores `tcp_rmem` and `tcp_wmem` in its shared transport area.
Writes to the IPv4 sysctl files update positive integers in order. A short write
updates a prefix and a bad field leaves prior successful fields in place.
New TCP sockets of either family sample the middle value. The [local transport](38-loopback.md)
uses the last value to cap automatic growth. Explicit buffer options lock their
respective directions. The first value is retained for readback. The pool does
not implement Linux memory pressure reclamation. Host TCP providers manage their
own native queues.

TCP `FIONREAD` uses the file ioctl path and reports the native receive queue size without
consuming bytes. Core supplies the Linux integer ABI, rejects listeners, and keeps SOCKS5
handshake bytes private.

`TCP_INQ` belongs to the shared open description and is inherited by accepted connections.
After each successful `recvmsg` entry, core emits the Linux `TCP_CM_INQ` control message from
the local or native queued byte count and the observed peer FIN. Peeking leaves the queue intact,
and a known FIN adds one to the hint. The control message follows the guest's buffer length
and reports truncation independently of data delivery.

The local transport timestamps coalesced stream data at enqueue when requested.
The Linux host can supply a TCP receive timestamp through its native `recvmsg` control
message. Core records the guest timestamp option on the open description, carries the
last timestamp across partial reads, and writes the guest timestamp before `TCP_CM_INQ`.
The timestamp describes packet arrival. Darwin exposes datagram timestamps, and the
Winsock timestamp interface is scoped to datagrams.

For UDP, core owns the timestamp option and selects the format when the guest reads.
The instance queue records arrival time as it accepts loopback datagrams and synthetic
DNS replies. Native ingress can supply arrival time through the host socket adapter.
Core attaches the accepted packet's time to the control message when enabled and saves
the last arrival for `SIOCGSTAMP` when disabled. A discarded relay packet leaves the
guest's timestamp history alone. Packets with no supplied arrival time carry no
timestamp control message.

UDP `FIONREAD` reports the payload length of the first guest-visible datagram. Core
uses the same admission, SOCKS5 framing and DNS queue order as receive. The size query
keeps the accepted packet queued and leaves the guest's arrival timestamp and deferred
error available. A zero result can also represent a queued empty datagram, which still
makes the socket readable. Host adapters supply the first native message's length when
the socket needs no guest-side filtering.

UDP shutdown directions belong to the shared open description and use the guest peer to
decide whether shutdown reports `ENOTCONN`. The requested directions take effect even
with that error, and reconnecting preserves them. The native socket stays available for
datagrams already queued or arriving after `SHUT_RD`. When the receive queue is empty,
a blocking read returns zero and a nonblocking read returns `EAGAIN`. The native queue
and the description's wake point feed the same blocking wait. The readiness relay
includes the guest shutdown flags so an epoll holder can see them without a socket FD.

UDP distinguishes the native connection, the guest peer, and the local bind. An
unconnected send without a destination still autobinds before reporting
`EDESTADDRREQ`. An explicit port zero autobinds and reports `EINVAL`, preserving
any pending error. Connecting to guest loopback port zero selects a local port and
enables implicit sends, while `getpeername` reports `ENOTCONN`.

Core records `ECONNREFUSED` on the shared socket description when a connected UDP
send targets port zero in the guest network, or its instance loopback peer has no
registered receiver. Readiness reports the error until a receive, send, or `SO_ERROR`
takes it. Darwin signals a pending native UDP error through read readiness. Core
latches the native error under the description lock and reports `POLLERR` from
shared state. The adapter checks actual queue input, including empty datagrams,
to distinguish an error wake from a packet wake. The same stored error feeds the
cross-process readiness relay, and a guest I/O call or `SO_ERROR` consumes it once.

Instance loopback UDP applies the receiver's peer filter before enqueue. Each committed
packet carries its guest source address and enqueue time in the receive queue owned by the
destination's open description: the description's endpoint of the instance's transport
(`core/net/inet_local_udp.c`, 38-loopback.md section 5), charged with Linux's truesize against
`SO_RCVBUF`. Packets accepted before a peer change remain queued. The
sender can close and its port can be reused while the packet still names its original source.
When the receiver closes, unread packets are reclaimed with that description's generation.
Blocked receivers and epoll waiters can observe queue readiness through the instance relay.

Synthetic DNS answers keep slots of their own and are read before the loopback queue. Each
loopback destination is bounded by its receive buffer as Linux bounds it (a datagram is dropped
once what is charged exceeds `SO_RCVBUF`), and by the transport's chunks. Excess packets can
be dropped after a successful UDP send. Native ingress and SOCKS5 traffic still arrive on the
host socket. The receive path checks committed guest packets and then the native queue.

An explicit UDP `SO_RCVBUF` setting stores the guest receive budget on the open description.
Core applies the Linux accounting multiplier and minimum. The Linux adapter reads back the
budget after the kernel applies its limits. Darwin reserves room for the source address and
timestamp metadata in its native receive buffer. The instance queue admits a datagram while
what is charged does not exceed the budget, so one may overshoot it, as on Linux. A native Darwin queue remains subject to its host high-water mark.

`sendmmsg` leases the socket once and uses its `sendmsg` provider for each message, including
AF_UNIX's control-message handling. Linux caps the send batch at 1024 entries. Core writes
each entry's byte count before counting it, and stops at the first error or short send.

The receive and send timeouts belong to the shared socket description. The worker takes one
monotonic deadline per socket transfer or accept/connect wait and passes the remaining time to
the host's readiness wait. A negative timeval second allows one attempt, and a zero timeval
leaves the wait unbounded. Finite waits return `EAGAIN` on expiry unless stream bytes have
already moved. A guest signal interrupts a timed call even with `SA_RESTART`.

## Socket accounting

`core/net/accounting.h` defines the shared counters. Every instance starts empty. A socket
description starts with its creator's filesystem UID and an optional account tag.
After the usual ownership checks, fchown updates the shared socket's UID and GID.
The new UID drives rule selection and untagged accounting. An explicit tag retains
its own UID.
Duplicate descriptors and holders in another process share the binding. Closing a socket
does not discard accumulated traffic. Consumers call `kernel_net_snapshot` to copy the two
interface totals and, optionally, the active UID and tag rows. Formatting and guest memory
access happen after the accounting lock is released.

* Local TCP counts progress inside `inet_local_socket.c`, so resuming a parked write skips
  bytes already charged. Host TCP counts at successful transfer, including the guest side
  of DNS. Proxy negotiation and headers are outside the guest payload.
* UDP uses the guest destination before routing and the restored source on receive. A
  consumed datagram counts at its original length, even when the caller's buffer truncates
  it. An empty datagram counts as one transfer. Peeks, errors, TCP EOF, AF_UNIX and Binder
  do not contribute.
* Counts describe socket payload. TCP units in packet columns are successful transport
  transfers. Segmentation, retransmission, ACKs and headers are invisible here. Receive
  accounting happens when a socket consumes data, so unread input does not advance it.
  The instance lock serializes updates. No packet capture or additional payload copy is
  involved. Counters are transient and reset on a fresh instance.

Linux reads interface totals from `/proc/net/dev`. Android's `/proc/net/xt_qtaguid` view
also exposes `iface_stat_all`, `iface_stat_fmt`, per-UID `stats` and a write-only `ctrl`.
The control commands are `t FD [TAG [UID]]`, `u FD`, `s SET UID`, and `d TAG [UID]`.
Tags are decimal with the lower 32 bits clear. Tag zero is the UID total, which includes
all tagged traffic. Do not sum tagged rows with their parent. Set 0 and 1 are independent.
Deleting a UID invalidates its tag references even if the same slots are reused.
The caller sees its own rows unless it is root or in the stats group (3006). Root and
the accounting group (3007) may attribute traffic to other UIDs and change sets.
This subset omits the legacy device's process tracking and the control file's tag listing.

The 2048 account slots are shared by UID totals and tag rows. At capacity an explicit
allocation returns ENOSPC. Completed traffic still contributes to interface totals.
`kernel_net_snapshot` exposes the count of transfers that lacked a UID row. Trace
`resource.limit` with pool `net.accounts` for exhaustion. Deletion frees capacity.

Darwin reads the same interface totals from the six-element `CTL_NET / PF_ROUTE / 0 /
family / NET_RT_IFLIST2 / index` sysctl. Index 0 requests all interfaces. The virtual
links are lo0 and en0, matching the Darwin device names. The response contains
`RTM_IFINFO2` and the configured IPv4 and IPv6 address records. It does not enumerate
host interfaces or multicast memberships.

The Linux 64-bit xtables adapter in `core/net/xtables.c` consumes the same successful
transfers. Each instance owns separate IPv4 and IPv6 `raw`, `filter`, `mangle` and `nat` tables and one pool of 64
named quotas. The control socket requires CAP_NET_RAW and table operations check
CAP_NET_ADMIN in the initial user namespace. All access stays inside the instance. There
is no host raw socket or host firewall access. The control descriptor is process-local.

* libiptc reads GET_INFO and GET_ENTRIES, then uses REPLACE and ADD_COUNTERS. The
  replacement and query structures have different layouts. Validate all entry boundaries,
  policies and jumps before swapping a table. Reject cycles, excessive traversal and
  unsupported matches or verdicts. A changed entry count returns EAGAIN. The old counters
  go back to the caller in rule order. Each table holds at most 64 KiB of entries.
* The matches and targets are a table of what Linux's x_tables registers (`kinds` in
  `xtables.c`): name, revision, size, families, the protocol a rule must name, the one table and
  the hooks it may be reached from. Matches: `owner` 1, `mark` 1, `quota2` 3, `policy` 0, `tcp`
  0, `udp` 0, `icmp` 0 (IPv4), `icmp6` 0 (IPv6), `connmark` 1, `state` 0, `u32` 0. Targets: the
  standard verdicts and jumps, `ERROR`, `MARK` 2, `CONNMARK` 1 and 2, `NFLOG` 0, `TCPMSS` 0,
  `REJECT` 0 (each family's). `IPT_SO_GET_REVISION_MATCH`/`_TARGET` return the best revision
  there is (`xt_find_revision`), `EPROTONOSUPPORT` for another revision of a name there is,
  `ENOENT` for a name there is none of. A replacement is checked as each extension's checkentry
  does: a match or target of another protocol than the rule's (`tcp` for `-p udp`) is EINVAL;
  `tcp`, `udp`, `icmp` and `icmp6`'s inversion flags; `u32`'s test counts; `REJECT` only in
  `filter`, never with an echo reply, a TCP reset only for TCP; `NFLOG`'s flags and a terminated
  prefix; `TCPMSS` only after a SYN match, its path-MTU clamping only reached from FORWARD,
  OUTPUT or POSTROUTING (the hooks each rule is reached from, `check_hooks`, are
  `mark_source_chains`' comefrom). A verdict other than a jump, ACCEPT, DROP, QUEUE or RETURN is
  EINVAL; QUEUE is EOPNOTSUPP (there is no queue). A built-in chain's policy stays ACCEPT.
* INPUT and OUTPUT use the socket owner, interface, protocol and payload length. The
  initial mark for OUTPUT comes from SO_MARK on the open socket description. A mark
  set through a duplicate or SCM_RIGHTS is visible to every holder. Accepted connections
  inherit their listener's mark. Setting it requires CAP_NET_ADMIN or CAP_NET_RAW.
  INPUT starts with zero. MARK changes only the current transfer. The adapter never
  passes marks to host sockets or selects host routing tables.
  The adapter handles chain calls, RETURN, ACCEPT, owner UID and socket existence, local
  marks, absence of IPsec and named quota2 matches. A transfer is a flow's data, not a packet:
  `tcp` matches it when its ports are all ports and its flags test holds for ACK|PSH (never SYN,
  FIN or RST), `udp` when its ports are all ports, `state` when it names ESTABLISHED, `connmark`
  against a connection mark of 0; `u32`, `icmp` and `icmp6` never match. `CONNMARK`, `NFLOG` and
  `TCPMSS` go on to the next rule doing nothing (no connection-tracking entry, no log message, no
  SYN). DROP and REJECT end the transfer's traversal of every table, as a dropped packet's,
  but the transfer has already happened at commit: the tables count it and the instance does
  not drop or refuse traffic (netd's firewall chains, Data Saver's REJECT, StrictMode's
  penalties are accepted and counted, not enforced). The `nat` table takes rules (its chains,
  jumps) and no transfer traverses it: there is no address translation. The transport has no forwarding
  path, so FORWARD receives no transfers. Receive traverses raw PREROUTING,
  mangle PREROUTING, mangle INPUT and filter INPUT. Send traverses raw OUTPUT,
  mangle OUTPUT, filter OUTPUT and mangle
  POSTROUTING. Marks carry across these hooks for accounting. There is no second
  route lookup after a MARK at transfer commit. Enforcing DROP and REJECT, connection tracking
  and NAT remain undone. Check: `tests/linux/xtables_restore.sh` (check L,
  `shadow-xtables-restore-native` and `shadow-xtables-restore`) restores netd's rules with the host's
  iptables-legacy, and rules x_tables refuses, natively in a network namespace and under the
  worker, and compares what iptables-save reads back.
* A quota stays live across table replacement while any family or table still references it.
  The last reference removes `/proc/net/xt_quota/NAME`. A stale descriptor cannot modify
  a new quota of the same name. Crossing zero sends one legacy ULOG notification on
  NETLINK_NFLOG group 1 after releasing the table lock, with the hook that exhausted the quota. Netlink SO_PASSCRED delivers
  SCM_CREDENTIALS on recvmsg, including for these kernel-originated notifications.

Run `python3 -B tests/net/accounting.py /path/to/vmia` on Apple Silicon (check I). It
exercises the Linux HV guest, a TCP peer on the host's loopback via 10.0.2.2, capacity
tracing, xtables lifecycle and notifications, and a freestanding Mach-O using the Darwin SDK's routing structures. The
core test `test_net_accounting` also checks instance isolation and slot reuse.

## The handler

`Instance.egress` (`core/instance.h`) is a `const KernelEgress *`; NULL sends every destination
directly, exactly as before this change. It belongs to the instance: every process of an instance
uses the same handler, and a fork child gets it again from the launcher's setting (Windows: the
`PART_EGRESS` part of the fork snapshot; Linux: the child is a `fork` of the worker). State a
handler builds up (fake-ip's names) is the instance's, in memory all its processes share
(`Instance.dns_map`), and lives as long as the instance, not as one process. The socket keeps only
its own connection state (`SocketEgress` on the `SocketObject`).

The handler is consulted:

| Call | Transport | When |
| --- | --- | --- |
| `connect` of a TCP socket | `KERNEL_EGRESS_STREAM` | each `connect` |
| `sendto`, `sendmsg` of a UDP socket | `KERNEL_EGRESS_DATAGRAM` | each datagram with an address |
| `connect` of a UDP socket | `KERNEL_EGRESS_DATAGRAM` | sets the route its later `send`s use; to port 53 with a DNS hook, each query instead (DNS) |

It is not consulted for destinations that are not outside (above: loopback, the unspecified
addresses, the guest's own address and the gateway), for `AF_UNIX` sockets, nor for `bind`, `listen`
and `accept`: incoming connections come only from the instance and from published ports (Loopback).

For each destination `route` answers one of:

- `KERNEL_EGRESS_DIRECT`: the plain host socket, as without a handler.
- `KERNEL_EGRESS_PROXY`: through the proxy `route.proxy`: a SOCKS5 server, or an HTTP proxy's
  `CONNECT` (below), which has no way for datagrams: the configured handler refuses UDP through
  one (`ENETUNREACH`).
- `KERNEL_EGRESS_REFUSE`: the call fails with `route.error`, a Linux errno the handler picks. The
  configured `deny` uses `ENETUNREACH`, what a host with no route outside returns; a policy that wants the guest to see an administrative block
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
http://[USER[:PASSWORD]@]HOST:PORT      every non-local TCP destination through this HTTP proxy's
                                        CONNECT; UDP refused (ENETUNREACH)
ws://HOST[:PORT]/[PATH], wss://...      every non-local TCP destination as a stream of this Wisp
                                        relay; UDP refused (ENETUNREACH); the WebAssembly host's
                                        only (40-wisp.md)
```

`HOST` is a numeric IPv4 address or a bracketed IPv6 one; `USER` and `PASSWORD` may use `%XX`
escapes; a trailing `/` is allowed, as proxy URLs often have one.

**One model on every host.** The setting alone says whether the guest has a network and how it
leaves: unset, the guest reaches the network directly, with no proxy to set up, on Linux, Windows
and macOS alike. No host has a second switch for it: the macOS worker is always signed with the
network entitlements (`host/darwin/sandbox.plist`), and the Windows launcher gives the worker's
AppContainer its network capabilities unless the setting is `deny`
(`kernel_egress_reaches_outside`), where the container then keeps the worker off the network as
well as the handler refusing it. Every host reads the same variables, `ELFRUN_EGRESS` and
`ELFRUN_DNS` (the Windows launcher's `--egress` and `--dns` take precedence over them), and
without DNS rules a proxy setting gets the same default everywhere (`kernel_egress_set_dns`, DNS
below): `localhost answer:127.0.0.1,::1; fake-ip`, so the proxy resolves the guest's names (a Wisp
relay's default is `localhost answer:127.0.0.1,::1; remote:8.8.8.8/tcp`, 40-wisp.md section 4); `""`
asks for no rules. A richer handler (per-destination rules) implements `KernelEgress` itself; nothing in
`core/net/socket.c` assumes the configured one.

- Linux worker: `ELFRUN_EGRESS`. The worker reads it, overwrites the value in its own memory and
  removes it from the environment before the guest starts, so the guest's `environ` and
  `/proc/self/environ` never hold it.
- Windows launcher: `elfrun run --egress SETTING`, or `ELFRUN_EGRESS` from its environment,
  passed to the worker in the options section (`windows/worker_options.c`), not on a command line.
- macOS worker: `ELFRUN_EGRESS`, or `VMIA_PROXY`, the desktop app's name for it (which also takes
  `socks5h://`).

A setting the worker cannot read stops it before the guest runs (status 125).

**Credentials.** The username and password are in the worker's memory, which on the in-process
engines is the guest's address space too: a guest that reads arbitrary host memory could find them.
They are not in any guest-visible file, environment variable, argument or socket option. A proxy
whose credentials must not be exposed to the guest at all needs an out-of-process proxy (a
`localhost` relay that adds them) or an engine that isolates host memory.

### No network on the host

`deny` is a guest that has sockets and a loopback but no route outside, as a Linux machine whose
only interface is `lo`: `socket` succeeds, `connect` and `sendto` to any destination that is not
the instance's own fail with `ENETUNREACH` (the handler's `REFUSE`), `bind` to an address other
than loopback or the wildcard fails with `EADDRNOTAVAIL`, and `127.0.0.1` and `::1` work as with
any other setting, since the loopback is core's own (Loopback, below). `tests/linux/net.c denied`
checks it all, and the native run is its oracle in a network namespace whose only interface is
`lo` (`unshare -rn`, with `lo` up); `tests/net/run.sh` also runs `loopback all` (TCP and UDP
across `fork`, both families) and `net options` under `deny` (check L).

Under `deny` the worker's OS sandbox makes sure the worker itself, even taken over by the guest,
reaches nothing either (45-sandbox.md): on Linux the broker refuses `AF_INET`/`AF_INET6`
`socket()` (`BIO_SOCKET`), and the seccomp filter kills a direct one; macOS's sandbox profile has
no network. So core's sockets cannot be the host's there. `core/net/socket.c` still keeps a host
socket for every TCP or UDP socket (`KernelHostNet.open`), which a socket on the loopback holds
but never moves data through. The host's backend makes those sockets without a host:

- `host/common/offline_net.c` is a host with no network, the primitives of `core/net/host_net.h`
  over a table of numbered sockets (`HostOfflineNet`): each keeps its family, type, options (read
  back as set) and the address it bound (loopback or the wildcard); a connection to loopback is
  `ECONNREFUSED`, anything else `ENETUNREACH`; nothing arrives, and a listener has no connection
  waiting. It holds no Linux semantics (those stay in `core/net/socket.c`, unchanged) and no host
  call, so every host can link it. Two do: the WebAssembly host's backend
  (`host/wasm/host_net.c`), which has no sockets of its own and keeps a Wisp relay's streams on top
  of it (its `WasmRelay` beside each number), and the POSIX one.
- `host/posix/host_net.c` takes it when the worker says the instance reaches nothing outside
  (`posix_host_net_set_offline(!kernel_egress_reaches_outside(...))`, from the Linux worker's
  `configure_egress` and macOS's `darwin_guest.c`, before any guest socket). From then on `open`
  makes the table's sockets; every other primitive hands a number of the table to it and a
  descriptor to BSD sockets.

**Why a dispatch by number, not a backend per instance.** `kernel_host_net` is one constant table
per host, and `core/net/socket.c` reads its `quirks` and calls it in about a hundred places, many
with a bare handle. Choosing a second table at instance setup would mean a writable pointer behind
all of them, and the offline table would then need each host's quirks (`KERNEL_NET_FORK_COPIES`
on POSIX, where a fork copies the worker's memory and so the table, as it copies descriptors; not
on WebAssembly), and every host-side reader of a socket's handle (the native poll of
`host/posix/host_events.c`, the SIGIO and SIGURG watch of `host/linux/signals.c`, the broker's
socket export) would still have to tell the two kinds apart. The POSIX backend owns its handle
space instead: the table's numbers start at `HOST_OFFLINE_NET_POSIX_BASE` (`0x80000000`), whose
low 32 bits read as a negative `int`, so no descriptor is one, and a cast that slips through is
one `poll(2)` skips and any other call refuses with `EBADF`. The host-side readers ask
`posix_host_socket_fd`, which gives `-1` for one. Core does not know which kind a socket is, and
the decision is still core's (`kernel_egress_reaches_outside`), made once by the worker that
assembles the host and core. A wait on one (`KernelHostNet.wait`) ends at once if it is ready
(writable) and otherwise sleeps on the rest: nothing but core changes it, and core wakes its own
waiters.

Not done, and not run:

- A TCP or UDP socket cannot go to another process with `SCM_RIGHTS` under `deny`: the table is
  the process's, and the broker's export refuses one (`EOPNOTSUPP`, `linux_broker_export_socket`;
  macOS's `unix_host_handle` does not offer one). Across `fork` it is inherited, as a copy.
- A published port (`-p`) is not reachable from the host under `deny` on Linux and macOS: its host
  socket would have to be a real one, which the sandbox forbids (before, `socket()` failed with
  `EACCES` there). Windows gives the AppContainer its network for a published port instead
  (Published ports, below) and makes real sockets.
- The gateway (`10.0.2.2`) is the host's loopback; under `deny` a connection to it is
  `ECONNREFUSED`, as on the WebAssembly host.
- Windows does not use the table: its AppContainer without network capabilities still makes
  Winsock sockets. macOS: compiled only, not run on a Mac.

## HTTP CONNECT (RFC 9110 section 9.3.6, RFC 7617)

For a network that offers only an HTTP proxy (a corporate one, a sandbox's), `core/net/http_connect.h`
is the same kind of pure state machine as SOCKS5's: it writes `CONNECT HOST:PORT HTTP/1.1` with a
`Host` header and, when the setting has a username, `Proxy-Authorization: Basic`, then reads the
reply's header a byte at a time up to its empty line, so that nothing of the tunnel (a server that
speaks first) is taken from the socket. A `2xx` status makes the socket a plain host socket, as a
SOCKS5 success does; anything else becomes the errno a SOCKS5 reply would give: `403` (the proxy's
rules) and `407` (credentials) `EACCES`, `504` `ETIMEDOUT`, others `ECONNREFUSED` (`502` and `503`
are what proxies answer for a refused destination); a reply that is not HTTP is `EPROTO`.

`core/net/tunnel.h` puts both behind one interface, which `core/net/socket.c` drives: the
blocking and nonblocking connect, polling and `SO_ERROR` below hold for either. The destination is
an address or a name (fake-ip's), which the proxy resolves. HTTP has no UDP association, so a UDP
socket's datagrams have no route through it; DNS needs the default rules (fake-ip) or `direct:`,
and `remote` needs a SOCKS5 server.

## Who makes a proxied connection: the broker

A TCP connection is the open socket description's, not a process's. On Linux the `struct sock`
holds its state (`sk_state`, `sk_err`), the kernel makes the connection in the background
whichever process waits, and any holder may pass the descriptor on in any state (`fork`,
`SCM_RIGHTS`): Wine's server makes a client's nonblocking connect and hands the descriptor over at
once. A direct connection is made by the host's kernel the same way, so it needs nothing of the
runtime. A proxied one needs the handshake above, which is the runtime's own protocol layer: it
must belong to the description, and something must move it along when no guest call does.

That something is the instance broker (13-broker.md): the one host process of the instance that
is no guest process and outlives every one of them, which already acts for the instance where no
guest call is in progress (the realtime clock's changes for timerfd). It dials:

- A member asks with `KERNEL_BROKER_DIAL` (the description, a serial for this attempt, the
  socket's family and the destination); the reply only says the dial started.
- The broker opens a host socket, connects it to the proxy of its own configuration (it reads
  the egress setting itself; a member never names the proxy or its credentials), and runs the
  handshake in its event loop (`core/net/dialer.h`: pure, the host brings the socket calls).
- Done, it keeps the connected socket as the description's data socket (the same pin that
  `EXPORT_SOCKET` makes, reaped when no process holds the description), and publishes the result
  in the description's shared state (`KernelSocketDial`: state, error, serial), then notifies the
  description's wake point.
- Each holder takes the connection when it next looks (`FETCH_SOCKET`) in place of its host
  socket: from then on reads and writes go to the host socket, as for a direct connection.
- Until then the socket is neither readable nor writable, `SO_ERROR` is 0, `getpeername` is
  `ENOTCONN`; a failure is reported once, as `sk_err` is, by `SO_ERROR` or the next call. A new
  `connect` after a failure is a new dial on a new host socket.

Everything else that speaks to the proxy goes the same way, so that a member never needs the
proxy's credentials (the Linux worker wipes them once it has read the setting; the Windows
launcher gives the worker the setting without them, `kernel_egress_strip_credentials`):

- A UDP socket's SOCKS5 association is a dial with `UDP ASSOCIATE`: the connection to the server
  becomes the description's control socket at the broker, which lives as long as the description,
  and the relay it names (the server's own address when it names none) goes into the
  description's state, where every holder sends its datagrams. The holder that needs it waits for
  it, as before.
- A DNS query that goes on over TCP through the proxy (`remote:SERVER/tcp`, and the stream answer
  path) uses a kernel socket, as Linux's in-kernel users have theirs (`sock_create_kern`): an open
  description that no guest descriptor names, which the broker connects, and which the querying
  process uses for the exchange and lets go of.

The broker trusts nothing the members share: it writes the result but decides nothing from
shared memory. A member that cannot reach a broker (hosts without one) runs the same handshake
itself from its system calls, and such a socket cannot leave its process while it runs.

State: the Linux broker dials in its poll loop (`host/linux/broker.c`, with
`host/posix/dialer_host.c`); the Windows broker on a thread of its own, woken over a loopback
connection (`host/win32/broker.c`, `host/win32/dialer_host.c`), with the launcher's egress setting.
A broker without a proxy (a Windows `--restore` without `--egress`) answers `-ENOSYS`, and the
member makes the handshake itself. The macOS supervisor dials in its poll loop
(`host/darwin/instance_jobs.c`, `host/darwin/instance.c`) with the same `host/posix/dialer_host.c`.
macOS moves sockets between processes as held host descriptors (`HOLD`, `FETCH`) rather than as
the description's socket at the broker, so the supervisor keeps a connection it made as a hold,
whose id the description's state carries (`KernelSocketDial.hold`) and the last holder releases;
and since it keeps no writable mapping of the instance, it maps the instance to publish the result
and lets go of the mapping, as it sets the camera's state. The macOS paths are checked by
compilation only here.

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
- The Linux x86-64 and Windows x64 workers share the relay address in the open description
  (`core/net/socket_state.h`). The first holder to use the proxy negotiates the association.
  The broker keeps its native TCP control socket until the last holder closes or exits.
  Every holder sends on the inherited UDP data socket. Windows gives the control socket to
  the broker with Winsock duplication and Linux passes its FD over the broker channel.
- The association is made synchronously, also on a nonblocking socket: the first `sendto` waits for
  the handshake (with the locks dropped). A UDP send that returned `EAGAIN` until the association
  was made would surprise programs that expect UDP sends never to block.

### BIND

Not supported: `listen` and `accept` stay local; a guest server is reachable from the host only at
a port the instance publishes (Loopback).

## DNS

There is no resolver in the runtime and no stack to put one in. DNS is controlled where every
other destination is, at the socket calls: a query is a message to port 53, and the kernel sees it
on its way out.

### The hook

`KernelEgress.dns_query` sees every query first, before any route:

- each UDP datagram to port 53, also one to a loopback name server (a `127.0.0.53` stub in
  `resolv.conf`) and one on a socket the handler would send directly. A UDP `connect` to port 53 is
  not routed: it records the peer, and each query the socket then sends reaches the hook;
- each message of a TCP connection to port 53 outside (the stream answer path, below).

It gets the message, how it came (`KernelEgressDns.transport`) and the name server the guest asked,
and returns a `KernelEgressDnsVerdict`:

| Verdict | What happens |
| --- | --- |
| `PASS` | the query is routed as any message to that server (`route`: direct, proxy or refuse) |
| `ANSWER` | `answer[0..size)` is the reply: the socket receives it from the server the guest asked (the next `recvfrom`; the socket polls readable), or reads it framed on the TCP stream |
| `FORWARD` | the query goes to `server` along `route`, over `transport`: by UDP (directly, or by the socket's UDP association), or by a TCP exchange of its own (directly, or by a SOCKS5 CONNECT). The guest receives the reply from its own server |
| `DROP` | nothing is sent and nothing comes back (not a query at all) |

A negative errno fails the send. A UDP query forwarded to another server is answered by that one;
the socket remembers which server stands in for which (`EgressStandIn`, the last four), and a reply
from the stand-in comes to the guest from the server it asked, past the filter of a connected
socket. A query forwarded over TCP is a whole exchange, waited for with the process locks dropped
(5 seconds a step); when the query came over UDP its reply is cut to the client's UDP size (with TC
set, so that it asks again over TCP); a failed exchange is answered `SERVFAIL`.

### The stream answer path

When the handler has a DNS hook, a TCP `connect` to port 53 of an outside address is not routed:
it succeeds at once, and the guest socket's host socket becomes one end of a host stream pair
(`socketpair` on POSIX, a connection over the host's loopback on Windows), put in its place as
`loopback_leave` does (`replace_handle`); the kernel keeps the other end (`SocketEgress.replies`).
What the guest writes is taken apart into messages by their 2-byte length; each goes to the hook
(`transport` `STREAM`), and its reply, framed alike, is written to the other end, where the guest
reads it. A message the hook passes or forwards is exchanged with the server over TCP (above).
Reads, readiness and close are the pair's own. `getpeername` is the server the guest asked;
`getsockname` is `10.0.2.15` with port 0, since no host port carries the connection.

### Strategies and the rule chain

The configured handler (`kernel_egress_parse`) has a DNS hook, which applies rules
(`core/net/dns.h`) to each query. The rules know no particular strategy: a strategy
(`KernelDnsStrategy`) takes a parsed query (name, type, class, id) and decides one of four things
(`KernelDnsVerdict`):

- **answer**: records of the type asked (none: no data of that type);
- **forward**: as it is, by the route (`PASS`), through the proxy or from the host;
- **rewrite**: ask for another name (a CNAME chain in the answer, at most 8 deep), or ask another
  name server;
- **refuse**: `NXDOMAIN` or `REFUSED` (`SERVFAIL` when a strategy cannot answer).

Rules compose strategies as an ordered chain: each matches names and query types and names a
strategy; the first that matches decides; a query no rule matches goes on as it is. Built in:

| Rule | Strategy |
| --- | --- |
| `fake-ip[:POOL[,POOL6]]` | an address of `POOL` (default `198.18.0.0/15`, RFC 2544's benchmark network) for each name, and of `POOL6` for AAAA when given; no data of other types. TTL 60 |
| `answer:ADDRESS[,ADDRESS]...` | these addresses (A for IPv4, AAAA for IPv6), TTL 300 |
| `ADDRESS NAME...` | a hosts-file line: `answer` for each name; later lines for a name add addresses |
| `nodata`, `nxdomain`, `refuse` | no records; no such name; `REFUSED` |
| `forward` | as it is, routed as any datagram |
| `remote[:SERVER]` | through the egress handler's SOCKS5 server, to `SERVER` or the guest's own |
| `direct[:SERVER]` | from the host, to `SERVER` or the guest's own, never through the proxy |
| `alias:NAME` | `NAME`'s answer, behind a CNAME |

`SERVER` is `IPV4[:PORT]` or `[IPV6][:PORT]` (port 53 by default), then `/udp` (the default: UDP
ASSOCIATE through a proxy) or `/tcp` (a TCP connection, through a proxy by CONNECT). A query that
came over TCP goes on over TCP. A new strategy is a new entry of `kernel_dns_strategies`.

DNS messages are read and written in one place, `core/net/dns_wire.h`: bounds-checked throughout,
a name at most 255 bytes on the wire with labels of at most 63, and every compression pointer
pointing before the place it is read at, so no message can make the reader loop or overrun. A
malformed query is answered `FORMERR`, another opcode `NOTIMP`, a response is dropped, and a class
other than IN is passed on. A UDP reply larger than the client's size (512, or its EDNS size) is
cut to the question with TC set.

### fake-ip

fake-ip answers each name with an address of a reserved pool and keeps the pair in the instance's
table (`core/net/dns_map.h`): one index per name, the IPv4 address the IPv4 pool's base plus the
index, the IPv6 address likewise. `route` maps a connection to such an address back to the name and
hands the proxy the name (SOCKS ATYP 3), which the proxy resolves; the guest goes on seeing the
fake address. An address of the pool that no name has (any more) is refused, `EHOSTUNREACH`. So
fake-ip needs egress through a proxy, either kind (the setting is refused otherwise); `remote`
needs a SOCKS5 server, which carries its queries.

The table holds 4096 names; when it is full, the name used longest ago gives its index up. It is
instance state, plain memory without pointers, so it lives in `KernelInstanceShared` beside the
process table and the loopback table, with a lock word of its own (`dns_lock`), taken as the
loopback table's is (`kernel_ptable_lock_word`: taken over from a holder whose host process is
gone). Every process of the instance, also one that is a host process of its own, therefore agrees
on every name. A snapshot keeps the table (`SNAPSHOT_DNS_MAP`, 11-snapshot.md); a restore needs the
same pools and refuses otherwise.

The rules are configuration, an immutable value every process reads alike; what fake-ip gave out is
the table's, which the rules do not hold. So the rules can be replaced as a whole later (from the
instance's control channel, the broker) while every mapping a guest may still use stays.

### The answer cache

musl keeps no answers, and every process of a pipeline resolves again; through a proxy each lookup
that leaves costs a CONNECT and a TCP exchange (in the browser, a Wisp stream over a WebSocket on
top). So the instance keeps the replies name servers gave (`core/net/dns_cache.h`) and answers the
next identical query from them, in any of its processes.

**What it holds.** Replies that came back from a name server outside: those of a `FORWARD`
(`remote:`, `direct:`, a rewrite to another server) and of a `PASS` the handler routes (a query no
rule decided, to a server that is not the guest's own loopback). Synthetic answers (fake-ip,
`answer`, `nodata`, `nxdomain`, a hosts line) are local already and never go in. The cache works
only where the handler has DNS rules, since without them there is no hook (a guest with no
`--dns` and direct egress sends its queries as any datagram, untouched).

**Key.** The question in lower case (name, type, class), the query flags that change the answer
(RD, CD, whether it has EDNS, DO), and the upstream: the name server's address and port and the
path to it (direct, or through the proxy). Two rules that send one name to different servers, or to
one server by different paths, never share an entry; `remote:8.8.8.8` and `direct:8.8.8.8` are two
entries. A query with EDNS options (a cookie, a client subnet) or other records (TSIG) is not
cached: its answer depends on more than the key (`dig` sends a cookie and is always asked anew).

**Ownership.** The instance's, as fake-ip's table: plain memory without pointers in
`KernelInstanceShared` (`dns_cache`, zeroed is empty), one operation at a time under a lock word of
its own (`dns_cache_lock`, `kernel_ptable_lock_word`), reached through `Instance.dns_cache`
(`KernelDnsCacheAccess`), which each host gives the handler (`kernel_egress_attach`). The handler
itself stays pure: the socket gives it the monotonic clock (`KernelEgressDns.now`).

**Hits.** The stored reply with the guest's id, the guest's question byte for byte as it sent it (the
letter case of a 0x20 resolver; the reply's own question has the same length, the names being equal
but for case), and every record's TTL less the whole seconds it spent in the cache (an OPT record's
TTL field is flags, left alone). Owner names that are compression pointers to the question read in
the guest's case too; others keep the server's. A UDP client still gets the reply cut to its size,
with TC (`kernel_dns_truncate`), and asks again over TCP, where the same entry answers whole. A hit
is on the trace as `-> cache`.

**Lifetimes.** Only `NOERROR` and `NXDOMAIN` replies whose question is the query's, without TC, are
kept. A positive reply lives as long as the least TTL of its answer records (and of an SOA in its
authority section, min(TTL, MINIMUM)), at most an hour (`KERNEL_DNS_CACHE_TTL_MAX`, 3600 s: a stub's
cache should not outlive what a long-running guest expects of a change upstream; systemd-resolved
and nscd cap alike). A negative reply (NXDOMAIN, or NOERROR without answer records: RFC 2308) lives
min(SOA TTL, SOA MINIMUM), at most five minutes (`KERNEL_DNS_CACHE_NEGATIVE_MAX`, 300 s); without an
SOA it is not kept (RFC 2308 section 5). A lifetime of 0 is not kept. `SERVFAIL`, `REFUSED`, the
rest, and truncated replies are never kept, not even briefly: most of them are the transport's
failure here (the `SERVFAIL` the kernel itself answers for a failed exchange among them), and the
next query should try again.

**Size.** At most 1024 entries (`KERNEL_DNS_CACHE_ENTRIES`), the replies in an arena of 1 MiB
(8192 blocks of 128 bytes; a reply is a chain of blocks, by index), a reply of at most 1232 bytes
(`KERNEL_DNS_CACHE_REPLY_MAX`, the EDNS size that needs no fragments); a larger one is not kept.
An A or AAAA reply takes one block, so 1024 typical entries use an eighth of the arena; the arena
bounds the worst case (819 replies of 1232 bytes). When either runs out, an expired entry goes,
else the one used longest ago (LRU). With the entry headers the cache is about 1.4 MiB of the
instance's shared memory, touched a page at a time as it fills.

**Coalescing.** A miss claims a pending entry for the caller's exchange. When that is an exchange of
the kernel's own over TCP (`remote:…/tcp`, `direct:…/tcp`, a query that came over TCP), an
identical query of any process meanwhile is told `CACHE_BUSY`; the socket waits for the instance's
wake point `dns_settled` (`KernelWakePoint` in the shared memory, as any shared object's; the
socket keeps its watch, `dns_watch`), asking again each time it rings, at most `DNS_WAIT_MS` (5 s,
kept across runs again), and then asks alone. A UDP query's send, which has done nothing yet,
parks on it (core/event/park.h: its waiter stays on the watch's queue, and the run again asks
anew), which an M:1 host (WebAssembly) needs, since the ring reaches a parked waiter as any wait
queue's; the stream answer path, whose write took the guest's bytes already, waits in place with
the locks dropped. The claimant's own exchange parks too (`DnsExchange`); its run again finds its
own pending entry (the same id) still its claim, not `BUSY`, and settles nothing until it ends. The claimant settles the entry when its exchange ends (`KernelEgress.dns_reply`:
the reply kept, or not kept, or the exchange failed) and rings the point. A claimant that never
comes back (its process died) is forgotten after 10 s. musl's A and AAAA are two keys and go
upstream side by side; musl's query to each name server of `resolv.conf` at once is one key when a
rule names the server, and coalesces. A UDP query that goes on as a datagram is not held: its
pending entry only says which reply to expect (the query's id), and a datagram from port 53 of
that server with that id and question is kept (`dns_reply` with no query, from the socket's
receive path, after copying it out of the guest's buffer); a reply nobody in the instance asked
for is not.

**Setting.** A statement of the rules, not a rule: `cache:N` keeps at most N entries (0..1024),
`cache:off` (or `cache:0`) none; without it, 1024. It takes no pattern or type.
`--dns 'cache:off; remote:8.8.8.8/tcp'`.

**Snapshots.** Not saved, as the loopback table is not: lifetimes count on the monotonic clock of
the live instance, and a restored instance asks again. It is in the shared memory's transient part
(11-snapshot.md, "实例的共享状态").

**Upstream connections.** Each exchange over TCP still opens its own connection (through a proxy:
the CONNECT and its handshake). Keeping one connection to each upstream and pipelining queries on
it (RFC 7766) is designed below ("Reusing the upstream connection") and not built. The query and
its length prefix go out in one write (`DnsExchange.out`), so an exchange does not wait 40 ms for
a delayed ACK (Nagle).

### Reusing the upstream connection (designed, not built)

What a reused connection needs, and why it is not part of the cache:

- **Who owns it.** A connection is a host socket, and a host socket belongs to one host process.
  Instance-wide, it would have to be the broker's (13-broker.md), which already makes every proxied
  connection: a new broker request "exchange this DNS message on your connection to SERVER along
  ROUTE" on each host (the Linux broker, the Windows launcher, the macOS supervisor), answered
  asynchronously, with the broker reading replies and handing each to its asker by id. That is a
  protocol of its own on three hosts and is the right place for it; it is not done here.
- **Per process instead.** Without the broker, a process can keep one connection per (server,
  route) in its own state: a fork child must forget it (the inherited descriptor is the parent's
  stream, and two readers of one stream lose replies), exec drops it, and a snapshot does not
  carry it (it is a proxied connection, `ECONNRESET` after restore). Threads of the process share
  it: queries go out under a lock, each with an id of the connection's own (rewritten back to the
  guest's), and whichever waiter reads a reply hands it to the waiter of its id; an idle timer
  (30 s) closes it, a failure (reset, EOF, timeout) fails every query in flight once with a retry
  on a new connection. Per process, the saving is for one long-lived process that resolves many
  names; across a shell pipeline (new processes) it saves nothing that the answer cache does not
  already save better. With the cache in place the gain is the first lookup of each name in a
  process, so the per-process design waits for a measurement that needs it.
- **Any proxy kind.** Either way the connection is made along `KernelEgressRoute`, as
  `dns_exchange` makes it now (`kernel_dial` through the broker, or the in-process handshake), so a
  new proxy kind (Wisp) serves it with no case of its own.

### Audit

`KernelEgressConfig.audit` is an optional callback: it sees each query with its decision (the name,
the type, the strategy's keyword, where it was sent, the addresses answered) and each routed
connection (its destination, the name a fake address stands for, the action). It runs in the
system call, with the process locks held, and must not block.

### Configuration

The rules are a setting of their own beside the egress setting, rather than part of it: what names
become is orthogonal to where traffic goes (the same rules serve a proxy or none); the rules hold
no secret, while the egress setting is wiped from memory for its credentials; and they may be long,
so they can come from a file. Without the setting nothing changes: no query is intercepted, and the
handler is what the egress setting alone makes. Changing that is one setting.

```
'*.ads.example nxdomain; .corp.example direct:10.0.0.53; fake-ip'
'blocked.test nxdomain
 .test fake-ip:198.18.0.0/16      # anything under .test
 type=AAAA nodata
 192.0.2.7 printer printer.lan'
rules:/path/to/dns.rules
```

Statements are separated by newlines or `;`, `#` starts a comment, a statement is
`[PATTERN] [type=TYPE[,TYPE]...] ACTION[:ARGUMENT]`, a hosts line, or the answer cache's size
(`cache:N`, `cache:off`; above). A pattern is a name, `.SUFFIX`
(the name and every name below it), a glob with `*` and `?`, or none (`*`): every name. A rule that
is wrong stops the worker with its line (status 125).

- Linux worker: `ELFRUN_DNS`; the worker reads `rules:FILE` itself.
- Windows launcher: `elfrun run --dns RULES`; the launcher reads `rules:FILE` and passes the text in
  the options section, since the sandboxed worker cannot open it. A fork child gets the rules again
  (`PART_DNS`).
- macOS: not wired (the egress setting is not either).

## Loopback

The guest's `127.0.0.0/8` and `::1` are the instance's own, as a network namespace's are: two
processes of an instance talk over them, a host process cannot reach them, and two instances each
have every port. The same holds for the wildcard and for eth0's address, `10.0.2.15`, which only the
instance has (Guest network identity). There is still no stack. TCP and UDP between the instance's
own sockets are the instance's own, in core, over its transport (38-loopback.md); only a published
port's listener (which also takes the host's clients) and the gateway use host sockets.

### Transport

**TCP inside the instance** (38-loopback.md, step c). A TCP socket that listens on the instance's
addresses gets a stream endpoint of the instance's transport
(`core/net/transport.h`, the one AF_UNIX uses) instead of a host listener; the table records it
(`KernelLoopbackName.endpoint`, set by `KERNEL_LOOPBACK_LISTEN`). A `connect` whose destination's
listener has one connects an endpoint of its own to it, and the listener's `accept` takes the
connection from the endpoint's queue. The connection is the instance's TCP
(`core/net/inet_local.c`): its states, backlog, half-closes, resets, `TIME_WAIT`, the stream with
its window and urgent byte, readiness, buffers and `TCP_INFO` as Linux's TCP shows them; the guest's
side (memory, waits, signals) is `core/net/inet_local_socket.c`, and `local_*` in
`core/net/socket.c` dispatch to it. The host socket of such a socket stays idle
(`guest_socket_handle` has none). The open file
description holds the endpoint (`kernel_transport_own`): its last close lets it go, and so does a
process's death that ends the description (`kernel_transport_sweep_owners`). What differs from
Linux's TCP is listed in 38-loopback.md section 10. A `connect` to a name nothing listens at
fails as Linux's does against an RST: `ECONNREFUSED`, or for a nonblocking socket `EINPROGRESS`
and then `SO_ERROR`.

**UDP inside the instance** (38-loopback.md, step d, section 5): each bound UDP description has a
datagram endpoint, its receive queue; a datagram to a name of the instance goes there, never
through a host socket. A UDP socket's host socket is only for outside and the gateway.

**Published ports** (38-loopback.md, step e, section 6): a listener on a published port has both
its endpoint, which the instance's own clients connect to, and a host listener at the published
host address, which the host's clients reach. Its readiness is the host socket's with the
endpoint's queue added as the readiness relay's synthetic input (`kernel_listener_queued`), and
`accept` takes the endpoint's connections first.

The instance table (`core/net/loopback.h`, `KernelLoopbackTable`) records the guest name, protocol,
binding options, whether it listens (and its endpoint), the open file description of a UDP name,
and a published name's host address. `core/net/socket.c` translates guest and host addresses for
published ports and the gateway at the socket interface.

| Call | What the table does |
| --- | --- |
| `bind` | reserves the guest name (`EADDRINUSE` by Linux's rules: wildcards overlap addresses, the IPv6 wildcard overlaps IPv4 unless `IPV6_V6ONLY`, sharing needs `SO_REUSEPORT` on both, or `SO_REUSEADDR` on both and no listener); port 0 takes the next free one of `32768-60999` |
| `listen` | marks the name listening (`EADDRINUSE` when another listener holds it) |
| `connect` (TCP) | finds the listener of the destination, an exact address before a wildcard; refused for none; an unbound socket first takes an ephemeral port, as Linux autobinds |
| `connect` (UDP) | records the guest peer; each `send` looks it up again, so the peer may bind later |
| `sendto`, `sendmsg` | the destination's open file description, whose endpoint takes the datagram; a datagram to a guest port nobody holds is dropped, as Linux drops one to a closed port; the limited broadcast goes to every wildcard name of its port |
| `accept`, `recvfrom`, `recvmsg` | on the host socket, a host peer comes to a published port, or answers a UDP socket that sent to the gateway; any other is closed or dropped. Its guest name is the gateway's address with its port |
| `getsockname`, `getpeername` | the guest names |
| close | frees the name |

The table applies the guest's `SO_REUSEADDR`, `SO_REUSEPORT` and `IPV6_V6ONLY`. A published TCP
listener on a POSIX host enables host `SO_REUSEADDR` so connections it accepted can enter
`TIME_WAIT` and the host port can be reused.

A private bind never touches the host socket: only a published name binds it, at the published
host address. A TCP socket that connects outside releases its guest name; one bound to a published
name has its host socket replaced (`loopback_leave`: `dup2` on POSIX or a handle swap on Windows).
A UDP socket's host socket binds when it first sends outside; a datagram from outside then reaches
it as from any host. A name goes when its open file description ends (its last close, or the death
of the processes that held it: `loopback_sweep` asks the description's liveness).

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
  (`windows/children.c`), so parent and child are one loopback network, as on Linux. A direct
  TCP socket can be inherited before bind. A later private lease and listener are shared with
  the other holders of that description.
- **macOS** (and the iOS worker) uses `KernelLocalInstance` too, in the instance's shared
  memory that the supervisor formats and every worker attaches, fork children included: the same
  loopback table as Linux and Windows. Until this change macOS kept the host's own loopback
  addresses and ports (`instance->loopback` was NULL), with exact TCP binds reserved and exact UDP
  binds delivered through the shared receive queue on the side; core no longer has that path
  (`native_loopback_instance`, the TCP reservations, the native UDP receivers). On a Mac this is
  compiled only.

TCP names follow the description's lifetime across `fork`. Closing the last reference frees its
lease. When a process exits, conflicting binds and table sweeps can remove entries whose
description generation has retired. UDP cleanup can probe whether the host address is available.

### Published ports

`vmia run -p` publishes ports, as `docker run -p` does: `[ADDRESS:]HOST_PORT:GUEST_PORT[/tcp|/udp]`
(`kernel_loopback_parse_publish`; the address defaults to `0.0.0.0`). `RunSpec.publish` carries
them to the instance's first process, which enters each in the instance's loopback table
(`KERNEL_LOOPBACK_PUBLISH`) before its program runs, and so before any fork; a restore publishes
what its own command line names, since a snapshot keeps none. A setting it cannot use stops it
before the guest runs (status 125). The Linux, Windows x64 and macOS workers do this alike. On
Windows and macOS the ports travel in the start record of the instance's first worker
(`WorkerStart.publish`, core/instance/worker_start.h), not of an exec'd one or another member of a
restored session. The Windows launcher gives the AppContainer its network capabilities when any
port is published, even with `--egress deny`, so that host clients can connect. Under wine
`tests/net/run.sh` (`net-published`) checks it; on a real Windows it has not run, and whether a
host client on `127.0.0.1` reaches a listener in an AppContainer without a loopback exemption is
not known (`--sandbox none` does not ask). On macOS `darwin_guest_init` enters them; compiled only,
not run on a Mac. The Windows ARM64 worker does not publish.

Under `--egress deny` the Linux and macOS workers make no host sockets (No network on the host,
above), so a published port is not reachable from the host there.

A guest socket that binds a published guest port on an address the host reaches (the wildcard or
eth0's address, not `127.0.0.1`) binds its host socket at the published host
address itself, so a host client connects straight to the guest's socket: no relay and no copy. Its
connections come from the gateway, `10.0.2.2`, with the host client's port. Only these ports admit
peers that are not the instance's.

### The gateway

`10.0.2.2` is the host: a `connect` or `sendto` to it goes to the host's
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

- netlink `RTM_GETLINK`, `RTM_GETADDR`, `RTM_GETROUTE` (`core/net/netlink.c`): what `ip`, `getifaddrs`
  and `if_nameindex` read;
- the interface ioctls on any socket (`SIOCGIFNAME`, `SIOCGIFCONF`, `SIOCGIFFLAGS`, `SIOCGIFADDR`,
  `SIOCGIFDSTADDR`, `SIOCGIFBRDADDR`, `SIOCGIFNETMASK`, `SIOCGIFMETRIC`, `SIOCGIFMTU`,
  `SIOCGIFHWADDR`, `SIOCGIFINDEX`, `SIOCGIFTXQLEN`, `SIOCGIFMAP`), which
  `ifconfig` reads;
- `/proc/net/dev`, `route`, `if_inet6`, `/proc/sys/kernel/hostname` and `domainname`;
- `/sys/class/net/<interface>/` (`address`, `addr_len`, `broadcast`, `carrier`, `flags`,
  `ifindex`, `mtu`, `operstate`, `type`);
- `uname` (node and domain name);
- `/etc/hosts` (`localhost`, and `elfrun` at `10.0.2.15`), `/etc/hostname` and `/etc/resolv.conf`,
  mounted read-only over the root file system's as a container runtime does
  (`KERNEL_BUILTIN_IDENTITY`, which core's mount table has on every host, `core/fs/mount_plan.h`);
- the names `core/net/socket.c` reports for sockets.

The instance can release and reacquire its configured IPv4 address. An address of
`0.0.0.0` with `SIOCSIFADDR` clears the uplink. The ioctl and `RTM_NEWADDR` /
`RTM_DELADDR` share one state. Address updates, dumps and notifications to
`RTMGRP_IPV4_IFADDR` are serialized by the netlink table lock. Until the lease returns,
the IPv4 address and uplink routes disappear from Linux interface queries, route dumps
and `/proc/net/route`. Binding that address fails. The interface and its link stay up.
The address is reserved for the guest even while unassigned, so traffic cannot escape
to a host with the same address. No live connection migration is attempted.

Interface changes require CAP_NET_ADMIN in the initial user namespace. Reapplying the
configured mask, MTU or flags succeeds. Replacing the configured address with a different
lease or changing those link properties is unsupported. These setters only read the
caller's ifreq. The host interfaces are never configured by guest requests.

The Linux uplink has instance-local IPv6 controls at
`/proc/sys/net/ipv6/conf/eth0/{disable_ipv6,use_tempaddr}`. Disabling IPv6 on the
uplink prevents new IPv6 connections through it and leaves loopback intact. The
temporary-address preference is retained. The virtual network advertises no SLAAC
prefix, so changing this preference cannot create global IPv6 addresses.
Each family also stores independent `retrans_time_ms` and `ucast_solicit` settings
under `/proc/sys/net/{ipv4,ipv6}/neigh/eth0`. Defaults are 1000 ms and 3 probes.
The socket uplink has no link-layer neighbor discovery, so the settings do not
trigger ARP or ND packets or change host network settings.

Socket addresses follow it. A socket bound to `10.0.2.15` is in the instance's loopback network
(above): its host socket is on the host's loopback, and only the instance and published ports
reach it, as only the guest's own machine reaches its eth0 address. A socket that connects outside
reports `10.0.2.15` as its own address, with the host's port, whatever host address carries it
(an IPv6 one reports `::`, since eth0 has no IPv6 address). Its peer is the real destination.

DNS is consistent with the hook: the name servers of `resolv.conf` are outside addresses, so a
query to them is an ordinary message to port 53, which reaches `KernelEgress.dns_query` first and,
left alone, is routed like any other. A guest that names a loopback name server reaches it too, and
the hook sees that query before the instance's loopback does; left alone, it goes to the instance's
socket on that port, or is dropped when there is none.

## Policy routing

Each instance has its own Linux routing policy database and forwarding tables in
`KernelNetlinkShared`. The netlink table lock serializes rule edits, route edits,
address changes, lookups and dumps. The tables contain guest interface indices and
addresses. No operation installs a host route, changes a host mark or opens a host
netlink socket. Once a guest route permits unicast, the existing transport and
egress policy decide how to reach that destination.

* `core/net/netlink.c` accepts a connection to kernel port zero and assigns the local
  port at connect time. A gathered writev carries one request. Rule and route
  mutations require CAP_NET_ADMIN. Validate attributes and interface indices before
  changing state. Respond with a sequenced NLMSG_ERROR for errors or requested
  acknowledgments, and notify subscribers to the corresponding route or rule group.
  RTM_GETRULE and RTM_GETROUTE dumps support both IP families. A single route query
  looks up a flow. The table attribute carries all 32 bits even for IDs over 255.
  `/proc/net/route` reports only IPv4 routes in the main table.
* `core/net/routing.c` starts with local and main lookups and the IPv4 default-table
  rule. Rules run in increasing priority order. Equal priorities retain insertion
  order. Selectors include source and destination prefixes, masked mark, socket UID
  range, input and output device names and inversion. Locally generated traffic
  has input device lo. SO_BINDTODEVICE supplies an explicit output interface.
* A table selects the longest matching prefix then the lowest metric. An absent
  route or a throw continues to the next rule. Prohibit returns EACCES, blackhole
  returns EINVAL and an unreachable rule or exhausted search returns ENETUNREACH.
  An unreachable route returns EHOSTUNREACH. See [ip-rule(8)](https://man7.org/linux/man-pages/man8/ip-rule.8.html)
  and [ip-route(8)](https://man7.org/linux/man-pages/man8/ip-route.8.html).
* TCP connect and unicast UDP check guest policy, including the path to the DNS
  hook. A UDP connect to destination port zero selects a route, local address and
  ephemeral port without making a native connection. It leaves getpeername reporting
  ENOTCONN. This matters on hosts that reject port zero.

The model targets local traffic on one configured uplink. There are 128 rule slots
and 128 route slots across both families, with room reserved for lease renewal.
The transport supports a direct uplink or the configured IPv4 gateway. Multipath,
arbitrary gateways, forwarding, XFRM, rule jumps, port selectors and checkpointing
of policy changes are outside this implementation. Established streams retain their
transport. `tests/net/routing.c` runs under Apple Silicon HV in check I. It uses a
disposable instance and needs no external traffic. The privileged test has not
been compared with a native Linux network namespace on this host.

## Generic netlink

`socket(AF_NETLINK, SOCK_RAW|SOCK_DGRAM, NETLINK_GENERIC)` is a netlink socket of the instance's
table like the others (`core/net/netlink.c`). Its requests are answered by `core/net/genetlink.c`,
outside the table's lock, every message of a datagram in turn as Linux's `netlink_rcv_skb` takes
them: a message without `NLM_F_REQUEST` is skipped, a control message (type below
`NLMSG_MIN_TYPE`) only acknowledged, a message for a family id the instance does not have is
`ENOENT`, one too short for its `genlmsghdr` `EINVAL`, a command the family does not have (or a
dump of one that only answers, or the reverse) `EOPNOTSUPP`. Replies follow Linux's: each
answer is a datagram of its own; a dump's messages (`NLM_F_MULTI`, to its `NLMSG_DONE`) go as
many to a datagram as fit in a packet of the table's pool (4 KiB).

The families are a table (`families` in `genetlink.c`): a name, an id, a version, a header size,
an attribute count, operations (a command with its handlers to answer and to dump, and the
`GENL_*` flags `CTRL_ATTR_OP_FLAGS` reports) and multicast groups. A family is added there with its
operations; nothing else changes. The instance has one: the controller, `nlctrl`, id
`GENL_ID_CTRL` (16), version 2, multicast group `notify` (16), maximum attribute 10 (Linux 6.6's
`CTRL_ATTR_MAX`). It answers `CTRL_CMD_GETFAMILY` by `CTRL_ATTR_FAMILY_ID` or by
`CTRL_ATTR_FAMILY_NAME` (which wins when both are given; neither is `EINVAL`) with a
`CTRL_CMD_NEWFAMILY` holding the family's name, id, version, header size, maximum attribute,
operations and groups, as `ctrl_fill_info` writes them, and dumps every family. A family the
instance does not have, `nl80211` (what `wificond` asks for) among them, is `ENOENT`: what Linux
answers for a family that is not registered and that no module provides.

Not done: `CTRL_CMD_GETPOLICY` (Linux 5.10 and later list it among nlctrl's operations; here it
is not listed, and is `EOPNOTSUPP`); the controller's notifications on group `notify` (no family
comes or goes); extended acknowledgements (`NETLINK_EXT_ACK`'s attributes) and
`NETLINK_CAP_ACK` (an error's acknowledgement carries the request's header alone, as with
`NETLINK_CAP_ACK` set). Check: `tests/linux/genetlink.c` (check L, `shadow-genetlink-native` and
`shadow-genetlink`, which must print the same).

## Socket diagnostics

`NETLINK_SOCK_DIAG` (`core/net/sock_diag.c`) answers inet_diag about the instance's TCP and UDP
sockets as Linux's `inet_diag.c`, `tcp_diag.c` and `udp_diag.c` do, from core/net's own state of
them: what `ss`, `netd`'s `SockDiag` and `getsockopt`-less tools read.

- `SOCK_DIAG_BY_FAMILY` with `NLM_F_DUMP` (`AF_INET` or `AF_INET6`; `IPPROTO_TCP`, `IPPROTO_UDP`,
  `IPPROTO_UDPLITE`, which has no socket): every socket of that family and protocol whose state is
  in `idiag_states`, whose ports match the request's `id` where they are not 0 (a listener never
  matches a destination port), and that the request's `INET_DIAG_REQ_BYTECODE` takes. The bytecode
  is audited first as `inet_diag_bc_audit` does (`EINVAL` for an unknown operation, a short one,
  a jump that does not land on an operation or just past the end; `EPERM` for `MARK_COND` without
  CAP_NET_ADMIN) and run as `inet_diag_bc_run` (`S_GE`/`S_LE`/`S_EQ`, `D_*`, `AUTO`, `S_COND`
  and `D_COND` with prefixes and v4-mapped addresses, `DEV_COND`, `MARK_COND`, `CGROUP_COND`,
  which only cgroup id 0 matches). Another protocol ends its dump with `NLMSG_DONE` carrying
  `ENOENT`, as Linux's dump does when it has no handler.
- Without `NLM_F_DUMP`: the one socket whose names are the request's (`ENOENT` for none). The
  cookie is not checked: a socket's cookie is its inode.
- `TCPDIAG_GETSOCK` (the older `inet_diag_req`), answered with messages of its own type;
  `DCCPDIAG_GETSOCK` finds no handler (`ENOENT`).
- `SOCK_DESTROY` is `EOPNOTSUPP`, as Linux built without `CONFIG_INET_DIAG_DESTROY` (the default)
  says; `ENOENT` for a protocol without a handler.
- Other families (`AF_UNIX`'s unix_diag, `AF_NETLINK`'s, `AF_PACKET`'s) are `ENOENT`, as a kernel
  built without them answers; a family at or past `AF_MAX`, or a request shorter than its
  structure, `EINVAL`.

A socket's message has its family, state, ports and addresses (an IPv4 socket's address in the
first word, an IPv6 socket's whole, v4-mapped for IPv4 peers), bound interface, cookie, uid
(the owner `fchown` sets) and inode (what `fstat` of it says), and for a connection on the
instance's loopback its transport's state (`TCP_ESTABLISHED` .. `TCP_CLOSING`) and its receive
and send queues (`SIOCINQ`, `SIOCOUTQ`). Its attributes: `INET_DIAG_SHUTDOWN` always,
`INET_DIAG_SKV6ONLY` for an IPv6 listener or unconnected socket, `INET_DIAG_MARK` to a caller
with CAP_NET_ADMIN, and when asked in `idiag_ext`: `INET_DIAG_TOS`, `INET_DIAG_TCLASS` and
`INET_DIAG_CLASS_ID` (0), `INET_DIAG_MEMINFO` and `INET_DIAG_SKMEMINFO` (zeros).

Which sockets: the calling process's own, from its descriptor table, with the names
`getsockname` and `getpeername` give it (a connection outside the instance has its host port on
the guest's address); then every socket whose state the instance's table holds
(`KernelSharedSockets`, `kernel_socket_state_each`): a socket is there once it binds or listens
on the instance's addresses, connects on its loopback, is accepted, dialed through the broker or
shared by fork or `SCM_RIGHTS`. As in Linux, a TCP socket that neither listens nor connects is not
listed, nor a UDP socket without a port. A connected UDP socket bound to the wildcard has the
address it sends from (what `getsockname` now says too, as Linux's `ip4_datagram_connect` sets it).

Not done: another process's socket that never left that process (a TCP connection it made
straight to a host outside the instance, a UDP socket that only sent outside) is not listed, and
such a socket of another process that is in the table has the names its state recorded (no
local port for an outside connection); `INET_DIAG_INFO` (`tcp_info`), `INET_DIAG_CONG`,
`INET_DIAG_CGROUP_ID` and `INET_DIAG_SOCKOPT` are not given; timers, retransmits, and a
listener's accept queue are 0; `TCP_BOUND_INACTIVE` (bound-only TCP sockets, Linux 6.8) is not
dumped; `SOCK_DESTROY`; unix_diag. Check: `tests/linux/sock_diag.c` (check L, `shadow-sock_diag-native`
and `shadow-sock_diag`, which must print the same: a listener, a connection and the one it
accepted, a peer's `FIN` (`CLOSE_WAIT`), bound and connected UDP, a child's listener, state and
port filters, bytecode, a lookup, errors).

## Snapshots and restore

A proxied connection is host socket state plus a handshake on it; neither survives a snapshot
restore. The rule for when sockets are carried across a restore: a proxied TCP socket reports
`ECONNRESET` on its next use (what a peer that went away gives), and a UDP socket with an
association makes a new one on its next proxied datagram. A process handoff within a live instance
preserves the UDP association and the DNS answer FIFO. The FIFO holds up to 64 datagrams across
the instance. Its nonempty state contributes read readiness to poll and shared epoll.
The handler itself comes back from the worker's settings. fake-ip's table is in the snapshot
(`SNAPSHOT_DNS_MAP`): a guest that holds fake addresses connects to them after a restore as before,
and the restoring worker must have the same fake-ip pools.

## Limits

Loopback and identity:

- macOS uses the host's loopback addresses. A native socket still uses the host's receive
  high-water mark for externally sourced UDP traffic. The Windows ARM64 worker has no instance.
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
- `AF_UNIX` sockets are the instance's own on the Linux and Windows workers, in its shared
  memory, named in the guest's mounts (14-unix-sockets.md), on every worker, macOS included.
- The macOS ARM64 worker accepts egress rules in instance mode. Its POSIX event adapter can
  wait for a SOCKS5 handshake through the core socket's readiness provider.
- The Windows ARM64 worker has no `Instance` and no egress yet.
- Windows: the AppContainer the launcher runs the guest in blocks loopback, so a proxy on
  `127.0.0.1` is unreachable from a contained worker; use a proxy on another address, or the
  engine-test build, which runs without a container.
- The credentials live in the worker's memory, which an in-process engine shares with the guest
  (above).

DNS:

- The hook must not block: a query the rules send on (remote, direct) waits for its reply over TCP
  with the locks dropped, or goes out over UDP and comes back as any datagram; an asynchronous
  upstream (DNS over HTTPS) has no strategy yet.
- The stream answer path answers TCP connections to port 53 only when the handler has a DNS hook;
  its host socket is a stream pair, so TCP socket options (`TCP_NODELAY`, keepalive) on it are the
  pair's and may fail on POSIX hosts (`EOPNOTSUPP`).
- A UDP query forwarded to another server remembers the last four stand-ins per socket; a reply
  from a fifth comes from that server's own address.
- `remote` without a server sends to the guest's own name server (`8.8.8.8`, `1.1.1.1`) through the
  proxy, which must reach it.
- fake-ip holds 4096 names; a name that gives up its index leaves a guest that kept its address
  unable to reach it (`EHOSTUNREACH`). Fake addresses are IPv4 unless a pool for IPv6 is given.
- The rules are fixed for the instance's life; replacing them at runtime (the broker) is designed
  for (the rules hold no state) but not built.
- The answer cache serves only where there are DNS rules; it does not hold a UDP query that waits
  for an identical one (only exchanges over TCP coalesce); an exchange over TCP opens a connection
  of its own each time (no reuse of the upstream connection, above).
- The audit callback is a core interface; no launcher sets one yet.
- On macOS ARM64, DNS and egress settings require an instance. The Windows ARM64 worker
  still has no instance.
