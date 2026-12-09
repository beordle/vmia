#!/usr/bin/env python3
"""A small SOCKS5 and HTTP CONNECT proxy for tests (RFC 1928 with RFC 1929's username and password;
RFC 9110's CONNECT with the Basic scheme of RFC 7617).

    python3 socks5_server.py [--user USER --password PASSWORD] [--map DEST=TARGET]...
                             [--fixtures] [--ready FILE] [--log FILE]

It serves CONNECT and UDP ASSOCIATE (BIND is refused, reply 7) on 127.0.0.1 at a port of its own,
and HTTP CONNECT at another, with the same destinations and credentials; it writes the ports to
the --ready file once it accepts connections, with the ports of its fixtures. Over HTTP a refused
destination is 502 and one not allowed 403; wrong credentials are 407.
Each request is logged as one line: "CONNECT 192.0.2.10:80", "UDP 192.0.2.10:7", or
"AUTH-FAILED". --map sends a destination elsewhere (DEST and TARGET are HOST:PORT, IPv6 in
brackets), so that tests can name addresses no host route reaches and still be served.

--fixtures starts what the tests talk to, and maps test addresses (RFC 5737, RFC 3849) to them:
    192.0.2.10:80, [2001:db8::10]:80, example.test:80   an HTTP server: "HTTP/1.0 200 OK", body "proxied"
    192.0.2.10:7                                        a UDP echo server
    192.0.2.11:80                                       the HTTP server, after the reply is held back 300 ms
    192.0.2.12:80                                       refused (reply 5, connection refused)
    192.0.2.13:80                                       not allowed (reply 2)
    192.0.2.53:53, 8.8.8.8:53, 1.1.1.1:53               a name server, over UDP and TCP: every name
                                                        under .test has the A record 192.0.2.10,
                                                        no other name exists (with an SOA, TTL 60); each query it
                                                        answers is logged, "QUERY NAME TYPE"
The name server is also on 127.0.0.1 itself, at the --ready file's fourth port. The HTTP server
is also at the sixth port, slow to accept: a connection there stays in progress until a request
for /release to the HTTP server (then about a second more, until the client sends its SYN again).
"""

import argparse
import base64
import ipaddress
import os
import select
import socket
import struct
import sys
import threading
import time

LOG_LOCK = threading.Lock()


def log(args, line):
    with LOG_LOCK:
        if args.log:
            with open(args.log, 'a') as out:
                out.write(line + '\n')
        else:
            print(line, flush=True)


def parse_hostport(text):
    if text.startswith('['):
        host, _, port = text[1:].partition(']:')
    else:
        host, _, port = text.rpartition(':')
    return host, int(port)


def canonical(host, port):
    try:
        address = ipaddress.ip_address(host)
        return ('[%s]:%d' if address.version == 6 else '%s:%d') % (address.compressed, port)
    except ValueError:
        return '%s:%d' % (host, port)


def recv_exact(conn, size):
    data = b''
    while len(data) < size:
        chunk = conn.recv(size - len(data))
        if not chunk:
            raise ConnectionError('client closed')
        data += chunk
    return data


def read_address(conn):
    """ATYP, address and port from a request; (host, port)."""
    atyp = recv_exact(conn, 1)[0]
    if atyp == 1:
        host = socket.inet_ntop(socket.AF_INET, recv_exact(conn, 4))
    elif atyp == 4:
        host = socket.inet_ntop(socket.AF_INET6, recv_exact(conn, 16))
    elif atyp == 3:
        host = recv_exact(conn, recv_exact(conn, 1)[0]).decode()
    else:
        raise ValueError('ATYP %d' % atyp)
    return host, struct.unpack('!H', recv_exact(conn, 2))[0]


def encode_address(host, port):
    try:
        address = ipaddress.ip_address(host)
        if address.version == 4:
            return b'\x01' + address.packed + struct.pack('!H', port)
        return b'\x04' + address.packed + struct.pack('!H', port)
    except ValueError:
        name = host.encode()
        return b'\x03' + bytes([len(name)]) + name + struct.pack('!H', port)


