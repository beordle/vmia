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

记录区仍是一个锁字保护（`kernel_ptable_lock_word`，持有者死了可接管），仍是"字节在锁下拷"，从不在锁下睡、调宿主或发通知；唤醒在放锁之后（`end`）。Linux worker 上共享内存是 `MAP_SHARED | MAP_ANONYMOUS`，没用到的块不占内存；Windows 的 section 按提交收费，回环池多 64 MiB 的提交。单进程宿主（wasm、iOS）把同一个结构放在自己的内存里，锁从不被争用。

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

- `connect` 先问名字表（`KERNEL_LOOPBACK_CONNECT`：精确地址先于通配）。没有监听者：`ECONNREFUSED`。非阻塞的也是立即 `ECONNREFUSED`（Linux 的回环上 RST 在 `connect` 返回之前就到了）。
- 有：没绑定的先自动取一个临时端口（名字表，和今天一样）。在监听端点上做一个胚胎：它的本地名是连接者看到的对端（监听的地址，通配换成连接者用的回环地址或 `10.0.2.15`），对端名是连接者。连接者立即 CONNECTED，可写（`EPOLLOUT`）。
- **accept 队列满**（Linux：`sk_ack_backlog > sk_max_ack_backlog` 时丢 SYN，客户端重传）：连接者进**半连接队列**（端点状态 SYN_SENT，记在监听端点上），阻塞的等，非阻塞的 `EINPROGRESS`，之后照常用 `poll`/`SO_ERROR`/再次 `connect` 看结果。`accept` 取走一个胚胎时，把半连接队列的第一个变成胚胎、连上并唤醒它：握手由腾出位置的那一方替它做完，不需要任何线程替连接者等。监听者关闭时，半连接队列里的得到 `ECONNREFUSED`。
- `backlog` 夹到 4096（`somaxconn`），`listen` 再调一次可以改。
- 胚胎在 `accept` 之前对方就关闭了：胚胎留在队列里，`accept` 照样返回它，读到 EOF（或 `ECONNRESET`，按 4.3）。这修掉 90-known-defects.md 的"连接在 accept 之前关闭就永远 accept 不到"。

### 4.2 数据、背压和半关闭

- 流的发送并进接收队列的最后一条消息（和 AF_UNIX 一样）；接收跨消息收集。`MSG_PEEK`、`MSG_WAITALL`、`SO_RCVLOWAT`、`MSG_DONTWAIT`、`MSG_TRUNC`（丢弃）照 Linux。
- 背压：发送方"已发未读"的字节达到 `sndbuf` 时等（或 `EAGAIN`、部分计数）；`poll` 在它不超过 `sndbuf` 的四分之一时报可写（同 AF_UNIX 的规则）。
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

`SO_SNDBUF`、`SO_RCVBUF` 读回的值照 Linux：默认 16384 和 131072（`tcp_wmem[1]`、`tcp_rmem[1]`），设置时是给的两倍（至少 4608 和 2304，至多两倍的 `wmem_max`/`rmem_max` 212992）。实际的记账上限：没设置过时按 Linux 自动调优的上限 4 MiB（`tcp_wmem[2]`），设置过就是设置的值（Linux 设置后关掉自动调优）。回环池用尽时发送当作没有空间：阻塞的等，非阻塞的 `EAGAIN`；池上的空间不属于某个端点，所以这样的等待带 10 ms 的复查点。`FIONREAD`/`SIOCINQ` 是排队的字节，`TIOCOUTQ`/`SIOCOUTQ` 是已发未读的字节。

### 4.5 紧急数据（`MSG_OOB`）

