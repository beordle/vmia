#!/usr/bin/env python3
"""A small SOCKS5 server for tests (RFC 1928, with the username and password of RFC 1929).

    python3 socks5_server.py [--user USER --password PASSWORD] [--map DEST=TARGET]...
                             [--fixtures] [--ready FILE] [--log FILE]

It serves CONNECT and UDP ASSOCIATE (BIND is refused, reply 7) on 127.0.0.1 at a port of its own,
which it writes to the --ready file once it accepts connections, with the ports of its fixtures.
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
                                                        no other name exists
The name server is also on 127.0.0.1 itself, at the --ready file's fourth port.
"""

import argparse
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

    def serve(self, listener):
        while True:
            conn, _ = listener.accept()
            threading.Thread(target=self.handle, args=(conn,), daemon=True).start()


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

    def serve_http():
        while True:
            conn, _ = http.accept()

            def answer(conn=conn):
                try:
                    request = b''
                    while b'\r\n\r\n' not in request:
                        chunk = conn.recv(4096)
                        if not chunk:
                            break
                        request += chunk
                    conn.sendall(b'HTTP/1.0 200 OK\r\nContent-Length: 7\r\n\r\nproxied')
                finally:
                    conn.close()
            threading.Thread(target=answer, daemon=True).start()

    echo = socket.socket(socket.AF_INET, socket.SOCK_DGRAM)
    echo.bind(('127.0.0.1', 0))

    def serve_echo():
        while True:
            data, source = echo.recvfrom(65536)
            echo.sendto(b'echo:' + data, source)

    threading.Thread(target=serve_http, daemon=True).start()
    threading.Thread(target=serve_echo, daemon=True).start()
    dns_port = start_dns()
    http_target = ('127.0.0.1', http.getsockname()[1])
    for dest in ('192.0.2.10:80', '[2001:db8::10]:80', 'example.test:80', '192.0.2.11:80'):
        server.map[canonical(*parse_hostport(dest))] = http_target
    server.map[canonical('192.0.2.10', 7)] = ('127.0.0.1', echo.getsockname()[1])
    server.map[canonical('192.0.2.12', 80)] = 5
    server.map[canonical('192.0.2.13', 80)] = 2
    for dest in ('192.0.2.53', '8.8.8.8', '1.1.1.1'):
        server.map[canonical(dest, 53)] = ('127.0.0.1', dns_port)
    server.delay[canonical('192.0.2.11', 80)] = 0.3
    return http.getsockname()[1], echo.getsockname()[1], dns_port


def dns_answer(query):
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
    exists = name == 'test' or name.endswith('.test')
    answers = b''
    if exists and qtype == 1:
        answers = b'\xc0\x0c' + struct.pack('!HHIH', 1, 1, 60, 4) + bytes([192, 0, 2, 10])
    flags = 0x8180 | (0 if exists else 3)  # QR, RD, RA; NOERROR or NXDOMAIN
    return query[:2] + struct.pack('!HHHHH', flags, 1, 1 if answers else 0, 0, 0) + question + answers


def start_dns():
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
            answer = dns_answer(data)
            if answer:
                udp.sendto(answer, source)

    def serve_tcp():
        while True:
            conn, _ = tcp.accept()

            def answer(conn=conn):
                try:
                    while True:
                        length = struct.unpack('!H', recv_exact(conn, 2))[0]
                        reply = dns_answer(recv_exact(conn, length))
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
    parser.add_argument('--ready', help='file to write "SOCKS_PORT HTTP_PORT ECHO_PORT DNS_PORT" to')
    parser.add_argument('--log')
    args = parser.parse_args()
    server = Server(args)
    ports = start_fixtures(server) if args.fixtures else (0, 0, 0)
    listener = socket.socket(socket.AF_INET, socket.SOCK_STREAM)
    listener.setsockopt(socket.SOL_SOCKET, socket.SO_REUSEADDR, 1)
    listener.bind(('127.0.0.1', 0))
    listener.listen(64)
    line = '%d %d %d %d\n' % ((listener.getsockname()[1],) + tuple(ports))
    if args.ready:
        with open(args.ready + '.tmp', 'w') as out:
            out.write(line)
        os.rename(args.ready + '.tmp', args.ready)
    else:
        sys.stdout.write(line)
        sys.stdout.flush()
    try:
        server.serve(listener)
    except KeyboardInterrupt:
        pass


if __name__ == '__main__':
    main()
