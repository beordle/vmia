#include "broker.h"
#include "mount_io.h"
#include "audio.h"
#include "audio_devices.h"
#include "children.h"
#include "signals.h"
#include "worker_options.h"
#include "socket_handoff.h"
#include "snapshot.h"
#include "dialer_host.h"
#include "core/net/egress.h"
#include "core/net/socket_state.h"
#include "core/instance/broker.h"
#include "core/instance/broker_role.h"
#include "core/net/socket.h"
#include "host/win32/errno_map.h"

#include <bcrypt.h>
#include <sddl.h>
#include <psapi.h>
#include <securityappcontainer.h>
#include <winsock2.h>

#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <wchar.h>
#include "desktop_api.h"

enum { PIPE_NAME_CHARS = 96 };

// ---- In the launcher ----------------------------------------------------------------------------

enum { MEMBER_ACCESS = PROCESS_DUP_HANDLE | PROCESS_QUERY_INFORMATION | SYNCHRONIZE };

// A member as the broker holds it: its handle (PROCESS_DUP_HANDLE, PROCESS_QUERY_INFORMATION,
// SYNCHRONIZE), which keeps its process id from being reused until the broker has reported its end.
typedef struct {
    DWORD pid;
    HANDLE process;
} Member;

static struct {
    HANDLE job;                        // the members: kill-on-close, closed when the launcher exits
    HANDLE port;                       // the job's completion port: members started and ended
    HANDLE section;                    // the instance's shared memory (KernelInstanceShared)
    KernelLocalInstance instance;      // over it: where deaths are reported
    int serving;
    ULONGLONG accounting_start;
    unsigned cpus;
    wchar_t pipe[PIPE_NAME_CHARS];
    char name[PIPE_NAME_CHARS];        // the pipe's, in UTF-8
    SECURITY_ATTRIBUTES security;      // the pipe's
    HANDLE listening;                  // the pipe's first instance, which windows_broker_open claims the name with
    SRWLOCK lock;                      // members
    Member *members;
    size_t count, capacity;
    WindowsSerialConfig serial;
    WindowsMountGrant grants[WINDOWS_WORKER_MOUNTS];
    // The connections the broker makes through the proxy for the instance's descriptions
    // (KERNEL_BROKER_DIAL) are stepped on a thread of their own (run_dialer), which this wakes:
    SOCKET wake_in, wake_out; // a connection over the loopback: a byte on it wakes the thread
} broker = {.lock = SRWLOCK_INIT, .wake_in = INVALID_SOCKET, .wake_out = INVALID_SOCKET};

// The broker role (core/instance/broker_role.h): HOLD's handles (the broker's own copies), the
// socket pins and exported sockets, the proxy of the launcher's egress setting
// (windows_broker_set_egress) and its dials.
static KernelBroker role;

// One member's connection: the process at its other end.
typedef struct {
    HANDLE pipe;
    HANDLE requester; // MEMBER_ACCESS, or NULL: not a member
} Connection;

static int64_t linux_error(DWORD error) {
    return error == ERROR_INVALID_HANDLE        ? -LINUX_EBADF
           : error == ERROR_NOT_ENOUGH_MEMORY ? -LINUX_ENOMEM
                                              : -LINUX_EPERM;
}

// ---- Membership: the job, as the host attests it

// Opens host process `pid` when it is in the job. The handle pins the process, so what the caller
// does with it is done to the process checked. IsProcessInJob needs PROCESS_QUERY_INFORMATION:
// the limited right is not enough on wine.
static HANDLE open_in_job(DWORD pid) {
    HANDLE process = OpenProcess(MEMBER_ACCESS, FALSE, pid);
    BOOL in_job = FALSE;
    if (process && (!IsProcessInJob(process, broker.job, &in_job) || !in_job)) {
        CloseHandle(process);
        return NULL;
    }
    return process;
}

static Member *find(DWORD pid) {
    for (size_t index = 0; index < broker.count; ++index)
        if (broker.members[index].pid == pid) return &broker.members[index];
    return NULL;
}

// Holds the member `pid`: one the job's port `announced`, or one a request named, which the port
// may not have announced yet. Returns a handle of it the caller owns (MEMBER_ACCESS), or NULL when
// it is not in the job. The port's messages of one process come in order, so a member the port
// announced is let go when the port says it ended; one a request names is held only while it
// runs, so that its end is still to come on the port.
static HANDLE hold(DWORD pid, int announced) {
    AcquireSRWLockExclusive(&broker.lock);
    Member *member = find(pid);
    HANDLE process = member ? member->process : open_in_job(pid);
    if (process && !member && !announced && WaitForSingleObject(process, 0) != WAIT_TIMEOUT) {
        CloseHandle(process);
        process = NULL;
    }
    if (process && !member) {
        if (broker.count == broker.capacity) {
            size_t capacity = broker.capacity ? 2 * broker.capacity : 16;
            Member *members = realloc(broker.members, capacity * sizeof(*members));
            if (members) broker.members = members, broker.capacity = capacity;
        }
        if (broker.count < broker.capacity) broker.members[broker.count++] = (Member){pid, process};
        else CloseHandle(process), process = NULL;
    }
    HANDLE copy = NULL;
    if (process) {
        HANDLE self = GetCurrentProcess();
        if (!DuplicateHandle(self, process, self, &copy, 0, FALSE, DUPLICATE_SAME_ACCESS)) copy = NULL;
    }
    ReleaseSRWLockExclusive(&broker.lock);
    return copy;
}

// The live member `pid`, held by the caller; NULL when it is not one.
static HANDLE open_member(int64_t pid) {
    if (pid <= 0 || pid > UINT32_MAX) return NULL;
    HANDLE process = hold((DWORD)pid, 0);
    if (process && WaitForSingleObject(process, 0) != WAIT_TIMEOUT) {
        CloseHandle(process);
        return NULL;
    }
    return process;
}

