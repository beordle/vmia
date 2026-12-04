# AF_UNIX sockets from Python, run in the guest from an Alpine root file system with python3
# (tests/linux/run.sh, when ELFRUN_TEST_PYROOTFS names one): a server process on a path, a client
# that sends it an open file with SCM_RIGHTS, and a socketserver. Prints one
# "demo ..." line per step and "demo done".
import array
import os
import socket
import socketserver
import tempfile

directory = tempfile.mkdtemp()
path = os.path.join(directory, "server.sock")

server = socket.socket(socket.AF_UNIX, socket.SOCK_STREAM)
server.bind(path)
server.listen(1)
pid = os.fork()
if pid == 0:
    server.close()
    client = socket.socket(socket.AF_UNIX, socket.SOCK_STREAM)
    client.connect(path)
    reader, writer = os.pipe()
    os.write(writer, b"through a pipe")
    os.close(writer)
    socket.send_fds(client, [b"fd"], [reader])
    client.sendall(b"hello from %d" % os.getpid())
    client.close()
    os._exit(0)

connection, _ = server.accept()
pid_seen, uid, gid = array.array("i", connection.getsockopt(socket.SOL_SOCKET, socket.SO_PEERCRED, 12))
print("demo peer", "child" if pid_seen == pid else "other %d" % pid_seen)
message, fds, _, _ = socket.recv_fds(connection, 16, 1)
print("demo fds", message.decode(), os.read(fds[0], 64).decode())
print("demo text", connection.recv(64).decode().split()[0:2])
os.waitpid(pid, 0)
connection.close()
server.close()
os.unlink(path)

class Echo(socketserver.StreamRequestHandler):
    def handle(self):
        self.wfile.write(self.rfile.readline().upper())

# socketserver in a process of its own (a thread would do as well on Linux; the worker's Python
# threads are a known defect at exit, refactor/90-known-defects.md).
with socketserver.UnixStreamServer(path, Echo) as echo:
    pid = os.fork()
    if pid == 0:
        echo.handle_request()
        os._exit(0)
    with socket.socket(socket.AF_UNIX, socket.SOCK_STREAM) as client:
        client.connect(path)
        client.sendall(b"echo me\n")
        print("demo echo", client.makefile().readline().strip())
    os.waitpid(pid, 0)
os.unlink(path)
os.rmdir(directory)
print("demo done")