def decode_datagram(data):
    """(host, port, payload) of a SOCKS5 UDP datagram, or None for a fragment or a malformed one."""
    if len(data) < 4 or data[0] or data[1] or data[2]:
        return None
    atyp, at = data[3], 4
    if atyp == 1:
        host, at = socket.inet_ntop(socket.AF_INET, data[at:at + 4]), at + 4
    elif atyp == 4:
        host, at = socket.inet_ntop(socket.AF_INET6, data[at:at + 16]), at + 16
    elif atyp == 3:
        length = data[at]
        host, at = data[at + 1:at + 1 + length].decode(), at + 1 + length
    else:
        return None
    port = struct.unpack('!H', data[at:at + 2])[0]
    return host, port, data[at + 2:]


def reply(conn, code, host='0.0.0.0', port=0):
    conn.sendall(b'\x05' + bytes([code, 0]) + encode_address(host, port))


def relay(a, b):
    sockets = [a, b]
    try:
        while True:
            readable, _, _ = select.select(sockets, [], [])
            for source in readable:
                data = source.recv(65536)
                if not data:
                    return
                (b if source is a else a).sendall(data)
    except OSError:
        pass
    finally:
        a.close()
        b.close()


class Server:
    def __init__(self, args):
        self.args = args
        self.map = {}  # canonical destination -> (host, port), or an int reply code
        self.delay = {}  # canonical destination -> seconds before the reply
        for item in args.map:
            dest, target = item.split('=', 1)
            self.map[canonical(*parse_hostport(dest))] = parse_hostport(target)

    def target(self, host, port):
        return self.map.get(canonical(host, port), (host, port))

    def handle(self, conn):
        args = self.args
        try:
            version, count = recv_exact(conn, 2)
            methods = recv_exact(conn, count)
            if version != 5:
                return
            if args.user is not None:
                if 2 not in methods:
                    conn.sendall(b'\x05\xff')
                    return
                conn.sendall(b'\x05\x02')
                if recv_exact(conn, 1) != b'\x01':
                    return
                user = recv_exact(conn, recv_exact(conn, 1)[0]).decode()
                password = recv_exact(conn, recv_exact(conn, 1)[0]).decode()
                if user != args.user or password != args.password:
                    log(args, 'AUTH-FAILED')
                    conn.sendall(b'\x01\x01')
                    return
                conn.sendall(b'\x01\x00')
            else:
                if 0 not in methods:
                    conn.sendall(b'\x05\xff')
                    return
                conn.sendall(b'\x05\x00')
            version, command, _ = recv_exact(conn, 3)
            host, port = read_address(conn)
            if command == 1:
                self.connect(conn, host, port)
            elif command == 3:
                self.associate(conn, host, port)
            else:
                log(args, 'UNSUPPORTED %d' % command)
                reply(conn, 7)
        except (ConnectionError, OSError, ValueError):
            pass
        finally:
            conn.close()

    def connect(self, conn, host, port):
        name = canonical(host, port)
        log(self.args, 'CONNECT ' + name)
        time.sleep(self.delay.get(name, 0))
        target = self.target(host, port)
        if isinstance(target, int):
            reply(conn, target)
            return
        try:
            upstream = socket.create_connection(target, timeout=5)
        except OSError:
            reply(conn, 5)
            return
        upstream.settimeout(None)
        local = upstream.getsockname()
        reply(conn, 0, local[0], local[1])
        relay(conn, upstream)

    def associate(self, conn, host, port):
        log(self.args, 'ASSOCIATE')
        relay_socket, outbound = udp_socket(), udp_socket()
        family = relay_socket.family
        # The address the client relays through: the one it reached this server at.
        reply(conn, 0, conn.getsockname()[0], relay_socket.getsockname()[1])
        client = None
        answers_from = {}  # where a reply comes from -> the destination the client named
        try:
            while True:
                readable, _, _ = select.select([conn, relay_socket, outbound], [], [])
                if conn in readable and not conn.recv(1):
                    return  # the association ends with its TCP connection
                if relay_socket in readable:
                    data, client = relay_socket.recvfrom(65536)
                    decoded = decode_datagram(data)
                    if not decoded:
                        log(self.args, 'UDP-DROPPED')
                        continue
                    dest_host, dest_port, payload = decoded
                    log(self.args, 'UDP ' + canonical(dest_host, dest_port))
                    target = self.target(dest_host, dest_port)
                    if isinstance(target, int):
                        continue
                    mapped = socket.getaddrinfo(target[0], target[1], family, socket.SOCK_DGRAM,
                                                0, socket.AI_V4MAPPED if family == socket.AF_INET6 else 0)[0][4]
                    answers_from[(ipaddress.ip_address(mapped[0]).compressed, mapped[1])] = (dest_host, dest_port)
                    outbound.sendto(payload, mapped)
                if outbound in readable:
                    data, source = outbound.recvfrom(65536)
                    origin = answers_from.get((ipaddress.ip_address(source[0].split('%')[0]).compressed, source[1]))
                    if origin and client:
                        relay_socket.sendto(b'\x00\x00\x00' + encode_address(*origin) + data, client)
        finally:
            relay_socket.close()
            outbound.close()

    def handle_http(self, conn):
        args = self.args
        try:
            header = b''
            while not header.endswith(b'\r\n\r\n'):
                byte = conn.recv(1)  # nothing after the header is the proxy's
                if not byte:
                    return
                header += byte
            lines = header.decode('latin-1').split('\r\n')
            method, authority, _ = lines[0].split(' ', 2)
            if method != 'CONNECT':
                conn.sendall(b'HTTP/1.1 405 Method Not Allowed\r\n\r\n')
                return
            if args.user is not None:
                expected = 'Basic ' + base64.b64encode(('%s:%s' % (args.user, args.password)).encode()).decode()
                given = [line.split(':', 1)[1].strip() for line in lines[1:]
                         if line.lower().startswith('proxy-authorization:')]
                if given != [expected]:
                    log(args, 'AUTH-FAILED')
                    conn.sendall(b'HTTP/1.1 407 Proxy Authentication Required\r\n'
                                 b'Proxy-Authenticate: Basic realm="test"\r\n\r\n')
                    return
            host, port = parse_hostport(authority)
            name = canonical(host, port)
            log(args, 'CONNECT ' + name)
            time.sleep(self.delay.get(name, 0))
            target = self.target(host, port)
            if isinstance(target, int):
                conn.sendall(b'HTTP/1.1 403 Forbidden\r\n\r\n' if target == 2 else b'HTTP/1.1 502 Bad Gateway\r\n\r\n')
                return
            try:
                upstream = socket.create_connection(target, timeout=5)
            except OSError:
                conn.sendall(b'HTTP/1.1 502 Bad Gateway\r\n\r\n')
                return
            upstream.settimeout(None)
            conn.sendall(b'HTTP/1.1 200 Connection established\r\n\r\n')
            relay(conn, upstream)
        except (ConnectionError, OSError, ValueError):
            pass
        finally:
            conn.close()

    def serve(self, listener, handle):
        while True:
            conn, _ = listener.accept()
            threading.Thread(target=handle, args=(conn,), daemon=True).start()


