// Darwin BSD socket syscall translation onto core/net/socket.
// Split from personality/darwin/syscall.c (shared internal helpers in personality/darwin/internal.h).

#include "personality/darwin/internal.h"
#include "personality/darwin/mdns.h"
#include "core/linux_errno.h"
#include "core/fd/sys_file.h"
#include "core/mm/mm.h"
#include "core/net/socket.h"
#include "core/net/unix_socket.h"
#include "core/task/sys_cred.h"
#include "core/task/task.h"

#include <string.h>

static int darwin_sock_domain(int domain) {
    if (domain == 30) return 10; // Darwin AF_INET6 -> Linux AF_INET6
    return domain;
}

static int linux_sock_domain(int domain) {
    if (domain == 10) return 30; // Linux AF_INET6 -> Darwin AF_INET6
    return domain;
}

static int darwin_sock_flags(int flags) {
    int out = 0;
    if (flags & 0x0001) out |= 0x0001; // MSG_OOB
    if (flags & 0x0002) out |= 0x0002; // MSG_PEEK
    if (flags & 0x0004) out |= 0x0004; // MSG_DONTROUTE
    if (flags & 0x0008) out |= 0x0080; // MSG_EOR
    if (flags & 0x0010) out |= 0x0020; // MSG_TRUNC
    if (flags & 0x0020) out |= 0x0008; // MSG_CTRUNC
    if (flags & 0x0040) out |= 0x0100; // MSG_WAITALL
    if (flags & 0x0080) out |= 0x0040; // MSG_DONTWAIT
    return out;
}

static int darwin_sockaddr_to_linux(uint8_t *buf, size_t len) {
    if (len < 2) return -LINUX_EINVAL;
    uint16_t fam = (uint16_t)darwin_sock_domain(buf[1]);
    memcpy(buf, &fam, 2);
    return 0;
}

static void linux_sockaddr_to_darwin(uint8_t *buf, size_t len) {
    if (len < 2) return;
    uint16_t fam = 0;
    memcpy(&fam, buf, 2);
    buf[0] = (uint8_t)(len > 255 ? 255 : len);
    buf[1] = (uint8_t)linux_sock_domain(fam);
}

static int64_t darwin_scratch_acquire(KernelTask *task) {
    DarwinAbiState *state = kernel_darwin_state(task->process);
    kernel_darwin_abi_lock(task->process);
    if (state->scratch_count) {
        uint64_t addr = state->scratch_pages[--state->scratch_count];
        kernel_darwin_abi_unlock(task->process);
        return (int64_t)addr;
    }
    kernel_darwin_abi_unlock(task->process);
    GuestSyscall map = {.number = 222, .args = {0, 4096, 3, 2 | LINUX_MAP_ANONYMOUS, UINT64_MAX, 0}};
    return kernel_darwin_linux_syscall(task, &map).value;
}

static void darwin_scratch_release(KernelTask *task, uint64_t addr) {
    DarwinAbiState *state = kernel_darwin_state(task->process);
    kernel_darwin_abi_lock(task->process);
    if (state->scratch_count < 4u) {
        state->scratch_pages[state->scratch_count++] = addr;
        kernel_darwin_abi_unlock(task->process);
        return;
    }
    kernel_darwin_abi_unlock(task->process);
    darwin_mach_unmap(task, addr, 4096);
}

static int64_t darwin_getsockopt_out(const GuestMemory *memory, uint64_t val_addr, uint64_t len_addr,
                                     const void *src, uint32_t src_len) {
    uint32_t len = 0;
    if (guest_copy_in(memory, len_addr, &len, sizeof(len))) return -LINUX_EFAULT;
    uint32_t out_len = len < src_len ? len : src_len;
    if (out_len && guest_copy_out(memory, val_addr, src, out_len)) return -LINUX_EFAULT;
    return guest_copy_out(memory, len_addr, &out_len, sizeof(out_len)) ? -LINUX_EFAULT : 0;
}

