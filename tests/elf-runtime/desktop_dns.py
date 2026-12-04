"""Exercise the desktop DNS cache through guest UDP/TCP and a local SOCKS5/DoH fixture."""

from collections import Counter
from contextlib import contextmanager, suppress
from http.server import BaseHTTPRequestHandler, ThreadingHTTPServer
from pathlib import Path
from queue import Empty, Queue
import select
import socket
import socketserver
import ssl
import struct
import subprocess
import sys
import tempfile
import threading
import time


DOH_IP = '127.0.0.2'
ANSWER_IP = '198.51.100.77'
GUEST_DNS = '127.0.0.53'
DNS_HEADER = struct.Struct('!6H')
RECORD_HEADER = struct.Struct('!HHIH')


def wire_name(name):
    return b''.join(bytes([len(label)]) + label.encode('ascii') for label in name.split('.')) + b'\0'


class DnsHandler(BaseHTTPRequestHandler):
    protocol_version = 'HTTP/1.1'

    def do_POST(self):
        data = self.rfile.read(int(self.headers['Content-Length']))
        if self.path != '/dns-query' or data[:2] != b'\0\0':
            self.send_error(400)
            return
        end = DNS_HEADER.size
        labels = []
        while data[end]:
            width = data[end]
            labels.append(data[end + 1:end + 1 + width].decode('ascii'))
            end += width + 1
        name = '.'.join(labels).lower()
        kind, dns_class = struct.unpack_from('!HH', data, end + 1)
        question = data[DNS_HEADER.size:end + 5]
        key = (name, kind)
        self.server.queries[key] += 1
        self.server.wire_queries[key] = data
        code, answers, authority = 0, 1, 0
        age, no_store = 0, name == 'no-store.example'
        ttl = {'ttl.example': 8, 'zero.example': 0, 'age.example': 30}.get(name, 60)
        if name == 'servfail.example' and self.server.queries[key] == 1:
            code, answers, record = 2, 0, b''
        elif name == 'negative.example':
            code, answers, authority = 3, 0, 1
            soa = wire_name('ns.example') + wire_name('hostmaster.example') + struct.pack('!5I', 1, 30, 30, 60, 17)
            record = b'\xc0\x0c' + RECORD_HEADER.pack(6, dns_class, 45, len(soa)) + soa
        else:
            address = socket.inet_aton(ANSWER_IP) if kind == 1 else socket.inet_pton(socket.AF_INET6, '2001:db8::77')
            record = b'\xc0\x0c' + RECORD_HEADER.pack(kind, dns_class, ttl, len(address)) + address
            if name == 'age.example':
                age = 6
        reply = DNS_HEADER.pack(0, 0x8180 | code, 1, answers, authority, 0) + question + record
        self.send_response(200)
        self.send_header('Content-Type', 'application/dns-message')
        self.send_header('Content-Length', str(len(reply)))
        if age:
            self.send_header('Age', str(age))
        if no_store:
            self.send_header('Cache-Control', 'no-store')
        self.end_headers()
        self.wfile.write(reply)

    def log_message(self, *_):
        pass


class SocksHandler(socketserver.StreamRequestHandler):
    def handle(self):
        self.server.clients.append(self.connection)
        self.connection.settimeout(5)
        try:
            greeting = self.rfile.read(2)
            if len(greeting) != 2 or greeting[0] != 5 or 0 not in self.rfile.read(greeting[1]):
                return
            self.wfile.write(b'\x05\x00')
            if self.rfile.read(4) != b'\x05\x01\x00\x01':
                return
            target = socket.inet_ntoa(self.rfile.read(4)), int.from_bytes(self.rfile.read(2), 'big')
            self.server.targets.append(target)
            if target != self.server.expected:
                self.wfile.write(b'\x05\x02\x00\x01' + bytes(6))
                return
            with socket.create_connection(self.server.upstream, timeout=5) as upstream:
                self.wfile.write(b'\x05\x00\x00\x01\x7f\x00\x00\x01\x00\x00')
                while True:
                    ready, _, _ = select.select([self.connection, upstream], [], [], 45)
                    if not ready:
                        return
                    for sender in ready:
                        packet = sender.recv(65536)
                        if not packet:
                            return
                        (upstream if sender is self.connection else self.connection).sendall(packet)
        except OSError:
            return


class SocksServer(socketserver.ThreadingTCPServer):
    daemon_threads = True

    def __init__(self, upstream):
        super().__init__(('127.0.0.1', 0), SocksHandler)
        self.clients, self.targets = [], []
        self.upstream = upstream
        self.expected = (DOH_IP, upstream[1])

    def disconnect(self):
        self.shutdown()
        self.server_close()
        for connection in self.clients:
            with suppress(OSError):
                connection.shutdown(socket.SHUT_RDWR)


