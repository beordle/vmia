# 实例的回环放进 core：名字加传输，传输按连接选

目的：guest 的 `127.0.0.0/8`、`::1`、通配地址和 eth0 的 `10.0.2.15` 是实例自己的网络（10-network.md，"Loopback"）。今天名字是实例的（`core/net/loopback.h` 的名字表），数据却走宿主回环上的 socket：guest 的每个 TCP 连接在宿主上是两个 socket，名字表把 guest 的地址翻成宿主的端口再翻回来。浏览器和 iOS 的单进程宿主没有宿主 socket（34-wasm.md 第 8.3 节），所以实例内部的 TCP/UDP 要完全在 core 里做。AF_UNIX 已经是这样做的（14-unix-sockets.md）。

结论（用户已定）：**回环 = 名字 + 传输，传输按连接选。**名字表不变；数据路径从宿主回环 socket 搬到 core 里的**本地传输**；本地传输就是 `core/net/unix.c` 的下半层拆出来，AF_UNIX 和 AF_INET 成为它上面的两个命名前端。原生宿主也改用它：只有一份实现。

## 1. 分层

```
 socket(2) ... recvmsg(2), poll, epoll
        |
        +-- AF_UNIX ---- core/net/unix_socket.c   guest 一侧：文件、guest 内存、控制消息、等待
        |                core/net/unix.c          命名前端：路径名、抽象名、凭据、SCM_RIGHTS、回收环
        |
        +-- AF_INET/6 -- core/net/socket.c        guest 一侧：选项、标志、按连接选传输、宿主传输
                         core/net/inet_local_socket.c  guest 一侧：本地 TCP 的内存、等待、信号
                         core/net/inet_local.c    命名前端：TCP/UDP 在本地传输上的语义
                         core/net/loopback.h      名字表：bind/listen/connect 的规则、临时端口、发布的端口
        v
 core/net/transport.c     本地传输：端点、接收队列、accept 队列、缓冲记账、唤醒点
                          （实例共享内存里，无指针，一个锁字；跨进程经 core/event/wake）
        v
 core/event/wake.c        唤醒点、门铃、中继线程（原生多进程）；同进程直接唤醒（单进程宿主）
```

| 模块 | 管什么 | 不管什么 |
| --- | --- | --- |
| `core/net/transport.{h,c}` | 记录区 `KernelTransportArea`（端点、消息、块、持有、权利记录的存储）；一次操作的锁和事后唤醒；端点的分配、持有和释放；消息和块；流的发送和接收（按前端给的合并规则）；数据报的入队和出队；accept 队列；关闭时的复位；就绪 | 名字、凭据、文件、guest 内存 |
| `core/net/unix.c` | AF_UNIX 的名字索引和自动绑定、凭据、SCM_RIGHTS（权利记录、按用户计数、回收环） | 队列怎么存 |
| `core/net/inet_local.c` | TCP 和 UDP 在传输上的语义（第 4、5 节） | 名字规则（名字表的事）、宿主 socket |
| `core/net/loopback.{h,c}` | 名字：保留、监听、查找、临时端口、`SO_REUSEADDR`/`SO_REUSEPORT`/`IPV6_V6ONLY`、`TIME_WAIT`、发布的端口；监听者的端点引用 | 数据 |
| `core/net/socket.c` | guest 的 AF_INET 文件：选项、标志、超时、信号、出网（egress）、宿主传输，以及每个调用按描述的传输分派 | 本地传输的细节 |

拆分的原则：凡是"一个端点给另一个端点送字节、对方读走"的事都在传输里；凡是"这个端点叫什么、能不能连、带着什么附件"的事在前端。消息带的附件（AF_UNIX 的凭据和文件，UDP 的来源地址，TCP 的紧急数据位置）由前端放、前端取，传输只按前端的规则决定"能不能并进上一条消息"和"释放时交给前端放掉"。

## 2. 传输的记录

`KernelInstanceShared` 里原来的 `KernelUnixArea unix_sockets` 和 `KernelUnixData unix_data` 改名为 `KernelTransportArea transport` 和两块数据池：

| 记录 | 数量（`core/instance/instance_limits.h`） | 用尽 |
| --- | --- | --- |
| 端点：域（UNIX、INET）、类型、状态、对端、监听者、accept 队列和半连接队列、`sndbuf`/`rcvbuf`、已发未读的记账、挂着的错误、关闭位、持有者、唤醒点；AF_UNIX 的名字和凭据，或 INET 的本地名、对端名和 TCP 的状态 | `KERNEL_TRANSPORT_ENDPOINTS` = 2048（两域共用） | `socket`、`accept`：`ENFILE`；`connect`（服务端那一端）：`ENOBUFS` |
| 消息：长度、读偏移、块链、发送端和它的记账；附件（凭据或来源地址，第一个权利） | `KERNEL_TRANSPORT_MESSAGES` = 16384 | `ENOBUFS`（UDP：丢弃，如 Linux 接收队列满） |
| 块：1 KiB，两个池：AF_UNIX 的 16 MiB（不变），回环的 64 MiB | `KERNEL_UNIX_CHUNKS` = 16384，`KERNEL_INET_CHUNKS` = 65536 | AF_UNIX：`ENOBUFS`；TCP：当作没有空间，等（第 4.4 节）；UDP：丢弃 |
| 持有（端点，guest pid，次数）：只有 AF_UNIX 用 | `KERNEL_UNIX_HOLDS` = 4096 | 同 14-unix-sockets.md |