`send(MSG_OOB)` 的最后一个字节是紧急字节：它前面的字节照常进流，紧急字节记在接收端（一个字节和它在流里的位置，新的覆盖旧的，同 Linux 只保留一个）。没有 `SO_OOBINLINE` 时：`recv(MSG_OOB)` 取它（`MSG_PEEK` 不取），没有时 `EINVAL`；普通的读在标记处停下；`SIOCATMARK` 报是否在标记处；`poll` 报 `EPOLLPRI`。有 `SO_OOBINLINE` 时紧急字节留在流里，`recv(MSG_OOB)` 是 `EINVAL`。接收端的属主收到 `SIGURG`（`core/fd/fasync.h`）。

### 4.6 选项

全部由 core 回答，存在描述或端点里：`SO_REUSEADDR`、`SO_REUSEPORT`、`IPV6_V6ONLY`（名字表的）、`SO_KEEPALIVE`、`TCP_NODELAY`、`TCP_CORK`、`TCP_MAXSEG`（读回 65483，回环 MTU 65536 的 MSS）、`TCP_KEEPIDLE` 等（读回设置的值，不产生行为）、`SO_LINGER`、`SO_RCVLOWAT`、超时；`TCP_INFO` 由传输填：状态、`tcpi_rtt` 等不存在的量为 0，`tcpi_snd_mss`/`rcv_mss`、未读和未发的字节数是真的。`SO_ACCEPTCONN`、`SO_ERROR`、`SO_TYPE`、`SO_PROTOCOL`、`SO_DOMAIN` 照常。

### 4.7 `TIME_WAIT`

主动关闭的一方（先发 FIN：先 `close` 或先 `shutdown(SHUT_WR)`，而且关闭时没有发 RST）的本地名在名字表里变成一个 `TIME_WAIT` 条目，60 秒（`TCP_TIMEWAIT_LEN`）。它只影响绑定：`bind` 到同一个地址和端口，新 socket 没有 `SO_REUSEADDR` 时 `EADDRINUSE`，有就成功。过期的条目在下一次查到时删掉。临时端口的分配跳过它们。

## 5. UDP

- 绑在实例地址上的 UDP 描述有一个 DGRAM 端点（第一次绑定、自动绑定时建）。发到实例里的数据报进目的端点的接收队列，消息带来源名（发送端绑通配时是按目的地选的回环地址或 `10.0.2.15`）。接收队列按 `rcvbuf` 记账，满了丢（Linux 的 `SO_RCVBUF` 默认 212992，读回两倍的规则同上）；发送从不等（回环上 `skb_orphan` 之后不占发送方的缓冲）。
- 已连接的 UDP 发往没有人绑的端口：这次发送成功，之后的一次发送或接收报 `ECONNREFUSED`（Linux 回环上的 ICMP 端口不可达在 `send` 返回之前就处理了）。没连接的什么也不报。
- 外面和网关的数据报走描述的宿主 socket。接收看两边：先本地队列，再宿主；等待时停在两个上（唤醒点的 watch 和宿主的 native）。
- 今天的实例内 UDP 队列（`KernelSharedSockets` 里的 `small`、`large` 槽，`kernel_udp_loopback_enqueue`）改成端点的接收队列；DNS 应答的 FIFO（`dns`）不变。

## 6. 发布的端口：有两个来源的监听者

`-p HOST_PORT:GUEST_PORT`（`KERNEL_LOOPBACK_PUBLISH`）：guest 在通配或 `10.0.2.15` 上监听这个端口时，除了本地的 LISTENING 端点，还在宿主上绑定并监听发布的地址。`accept` 先取本地队列，再非阻塞地 `accept` 宿主监听 socket；都没有就停在两个上（watch 和宿主 native）。宿主客户端的连接是宿主传输的 socket（数据不经过中继、不多拷一次），它的对端是网关 `10.0.2.2` 加客户端的端口，和今天一样。`poll` 是两边就绪的并。

网关（`10.0.2.2` 就是宿主的回环）不变：连到它的是宿主传输。

## 7. 等待