def udp_socket():
    """A UDP socket on every address: dual-stack IPv6 where the host has IPv6, else IPv4."""
    try:
        sock = socket.socket(socket.AF_INET6, socket.SOCK_DGRAM)
        sock.setsockopt(socket.IPPROTO_IPV6, socket.IPV6_V6ONLY, 0)
        sock.bind(('::', 0))
    except OSError:
        sock = socket.socket(socket.AF_INET, socket.SOCK_DGRAM)
        sock.bind(('0.0.0.0', 0))
    return sock


def start_fixtures(server):
    """An HTTP server and a UDP echo server on 127.0.0.1, and the test addresses mapped to them."""
    http = socket.socket(socket.AF_INET, socket.SOCK_STREAM)
    http.setsockopt(socket.SOL_SOCKET, socket.SO_REUSEADDR, 1)
    http.bind(('127.0.0.1', 0))
    http.listen(16)

    def answer(conn):
        try:
            request = b''
            while b'\r\n\r\n' not in request:
                chunk = conn.recv(4096)
                if not chunk:
                    break
                request += chunk
            if request.startswith(b'GET /release '):
                release.set()
            conn.sendall(b'HTTP/1.0 200 OK\r\nContent-Length: 7\r\n\r\nproxied')
        finally:
            conn.close()

    def serve_http(listener):
        while True:
            conn, _ = listener.accept()
            threading.Thread(target=answer, args=(conn,), daemon=True).start()

    # The same HTTP server, slow to accept: its accept queue is full of connections of its own, so
    # a client's connection stays in progress (the host drops its SYN) until the HTTP server is
    # asked for /release: then the queue drains, and the SYN the client sends again gets through.
    # Two seconds later the queue is full again.
    slow = socket.socket(socket.AF_INET, socket.SOCK_STREAM)
    slow.setsockopt(socket.SOL_SOCKET, socket.SO_REUSEADDR, 1)
    slow.bind(('127.0.0.1', 0))
    slow.listen(0)
    release = threading.Event()

    def fill_slow():
        fillers = []
        for _ in range(2):
            filler = socket.socket(socket.AF_INET, socket.SOCK_STREAM)
            filler.setblocking(False)
            filler.connect_ex(slow.getsockname())
            fillers.append(filler)
        time.sleep(0.1)
        return fillers

    def serve_slow():
        while True:
            fillers = fill_slow()
            release.wait()
            release.clear()
            names = {filler.getsockname() for filler in fillers}
            deadline = time.monotonic() + 2
            slow.settimeout(0.05)
            while time.monotonic() < deadline:
                try:
                    conn, peer = slow.accept()
                except (socket.timeout, BlockingIOError):
                    continue
                if peer in names:
                    conn.close()
                else:
                    conn.settimeout(None)
                    threading.Thread(target=answer, args=(conn,), daemon=True).start()
            for filler in fillers:
                filler.close()

    echo = socket.socket(socket.AF_INET, socket.SOCK_DGRAM)
    echo.bind(('127.0.0.1', 0))

    def serve_echo():
        while True:
            data, source = echo.recvfrom(65536)
            echo.sendto(b'echo:' + data, source)

    threading.Thread(target=serve_http, args=(http,), daemon=True).start()
    threading.Thread(target=serve_slow, daemon=True).start()
    threading.Thread(target=serve_echo, daemon=True).start()
    dns_port = start_dns(server.args)
    http_target = ('127.0.0.1', http.getsockname()[1])
    for dest in ('192.0.2.10:80', '[2001:db8::10]:80', 'example.test:80', '192.0.2.11:80'):
        server.map[canonical(*parse_hostport(dest))] = http_target
    server.map[canonical('192.0.2.10', 7)] = ('127.0.0.1', echo.getsockname()[1])
    server.map[canonical('192.0.2.12', 80)] = 5
    server.map[canonical('192.0.2.13', 80)] = 2
    for dest in ('192.0.2.53', '8.8.8.8', '1.1.1.1'):
        server.map[canonical(dest, 53)] = ('127.0.0.1', dns_port)
    server.delay[canonical('192.0.2.11', 80)] = 0.3
    return http.getsockname()[1], echo.getsockname()[1], dns_port, slow.getsockname()[1]