@contextmanager
def network_fixture(directory):
    cert, key = directory / 'test-ca.pem', directory / 'test-ca.key'
    subprocess.run(['openssl', 'req', '-x509', '-newkey', 'rsa:2048', '-nodes', '-days', '2',
                    '-subj', '/CN=VMIA DNS regression', '-addext', f'subjectAltName=IP:{DOH_IP}',
                    '-addext', 'basicConstraints=critical,CA:TRUE', '-keyout', key, '-out', cert],
                   check=True, capture_output=True, timeout=30)
    with ThreadingHTTPServer(('127.0.0.1', 0), DnsHandler) as doh:
        doh.queries = Counter()
        doh.wire_queries = {}
        tls = ssl.SSLContext(ssl.PROTOCOL_TLS_SERVER)
        tls.load_cert_chain(cert, key)
        doh.socket = tls.wrap_socket(doh.socket, server_side=True)
        with SocksServer(doh.server_address) as proxy:
            for server in (doh, proxy):
                threading.Thread(target=server.serve_forever, daemon=True).start()
            try:
                yield doh, proxy, cert
            finally:
                proxy.disconnect()
                doh.shutdown()


class GuestShell:
    def __init__(self, process):
        self.process = process
        self.lines = Queue()
        threading.Thread(target=self.read_output, daemon=True).start()
        self.read_until('VMIA_DNS_READY', 90)

    def read_output(self):
        try:
            for line in self.process.stdout:
                self.lines.put(line)
        finally:
            self.lines.put(None)

    def read_until(self, marker, timeout):
        lines, deadline = [], time.monotonic() + timeout
        try:
            while True:
                line = self.lines.get(timeout=max(0, deadline - time.monotonic()))
                if line is None:
                    raise AssertionError(f'guest exited before {marker}: {"".join(lines)[-800:]}')
                if line.strip() == marker:
                    return ''.join(lines)
                lines.append(line)
        except Empty:
            raise AssertionError(f'timed out at {marker}: {"".join(lines)[-800:]}') from None

    def evaluate(self, command):
        self.process.stdin.write(command + '\n')
        self.process.stdin.flush()
        return self.read_until('VMIA_DNS_DONE', 25)


def query_command(home, name, transaction, kind, template):
    question = wire_name(name) + struct.pack('!HH', kind, 1)
    if template:
        # Keep the UDP client's flags and options when repeating its question over TCP.
        query = struct.pack('!H', transaction) + template[2:DNS_HEADER.size] + question + template[DNS_HEADER.size + len(question):]
    else:
        query = DNS_HEADER.pack(transaction, 0x0100, 1, 0, 0, 0) + question
    filename = f'dns-{transaction}.tcp'
    (home / filename).write_bytes(struct.pack('!H', len(query)) + query)
    command = f'nc -w 3 {GUEST_DNS} 53 < /root/{filename} | od -An -v -tx1'
    return command, question


def parse_reply(output, question, transaction):
    try:
        wire = bytes.fromhex(output)
        size, txid, flags, questions, answers, authority, _ = struct.unpack_from('!7H', wire)
        if size != len(wire) - 2 or txid != transaction or questions != 1 or not flags & 0x8000:
            raise ValueError('unexpected DNS header')
        at = 14 + len(question)
        if wire[14:at] != question:
            raise ValueError('the reply question differs from the query')
        ttl = struct.unpack_from('!I', wire, at + 6)[0] if answers or authority else None
        return flags & 15, ttl
    except (ValueError, struct.error) as error:
        raise AssertionError(f'DNS reply for transaction {transaction}: {error}, output={output[-800:]!r}') from error


def expect(actual, expected, label):
    if actual != expected:
        raise AssertionError(f'{label}: got {actual!r}, expected {expected!r}')


def cached_ttl(reply, code, ttl, label):
    actual_code, remaining = reply
    if actual_code != code or remaining is None or not 0 < remaining <= ttl:
        raise AssertionError(f'{label}: expected rcode {code} and 0 < TTL <= {ttl}, got {reply!r}')