// ---- Deaths: every member's, from the job's port

static uint64_t time_ns(FILETIME time) {
    return ((uint64_t)time.dwHighDateTime << 32 | time.dwLowDateTime) * 100;
}

// Member `pid` ended. Its guest process ends in the table with the wait status its exit code
// says. The table keeps any larger CPU counters sampled while the worker was alive. A member
// the broker could not open in time (it ended before the port's message was read, and no handle
// kept it) is reported killed.
static void member_ended(DWORD pid) {
    AcquireSRWLockExclusive(&broker.lock);
    Member *member = find(pid);
    HANDLE process = member ? member->process : NULL;
    if (member) *member = broker.members[--broker.count];
    ReleaseSRWLockExclusive(&broker.lock);
    int32_t status = 9; // SIGKILL
    uint64_t user_ns = 0, system_ns = 0;
    DWORD code;
    if (process && GetExitCodeProcess(process, &code) && code != STILL_ACTIVE) {
        status = windows_wait_status(code);
        FILETIME created, exited, kernel, user;
        if (GetProcessTimes(process, &created, &exited, &kernel, &user)) {
            user_ns = time_ns(user);
            system_ns = time_ns(kernel);
        }
    }
    kernel_instance_process_gone(&broker.instance.instance, pid, status, user_ns, system_ns);
    if (process) CloseHandle(process);
}

// Sample the job once, irrespective of how many Linux pids share a worker.
// Private commit avoids counting mapped sections once for every member.
static void sample_job(ULONGLONG now) {
    JOBOBJECT_BASIC_ACCOUNTING_INFORMATION cpu;
    MEMORYSTATUSEX memory = {.dwLength = sizeof(memory)};
    if (!QueryInformationJobObject(broker.job, JobObjectBasicAccountingInformation, &cpu, sizeof(cpu), NULL) ||
        !GlobalMemoryStatusEx(&memory)) return;
    KernelUsageSample sample = {.elapsed_ns = (now - broker.accounting_start) * 1000000,
                                .user_ns = (uint64_t)cpu.TotalUserTime.QuadPart * 100,
                                .system_ns = (uint64_t)cpu.TotalKernelTime.QuadPart * 100,
                                .capacity = memory.ullTotalPhys};
    AcquireSRWLockShared(&broker.lock);
    for (size_t i = 0; i < broker.count; ++i) {
        PROCESS_MEMORY_COUNTERS_EX counters = {.cb = sizeof(counters)};
        HANDLE process = broker.members[i].process;
        if (GetProcessMemoryInfo(process, (PROCESS_MEMORY_COUNTERS *)&counters, sizeof(counters))) {
            sample.committed += counters.PrivateUsage;
            FILETIME created, exited, kernel, user;
            if (GetProcessTimes(process, &created, &exited, &kernel, &user))
                kernel_ptable_sample_worker(&broker.instance.processes, broker.members[i].pid,
                                            time_ns(user), time_ns(kernel), counters.WorkingSetSize);
        } else if (WaitForSingleObject(process, 0) != WAIT_OBJECT_0) {
            // Keep the last complete sample if a live member could not be read.
            ReleaseSRWLockShared(&broker.lock);
            return;
        }
    }
    ReleaseSRWLockShared(&broker.lock);
    kernel_ptable_sample(&broker.instance.processes, sample, broker.cpus);
}

// The job's port: every process that joins the job (the first worker, which the launcher puts
// there, and every process a member starts, which the host puts there) and every one that ends.
static DWORD WINAPI watch_job(void *argument) {
    (void)argument;
    ULONGLONG next = broker.accounting_start + 1000;
    for (;;) {
        ULONGLONG now = GetTickCount64();
        if (now >= next) {
            sample_job(now);
            next = now + 1000;
        }
        DWORD message;
        ULONG_PTR key;
        OVERLAPPED *detail;
        if (!GetQueuedCompletionStatus(broker.port, &message, &key, &detail, (DWORD)(next - now))) continue;
        DWORD pid = (DWORD)(uintptr_t)detail;
        if (message == JOB_OBJECT_MSG_NEW_PROCESS) {
            HANDLE process = hold(pid, 1);
            if (process) CloseHandle(process);
        } else if (message == JOB_OBJECT_MSG_EXIT_PROCESS || message == JOB_OBJECT_MSG_ABNORMAL_EXIT_PROCESS) {
            member_ended(pid);
        }
    }
    return 0;
}

// ---- The requests (KernelBrokerHost)

static int member(void *context, int64_t process) {
    (void)context;
    HANDLE handle = open_member(process);
    if (!handle) return -LINUX_ESRCH;
    CloseHandle(handle);
    return 0;
}

// The handle goes into the requester as it is (DuplicateHandle with the same access), not
// inheritable; the reply carries its value there.
static int import(void *context, int64_t requester, int64_t source, int64_t handle, int64_t *out, uint32_t *flags) {
    const Connection *connection = context;
    if (!connection->requester || GetProcessId(connection->requester) != (DWORD)requester) return -LINUX_EPERM;
    HANDLE from = open_member(source);
    if (!from) return -LINUX_ESRCH;
    HANDLE copy = NULL;
    int error = DuplicateHandle(from, (HANDLE)(uintptr_t)handle, connection->requester, &copy, 0, FALSE,
                                DUPLICATE_SAME_ACCESS)
                    ? 0
                    : (int)linux_error(GetLastError());
    CloseHandle(from);
    if (error) return error;
    *out = (int64_t)(uintptr_t)copy;
    *flags = 0;
    return 0;
}