都用停下的模型（34-wasm.md 第 7.3.1 节，36-scheduler.md）：试一次；没好就 `kernel_park_reserve`，把 waiter 挂到端点 watch 的队列上，`kernel_wake_arm`，再试一次，还没好就 `kernel_park_hold`（带宿主来源时也 `kernel_park_reserve_native`），返回 `KERNEL_PARK`；分发器在 1:1 宿主上就地等，M:1 下交给调度器。`connect` 等半连接队列、`accept`、`send` 等空间、还没收到字节的 `recv` 都在窗口里。收了一部分再等的读、发了一部分再等的写，按 AF_UNIX 的做法把进度交给 park（`kernel_park_progress`）。超时是 `SO_RCVTIMEO`/`SO_SNDTIMEO`，固定在第一次运行时（`kernel_park_fixed`）。

多进程宿主（Linux 的 `MAP_SHARED`、Windows 的 section）：另一个进程改了端点，经唤醒点和门铃叫醒本进程的中继，中继唤醒 watch 的队列。单进程宿主：没有门铃，通知直接唤醒同进程的 watch（`KernelWake.host` 为 NULL 时就是这样）。

## 8. 删掉的

本地传输接管之后，下面这些只为"实例内的流量走宿主回环"而存在的代码删掉：

- 名字表的宿主一半：`KernelLoopbackName.host` 只剩发布端口用；`KERNEL_LOOPBACK_ATTACH`、`KERNEL_LOOPBACK_PEER` 删掉；`loopback_bind_transport`、`loopback_ensure_tcp_transport`、`loopback_route` 的宿主地址、`loopback_admit` 对实例 socket 的查找、`host_name_free` 的探测绑定。
- `loopback_leave` 的换 socket（POSIX `dup2`、Windows 的句柄交换）：私有绑定从不碰宿主 socket，连出去时只放掉 guest 名字。
- macOS 的"宿主原生地址"特例（`native_loopback_instance`、`kernel_udp_native_*`、`kernel_tcp_reservation_*`，`native_tcp_*`）：macOS 有实例之后同样走本地传输；在那之前 macOS 照旧用宿主回环（10-network.md 的"Limits"）。
- 实例内 UDP 的槽队列（第 5 节）。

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
- 步骤 c 按下面的**简化做法**完成，**默认不开**：`vmia run --debug loopback-transport`（core 自己的调试开关，
  `core/util/debug_options.c`）才让监听者用传输；不开时一切照旧走宿主回环。默认打开时 Linux 检查 L 里
  这些失败（都是下面"还差的"）：`smoke.c` 的 `async-socket`、`async-socket-rt`（套接字的 `O_ASYNC`
  `SIGIO` 靠宿主 fd 的 `O_ASYNC`，传输上的变化没人发 `SIGIO`）、`async-urgent`、`async-urgent-ahead`
  （`MSG_OOB`/`SIGURG`）、`epoll-edge-tcp`（边沿触发的 `EPOLLOUT` 只报一次，没查清）；`net.c` 的
  `options-tcp-info`（`TCP_INFO`）；`scope.c` 的 `tcp-scm-truncated`、`tcp-scm-queue-close`（在途的
  TCP 描述关掉后端点的寿命）；`net_park.c` 的 SO_SNDTIMEO 连接超时（已改成 `EINPROGRESS`）。
  这些修好之后去掉开关、默认打开。
