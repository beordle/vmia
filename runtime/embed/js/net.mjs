// The module's network imports ("vmia" "net_*", host/wasm/host_net.c; refactor/40-wisp.md) on the
// network the caller gave vmia.mjs (`network`: runtime/embed/wisp/client.mjs's WispNetwork, or any
// object with its methods). Without one nothing leaves the instance: a stream cannot be opened
// (-ENETUNREACH). Only what every JavaScript host has is used here.
//
// The network's interface, all synchronous: open(id, url, host, port) -> 0 or -errno;
// send(id, bytes) -> taken or -errno; receive(id, target, peek) -> count (0: end) or -errno;
// state(id) -> NET_* bits; queued(id) -> bytes; error(id, take) -> positive errno or 0; close(id);
// and `wake`, which it calls when a stream moved, set here to step the module.

const ENETUNREACH = 101, EPIPE = 32;
const decoder = new TextDecoder();

// The imports, reading the module's memory through `memory()` (it grows: never keep a view).
// `wake` steps the module.
export function netImports(network, memory, wake) {
  if (network) network.wake = wake;
  const bytes = (at, size) => new Uint8Array(memory(), at >>> 0, size >>> 0);
  const text = (at, size) => decoder.decode(bytes(at, size).slice());
  return {
    net_open: (id, url, urlSize, host, hostSize, port) =>
      network ? network.open(id, text(url, urlSize), text(host, hostSize), port) : -ENETUNREACH,
    net_open_udp: (id, url, urlSize, host, hostSize, port) =>
      network && typeof network.openUdp === 'function'
        ? network.openUdp(id, text(url, urlSize), text(host, hostSize), port)
        : -ENETUNREACH,
    net_send: (id, at, size) => (network ? network.send(id, bytes(at, size)) : -EPIPE),
    net_receive: (id, at, size, peek) => (network ? network.receive(id, bytes(at, size), peek !== 0) : 0),
    net_state: id => (network ? network.state(id) : 0),
    net_queued: id => (network ? network.queued(id) : 0),
    net_error: (id, take) => (network ? network.error(id, take !== 0) : 0),
    net_close: id => network?.close(id),
  };
}