// HOLD: the broker's own copy of the requester's handle.
static int take(void *context, int64_t requester, int64_t handle, int64_t received, int64_t *own) {
    const Connection *connection = context;
    (void)received;
    if (!connection->requester || GetProcessId(connection->requester) != (DWORD)requester) return -LINUX_EPERM;
    HANDLE copy = NULL;
    if (!DuplicateHandle(connection->requester, (HANDLE)(uintptr_t)handle, GetCurrentProcess(), &copy, 0, FALSE,
                         DUPLICATE_SAME_ACCESS))
        return (int)linux_error(GetLastError());
    *own = (int64_t)(uintptr_t)copy;
    return 0;
}

// FETCH: a copy in the requester, as IMPORT's.
static int give(void *context, int64_t requester, int64_t own, int64_t *out) {
    const Connection *connection = context;
    if (!connection->requester || GetProcessId(connection->requester) != (DWORD)requester) return -LINUX_EPERM;
    HANDLE copy = NULL;
    if (!DuplicateHandle(GetCurrentProcess(), (HANDLE)(uintptr_t)own, connection->requester, &copy, 0, FALSE,
                         DUPLICATE_SAME_ACCESS))
        return (int)linux_error(GetLastError());
    *out = (int64_t)(uintptr_t)copy;
    return 0;
}

static void drop(void *context, int64_t own) {
    (void)context;
    CloseHandle((HANDLE)(uintptr_t)own);
}

static const KernelBrokerHost host = {.member = member, .import = import, .take = take, .give = give, .drop = drop};

// What the broker's own view of the instance lets go of (a dead member's queued messages).
static int release_own(Instance *instance, int64_t id) {
    (void)instance;
    return kernel_broker_release_own(&role, id);
}

typedef struct {
    KernelBrokerRequest request;
    WSAPROTOCOL_INFOW packet;
} SocketPinRequest;

typedef struct {
    KernelBrokerReply reply;
    WSAPROTOCOL_INFOW packet;
} SocketFetchReply;

typedef struct {
    DWORD pid;
    WSAPROTOCOL_INFOW *packet;
} SocketRecipient;

static int copy_socket(uintptr_t socket, void *context) {
    SocketRecipient *recipient = context;
    return WSADuplicateSocketW((SOCKET)socket, recipient->pid, recipient->packet)
               ? -linux_errno_from_wsa(WSAGetLastError()) : 0;
}

static void reap_sockets(Instance *instance) {
    (void)instance;
    kernel_broker_reap(&role);
}

// ---- Dials (core/net/dialer.h) ------------------------------------------------------------------

static DWORD WINAPI run_dialer(void *argument) {
    (void)argument;
    static WSAPOLLFD polled[1 + KERNEL_DIALS];
    static KernelDialerWait waits[KERNEL_DIALS];
    for (;;) {
        size_t count = kernel_broker_dial_waits(&role, waits, KERNEL_DIALS);
        polled[0] = (WSAPOLLFD){.fd = broker.wake_in, .events = POLLRDNORM};
        for (size_t i = 0; i < count; ++i)
            polled[1 + i] = (WSAPOLLFD){.fd = (SOCKET)waits[i].socket,
                                        .events = waits[i].events & KERNEL_DIAL_WAIT_OUT ? POLLWRNORM : POLLRDNORM};
        if (WSAPoll(polled, (ULONG)(1 + count), -1) == SOCKET_ERROR) {
            Sleep(10);
            continue;
        }
        if (polled[0].revents) {
            char drained[64];
            while (recv(broker.wake_in, drained, sizeof(drained), 0) > 0) {}
        }
        for (size_t i = 0; i < count; ++i)
            if (polled[1 + i].revents) kernel_broker_dial_step(&role, waits[i].socket);
    }
}

// The thread's wake: two ends of a connection over the loopback, the reading one nonblocking.
static DWORD open_wake(void) {
    SOCKET listener = socket(AF_INET, SOCK_STREAM, IPPROTO_TCP);
    struct sockaddr_in address = {.sin_family = AF_INET, .sin_addr.s_addr = htonl(INADDR_LOOPBACK)};
    int length = sizeof(address);
    DWORD error = listener == INVALID_SOCKET ? (DWORD)WSAGetLastError() : 0;
    if (!error && (bind(listener, (struct sockaddr *)&address, length) || listen(listener, 1) ||
                   getsockname(listener, (struct sockaddr *)&address, &length)))
        error = (DWORD)WSAGetLastError();
    if (!error && ((broker.wake_out = socket(AF_INET, SOCK_STREAM, IPPROTO_TCP)) == INVALID_SOCKET ||
                   connect(broker.wake_out, (struct sockaddr *)&address, length) ||
                   (broker.wake_in = accept(listener, NULL, NULL)) == INVALID_SOCKET))
        error = (DWORD)WSAGetLastError();
    u_long on = 1;
    if (!error && ioctlsocket(broker.wake_in, FIONBIO, &on)) error = (DWORD)WSAGetLastError();
    if (listener != INVALID_SOCKET) closesocket(listener);
    return error;
}

DWORD windows_broker_set_egress(const char *setting) {
    WSADATA data;
    if (WSAStartup(MAKEWORD(2, 2), &data)) return ERROR_NOT_READY;
    const KernelDialerHost dial_host = windows_dialer_host(NULL);
    if (kernel_broker_set_egress(&role, setting, &dial_host)) return ERROR_INVALID_PARAMETER;
    if (!role.dials) return ERROR_SUCCESS; // nothing to dial
    DWORD error = open_wake();
    if (error) return error;
    HANDLE thread = CreateThread(NULL, 64 * 1024, run_dialer, NULL, 0, NULL);
    if (!thread) return GetLastError();
    CloseHandle(thread);
    return ERROR_SUCCESS;
}

// KernelBroker.wake: a dial started, and the dial thread has a socket more to wait on.
static void wake_dialer(KernelBroker *woken) {
    (void)woken;
    if (broker.wake_out != INVALID_SOCKET) send(broker.wake_out, "d", 1, 0);
}