int64_t darwin_socket_call(KernelTask *task, int64_t number, const uint64_t args[8]) {
    const GuestMemory *memory = task->process->memory;
    GuestSyscall call = {0};
    memcpy(call.args, args, sizeof(call.args));
    switch (number) {
    case 97: // socket
        call.number = 198;
        if ((int)args[0] == 32 /* PF_SYSTEM */ && (int)args[2] == 1 /* SYSPROTO_EVENT */) {
            call.args[0] = 16; // LINUX_AF_NETLINK
            call.args[1] = 3;  // SOCK_RAW
            call.args[2] = 15; // LINUX_NETLINK_KOBJECT_UEVENT
            return kernel_darwin_linux_syscall(task, &call).value;
        }
        if ((int)args[0] == 17 /* PF_ROUTE */) {
            call.args[0] = 16; // LINUX_AF_NETLINK
            call.args[1] = 3;  // SOCK_RAW
            call.args[2] = 0;  // LINUX_NETLINK_ROUTE
            return kernel_darwin_linux_syscall(task, &call).value;
        }
        call.args[0] = (uint64_t)(int64_t)darwin_sock_domain((int)args[0]);
        return kernel_darwin_linux_syscall(task, &call).value;
    case 135: // socketpair
        call.number = 199;
        call.args[0] = (uint64_t)(int64_t)darwin_sock_domain((int)args[0]);
        return kernel_darwin_linux_syscall(task, &call).value;
    case 106: // listen
        call.number = 201;
        return kernel_darwin_linux_syscall(task, &call).value;
    case 134: // shutdown
        call.number = 210;
        return kernel_darwin_linux_syscall(task, &call).value;
    case 105: case 118: { // setsockopt, getsockopt
        int level = (int)args[1], opt = (int)args[2];
        if (level == 0xffff) { // Darwin SOL_SOCKET -> Linux SOL_SOCKET (1)
            level = 1;
            switch (opt) {
            case 0x0001: opt = 1; break;  // SO_DEBUG
            case 0x0004: opt = 2; break;  // SO_REUSEADDR
            case 0x0008: opt = 9; break;  // SO_KEEPALIVE
            case 0x0010: opt = 5; break;  // SO_DONTROUTE
            case 0x0020: opt = 6; break;  // SO_BROADCAST
            case 0x0080: opt = 13; break; // SO_LINGER
            case 0x0100: opt = 10; break; // SO_OOBINLINE
            case 0x0200: opt = 15; break; // SO_REUSEPORT
            case 0x1001: opt = 7; break;  // SO_SNDBUF
            case 0x1002: opt = 8; break;  // SO_RCVBUF
            case 0x1003: opt = 19; break; // SO_SNDLOWAT
            case 0x1004: opt = 18; break; // SO_RCVLOWAT
            case 0x1005: opt = 21; break; // SO_SNDTIMEO
            case 0x1006: opt = 20; break; // SO_RCVTIMEO
            case 0x1007: opt = 4; break;  // SO_ERROR
            case 0x1008: opt = 3; break;  // SO_TYPE
            case 0x1100: case 0x1101: { // SO_DEFUNCTOK, SO_ISDEFUNCT
                if (number == 105) return 0; // setsockopt
                uint32_t len = 0;
                if (guest_copy_in(memory, args[4], &len, sizeof(len))) return -LINUX_EFAULT;
                int32_t val = opt == 0x1100 ? 1 : 0;
                uint32_t out_len = len < sizeof(val) ? len : (uint32_t)sizeof(val);
                if (out_len && guest_copy_out(memory, args[3], &val, out_len)) return -LINUX_EFAULT;
                if (guest_copy_out(memory, args[4], &out_len, sizeof(out_len))) return -LINUX_EFAULT;
                return 0;
            }
            case 0x1022: { // SO_NOSIGPIPE
                GuestFdTable *table = task->process->files ? task->process->files->table : NULL;
                GuestFileDescription *fd_desc = table ? guest_fd_file(table, (int)args[0]) : NULL;
                if (!fd_desc) return -LINUX_EBADF;
                if (number == 105) { // setsockopt
                    int32_t val = 0;
                    if (args[4] < sizeof(val)) return -LINUX_EINVAL;
                    if (guest_copy_in(memory, args[3], &val, sizeof(val))) return -LINUX_EFAULT;
                    guest_file_set_nosigpipe(fd_desc, val != 0);
                    return 0;
                } else { // getsockopt
                    int32_t val = guest_file_nosigpipe(fd_desc) ? 1 : 0;
                    return darwin_getsockopt_out(memory, args[3], args[4], &val, (uint32_t)sizeof(val));
                }
            }
            default: return -LINUX_ENOPROTOOPT;
            }
        } else if (level == 6) { // IPPROTO_TCP: Darwin -> Linux option numbers
            if (number == 118 && (opt == 0x106 || opt == 0x200)) { // TCP_CONNECTION_INFO / TCP_INFO
                GuestFdTable *table = task->process->files ? task->process->files->table : NULL;
                const GuestFdResource *res = table ? guest_fd_get(table, (int)args[0]) : NULL;
                if (!res) return -LINUX_EBADF;
                uint32_t mask = (res->ops && res->ops->poll_mask) ? res->ops->poll_mask(res->metadata)
                                                                  : (GUEST_EVENT_IN | GUEST_EVENT_OUT);
                uint8_t tcp_state = 2; // TCPS_SYN_SENT
                if (guest_socket_is_connected(*res))
                    tcp_state = 4; // TCPS_ESTABLISHED
                else if (mask & (GUEST_EVENT_HUP | GUEST_EVENT_ERR))
                    tcp_state = (mask & GUEST_EVENT_IN) ? 7 : 0; // TCPS_CLOSE_WAIT / TCPS_CLOSED
                uint8_t info[424];
                memset(info, 0, sizeof(info));
                uint32_t struct_size = opt == 0x106 ? 112u : 424u;
                info[0] = tcp_state;
                if (opt == 0x106) { // struct tcp_connection_info
                    info[1] = 6; // tcpi_snd_wscale
                    info[2] = 6; // tcpi_rcv_wscale
                    uint32_t v_opt = 7, v_rto = 200, v_mss = 1460, v_wnd = 65536;
                    memcpy(info + 0x04, &v_opt, 4);
                    memcpy(info + 0x0c, &v_rto, 4);
                    memcpy(info + 0x10, &v_mss, 4);
                    memcpy(info + 0x18, &v_wnd, 4);
                    memcpy(info + 0x1c, &v_wnd, 4);
                    memcpy(info + 0x24, &v_wnd, 4);
                } else { // struct tcp_info (0x200)
                    info[1] = 7; // tcpi_options
                    info[2] = 6; // tcpi_snd_wscale
                    info[3] = 6; // tcpi_rcv_wscale
                    uint32_t v_mss = 1460, v_wnd = 65536;
                    memcpy(info + 0x0c, &v_mss, 4);
                    memcpy(info + 0x10, &v_mss, 4);
                    memcpy(info + 0x28, &v_wnd, 4);
                    memcpy(info + 0x2c, &v_wnd, 4);
                    memcpy(info + 0x30, &v_wnd, 4);
                }
                return darwin_getsockopt_out(memory, args[3], args[4], info, struct_size);
            }
            switch (opt) {
            case 0x01: opt = 1; break;  // TCP_NODELAY
            case 0x02: opt = 2; break;  // TCP_MAXSEG
            case 0x04: opt = 3; break;  // TCP_NOPUSH -> TCP_CORK
            case 0x10: opt = 4; break;  // TCP_KEEPALIVE -> TCP_KEEPIDLE
            case 0x20: opt = 18; break; // TCP_CONNECTIONTIMEOUT -> TCP_USER_TIMEOUT
            case 0x101: opt = 5; break; // TCP_KEEPINTVL
            case 0x102: opt = 6; break; // TCP_KEEPCNT
            case 0x201: opt = 25; break; // TCP_NOTSENT_LOWAT
    default: break;
            }
        } else if (number == 118 && level == 0 && (opt == 0x1 || opt == 0x2 || opt == 0x3 || opt == 0x6)) {
            // SOL_LOCAL: LOCAL_PEERCRED (0x1), LOCAL_PEERPID (0x2), LOCAL_PEEREPID (0x3), LOCAL_PEERTOKEN (0x6)
            GuestFdTable *table = task->process->files ? task->process->files->table : NULL;
            const GuestFdResource *res = table ? guest_fd_get(table, (int)args[0]) : NULL;
            if (!res) return -LINUX_EBADF;
            const KernelCredentials *cred = kernel_task_cred(task);
            uint32_t pid = (uint32_t)task->process->pid;
            uint8_t buf[76] = {0};
            uint32_t need = 0;
            if (opt == 0x2 || opt == 0x3) {
                need = 4;
                memcpy(buf, &pid, 4);
            } else if (opt == 0x1) { // struct xucred
                need = 76;
                uint32_t ver = 0, uid = cred ? cred->euid : 0;
                int16_t ngroups = 1;
                uint32_t gid = cred ? cred->egid : 0;
                memcpy(buf + 0, &ver, 4);
                memcpy(buf + 4, &uid, 4);
                memcpy(buf + 8, &ngroups, 2);
                memcpy(buf + 12, &gid, 4);
            } else { // LOCAL_PEERTOKEN: audit_token_t (8 x uint32_t)
                need = 32;
                uint32_t tok[8] = {
                    cred ? cred->uid : 0, cred ? cred->euid : 0, cred ? cred->egid : 0,
                    cred ? cred->uid : 0, cred ? cred->gid : 0, pid, pid, 1
                };
                memcpy(buf, tok, 32);
            }
            return darwin_getsockopt_out(memory, args[3], args[4], buf, need);
        } else if (number == 118 && level == 0 && opt == 0x25e0) {
            GuestFdTable *table = task->process->files ? task->process->files->table : NULL;
            const GuestFdResource *res = table ? guest_fd_get(table, (int)args[0]) : NULL;
            if (!res) return -LINUX_EBADF;
            int32_t val = 0;
            return darwin_getsockopt_out(memory, args[3], args[4], &val, (uint32_t)sizeof(val));
        }
        call.number = number == 105 ? 208 : 209;
        call.args[1] = (uint64_t)(int64_t)level;
        call.args[2] = (uint64_t)(int64_t)opt;
        int64_t sockopt_ret = kernel_darwin_linux_syscall(task, &call).value;
        if (sockopt_ret == 0 && number == 118 && level == 1 && opt == 4 && args[3] && args[4]) { // getsockopt(SOL_SOCKET, SO_ERROR)
            uint32_t olen = 0;
            int32_t lerr = 0;
            if (!guest_copy_in(memory, args[4], &olen, sizeof(olen)) && olen >= sizeof(lerr) &&
                !guest_copy_in(memory, args[3], &lerr, sizeof(lerr)) && lerr > 0) {
                int32_t derr = darwin_abi_errno(lerr);
                (void)guest_copy_out(memory, args[3], &derr, sizeof(derr));
            }
        }
        return sockopt_ret;
    }
    case 104: case 98: case 409: case 133: case 413: { // bind, connect[_nocancel], sendto[_nocancel]
        int is_sendto = number == 133 || number == 413;
        uint64_t addr_arg = is_sendto ? args[4] : args[1];
        uint32_t addr_len = is_sendto ? (uint32_t)args[5] : (uint32_t)args[2];
        int unix_dgram_noblock = 0;
        if (is_sendto) {
            call.args[3] = (uint64_t)(int64_t)darwin_sock_flags((int)args[3]);
            // On XNU, AF_UNIX SOCK_DGRAM sendto() never blocks on a full peer buffer (e.g. /var/run/syslog);
            // it immediately returns ENOBUFS instead of parking the sender (which can self-deadlock launchd).
            if (task->process->files && task->process->files->table) {
                GuestFileDescription *fd_desc = guest_fd_file(task->process->files->table, (int)args[0]);
                if (fd_desc && guest_file_nosigpipe(fd_desc))
                    call.args[3] |= 0x4000u; // LINUX_MSG_NOSIGNAL
                if (!(call.args[3] & 0x40u) && fd_desc && kernel_unix_is_dgram(guest_file_resource(fd_desc))) {
                    call.args[3] |= 0x40u; // LINUX_MSG_DONTWAIT
                    unix_dgram_noblock = 1;
                }
            }
        }
        call.number = number == 104 ? 200 : is_sendto ? 206 : 203;
        if (!addr_arg || !addr_len) {
            int64_t ret = kernel_darwin_linux_syscall(task, &call).value;
            return (unix_dgram_noblock && ret == -LINUX_EAGAIN) ? -LINUX_ENOBUFS : ret;
        }
        if (addr_len > 256) return -LINUX_EINVAL;
        uint8_t buf[256];
        if (guest_copy_in(memory, addr_arg, buf, addr_len)) return -LINUX_EFAULT;
        int err = darwin_sockaddr_to_linux(buf, addr_len);
        if (err) return err;
        // Route /var/run/mDNSResponder to the built-in portable mDNSResponder stub so
        // launchd creating the socket path on Linux does not intercept DNS/Bonjour IPC
        // into a guest mDNSResponder that lacks macOS kernel networking.
        if ((number == 98 || number == 409) && addr_len > 2 && buf[0] == 1 && buf[1] == 0) {
            char upath[128];
            size_t ulen = addr_len - 2;
            if (ulen >= sizeof(upath)) ulen = sizeof(upath) - 1;
            memcpy(upath, buf + 2, ulen);
            upath[ulen] = '\0';
            if (!strcmp(upath, "/var/run/mDNSResponder") || !strcmp(upath, "/private/var/run/mDNSResponder")) {
                if (!darwin_mdns_connect(task, (int)args[0])) return 0;
            }
        }
        int64_t scratch = darwin_scratch_acquire(task);
        if (scratch < 0) return scratch;
        int64_t ret = guest_copy_out(memory, (uint64_t)scratch, buf, addr_len) ? -LINUX_EFAULT : 0;
        if (!ret) {
            if (is_sendto) call.args[4] = (uint64_t)scratch;
            else call.args[1] = (uint64_t)scratch;
            ret = kernel_darwin_linux_syscall(task, &call).value;
        }
        darwin_scratch_release(task, (uint64_t)scratch);
        return (unix_dgram_noblock && ret == -LINUX_EAGAIN) ? -LINUX_ENOBUFS : ret;
    }
    case 30: case 404: case 31: case 32: case 29: case 403: { // accept[_nocancel], getpeername, getsockname, recvfrom[_nocancel]
        int is_recv = number == 29 || number == 403;
        uint64_t addr_arg = is_recv ? args[4] : args[1];
        uint64_t len_arg = is_recv ? args[5] : args[2];
        if (is_recv) call.args[3] = (uint64_t)(int64_t)darwin_sock_flags((int)args[3]);
        call.number = (number == 30 || number == 404) ? 202 : number == 31 ? 205 : number == 32 ? 204 : 207;
        int64_t ret = kernel_darwin_linux_syscall(task, &call).value;
        if (ret >= 0 && addr_arg && len_arg) {
            uint32_t out_len = 0;
            if (!guest_copy_in(memory, len_arg, &out_len, sizeof(out_len)) && out_len >= 2 && out_len <= 256) {
                uint8_t buf[256];
                if (!guest_copy_in(memory, addr_arg, buf, out_len)) {
                    linux_sockaddr_to_darwin(buf, out_len);
                    (void)guest_copy_out(memory, addr_arg, buf, out_len);
                }
            }
        }
        return ret;
    }
    case 27: case 401: case 28: case 402: { // recvmsg[_nocancel], sendmsg[_nocancel]
        typedef struct {
            uint64_t name;
            uint32_t namelen, pad0;
            uint64_t iov;
            int32_t iovlen, pad1;
            uint64_t control;
            uint32_t controllen;
            int32_t flags;
        } DarwinMsghdr;
        typedef struct {
            uint64_t name;
            uint32_t namelen, pad0;
            uint64_t iov, iovlen, control, controllen;
            uint32_t flags, pad1;
        } LinuxMsghdr;
        _Static_assert(sizeof(DarwinMsghdr) == 48 && sizeof(LinuxMsghdr) == 56, "msghdr ABI");
        int is_send = number == 28 || number == 402;
        int nosigpipe = 0;
        if (is_send && task->process->files && task->process->files->table) {
            GuestFileDescription *fd_desc = guest_fd_file(task->process->files->table, (int)args[0]);
            if (fd_desc && guest_file_nosigpipe(fd_desc)) nosigpipe = 1;
        }
        DarwinMsghdr dm;
        if (guest_copy_in(memory, args[1], &dm, sizeof(dm))) return -LINUX_EFAULT;
        if (dm.iovlen < 0) return -LINUX_EINVAL;
        int64_t scratch = darwin_scratch_acquire(task);
        if (scratch < 0) return scratch;
        LinuxMsghdr lm = {
            .name = dm.name, .namelen = dm.namelen,
            .iov = dm.iov, .iovlen = (uint64_t)(uint32_t)dm.iovlen,
            .control = 0, .controllen = 0,
            .flags = (uint32_t)darwin_sock_flags(dm.flags),
        };
        enum { SCRATCH_CMSG_OFF = 320, SCRATCH_CMSG_CAP = 4096 - SCRATCH_CMSG_OFF };
        int64_t ret = 0;
        uint32_t orig_dcontrollen = dm.controllen;
        if (is_send && dm.name && dm.namelen >= 2 && dm.namelen <= 256) {
            uint8_t sbuf[256];
            if (guest_copy_in(memory, dm.name, sbuf, dm.namelen)) ret = -LINUX_EFAULT;
            else ret = darwin_sockaddr_to_linux(sbuf, dm.namelen);
            if (!ret) {
                lm.name = (uint64_t)scratch + 64;
                if (guest_copy_out(memory, lm.name, sbuf, dm.namelen)) ret = -LINUX_EFAULT;
            }
        }
        if (!ret && is_send && dm.control && dm.controllen) {
            if (dm.controllen > SCRATCH_CMSG_CAP) {
                ret = -LINUX_EINVAL;
            } else {
                uint8_t dbuf[SCRATCH_CMSG_CAP], lbuf[SCRATCH_CMSG_CAP];
                if (guest_copy_in(memory, dm.control, dbuf, dm.controllen)) {
                    ret = -LINUX_EFAULT;
                } else {
                    size_t dpos = 0, lpos = 0;
                    while (dpos + 12 <= dm.controllen) {
                        uint32_t dlen;
                        int32_t dlevel, dtype;
                        memcpy(&dlen, dbuf + dpos, 4);
                        memcpy(&dlevel, dbuf + dpos + 4, 4);
                        memcpy(&dtype, dbuf + dpos + 8, 4);
                        if (dlen < 12 || dlen > dm.controllen - dpos) { ret = -LINUX_EINVAL; break; }
                        size_t payload = (size_t)dlen - 12;
                        size_t lentry = 16 + payload;
                        size_t laligned = (lentry + 7u) & ~(size_t)7u;
                        if (lpos + laligned > sizeof(lbuf)) { ret = -LINUX_EINVAL; break; }
                        uint64_t llen = (uint64_t)lentry;
                        int32_t llevel = dlevel == 0xffff ? 1 : dlevel;
                        memset(lbuf + lpos, 0, laligned);
                        memcpy(lbuf + lpos, &llen, 8);
                        memcpy(lbuf + lpos + 8, &llevel, 4);
                        memcpy(lbuf + lpos + 12, &dtype, 4);
                        if (payload) memcpy(lbuf + lpos + 16, dbuf + dpos + 12, payload);
                        lpos += laligned;
                        size_t daligned = ((size_t)dlen + 3u) & ~(size_t)3u;
                        if (daligned > dm.controllen - dpos) break;
                        dpos += daligned;
                    }
                    if (!ret && lpos) {
                        lm.control = (uint64_t)scratch + SCRATCH_CMSG_OFF;
                        lm.controllen = lpos;
                        if (guest_copy_out(memory, lm.control, lbuf, lpos)) ret = -LINUX_EFAULT;
                    }
                }
            }
        } else if (!ret && !is_send && dm.control && dm.controllen) {
            lm.control = (uint64_t)scratch + SCRATCH_CMSG_OFF;
            size_t lcap = (size_t)dm.controllen + 64;
            if (lcap > SCRATCH_CMSG_CAP) lcap = SCRATCH_CMSG_CAP;
            lm.controllen = lcap;
        }
        if (!ret && guest_copy_out(memory, (uint64_t)scratch, &lm, sizeof(lm))) ret = -LINUX_EFAULT;
        if (!ret) {
            call.number = is_send ? 211 : 212;
            call.args[1] = (uint64_t)scratch;
            call.args[2] = (uint64_t)(int64_t)darwin_sock_flags((int)args[2]);
            if (nosigpipe) call.args[2] |= 0x4000u; // LINUX_MSG_NOSIGNAL
            ret = kernel_darwin_linux_syscall(task, &call).value;
            if (!is_send && ret >= 0 && !guest_copy_in(memory, (uint64_t)scratch, &lm, sizeof(lm))) {
                uint32_t dcap = dm.controllen;
                dm.namelen = lm.namelen;
                dm.controllen = 0;
                dm.flags = 0;
                if (lm.flags & 0x0020) dm.flags |= 0x0010; // MSG_TRUNC
                if (lm.flags & 0x0008) dm.flags |= 0x0020; // MSG_CTRUNC
                if (dm.control && orig_dcontrollen && lm.controllen) {
                    size_t lbytes = lm.controllen > SCRATCH_CMSG_CAP ? SCRATCH_CMSG_CAP : (size_t)lm.controllen;
                    uint8_t lbuf[SCRATCH_CMSG_CAP], dbuf[SCRATCH_CMSG_CAP];
                    if (!guest_copy_in(memory, lm.control, lbuf, lbytes)) {
                        size_t lpos = 0, dpos = 0;
                        size_t dlimit = orig_dcontrollen > sizeof(dbuf) ? sizeof(dbuf) : (size_t)orig_dcontrollen;
                        while (lpos + 16 <= lbytes) {
                            uint64_t llen;
                            int32_t llevel, ltype;
                            memcpy(&llen, lbuf + lpos, 8);
                            memcpy(&llevel, lbuf + lpos + 8, 4);
                            memcpy(&ltype, lbuf + lpos + 12, 4);
                            if (llen < 16 || llen > lbytes - lpos) break;
                            size_t payload = (size_t)llen - 16;
                            size_t dentry = 12 + payload;
                            size_t daligned = (dentry + 3u) & ~(size_t)3u;
                            if (dpos + dentry > dlimit) { dm.flags |= 0x0020; break; } // MSG_CTRUNC
                            uint32_t dlen = (uint32_t)dentry;
                            int32_t dlevel = llevel == 1 ? 0xffff : llevel;
                            size_t clear_len = dpos + daligned <= dlimit ? daligned : dentry;
                            memset(dbuf + dpos, 0, clear_len);
                            memcpy(dbuf + dpos, &dlen, 4);
                            memcpy(dbuf + dpos + 4, &dlevel, 4);
                            memcpy(dbuf + dpos + 8, &ltype, 4);
                            if (payload) memcpy(dbuf + dpos + 12, lbuf + lpos + 16, payload);
                            dpos += clear_len;
                            size_t laligned = ((size_t)llen + 7u) & ~(size_t)7u;
                            if (laligned > lbytes - lpos) break;
                            lpos += laligned;
                        }
                        if (dpos && !guest_copy_out(memory, dm.control, dbuf, dpos))
                            dm.controllen = (uint32_t)dpos;
                    }
                    (void)dcap;
                }
                if (dm.name && dm.namelen >= 2 && dm.namelen <= 256) {
                    uint8_t sbuf[256];
                    if (!guest_copy_in(memory, dm.name, sbuf, dm.namelen)) {
                        linux_sockaddr_to_darwin(sbuf, dm.namelen);
                        (void)guest_copy_out(memory, dm.name, sbuf, dm.namelen);
                    }
                }
                (void)guest_copy_out(memory, args[1], &dm, sizeof(dm));
            }
        }
        darwin_scratch_release(task, (uint64_t)scratch);
        return ret;
    }
    default: return -LINUX_ENOSYS;
    }
}