记录区由锁字保护（`kernel_ptable_lock_word`，持有者死了可接管；区域锁管结构，AF_UNIX 已连接 stream 的收发只拿端点锁，见 14-unix-sockets.md 第 2 节），仍是"字节在锁下拷"，从不在锁下睡、调宿主或发通知；唤醒在放锁之后（`end`）。Linux worker 上共享内存是 `MAP_SHARED | MAP_ANONYMOUS`，没用到的块不占内存；Windows 的 section 按提交收费，回环池多 64 MiB 的提交。单进程宿主（wasm、iOS）把同一个结构放在自己的内存里，锁从不被争用。

**两个池**：回环的大流量（一个 TCP 连接默认能攒到 4 MiB，第 4.4 节）不该挤掉 AF_UNIX 的消息，反过来也一样。池由端点的域决定，块分配、释放和记账都按池。

## 3. 每个连接的传输

一个 AF_INET 描述在下面几个时刻定下它的传输，之后不变：

| 时刻 | 目的地 | 传输 |
| --- | --- | --- |
| `listen` | 绑在实例的地址上（不绑就是通配） | 本地：一个 LISTENING 端点，名字表的监听名字记下它的引用；发布的端口另有一个宿主监听 socket（第 6 节） |
| `connect`（TCP） | 实例里（回环、通配、`10.0.2.15`） | 本地：在监听端点的 accept 队列上放一个胚胎，自己的端点连上它 |
| `connect`（TCP） | 网关 `10.0.2.2` 或外面 | 宿主（`KernelHostNet`），和今天一样；已保留的 guest 名字放掉 |
| `accept` | 本地队列里的胚胎 | 本地；宿主监听 socket 上来的连接是宿主传输 |
| UDP | 每个数据报自己选：实例里的目的地走本地端点，外面和网关走宿主 socket；接收两边都看 | 两个来源 |

描述的共享状态（`KernelSocketState`，实例内存里，各进程看同一份）记下端点引用 `lo`。`lo` 不为 0 的描述，数据、关闭、就绪、等待都走 `core/net/inet_local.c`；它的宿主 socket 闲着（`guest_socket_handle` 对它报"没有"，宿主的 poll 不看它）。以后单进程宿主上宿主 socket 可以按需再开，这一步不做（第 9 节）。

**端点的寿命跟着描述。**AF_UNIX 按进程持有（fork 时给子进程加持有），因为 AF_UNIX 的文件就是端点。AF_INET 的文件是 `SocketObject`，跨进程共享的是描述（`core/instance/object.h` 的对象，fork、`SCM_RIGHTS`、Windows 的 handoff 都已经按描述算）；端点只有一个持有者：描述。描述最后一次关闭（`close_socket_description` 看到对象不再存活）时放掉端点；进程死了没关的，由 `kernel_instance_process_gone` 在放掉它对对象的持有之后扫一遍：所有者描述已死的 INET 端点放掉。放掉是幂等的（引用带代数）。

## 4. TCP

只模拟程序看得到的东西：连接的建立和拒绝、背压、半关闭、复位、`TIME_WAIT` 对重新绑定的影响。没有重传、窗口和拥塞控制。

### 4.1 建立和拒绝

- `connect` 先问名字表（`KERNEL_LOOPBACK_CONNECT`：精确地址先于通配）。没有监听者：阻塞的 `ECONNREFUSED`；非阻塞的 `EINPROGRESS`，之后 `poll` 报 `POLLIN|POLLOUT|POLLRDHUP|POLLHUP|POLLERR`，`SO_ERROR` 一次 `ECONNREFUSED`，再 `connect` 是 `ECONNABORTED`（在本机 Linux 上量的）。监听名字的端点不在监听（监听者刚关）时一样，由 `inet_local.c` 给出。
- 有：没绑定的先自动取一个临时端口（名字表，和今天一样）。在监听端点上做一个胚胎：它的本地名是连接者看到的对端（监听的地址，通配换成连接者用的回环地址或 `10.0.2.15`），对端名是连接者。连接者立即 CONNECTED，可写（`EPOLLOUT`）。
- **accept 队列满**（Linux：`sk_ack_backlog > sk_max_ack_backlog` 时丢 SYN，客户端重传）：连接者进**半连接队列**（端点状态 SYN_SENT，记在监听端点上），阻塞的等，非阻塞的 `EINPROGRESS`，之后照常用 `poll`/`SO_ERROR`/再次 `connect` 看结果。`accept` 取走一个胚胎时，把半连接队列的第一个变成胚胎、连上并唤醒它：握手由腾出位置的那一方替它做完，不需要任何线程替连接者等。监听者关闭时，半连接队列里的得到 `ECONNREFUSED`。
- `backlog` 夹到 4096（`somaxconn`），`listen` 再调一次可以改。
- 胚胎在 `accept` 之前对方就关闭了：胚胎留在队列里，`accept` 照样返回它，读到 EOF（或 `ECONNRESET`，按 4.3）。这修掉 90-known-defects.md 的"连接在 accept 之前关闭就永远 accept 不到"。