typedef struct {
    KernelBrokerRequest request;
    char id[WINDOWS_AUDIO_DEVICE_ID];
} AudioSelectRequest;

_Static_assert(sizeof(AudioSelectRequest) <= sizeof(SocketPinRequest), "audio request fits broker message buffer");

static int serve_host_device(const Connection *connection, DWORD pid, const void *message, DWORD size,
                             KernelBrokerReply *reply, HANDLE *remote) {
    KernelBrokerRequest request;
    if (size < sizeof(request)) return 0;
    memcpy(&request, message, sizeof(request));
    bool select = request.operation == KERNEL_BROKER_AUDIO_SELECT;
    if (request.operation != KERNEL_BROKER_SERIAL_LIST && request.operation != KERNEL_BROKER_SERIAL_OPEN &&
        request.operation != KERNEL_BROKER_AUDIO_ROUTE && !select) return 0;
    *reply = (KernelBrokerReply){.error = -LINUX_EINVAL, .handle = -1};
    if (size != (select ? sizeof(AudioSelectRequest) : sizeof(request)) ||
        request.magic != KERNEL_BROKER_MAGIC || request.version != KERNEL_BROKER_VERSION || request.reserved)
        return 1;
    if (!connection->requester || !pid || request.process != pid) {
        reply->error = -LINUX_EPERM;
    } else if (select) {
        const char *id = (const char *)message + offsetof(AudioSelectRequest, id);
        if ((request.handle == 0 || request.handle == 1) && *id && memchr(id, 0, WINDOWS_AUDIO_DEVICE_ID))
            reply->error = windows_audio_select(request.handle != 0, id);
    } else if (request.operation == KERNEL_BROKER_AUDIO_ROUTE) {
        if (request.handle == 0 || request.handle == 1)
            reply->error = windows_audio_set_attached(request.handle != 0);
    } else if (request.operation == KERNEL_BROKER_SERIAL_LIST) {
        if (request.handle) return 1;
        memcpy(&reply->handle, &broker.serial.ports, sizeof(reply->handle));
        reply->error = 0;
    } else if (request.handle > 0 && request.handle <= KERNEL_SERIAL_PORTS) {
        HANDLE handle;
        reply->error = windows_serial_open(&broker.serial, (unsigned)request.handle, &handle);
        if (!reply->error) {
            if (DuplicateHandle(GetCurrentProcess(), handle, connection->requester, remote, 0, FALSE,
                                DUPLICATE_SAME_ACCESS)) reply->handle = (int64_t)(uintptr_t)*remote;
            else reply->error = (int)linux_error(GetLastError());
            CloseHandle(handle);
        }
    }
    return 1;
}

// Serves one connection until its member closes it.
static DWORD WINAPI serve_connection(void *argument) {
    Connection connection = {.pipe = argument};
    ULONG pid = 0;
    // The host names the process at the other end. Held, it stays that process for the
    // connection's life, so it is checked once.
    if (GetNamedPipeClientProcessId(connection.pipe, &pid)) connection.requester = open_member(pid);
    if (!connection.requester) pid = 0; // refused: kernel_broker_serve answers -EPERM
    for (;;) {
        _Static_assert(sizeof(WindowsMountRequest) > sizeof(SocketPinRequest), "broker message capacity");
        _Alignas(WindowsMountRequest) unsigned char message[sizeof(WindowsMountRequest) + 1];
        DWORD size = 0;
        if (!ReadFile(connection.pipe, message, sizeof(message), &size, NULL)) {
            if (GetLastError() != ERROR_MORE_DATA) break;
            // Too long to be a request: the rest goes, and the message is refused as it is.
            unsigned char rest[1024];
            DWORD more;
            while (!ReadFile(connection.pipe, rest, sizeof(rest), &more, NULL) && GetLastError() == ERROR_MORE_DATA) {}
        }
        if (size == sizeof(WindowsMountRequest)) {
            WindowsMountRequest request;
            WindowsMountReply reply = {0};
            memcpy(&request, message, sizeof(request));
            windows_mount_serve(broker.grants, connection.requester, &request, &reply);
            DWORD written;
            if (!WriteFile(connection.pipe, &reply, sizeof(reply), &written, NULL) || written != sizeof(reply)) break;
            continue;
        }
        SocketFetchReply response = {0};
        DWORD response_size = sizeof(response.reply);
        KernelBrokerRequest request;
        KernelObjectId described;
        KernelDialRequest dial;
        int dialing = kernel_dial_request_parse(message, size, pid, &described, &dial);
        int sockets = dialing ? 0 : kernel_broker_socket_request(message, size, pid, &request);
        HANDLE serial_copy = NULL;
        if (dialing) {
            response.reply = (KernelBrokerReply){
                .error = dialing < 0 ? dialing : kernel_broker_dial(&role, pid, described, &dial), .handle = -1};
        } else if (sockets) {
            int error = sockets < 0 ? sockets : 0;
            int pinning =
                request.operation == KERNEL_BROKER_PIN_SOCKET || request.operation == KERNEL_BROKER_EXPORT_SOCKET;
            if (request.operation == KERNEL_BROKER_FETCH_SOCKET) response_size = sizeof(response);
            // The form this transport carries: a pinned socket's packet follows the request.
            if (!error && size != (pinning ? sizeof(SocketPinRequest) : sizeof(request))) error = -LINUX_EINVAL;
            uintptr_t socket = (uintptr_t)-1;
            if (!error && pinning)
                error = windows_socket_handoff_open(message + offsetof(SocketPinRequest, packet),
                                                    sizeof(WSAPROTOCOL_INFOW), 0, &socket);
            if (!error) {
                SocketRecipient recipient = {.pid = pid, .packet = &response.packet};
                int kept;
                error = kernel_broker_socket(&role, pid, &request, socket, &kept, copy_socket, &recipient);
                if (!kept && socket != (uintptr_t)-1) host_socket_close(socket);
            }
            response.reply = (KernelBrokerReply){.error = error, .handle = -1};
        } else if (!serve_host_device(&connection, pid, message, size, &response.reply, &serial_copy)) {
            int64_t handle;
            kernel_broker_serve(&host, &connection, &role.holds, pid, message, size, -1, &response.reply, &handle);
        }
        DWORD written;
        if (!WriteFile(connection.pipe, &response, response_size, &written, NULL) || written != response_size) {
            if (serial_copy)
                DuplicateHandle(connection.requester, serial_copy, NULL, NULL, 0, FALSE, DUPLICATE_CLOSE_SOURCE);
            break;
        }
    }
    if (connection.requester) CloseHandle(connection.requester);
    CloseHandle(connection.pipe);
    return 0;
}