def dns_answer(query, args=None):
    """The fixture name server's reply to `query`: names under .test have the A record 192.0.2.10
    (and no other records), any other name does not exist. None for a message it ignores."""
    if len(query) < 12 or query[2] & 0x80 or struct.unpack('!H', query[4:6])[0] != 1:
        return None
    labels, at = [], 12
    while at < len(query) and query[at]:
        labels.append(query[at + 1:at + 1 + query[at]].decode('ascii', 'replace').lower())
        at += 1 + query[at]
    at += 1
    if at + 4 > len(query):
        return None
    qtype = struct.unpack('!H', query[at:at + 2])[0]
    question = query[12:at + 4]
    name = '.'.join(labels)
    if args is not None:
        log(args, 'QUERY %s %d' % (name, qtype))
    exists = name == 'test' or name.endswith('.test')
    answers = b''
    if exists and qtype == 1:
        answers = b'\xc0\x0c' + struct.pack('!HHIH', 1, 1, 60, 4) + bytes([192, 0, 2, 10])
    flags = 0x8180 | (0 if exists else 3)  # QR, RD, RA; NOERROR or NXDOMAIN
    # No data (or no name): the zone's SOA in the authority section, for negative caching (RFC 2308).
    authority = b''
    if not answers:
        soa = b'\x02ns\xc0\x0c\x0ahostmaster\xc0\x0c' + struct.pack('!IIIII', 1, 3600, 600, 86400, 60)
        authority = b'\xc0\x0c' + struct.pack('!HHIH', 6, 1, 60, len(soa)) + soa
    return (query[:2] + struct.pack('!HHHHH', flags, 1, 1 if answers else 0, 1 if authority else 0, 0) + question +
            answers + authority)