### 4.2 数据、背压和半关闭

- 流的发送并进接收队列的最后一条消息（和 AF_UNIX 一样）；接收跨消息收集。`MSG_PEEK`、`MSG_WAITALL`、`SO_RCVLOWAT`、`MSG_DONTWAIT`、`MSG_TRUNC`（丢弃）照 Linux。
- 流按 Linux 的序号记：接收端的 `received`（对方排进来的）、`visible`（进了接收窗口的，`rcv_nxt`）、`copied`（读走的）。窗口是 `rcvbuf` 减八分之一（`tcp_adv_win_scale`）；进不了窗口的字节还算发送方的（`SIOCOUTQ`），读走腾出窗口时再进来。
- 背压：发送方在途（排进去还没进窗口）的字节达到 `sndbuf` 时等（或 `EAGAIN`、部分计数）；`poll` 在在途的不超过 `sndbuf` 的三分之二时报可写（`sk_stream_is_writeable`）。
- `shutdown(SHUT_WR)`：对端读完之后读到 0，自己还能读。`SHUT_RD`：只在本地，之后的读返回 0（已经排队的先读出），对端照常能写，和 Linux 的 TCP 一样（AF_UNIX 的 `SHUT_RD` 会让对端写 `EPIPE`，TCP 不会）。

### 4.3 关闭、复位、`EPIPE`

按 Linux `tcp_close`、`tcp_reset` 的结果：

| 关闭的一方 | 对方看到 |
| --- | --- |
| 正常关闭（没有未读数据，没有 `SO_LINGER {1,0}`） | 读完已有数据后读到 0。之后第一次写**成功**（字节被丢弃，关掉的一方回 RST），并把对方的错误设成 `EPIPE`；再写 `EPIPE` 和 `SIGPIPE`；读仍是 0 |
| 有未读数据，或 `SO_LINGER {1,0}` | RST：已经排队的数据还能读完，然后一次 `ECONNRESET`，之后读 0；写先报一次 `ECONNRESET`（取走挂着的错误），之后 `EPIPE`；`poll` 报 `EPOLLERR | EPOLLHUP` |
| 胚胎还没被 accept 就被监听者关闭（监听者关闭） | 连接者 RST，同上 |

`SO_ERROR` 读出并清掉挂着的错误。

### 4.4 缓冲

实例的 `/proc/sys/net/ipv4/tcp_wmem` 和 `tcp_rmem` 各有三个正整数。IPv4 和 IPv6 在创建 TCP socket 时取中间值，初始分别为 16384 和 131072。已创建的 socket 保留原值，accept 的连接继承监听端的设置。UDP 默认收发缓冲各为 212992 字节，独立于 TCP 参数和宿主默认值。

回环 TCP 建连时按回环 MSS 和初始拥塞窗口估算发送缓冲，增长目标 2626560 字节，受 `tcp_wmem[2]` 限制。读走数据后若仍有在途字节，接收缓冲可翻倍，受 `tcp_rmem[2]` 限制。显式设置 `SO_SNDBUF` 或 `SO_RCVBUF` 会锁定相应方向，读回请求值的两倍，最小值分别为 4608 和 2304，最大值为 212992 的两倍。带 FORCE 的选项不受这个上限。回环池用尽时，阻塞发送等待 `KERNEL_TRANSPORT_POOL_REF` 唤醒，非阻塞发送返回 `EAGAIN`。

`FIONREAD` 和 `SIOCINQ` 统计可读数据。`TCP_CM_INQ` 在同一把队列锁内取样，已收到的 FIN 额外占一个序号。接收时间戳记录合并段最后一次入队的时间，`MSG_PEEK` 不消费数据，`MSG_WAITALL` 使用最后读到的段的时间戳。控制消息先给时间戳，再给 `TCP_CM_INQ`，空间不够时按 Linux 的 `MSG_CTRUNC` 语义截断。已接受的连接再次调用 `connect` 返回 `EISCONN`。