static HANDLE new_pipe(DWORD first) {
    return CreateNamedPipeW(broker.pipe, PIPE_ACCESS_DUPLEX | first,
                            PIPE_TYPE_MESSAGE | PIPE_READMODE_MESSAGE | PIPE_WAIT | PIPE_REJECT_REMOTE_CLIENTS,
                            PIPE_UNLIMITED_INSTANCES, sizeof(SocketFetchReply), sizeof(SocketPinRequest), 0,
                            &broker.security);
}

// Takes each connection on a thread of its own.
static DWORD WINAPI listen_pipe(void *argument) {
    (void)argument;
    for (HANDLE pipe = broker.listening; pipe != INVALID_HANDLE_VALUE; pipe = new_pipe(0)) {
        if (!ConnectNamedPipe(pipe, NULL) && GetLastError() != ERROR_PIPE_CONNECTED) {
            CloseHandle(pipe);
            continue;
        }
        HANDLE thread = CreateThread(NULL, 64 * 1024, serve_connection, pipe, 0, NULL);
        if (thread) CloseHandle(thread);
        else CloseHandle(pipe);
    }
    return 1;
}

// The SID of this process's user, as SDDL writes it, in memory LocalFree releases; NULL on failure.
static wchar_t *user_sid(void) {
    HANDLE token;
    if (!OpenProcessToken(GetCurrentProcess(), TOKEN_QUERY, &token)) return NULL;
    union {
        TOKEN_USER user;
        unsigned char bytes[sizeof(TOKEN_USER) + SECURITY_MAX_SID_SIZE];
    } information;
    DWORD size;
    wchar_t *text = NULL;
    if (GetTokenInformation(token, TokenUser, &information, sizeof(information), &size))
        ConvertSidToStringSidW(information.user.User.Sid, &text);
    CloseHandle(token);
    return text;
}

// Who may open the pipe: this user, and processes of the AppContainer `sandbox`, whose tokens
// are of low integrity.
static DWORD pipe_security(PSID sandbox) {
    wchar_t *user = user_sid(), *container = NULL;
    DWORD error = user ? ERROR_SUCCESS : GetLastError();
    if (!error && sandbox && !ConvertSidToStringSidW(sandbox, &container)) error = GetLastError();
    wchar_t sddl[512];
    if (!error) {
        if (container) swprintf(sddl, 512, L"D:P(A;;GA;;;%ls)(A;;GRGW;;;%ls)S:(ML;;NW;;;LW)", user, container);
        else swprintf(sddl, 512, L"D:P(A;;GA;;;%ls)", user);
        broker.security = (SECURITY_ATTRIBUTES){.nLength = sizeof(broker.security)};
        if (!ConvertStringSecurityDescriptorToSecurityDescriptorW(sddl, SDDL_REVISION_1,
                                                                  &broker.security.lpSecurityDescriptor, NULL))
            error = GetLastError();
    }
    LocalFree(user);
    LocalFree(container);
    return error;
}

// The members' namespace for named objects: their AppContainer's.
static DWORD objects_namespace(PSID sandbox) {
    if (!sandbox) return ERROR_SUCCESS;
    wchar_t path[WINDOWS_OBJECT_NAME_CHARS / 2 - 1];
    ULONG length = 0;
    if (!GetAppContainerNamedObjectPath(NULL, sandbox, sizeof(path) / sizeof(*path) - 1, path, &length))
        return GetLastError();
    wcscat(path, L"\\");
    windows_objects_set_namespace(path);
    return ERROR_SUCCESS;
}

void windows_broker_end(unsigned status) { TerminateJobObject(broker.job, status); }