def check_cache(shell, home, launch, environment, doh, proxy):
    transaction = 1800

    def query(name, kind=1, separate_instance=False, template=None):
        nonlocal transaction
        transaction += 1
        command, question = query_command(home, name, transaction, kind, template)
        if separate_instance:
            output = subprocess.run(launch(['shell', 'sh', '-ec', command]), env=environment,
                                    capture_output=True, text=True, check=True, timeout=90).stdout
        else:
            output = shell.evaluate(command)
        return parse_reply(output, question, transaction)

    def count(name, expected, kind=1):
        expect(doh.queries[name, kind], expected, f'DoH requests for {name} type {kind}')

    if ANSWER_IP not in shell.evaluate('nslookup -type=A shared.example'):
        raise AssertionError('initial UDP lookup did not return the fixture address')
    count('shared.example', 1)
    original = doh.wire_queries['shared.example', 1]
    cached_ttl(query('ShArEd.example', template=original), 0, 60, 'case-insensitive TCP cache hit')
    count('shared.example', 1)
    expect(query('shared.example', kind=28), (0, 60), 'independent AAAA lookup')
    count('shared.example', 1, kind=28)
    cached_ttl(query('shared.example', template=original), 0, 60, 'original A cache hit')
    count('shared.example', 1)
    expect(query('shared.example', separate_instance=True, template=original), (0, 60), 'cold cache in a second VMIA instance')
    count('shared.example', 2)

    expect(query('ttl.example'), (0, 8), 'fresh TTL')
    started = time.monotonic()
    time.sleep(1.1)
    cached_ttl(query('ttl.example'), 0, 7, 'remaining TTL decreases')
    count('ttl.example', 1)
    time.sleep(max(0, 8.25 - (time.monotonic() - started)))
    expect(query('ttl.example'), (0, 8), 'new reply after expiry')
    count('ttl.example', 2)

    expect(query('servfail.example'), (2, None), 'first upstream SERVFAIL')
    expect(query('servfail.example'), (0, 60), 'query retried after SERVFAIL')
    count('servfail.example', 2)
    expect(query('negative.example'), (3, 17), 'NXDOMAIN with SOA negative TTL')
    cached_ttl(query('negative.example'), 3, 17, 'cached NXDOMAIN')
    count('negative.example', 1)
    for name, ttl in (('zero.example', 0), ('no-store.example', 60)):
        for _ in range(2):
            expect(query(name), (0, ttl), name)
        count(name, 2)
    expect(query('age.example'), (0, 24), 'DoH Age reduces the TTL')
    cached_ttl(query('age.example'), 0, 24, 'cached response with DoH Age')
    count('age.example', 1)

    expect(query('offline-hit.example'), (0, 60), 'warm entry before proxy disconnect')
    upstream_before = doh.queries.copy()
    proxy.disconnect()
    cached_ttl(query('offline-hit.example'), 0, 60, 'unexpired entry after proxy disconnect')
    expect(query('localhost'), (2, None), 'uncached loopback name must not use the host resolver')
    expect(query('offline-miss.example'), (2, None), 'uncached name after proxy disconnect')
    expect(doh.queries, upstream_before, 'no additional DoH requests after disconnect')
    expect(set(proxy.targets), {proxy.expected}, 'SOCKS CONNECT destinations')
    return {'same_query_doh_requests': 1, 'independent_instances_doh_requests': 2,
            'ttl_refresh_doh_requests': 2, 'servfail_retry_doh_requests': 2, 'offline_miss_rcode': 2}


def run_dns_cache(vmia, rootfs, crossover, environment):
    def launch(arguments):
        return crossover.command(arguments) if crossover else [vmia, *arguments]

    def path_on_host(path):
        return 'Z:' + str(path.resolve()).replace('/', '\\') if crossover else str(path)

    with tempfile.TemporaryDirectory(prefix='vmia-dns-', dir='/private/tmp' if sys.platform == 'darwin' else None) as temporary:
        directory = Path(temporary)
        state = directory / 'state'
        mac = sys.platform == 'darwin' and not crossover
        home = state / ('desktop/home' if mac else 'home')
        home.mkdir(parents=True)
        environment = environment | {'VMIA_HOME': path_on_host(state), 'NO_PROXY': '*'}
        environment.pop('VMIA_DNS_PROXY', None)
        environment.pop('VMIA_PROXY', None)
        if mac:
            subprocess.run(launch(['import', '--platform', 'linux/arm64', rootfs, 'alpine']),
                           env=environment, capture_output=True, text=True, check=True, timeout=60)
        with network_fixture(directory) as (doh, proxy, cert):
            environment.update(VMIA_PROXY=f'socks5h://127.0.0.1:{proxy.server_address[1]}',
                               VMIA_DOH_URL=f'https://{DOH_IP}:{doh.server_port}/dns-query',
                               VMIA_DOH_CA_FILE=path_on_host(cert))
            command = ('printf "VMIA_DNS_READY\\n"; while IFS= read -r test; do '
                       'eval "$test"; printf "VMIA_DNS_DONE\\n"; done')
            with subprocess.Popen(launch(['shell', 'sh', '-c', command]), env=environment, text=True,
                                  stdin=subprocess.PIPE, stdout=subprocess.PIPE, stderr=subprocess.STDOUT) as guest:
                try:
                    result = check_cache(GuestShell(guest), home, launch, environment, doh, proxy)
                    guest.stdin.close()
                    expect(guest.wait(timeout=20), 0, 'guest shell exit')
                    return result
                finally:
                    if guest.poll() is None:
                        guest.kill()