### 4.5 紧急数据（`MSG_OOB`）

`send(MSG_OOB)` 的最后一个字节是紧急字节：它前面的字节照常进流，紧急字节记在接收端（一个字节和它在流里的位置，新的覆盖旧的，同 Linux 只保留一个）。没有 `SO_OOBINLINE` 时：`recv(MSG_OOB)` 取它（`MSG_PEEK` 不取），没有时 `EINVAL`；普通的读在标记处停下；`SIOCATMARK` 报是否在标记处；`poll` 报 `EPOLLPRI`。有 `SO_OOBINLINE` 时紧急字节留在流里，`recv(MSG_OOB)` 是 `EINVAL`。接收端的属主收到 `SIGURG`（`core/fd/fasync.h`）。

### 4.6 选项

全部由 core 回答，存在描述或端点里：`SO_REUSEADDR`、`SO_REUSEPORT`、`IPV6_V6ONLY`（名字表的）、`SO_KEEPALIVE`、`TCP_NODELAY`、`TCP_CORK`、`TCP_MAXSEG`（没连上时 536，连上后 65483，回环 MTU 65536 的 MSS；设置值小于 88 或大于 32767 是 `EINVAL`）、`TCP_KEEPIDLE` 等（读回设置的值，不产生行为）、`SO_LINGER`、`SO_RCVLOWAT`、超时；`TCP_INFO` 由传输填：状态、`tcpi_rtt` 等不存在的量为 0，`tcpi_snd_mss`/`rcv_mss`、未读和未发的字节数是真的。`SO_ACCEPTCONN`、`SO_ERROR`、`SO_TYPE`、`SO_PROTOCOL`、`SO_DOMAIN` 照常。

### 4.7 `TIME_WAIT`

主动关闭的一方（先发 FIN：先 `close` 或先 `shutdown(SHUT_WR)`，而且关闭时没有发 RST）的本地名在名字表里变成一个 `TIME_WAIT` 条目，60 秒（`TCP_TIMEWAIT_LEN`）。它只影响绑定：`bind` 到同一个地址和端口，新 socket 和关掉的那个都有 `SO_REUSEADDR` 时成功，否则 `EADDRINUSE`（本机 Linux 上量的）。过期的条目在下一次查到时删掉；名字表满时最早过期的让位。临时端口的分配跳过它们。复位（`SO_LINGER {1,0}`、带未读数据关闭）不留 `TIME_WAIT`。accept 出来的连接没有自己的名字条目，它的 `TIME_WAIT` 新建一个（`KERNEL_LOOPBACK_TIME_WAIT` 的 id 0）。

## 5. UDP

- 有名字（绑定或自动绑定）的 UDP 描述有一个 DGRAM 端点（`core/net/inet_local_udp.c`），由描述持有（`kernel_transport_own`），最后一次关闭时放掉；断开、重新绑定都不换端点。发到实例里的数据报进目的端点的接收队列，一个数据报一条消息，带来源名和到达时间（发送端绑通配时是按目的地选的回环地址或 `10.0.2.15`）。名字、已连接时只收对端的过滤仍是 `KernelSharedSockets.ingress` 的；送达在它的锁（`udp_lock`）里，再进传输的锁，就绪的发布（`kernel_host_ready_input`）和 `changed` 唤醒照旧。
- 记账按 Linux：消息记在接收端点自己身上（它的 `sent` 就是 `sk_rmem_alloc`），每个数据报记它在 Linux 回环上的 truesize（`kernel_inet_udp_truesize`：数据加 384 字节头部按 512、1 Ki、2 Ki、4 Ki、8 Ki、16 Ki 分档，各档 840、1290、2360、4400、9000、20000；再大是数据加约 6000）。来的时候已记的超过 `SO_RCVBUF` 读回的值就丢（`__udp_enqueue_schedule_skb`：可以超一个），传输的块或消息用完也丢；发送都算成功，从不等（回环上 `skb_orphan` 之后不占发送方的缓冲），`SIOCOUTQ` 是 0。`SO_RCVBUF` 默认 212992。在本机 Linux 上按 `SO_RCVBUF` 64 KiB 收下的个数量过，各档和 Linux 一样；很小的缓冲（读回 8192）Linux 还按页预分配，能比这里少收一个。
- 已连接的 UDP 发往没有人绑的端口：这次发送成功，之后的一次发送或接收报 `ECONNREFUSED`（Linux 回环上的 ICMP 端口不可达在 `send` 返回之前就处理了）。没连接的什么也不报。
- 断开（`connect` 到 `AF_UNSPEC`，`udp_disconnect`）：`bind` 没指定端口的，端口还回去（名字表里的名字删掉，`getsockname` 是保留的地址加端口 0），下一次发送先自动绑一个新端口，哪怕这次发送因为没有地址失败（`EDESTADDRREQ`）；`bind` 没指定地址的，地址回到通配。记在 `KernelInetNames.bind_locks`（Linux 的 `SOCK_BINDADDR_LOCK`、`SOCK_BINDPORT_LOCK`）和 `unhashed`。
- 受限广播 `255.255.255.255`：没有 `SO_BROADCAST` 是 `EACCES`；有的话送给实例里这个端口上绑通配（IPv6 通配不是 `IPV6_V6ONLY` 的也算）或绑广播地址的每个 socket，不出实例。组播没有做：Linux 在 `lo` 上要 `IP_ADD_MEMBERSHIP` 加 `IP_MULTICAST_IF 127.0.0.1` 才收得到，这里不记成员，发往组播地址的照旧交给宿主（90-known-defects.md）。
- 外面和网关的数据报走描述的宿主 socket。接收看两边：先本地队列，再宿主；等待时停在两个上（`changed` 的 watch 和宿主的 native）。
- DNS 应答的 FIFO（`KernelSharedSockets.dns`，代理的解析器做的）不变；原来的 `small`、`large` 槽删了。