DWORD windows_broker_open_with_serial(PSID sandbox, const WindowsSerialConfig *serial) {
    if (serial) broker.serial = *serial;
    DWORD error = objects_namespace(sandbox);
    if (error) return error;
    JOBOBJECT_EXTENDED_LIMIT_INFORMATION limits = {
        .BasicLimitInformation.LimitFlags = JOB_OBJECT_LIMIT_KILL_ON_JOB_CLOSE};
    if (!(broker.job = CreateJobObjectW(NULL, NULL)) ||
        !SetInformationJobObject(broker.job, JobObjectExtendedLimitInformation, &limits, sizeof(limits)) ||
        !(broker.port = CreateIoCompletionPort(INVALID_HANDLE_VALUE, NULL, 0, 1)))
        return GetLastError();
    JOBOBJECT_ASSOCIATE_COMPLETION_PORT port = {.CompletionKey = broker.job, .CompletionPort = broker.port};
    if (!SetInformationJobObject(broker.job, JobObjectAssociateCompletionPortInformation, &port, sizeof(port)))
        return GetLastError();
    SECURITY_ATTRIBUTES inherit = {sizeof(inherit), NULL, TRUE};
    broker.section = CreateFileMappingW(INVALID_HANDLE_VALUE, &inherit, PAGE_READWRITE | SEC_RESERVE, 0,
                                        sizeof(WindowsSharedInstance), NULL);
    if (!broker.section) return GetLastError();
    WindowsSharedInstance *mapped = MapViewOfFile(broker.section, FILE_MAP_WRITE, 0, 0, sizeof(*mapped));
    if (!mapped) return GetLastError();
    KernelInstanceShared *shared = &mapped->kernel;
    // Commit the existing instance state and channel buffers. Pipe payload pages stay reserved.
    if (!VirtualAlloc(shared, offsetof(KernelInstanceShared, pipe_payloads), MEM_COMMIT, PAGE_READWRITE) ||
        !VirtualAlloc(&mapped->checkpoint, sizeof(mapped->checkpoint), MEM_COMMIT, PAGE_READWRITE))
        return GetLastError();
    if (kernel_local_instance_init(&broker.instance, shared, 1, windows_process_table_host(), kernel_wake_host(), NULL))
        return ERROR_INVALID_DATA;
    broker.instance.instance.release_handle = release_own;
    broker.instance.instance.reap_sockets = reap_sockets;
    kernel_broker_init(&role, &broker.instance.instance, &host, NULL, host_socket_close, GetCurrentProcessId());
    role.wake = wake_dialer;

    unsigned char random[16];
    if (BCryptGenRandom(NULL, random, sizeof(random), BCRYPT_USE_SYSTEM_PREFERRED_RNG)) return ERROR_GEN_FAILURE;
    int length = swprintf(broker.pipe, PIPE_NAME_CHARS, L"\\\\.\\pipe\\vmia-broker-");
    for (size_t index = 0; index < sizeof(random); ++index)
        length += swprintf(broker.pipe + length, PIPE_NAME_CHARS - (size_t)length, L"%02x", random[index]);
    char *name = windows_utf8_from_wide(broker.pipe);
    if (!name) return ERROR_NOT_ENOUGH_MEMORY;
    strcpy(broker.name, name);
    free(name);
    if ((error = pipe_security(sandbox))) return error;
    // The first instance claims the name: a process that made one before would fail it.
    broker.listening = new_pipe(FILE_FLAG_FIRST_PIPE_INSTANCE);
    return broker.listening == INVALID_HANDLE_VALUE ? GetLastError() : ERROR_SUCCESS;
}

DWORD windows_broker_open(PSID sandbox) { return windows_broker_open_with_serial(sandbox, NULL); }

HANDLE windows_broker_section(void) { return broker.section; }
void windows_broker_drop_lease(int64_t id) { if (id) (void)release_own(NULL, id); }
const char *windows_broker_name(void) { return broker.name; }
DWORD windows_broker_start_audio(int stats) { return windows_audio_start(&broker.instance.instance, stats); }

static LRESULT CALLBACK realtime_window(HWND window, UINT message, WPARAM wparam, LPARAM lparam) {
    if (message == WM_TIMECHANGE) {
        kernel_timerfd_realtime_changed(&broker.instance.instance);
        return 0;
    }
    return windows_user32()->DefWindowProcW(window, message, wparam, lparam);
}

static DWORD WINAPI watch_realtime(void *ready) {
    if (!windows_user32()) { SetEvent(ready); return 0; }
    const WNDCLASSW cls = {.lpfnWndProc = realtime_window, .hInstance = GetModuleHandleW(NULL),
                           .lpszClassName = L"VMIA.RealtimeMonitor"};
    HWND window = NULL;
    if (windows_user32()->RegisterClassW(&cls) || GetLastError() == ERROR_CLASS_ALREADY_EXISTS) {
        // WM_TIMECHANGE is broadcast to top-level windows, including hidden ones.
        window = windows_user32()->CreateWindowExW(0, cls.lpszClassName, L"", WS_POPUP, 0, 0, 0, 0,
                                 NULL, NULL, cls.hInstance, NULL);
    }
    if (window) kernel_timerfd_monitor_realtime(&broker.instance.instance);
    SetEvent(ready);
    if (!window) return 0;
    MSG message;
    while (windows_user32()->GetMessageW(&message, NULL, 0, 0) > 0) windows_user32()->DispatchMessageW(&message);
    windows_user32()->DestroyWindow(window);
    return 0;
}

static void start_realtime_monitor(void) {
    HANDLE ready = CreateEventW(NULL, TRUE, FALSE, NULL);
    if (!ready) return;
    HANDLE thread = CreateThread(NULL, 0, watch_realtime, ready, 0, NULL);
    if (thread) {
        HANDLE started[] = {ready, thread};
        // Start the subscription before the first member can arm a timer.
        WaitForMultipleObjects(2, started, FALSE, INFINITE);
        CloseHandle(thread);
    }
    CloseHandle(ready);
}

DWORD windows_broker_mount(unsigned slot, HANDLE root, int read_only) {
    if (broker.serving || slot >= WINDOWS_WORKER_MOUNTS || broker.grants[slot].root) return ERROR_INVALID_PARAMETER;
    BY_HANDLE_FILE_INFORMATION info;
    if (!GetFileInformationByHandle(root, &info)) return GetLastError();
    if (!(info.dwFileAttributes & FILE_ATTRIBUTE_DIRECTORY) || (info.dwFileAttributes & FILE_ATTRIBUTE_REPARSE_POINT))
        return ERROR_BAD_PATHNAME;
    // Retain the grant until process exit, independent of launcher cleanup.
    if (!DuplicateHandle(GetCurrentProcess(), root, GetCurrentProcess(), &broker.grants[slot].root,
                         0, FALSE, DUPLICATE_SAME_ACCESS)) return GetLastError();
    broker.grants[slot].read_only = read_only;
    return ERROR_SUCCESS;
}