- 步骤 c 的做法：TCP 回环走本地传输，但用的是 AF_UNIX 的流规则，没有单独的
  `inet_local.c`，也还没有第二个数据池。
  - 监听：绑在实例地址上、不是发布端口的监听者，在传输上开一个 STREAM 端点，取一个 AF_UNIX 地址拼不出来的
    名字（`KERNEL_UNIX_NAME_INET`，`'L'` 加名字表的 id），`listen` 它；名字表的 `LISTEN` 记下端点引用
    （`KernelLoopbackName.endpoint`）。宿主 socket 不 `listen`，闲着。
  - 连接：`KERNEL_LOOPBACK_CONNECT` 找到的监听者有端点时，连接者开自己的端点，名字是 `'C'` 加自己的地址和
    目的地址，按名字连上监听端点（`kernel_unix_file_connect_name`）；accept 队列满时线程睡（不 park），
    非阻塞的得 `EAGAIN`。胚胎带连接者的名字，`accept` 由它得出新 socket 的对端和本端地址，连接者已经关了也
    一样（修掉 90-known-defects.md 那条）。
  - 每个进程的 `SocketObject` 第一次用时借一个不持有的 AF_UNIX 打开文件（`kernel_unix_file_borrow`），
    读、写、`recv*`/`send*`（含 `recvmmsg`/`sendmmsg`）、`poll`、`epoll`（本进程的和共享的，后者按
    `KERNEL_EPOLL_UNIX` 看端点）、`FIONREAD`/`SIOCOUTQ`、`SO_ERROR`、`shutdown`、超时都转给它；
    `getsockname`/`getpeername`、`SO_ACCEPTCONN` 由 `state->net` 回答，其余选项仍由宿主 socket 回答。
  - 端点由描述持有：描述最后一次关闭时放掉；进程死而描述随之结束的，由 `kernel_instance_process_gone`
    扫掉。fork 前没 listen、fork 后再 listen 的 socket 照常（测试里有）。
  - 测试 `tests/linux/inet_local.c`（`run.sh` 的 `net-inet-local-host` 先在本机跑，`net-inet-local`
    在 worker 下，带开关）：拒绝、accept 和名字、线程间和进程间 8 MiB/3 MiB 带校验的数据和背压、半关闭、带未读
    数据关闭的 `ECONNRESET`、正常关闭后的 EOF 和 `EPIPE`、`MSG_PEEK`、`MSG_WAITALL`、`FIONREAD`、
    accept 前就关闭的连接、非阻塞加 epoll（`EPOLLIN`、`EPOLLRDHUP`）、绑定冲突和 `SO_REUSEADDR`、
    `IPV6_V6ONLY`、accept 中的信号、fork 后再 listen。改前的 worker 跑它会卡住（accept 前关闭的连接）。
    本机容器没有 IPv6，`::1` 的一半两边都跳过（`tcp6 skipped`），没有验证。
  - 测量（带开关，Linux worker，4 核 Intel Xeon 2.10GHz，`inet_local bulk 4096`：两个进程间 4 GiB，每次 128 KiB，
    原生、改前、改后交替各 5 次，取中位数）：原生 2273 MiB/s；改前（宿主回环 socket）1979 MiB/s，
    原生的 0.87；改后 2116 MiB/s，原生的 0.93。
  - 和本文第 4 节相比还差的（都按 AF_UNIX 的规则走了）：半连接队列（满了阻塞的睡、非阻塞的 `EAGAIN`，
    Linux 是 `EINPROGRESS` 后再连上）；对端正常关闭后第一次写应当成功（现在立即 `EPIPE`）；
    `SHUT_RD` 只在本地（现在对端写会 `EPIPE`）；`SO_LINGER {1,0}` 的复位；`MSG_OOB`/`SIOCATMARK`；
    `SO_SNDBUF`/`SO_RCVBUF` 的 Linux 默认值和 4 MiB 上限（现在用 AF_UNIX 的默认）；回环自己的 64 MiB
    数据池（现在和 AF_UNIX 共用 16 MiB 的池，用尽时 `ENOBUFS`）；`TIME_WAIT`；`TCP_INFO` 的状态
    （仍由闲着的宿主 socket 回答）；带 `msg_name` 的 `sendmsg` 和带控制消息的 `sendmsg`（按 AF_UNIX
    的规则）。快照照旧把这样的 socket 存成已关闭的（和改前的宿主 TCP socket 一样），排队的字节不保存。
- 步骤 d（UDP）、e（发布端口的双来源监听者、删第 8 节的宿主回环代码、34-wasm.md 第 8.3 节）没有做。
  发布端口的监听者、UDP、网关仍走宿主；macOS 仍是第 8 节说的宿主原生地址。