## 6. 发布的端口：有两个来源的监听者

`-p HOST_PORT:GUEST_PORT`（`KERNEL_LOOPBACK_PUBLISH`）：guest 绑发布的名字时宿主 socket 绑在发布的宿主地址上（`loopback_bind_transport`，只有发布的名字才碰宿主 socket）；`listen` 时除了本地的 LISTENING 端点（名字表记它，实例里的客户端连它），宿主 socket 也监听。这样的描述记 `dual_listener`：对外它是宿主 socket（`socket_is_local` 为假，`guest_socket_handle` 给宿主的监听 socket，epoll 按宿主 socket 看它），端点是第二个来源，按 UDP 的做法并进来：实例里的客户端连进端点的接收队列后，`kernel_listener_queued` 在描述上发布合成的可读（`kernel_host_ready_input`，就绪中继和 epoll 看得到）并唤醒 `changed`；`accept` 先非阻塞地取端点的队列，再非阻塞地 `accept` 宿主 socket，都没有就同时等两个（`changed` 的 watch 加宿主 native；能停下的调用 `socket_park` 带 watch）；取走端点最后一个连接时撤掉合成的可读（`kernel_listener_drained`，和发布都在 `udp_lock` 里，不会丢）。`poll` 是两边的并。宿主客户端的连接是宿主传输的 socket（数据不经过中继、不多拷一次），它的对端是网关 `10.0.2.2` 加客户端的端口，和以前一样；实例里的连接是本地传输的连接，对端是客户端自己的名字。

网关（`10.0.2.2` 就是宿主的回环）不变：连到它的是宿主传输。

## 7. 等待

都用停下的模型（34-wasm.md 第 7.3.1 节，36-scheduler.md）：试一次；没好就 `kernel_park_reserve`，把 waiter 挂到端点 watch 的队列上，`kernel_wake_arm`，再试一次，还没好就 `kernel_park_hold`（带宿主来源时也 `kernel_park_reserve_native`），返回 `KERNEL_PARK`；分发器在 1:1 宿主上就地等，M:1 下交给调度器。`connect` 等半连接队列、`accept`、`send` 等空间、还没收到字节的 `recv` 都在窗口里。收了一部分再等的读、发了一部分再等的写，按 AF_UNIX 的做法把进度交给 park（`kernel_park_progress`）。超时是 `SO_RCVTIMEO`/`SO_SNDTIMEO`，固定在第一次运行时（`kernel_park_fixed`）。

多进程宿主（Linux 的 `MAP_SHARED`、Windows 的 section）：另一个进程改了端点，经唤醒点和门铃叫醒本进程的中继，中继唤醒 watch 的队列。单进程宿主：没有门铃，通知直接唤醒同进程的 watch（`KernelWake.host` 为 NULL 时就是这样）。

## 8. 删掉的

本地传输接管之后，只为"实例内的流量走宿主回环"而存在的代码删掉了（步骤 e）：

- 名字表的宿主一半：`KernelLoopbackName.host` 只剩发布的名字用；`KERNEL_LOOPBACK_ATTACH`、`KERNEL_LOOPBACK_PEER` 删了；`loopback_bind_transport` 只给发布的名字绑宿主 socket；`loopback_ensure_tcp_transport`、`loopback_route`、`loopback_admit` 对实例 socket 的查找、`host_name_free` 的探测绑定删了。名字的存活看它的打开文件描述（`loopback_name_gone`），`CONNECT` 只给有端点的 TCP 监听者和有描述的 UDP 名字。
- 实例里连接一个没有监听者的名字不再经宿主：本地端点拿到 RST 的结果（`KERNEL_INET_NO_LISTENER`），阻塞的 `ECONNREFUSED`，非阻塞的 `EINPROGRESS` 加 `SO_ERROR`，下一次 `connect` 是 `ECONNABORTED`，和 Linux 一样。
- `loopback_leave` 的换 socket 只剩绑了发布名字的 TCP socket 往外连时用：私有绑定从不碰宿主 socket。
- 实例内 UDP 的槽队列（第 5 节，步骤 d）。