DWORD windows_broker_admit(HANDLE process) {
    if (!AssignProcessToJobObject(broker.job, process)) return GetLastError();
    if (broker.serving) return ERROR_SUCCESS;
    HANDLE first = hold(GetProcessId(process), 0);
    if (first) CloseHandle(first);
    // Publish before the launcher resumes the first worker.
    broker.cpus = (unsigned)host_online_cpus();
    broker.accounting_start = GetTickCount64();
    sample_job(broker.accounting_start);
    LPTHREAD_START_ROUTINE serve[] = {watch_job, listen_pipe};
    for (size_t index = 0; index < sizeof(serve) / sizeof(*serve); ++index) {
        HANDLE thread = CreateThread(NULL, 64 * 1024, serve[index], NULL, 0, NULL);
        if (!thread) return GetLastError();
        CloseHandle(thread);
    }
    start_realtime_monitor();
    broker.serving = 1;
    return ERROR_SUCCESS;
}

// ---- In a worker --------------------------------------------------------------------------------

static struct {
    SRWLOCK lock;  // the pipe, which one request at a time uses
    wchar_t *pipe; // its name; NULL: no broker
    char *name;    // in UTF-8
    HANDLE connection;
    struct { SRWLOCK lock; HANDLE pipe; } files[8];
} member_state = {.lock = SRWLOCK_INIT};

int windows_broker_join(const char *name) {
    // Mounts can be consulted before the first guest program joins the instance.
    if (member_state.pipe) return strcmp(name, member_state.name) ? -LINUX_EINVAL : 0;
    if (!(member_state.name = _strdup(name)) || !(member_state.pipe = windows_wide_from_utf8(name)))
        return -LINUX_ENOMEM;
    return 0;
}

const char *windows_broker_joined(void) { return member_state.name; }

// Opens the connection, which the instance's broker may not be listening on for a moment.
static HANDLE connect_broker(void) {
    for (int tries = 0; tries < 50; ++tries) {
        HANDLE pipe = CreateFileW(member_state.pipe, GENERIC_READ | GENERIC_WRITE, 0, NULL, OPEN_EXISTING,
                                  SECURITY_SQOS_PRESENT | SECURITY_IDENTIFICATION, NULL);
        if (pipe != INVALID_HANDLE_VALUE) {
            DWORD mode = PIPE_READMODE_MESSAGE;
            if (SetNamedPipeHandleState(pipe, &mode, NULL, NULL)) return pipe;
            CloseHandle(pipe);
            return NULL;
        }
        if (GetLastError() != ERROR_PIPE_BUSY || !WaitNamedPipeW(member_state.pipe, 100)) Sleep(10);
    }
    return NULL;
}

// Sends the request over the locked pipe. A failed exchange discards the connection.
static int call_locked(const void *request, DWORD length, void *reply, DWORD reply_size) {
    DWORD size = 0;
    int ok = member_state.connection &&
             WriteFile(member_state.connection, request, length, &size, NULL) && size == length &&
             ReadFile(member_state.connection, reply, reply_size, &size, NULL) && size == reply_size;
    if (!ok && member_state.connection) {
        CloseHandle(member_state.connection);
        member_state.connection = NULL;
    }
    return ok ? 0 : -LINUX_EIO;
}

// File traffic has its own bounded pool of connections to the same authenticated
// listener. Neither a slow file nor a busy control pipe serializes other lanes.
// A failed write/read is never replayed: the operation may already have committed.
int windows_mount_call(const WindowsMountRequest *request, WindowsMountReply *reply) {
    if (!member_state.pipe) return -LINUX_EIO;
    const unsigned count = sizeof(member_state.files) / sizeof(member_state.files[0]);
    unsigned i = 0;
    while (i < count && !TryAcquireSRWLockExclusive(&member_state.files[i].lock)) ++i;
    if (i == count) {
        i = (GetCurrentThreadId() >> 2) % count;
        AcquireSRWLockExclusive(&member_state.files[i].lock);
    }
    HANDLE *pipe = &member_state.files[i].pipe;
    if (!*pipe) *pipe = connect_broker();
    DWORD bytes;
    int ok = *pipe && WriteFile(*pipe, request, sizeof(*request), &bytes, NULL) && bytes == sizeof(*request) &&
             ReadFile(*pipe, reply, sizeof(*reply), &bytes, NULL) && bytes == sizeof(*reply);
    if (!ok && *pipe) {
        CloseHandle(*pipe);
        *pipe = NULL;
    }
    ReleaseSRWLockExclusive(&member_state.files[i].lock);
    return ok ? reply->result : -LINUX_EIO;
}

static int call_message(const void *request, DWORD length, KernelBrokerReply *reply) {
    if (!member_state.pipe) return -LINUX_EIO;
    AcquireSRWLockExclusive(&member_state.lock);
    if (!member_state.connection) member_state.connection = connect_broker();
    int error = call_locked(request, length, reply, sizeof(*reply));
    ReleaseSRWLockExclusive(&member_state.lock);
    return error;
}

static int call(const KernelBrokerRequest *request, KernelBrokerReply *reply) {
    return call_message(request, sizeof(*request), reply);
}

int windows_broker_dial(Instance *instance, KernelObjectId description, uint32_t serial, unsigned command, unsigned family,
                        const KernelNetEndpoint *destination) {
    (void)instance;
    unsigned char message[sizeof(KernelBrokerRequest) + sizeof(KernelDialRequest)];
    size_t size;
    kernel_dial_request(description, serial, command, family, destination, GetCurrentProcessId(), message, &size);
    KernelBrokerReply reply;
    int error = call_message(message, (DWORD)size, &reply);
    return error ? error : reply.error;
}