def start_dns(args):
    """The fixture name server, over UDP and TCP on one port of 127.0.0.1; returns the port."""
    while True:
        udp = socket.socket(socket.AF_INET, socket.SOCK_DGRAM)
        udp.bind(('127.0.0.1', 0))
        tcp = socket.socket(socket.AF_INET, socket.SOCK_STREAM)
        tcp.setsockopt(socket.SOL_SOCKET, socket.SO_REUSEADDR, 1)
        try:
            tcp.bind(('127.0.0.1', udp.getsockname()[1]))
            break
        except OSError:
            udp.close()
            tcp.close()
    tcp.listen(16)

    def serve_udp():
        while True:
            data, source = udp.recvfrom(65536)
            answer = dns_answer(data, args)
            if answer:
                udp.sendto(answer, source)

    def serve_tcp():
        while True:
            conn, _ = tcp.accept()

            def answer(conn=conn):
                try:
                    while True:
                        length = struct.unpack('!H', recv_exact(conn, 2))[0]
                        reply = dns_answer(recv_exact(conn, length), args)
                        if reply:
                            conn.sendall(struct.pack('!H', len(reply)) + reply)
                except (ConnectionError, OSError):
                    pass
                finally:
                    conn.close()
            threading.Thread(target=answer, daemon=True).start()

    threading.Thread(target=serve_udp, daemon=True).start()
    threading.Thread(target=serve_tcp, daemon=True).start()
    return udp.getsockname()[1]


def main():
    parser = argparse.ArgumentParser(description=__doc__.splitlines()[0])
    parser.add_argument('--user')
    parser.add_argument('--password', default='')
    parser.add_argument('--map', action='append', default=[])
    parser.add_argument('--fixtures', action='store_true')
    parser.add_argument('--ready',
                        help='file to write "SOCKS_PORT HTTP_PORT ECHO_PORT DNS_PORT HTTP_PROXY_PORT SLOW_PORT" to')
    parser.add_argument('--log')
    args = parser.parse_args()
    server = Server(args)
    ports = start_fixtures(server) if args.fixtures else (0, 0, 0, 0)
    listeners = []
    for _ in range(2):
        listener = socket.socket(socket.AF_INET, socket.SOCK_STREAM)
        listener.setsockopt(socket.SOL_SOCKET, socket.SO_REUSEADDR, 1)
        listener.bind(('127.0.0.1', 0))
        listener.listen(64)
        listeners.append(listener)
    socks, http = listeners
    line = '%d %d %d %d %d %d\n' % ((socks.getsockname()[1],) + tuple(ports[:3]) + (http.getsockname()[1], ports[3]))
    if args.ready:
        with open(args.ready + '.tmp', 'w') as out:
            out.write(line)
        os.rename(args.ready + '.tmp', args.ready)
    else:
        sys.stdout.write(line)
        sys.stdout.flush()
    threading.Thread(target=server.serve, args=(http, server.handle_http), daemon=True).start()
    try:
        server.serve(socks, server.handle)
    except KeyboardInterrupt:
        pass


if __name__ == '__main__':
    main()