macOS 的"宿主原生地址"特例（`native_loopback_instance`、`kernel_udp_native_*`、`kernel_tcp_reservation_*`、`native_tcp_*`）和只有它会触发的拒绝状态机（`tcp_refuse_connect`、`tcp_release_refused_binding`、`tcp_replace_dormant_transport`、`KernelSocketState.tcp_refusal`）连同 broker 的 `REPLACE_GUARDED` 都删了：macOS 有实例的回环之后同样走本地传输，这条路不再有宿主走到。把还没有监听或连接的 TCP 传输停在 broker 上的整套机制（`tcp_park_transport`、`tcp_attach_transport`、`tcp_borrow_transport`、`KernelSocketState.tcp_native_hold`、`Instance.hold_guarded_handle` 与 `KERNEL_BROKER_HOLD_GUARDED`）也已验证后一并删除：macOS 经原生 `fork()` 继承宿主 socket fd，与 Linux 行为一致，不再需要 broker 托管。

## 9. 步骤

每步一个提交，每步都过检查：

| 步骤 | 内容 |
| --- | --- |
| a | 本文 |
| b | 把 `core/net/unix.c` 的下半层拆成 `core/net/transport.{h,c}`，AF_UNIX 行为不变（`tests/core/test_unix.c`、`tests/linux/unix.c` 照样过） |
| c | TCP 回环走本地传输：名字表记监听端点，`connect`/`accept`/数据/关闭/就绪/选项走 `inet_local.c`；`TIME_WAIT`；guest 测试 `tests/linux/inet_local.c` |
| d | UDP 回环走本地传输 |
| e | 发布的端口和两个来源的监听者；网关不变；删第 8 节的代码；更新 10-network.md、14-unix-sockets.md、34-wasm.md 第 8.3 节、90-known-defects.md |

**测试**（先在本机 Linux 上跑过，再经 worker）：`tests/linux/inet_local.c`，127.0.0.1 和 `::1` 上，线程之间和进程之间：连接和拒绝、backlog 和半连接队列、半关闭、复位、`TIME_WAIT` 后重新绑定、`SO_REUSEADDR`/`SO_REUSEPORT`、`IPV6_V6ONLY`、`MSG_OOB`、`MSG_PEEK`、`MSG_WAITALL`、非阻塞加 epoll、等待中的信号、已连接 UDP 的 `ECONNREFUSED`、宿主客户端连发布的端口。已有的网络测试（`tests/linux/loopback.c`、`net_park.c`、`tests/net/`）照样过。

**测量**：Linux 上回环 TCP 的大块吞吐，改前改后，同一台机器交替运行，报与原生之比。

## 10. 现状

（随步骤更新。）

- 步骤 b 完成：`core/net/transport.{h,c}` 是从 `core/net/unix.c` 分出来的传输（端点、消息、块、持有、锁、
  唤醒、释放、进程消失），`unix.c` 只剩 AF_UNIX 的语义（名字、监听/连接/接受、权利、凭据、回收）。
  AF_UNIX 的行为不变（单元测试与 Linux 客体检查照旧通过）。传输另有按描述持有端点的办法
  （`kernel_transport_own`/`disown`，进程死后 `kernel_transport_sweep_owners`），记录区布局因此改了
  （`KERNEL_UNIX_AREA_VERSION` = 6）。