int windows_broker_serial_list(uint64_t *out) {
    KernelBrokerRequest request = kernel_broker_request(KERNEL_BROKER_SERIAL_LIST, GetCurrentProcessId(), 0);
    KernelBrokerReply reply;
    int error = call(&request, &reply);
    if (!error) error = reply.error;
    if (!error) memcpy(out, &reply.handle, sizeof(*out));
    return error;
}

int windows_broker_serial_open(unsigned port, HANDLE *out) {
    KernelBrokerRequest request = kernel_broker_request(KERNEL_BROKER_SERIAL_OPEN, GetCurrentProcessId(), port);
    KernelBrokerReply reply;
    int error = call(&request, &reply);
    if (!error) error = reply.error;
    if (!error) *out = (HANDLE)(uintptr_t)reply.handle;
    return error;
}

int windows_broker_audio_set_attached(bool attached) {
    KernelBrokerRequest request = kernel_broker_request(KERNEL_BROKER_AUDIO_ROUTE, GetCurrentProcessId(), attached);
    KernelBrokerReply reply;
    int error = call(&request, &reply);
    return error ? error : reply.error;
}

int windows_broker_audio_select(bool input, const char *id) {
    AudioSelectRequest message = {.request = kernel_broker_request(KERNEL_BROKER_AUDIO_SELECT,
                                                                   GetCurrentProcessId(), input)};
    size_t length = strlen(id);
    if (!length || length >= sizeof(message.id)) return -LINUX_EINVAL;
    memcpy(message.id, id, length + 1);
    KernelBrokerReply reply;
    int error = call_message(&message, sizeof(message), &reply);
    return error ? error : reply.error;
}

static int publish_socket(unsigned operation, KernelObjectId description, uintptr_t socket) {
    if (!member_state.pipe) return -LINUX_EIO;
    SocketPinRequest message = {.request = kernel_broker_request(operation, GetCurrentProcessId(),
                                                               kernel_broker_socket_key(description))};
    AcquireSRWLockExclusive(&member_state.lock);
    if (!member_state.connection) member_state.connection = connect_broker();
    ULONG server;
    int error = -LINUX_EIO;
    if (member_state.connection && GetNamedPipeServerProcessId(member_state.connection, &server)) {
        if (WSADuplicateSocketW((SOCKET)socket, server, &message.packet)) error = -linux_errno_from_wsa(WSAGetLastError());
        else {
            KernelBrokerReply reply;
            error = call_locked(&message, sizeof(message), &reply, sizeof(reply));
            if (!error) error = reply.error;
        }
    }
    ReleaseSRWLockExclusive(&member_state.lock);
    return error;
}

int windows_broker_pin_socket(Instance *instance, KernelObjectId description, uintptr_t socket) {
    (void)instance;
    return publish_socket(KERNEL_BROKER_PIN_SOCKET, description, socket);
}

int windows_broker_export_socket(Instance *instance, KernelObjectId description, uintptr_t socket) {
    (void)instance;
    return publish_socket(KERNEL_BROKER_EXPORT_SOCKET, description, socket);
}

int windows_broker_fetch_socket(Instance *instance, KernelObjectId description, uintptr_t *socket) {
    (void)instance;
    if (!member_state.pipe) return -LINUX_EIO;
    KernelBrokerRequest request = kernel_broker_request(KERNEL_BROKER_FETCH_SOCKET, GetCurrentProcessId(),
                                                       kernel_broker_socket_key(description));
    SocketFetchReply response;
    AcquireSRWLockExclusive(&member_state.lock);
    if (!member_state.connection) member_state.connection = connect_broker();
    int error = call_locked(&request, sizeof(request), &response, sizeof(response));
    ReleaseSRWLockExclusive(&member_state.lock);
    if (error) return error;
    if (response.reply.error) return response.reply.error;
    return windows_socket_handoff_open(&response.packet, sizeof(response.packet), 0, socket);
}

void windows_broker_reap_sockets(Instance *instance) {
    (void)instance;
    KernelBrokerRequest request = kernel_broker_request(KERNEL_BROKER_REAP_SOCKETS, GetCurrentProcessId(), 0);
    KernelBrokerReply reply;
    call(&request, &reply);
}

int windows_broker_hold(Instance *instance, int64_t handle, int64_t *id) {
    (void)instance;
    KernelBrokerRequest request = kernel_broker_request(KERNEL_BROKER_HOLD, GetCurrentProcessId(), handle);
    KernelBrokerReply reply;
    int error = call(&request, &reply);
    if (error) return error;
    if (!reply.error) *id = reply.handle;
    return reply.error;
}

int windows_broker_fetch(Instance *instance, int64_t id, int release, int64_t *out) {
    (void)instance;
    *out = -1;
    KernelBrokerRequest request = kernel_broker_request(KERNEL_BROKER_FETCH, GetCurrentProcessId(), id);
    request.reserved = release ? KERNEL_BROKER_FETCH_RELEASE : 0;
    KernelBrokerReply reply;
    int error = call(&request, &reply);
    if (error) return error;
    if (!reply.error) *out = reply.handle;
    return reply.error;
}

int windows_broker_release(Instance *instance, int64_t id) {
    (void)instance;
    KernelBrokerRequest request = kernel_broker_request(KERNEL_BROKER_RELEASE, GetCurrentProcessId(), id);
    KernelBrokerReply reply;
    int error = call(&request, &reply);
    return error ? error : reply.error;
}

int windows_broker_import(Instance *instance, int32_t from, int64_t handle, int64_t *out) {
    *out = -1;
    int64_t source;
    int error = kernel_instance_process_host(instance, from, &source);
    if (error) return error;
    KernelBrokerRequest request = kernel_broker_request(KERNEL_BROKER_IMPORT, source, handle);
    KernelBrokerReply reply;
    if ((error = call(&request, &reply))) return error;
    if (reply.error) return reply.error;
    *out = reply.handle;
    return 0;
}