- 步骤 c 完成，默认打开（原来的 `--debug loopback-transport` 开关和"借 AF_UNIX 打开文件"的做法都删了）：
  - `core/net/inet_local.c` 是实例自己的 TCP：状态机（监听、半连接队列和 accept 队列带 backlog、
    已连接、两个方向的半关闭、复位、`TIME_WAIT`），按 4.2 节的序号记流（窗口、在途、紧急字节），
    就绪（`tcp_poll`），连接自己的选项（4.4、4.6 节）和 `TCP_INFO`。传输给它第二个数据池（64 MiB，
    `KERNEL_INET_CHUNKS`），按端点的域分池。端点的发信号（`SIGIO`、`SIGURG`）在放锁之后发
    （`KernelTransportOp.signals`，`kernel_fasync_notify`、`kernel_fasync_urgent_notify`）；描述的
    `F_SETOWN`/`O_ASYNC` 经新的文件操作 `async_changed` 记到端点上。
  - `core/net/inet_local_socket.c` 是 guest 一侧：guest 内存的分段、`MSG_WAITALL`/`SO_RCVLOWAT` 的目标、
    部分写、`EPIPE` 的 `SIGPIPE`（`MSG_NOSIGNAL` 不发）、`recvmsg` 的 `TCP_CM_INQ`、`connect`/`accept`
    的等待。等待的循环（试、挂 watch、arm、再试、park 或睡）从 `unix_socket.c` 抽成
    `core/net/transport_wait.{h,c}`，AF_UNIX 和 TCP 共用；读了一部分的接收不 park（重跑不知道读过什么），
    只窥视的可以；它的等待以超时或信号结束时，已读的部分就是结果（`tcp_recvmsg` 返回 `copied`，
    测试 `waitall-kept`）。
  - `core/net/socket.c` 只按 `state->lo` 分派：读、写、`recv*`/`send*`（含批量）、`poll`、`epoll`、
    `FIONREAD`/`SIOCINQ`/`SIOCOUTQ`/`SIOCATMARK`、`SO_ERROR`、`SO_ACCEPTCONN`、缓冲、`TCP_MAXSEG`、
    `TCP_INFO`、`shutdown`、`getpeername`，其余选项照旧存在描述的状态里并同步给端点（`SO_OOBINLINE`、
    `SO_RCVLOWAT`、`SO_LINGER`）。
  - 端点的寿命跟着描述；进程死了没关的，和在途的 `SCM_RIGHTS` 消息被丢掉（截断、队列关闭）而结束的描述，
    由 `kernel_transport_sweep_owners` 扫掉（`instance_local.c` 的 `reap_unix_descriptions` 也调它）。
  - 测试 `tests/linux/inet_local.c`（`run.sh` 的 `net-inet-local-host` 先在本机跑，`net-inet-local` 在 worker
    下；`inet_local only NAME` 只跑一项）：原来的各项，加上半关闭（`SHUT_WR`、`SHUT_RD`、`POLLRDHUP`/`POLLHUP`、
    `EPIPE` 和 `SIGPIPE`）、对端关闭后第一次写成功再 `EPIPE`、`SO_LINGER {1,0}` 的复位（`POLLERR`、
    `SO_ERROR` 的 `ECONNRESET`）、非阻塞连接（等 backlog 的 `EINPROGRESS`/`EALREADY`、accept 腾出位置后
    连上、被拒的 `SO_ERROR` 和 `ECONNABORTED`）、监听者关闭时 accept 队列的复位和半连接队列的拒绝、
    再 `listen` 放大 backlog、紧急数据（`SIGURG`、`POLLPRI`、`SIOCATMARK`、读在标记处停、`MSG_OOB`
    的 `EINVAL`、被读过去的紧急字节、`SO_OOBINLINE`）、选项（缓冲的默认、翻倍和上下限，`TCP_MAXSEG`，
    `TCP_NODELAY`/`TCP_CORK`/`SO_KEEPALIVE`，`TCP_INFO` 的状态，监听者上 `FIONREAD` 的 `EINVAL`）、
    非阻塞写的部分写和背压、`O_ASYNC` 的 `SIGIO`、`TIME_WAIT` 和 `SO_REUSEADDR`、`MSG_TRUNC`/
    `MSG_DONTWAIT`/`SO_RCVTIMEO`/`SO_RCVLOWAT`。宿主相关的值（`wmem_max` 的上限、连上后的 MSS）测试只查
    规则，不查数。本机容器没有 IPv6，`::1` 的一半两边都跳过（`tcp6 skipped`），没有验证；worker 上
    `socket(AF_INET6)` 仍要宿主 socket，宿主没有 IPv6 时 `EAFNOSUPPORT`（步骤 e 之后不再需要）。
  - 本机那一遍（`net-inet-local-host`）和宿主上所有别的程序共用回环，CI 的机器很忙时也必须每次一样：
    - 不按时间等。每项检查等它要的事件本身，不设时限（挂住时 `run.sh` 报 hung）：数据到了（`poll`
      的 `POLLIN`/`POLLPRI`/`POLLRDHUP`）、复位到了（`events` 为 0 的 `poll` 只等 `POLLERR`/`POLLHUP`）、
      信号到了（`sigsuspend`，`SIGIO`）、对方进程睡在它要做的调用里（`/proc/PID/stat` 的 `S`，
      `MSG_WAITALL`、epoll、UDP 的跨进程项）、两件事要分两次到达时用管道排序、`LAST_ACK` 收到最后
      的确认（`TCP_INFO` 的 `TCP_CLOSE`）。UDP 的 `SO_RCVBUF` 一项把发送钉在一个 CPU 上，再发一个
      数据报给另一个 socket：回环在发送的 CPU 上按序交付（lo 没有 RPS），它到了，前 100 个都已收下或丢掉。
    - 要求端口空着的检查（`TIME_WAIT`、复位不留名字、`bind-conflicts`、拒绝连接、UDP 的
      `ECONNREFUSED`、`IPV6_V6ONLY`）用测试自己占着的端口（`hold_port`）：通配地址（IPv6 上双栈）带
      `SO_REUSEADDR` 绑端口 0，TCP 的这个选择只给谁都没占的端口；关掉它之前，同一端口另绑一个带
      `SO_REUSEADDR`、不监听的 socket 占着：在测试自己的地址上（TCP 连接被拒；UDP 的占位者连到别处，
      只收那里来的，数据报照样 `ECONNREFUSED`；别人都绑不上），或在
      127.0.73.73 上（测试自己的地址留给不带 `SO_REUSEADDR` 的绑定；别的程序的通配绑定和 `connect`
      选的端口都避开它）。原来的客户端端口是 `connect` 选的，Linux 让它和别的连接共用，别的程序随时
      占着它，`bind` 就 `EADDRINUSE`（CI 上 `time-wait` 的失败）。
    - 子进程从 0 数自己的失败（`fork_child`），它失败的行带 `child`。原来子进程继承父进程的计数，
      父进程有一项失败之后每个子进程都以 1 退出，只看得到父进程 `waitpid` 那一行。
    - 剩下的：别的程序明确绑测试的地址（127.0.0.1、`::1`）端口 0，恰好在占位者之外、测试关掉自己的
      socket 和下一次 `bind` 之间的几微秒里选中那个端口；别的程序往测试的 UDP 端口发数据报。这两样
      测试防不住。本机容器没有 IPv6，这些改动的 `::1` 一半没有跑过（只按 Linux 的绑定规则推过）。
  - 测量（Linux worker，4 核 Intel Xeon 2.30GHz，`inet_local bulk 4096`：两个进程间 4 GiB，每次 128 KiB，
    原生、宿主回环 socket（改前的默认）、借 AF_UNIX（改前带开关）、本步交替各 5 次，取中位数）：原生
    2528 MiB/s；宿主回环 2228 MiB/s，原生的 0.88；借 AF_UNIX 2720 MiB/s，1.08；本步 3345 MiB/s，1.32
    （没有协议栈，窗口和缓冲按 Linux 的自动调优；这台机器上各次相差到 1.9 倍）。
  - 和 Linux 不同、留着的（90-known-defects.md）：半连接队列里的连接在 accept 腾出位置时立即连上
    （Linux 等客户端重传 SYN，约 1 秒）；`SO_LINGER` 带秒数时 `close` 不等；accept 出来的连接在监听者
    关闭后不占端口；`SIOCATMARK` 只对实例自己的连接（宿主的 TCP 连接 `EINVAL`）。快照照旧把这样的
    socket 存成已关闭的，排队的字节不保存。
- 步骤 d 完成：实例内的 UDP 数据报走本地传输（第 5 节）。guest 测试 `tests/linux/inet_local.c` 加了
  `udp-datagrams`（消息边界、`MSG_TRUNC` 两种、空数据报、`FIONREAD`、`SIOCOUTQ`、最大 65507 和
  `EMSGSIZE`）、`udp-connected`（对端过滤、断开放端口留地址、自动重绑）、`udp-refused`、
  `udp-receive-buffer`、`udp-wildcard`、`udp-processes`（跨进程的阻塞接收和 epoll）、`udp-broadcast`，
  先在本机 Linux 上过，改前的 worker 上 `udp-datagrams`、`udp-connected`、`udp-broadcast` 失败，现在都过。
  - 测量（Linux worker，4 核 Intel Xeon 2.30GHz，`inet_local pingpong 50000`：两个进程间 64 字节数据报
    来回，原生、改前、本步交替各 5 次，取中位数）：原生 3.6 µs 一个来回；改前 22.4 µs，本步 22.7 µs，
    都是原生的约 6 倍（时间在唤醒上，队列换了不变）。
  - 没做的：组播（第 5 节）；IPv6 这台机器上没有，没有验证；宿主 socket 仍是每个 UDP 描述一个
    （步骤 e）。
- 步骤 e 完成：发布端口的监听者有两个来源（第 6 节），第 8 节的宿主回环代码删了；实例内的 TCP 和 UDP
  不再用宿主 socket。guest 测试：`tests/linux/loopback.c` 的 `serve-both`（检查 L 的
  `net-published-both`：同一个发布端口的监听者先后接受宿主客户端，对端 `10.0.2.2`，和实例里子进程的
  连接，对端 `127.0.0.1`，各用 `poll` 等）；没有发布的端口宿主连不上（`net-unpublished`）照旧。
  - 没做的：`socket(AF_INET6)` 仍要建宿主 socket（它同时管外面的流量），宿主没有 IPv6 时
    `EAFNOSUPPORT`，没有顺带解决；这台机器没有 IPv6，`::1` 一半没有验证。macOS 照旧走宿主原生地址
    （第 8 节），只编译过；Windows worker 用同一份 core，只编译过、wine 下的检查结果见报告。
