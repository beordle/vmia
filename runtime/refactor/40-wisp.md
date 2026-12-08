# Wisp：WebAssembly 宿主的出网

`vmia.wasm`（Node 和浏览器页面）里的 guest 经 [Wisp](https://github.com/MercuryWorkshop/wisp-protocol)
v1 中继连外面的 TCP。Wisp 是 egress 的又一种代理（`KERNEL_PROXY_WISP`），和 SOCKS5、HTTP CONNECT
并列；JavaScript 一侧只搬字节，不懂 Linux 的 socket。协议、客户端、两种中继都是本仓库自己写的，没有
新的依赖。

## 0. 结论

- `vmia run --egress wss://RELAY/PATH`（或 `ws://`）：guest 的每个出站 TCP 连接是中继上的一条 Wisp
  流。只有 WebAssembly 宿主接受这个设置（`RunHost.relay_egress`）；别的宿主上 `run_spec_check` 拒绝。
- DNS：Wisp egress 的默认规则是 `localhost answer:127.0.0.1,::1; remote:8.8.8.8/tcp`，guest 看到真实
  地址，查询经中继的一条 TCP 流送到 8.8.8.8:53。`--dns` 照旧覆盖默认（例如 fake-ip）。
- UDP：除 DNS 外没有。一个经 Wisp 出去的 UDP 数据报得到 `ENETUNREACH`，和 HTTP 代理一样（第 5 节）。
- 中继两种：`runtime/embed/wisp/server.mjs`（只用 Node 内建模块，自带 RFC 6455 服务端），
  `runtime/embed/wisp/cloudflare/`（Cloudflare Worker，`deploy.sh DOMAIN`）。两者共用协议
  （`protocol.mjs`）和服务端会话（`session.mjs`）。
- 页面：站点的默认中继由构建时的 `build_web.sh --wisp wss://RELAY/` 写进 `site.json`，页面不带参数就联网；
  `?wisp=wss://RELAY/` 换一个中继，`?wisp=off` 不联网；没有 `site.json` 也没有 `?wisp=` 就没有网络。
  `?dns=RULES` 是 shell 的 `--dns`。wisp.me 用 `--wisp wss://proxy.wisp.me/` 构建（用户的决定：默认联网）。

## 1. 接缝

一个 TCP `connect` 走 egress 的路由（`core/net/egress.c`，10-network.md "The handler"）。代理种类为
`KERNEL_PROXY_WISP` 时：

1. **core**（`core/net/socket.c` `handshake_start`）不连代理的地址，而是调宿主原语
   `KernelHostNet.connect_relay(socket, proxy, destination)`（`core/net/host_net.h`，可选；没有它的
   宿主得到 `ENETUNREACH`）。目的地是 fake-ip 地址时，`route()` 已把它换成名字
   （`KERNEL_NET_NAME`），名字原样交给中继（socks5h 式）。
2. **隧道**（`core/net/tunnel.c`）对 Wisp 没有字节要换：`kernel_tunnel_start` 直接到
   `DONE`，等的只是宿主那条流"连上"。之后 socket 就是普通的宿主 socket，读写、poll、shutdown、
   `SO_ERROR` 全走 `KernelHostNet`。连接中、阻塞 connect 的重做、`EALREADY`、失败后的
   `renew_handle`，都是 SOCKS5 已有的路径。
3. **宿主**（`host/wasm/host_net.c`）把 socket 表里这一项标为 relayed，经导入 `vmia.net_*`
   （`net_open/send/receive/state/queued/error/close`）交给嵌入方。状态位（`NET_OPEN`、`DATA`、
   `END`、`FAILED`、`WRITABLE`、`CLOSED`）由 `net_poll` 变成 guest 的事件位。
4. **嵌入方**（`runtime/embed/js/net.mjs`，由 `vmia.mjs` 接进导入表，改动只有几行）把导入转给
   `load()` 选项里的 `network` 对象；`runtime/embed/wisp/client.mjs` 的 `WispNetwork` 是一个实现：每个
   中继 URL 一个 WebSocket（WHATWG 接口，浏览器的或 Node 22 的全局 `WebSocket`，可以换），每个 guest
   socket 一条流。流有变化时它调 `wake`，`vmia.mjs` 再走一步实例。
5. **M:1 的等待**：wasm 上一个阻塞的调用"停下、之后重做"（34-wasm.md 第 7 节）。relayed socket 的等待
   是 `KernelHostWait`，`worker/wasm_x86_64.c` 的 `sched_idle` 和每步之后由 `wasm_net_look`
   （`host/wasm/net_look.h`）查它们的状态并唤醒。`poll`/`epoll` 对 guest socket 问
   `guest_socket_poll`（`host/wasm/events.c` 的 `poll_other`）。为此 `handshake_wait` 改成先停下
   （`socket_park`），睡在原地只留给不能停的调用。

没有在 JavaScript 里写第二个 TCP 栈：Linux 的语义（connect 的状态、错误码、`SO_ERROR`、半关闭的
读端、`MSG_PEEK`）都在 core 和 `host_net.c`，JavaScript 只排队字节。

## 2. 连上的时刻

Wisp v1 不确认 CONNECT，只在失败时发 CLOSE。客户端把一条流算作连上：收到它的第一个 CONTINUE 或 DATA
时（本仓库的两种中继都在连接建立时立刻给这条流发一个 CONTINUE，协议允许），或者 CONNECT 发出后
`assumeOpenMs`（默认 1000 ms）还没有 CLOSE 时（别人的中继）。所以 `connect` 在本仓库的中继上返回
的是真实结果；在别的中继上，被拒的连接可能先报成功，再在第一次读写时报 `ECONNRESET`。

CLOSE 的原因码到 errno：0x48 blocked → `EACCES`，0x42 unreachable → `EHOSTUNREACH`，0x43 timeout →
`ETIMEDOUT`，0x44 refused、0x41 invalid、0x49 throttled → `ECONNREFUSED`，0x02 voluntary → 文件结束，
其余：连上之前 `ECONNREFUSED`，之后 `ECONNRESET`。WebSocket 本身连不上（握手被拒、token 错）→
`ENETUNREACH`。

## 3. 数据、流控、关闭

- 发送：每流 256 KiB 的缓冲，32 KiB 一个 DATA；按服务端的 CONTINUE（以包计）放行。缓冲满时
  `send` 是 `EAGAIN`，guest 的阻塞写停下，等 `WRITABLE`。
- 接收：DATA 排进流的队列，`receive` 取走；`MSG_PEEK` 不取。
- 关闭：guest 关 socket → 客户端把已发的送完，再发 CLOSE 0x02。
- **没有半关闭**：Wisp v1 没有 FIN。`shutdown(SHUT_WR)` 只在本地生效（之后写是 `EPIPE`），远端看不到
  文件结束。等对方看到 EOF 才结束的程序会等住：`echo hi | nc HOST PORT` 在 Linux 上会退出，经 Wisp
  不会；`nc -w 2` 可以。这是协议的限制，不是实现的。

## 4. DNS

不另建解析器。Wisp egress 走 egress 已有的 DNS 钩子（10-network.md "DNS"），默认规则按代理种类定
（`kernel_egress_set_dns`）：

| egress | 没有 `--dns` 时的规则 |
| --- | --- |
| `socks5://`、`http://` | `localhost answer:127.0.0.1,::1; fake-ip`（不变） |
| `ws://`、`wss://`（Wisp） | `localhost answer:127.0.0.1,::1; remote:8.8.8.8/tcp` |

- **默认：真实地址。**guest 发给任何名字服务器的 UDP 查询由钩子转成一次 TCP 交换，经中继
  的一条流到 8.8.8.8:53（`dns_exchange`）。不用 1.1.1.1 作例子：Cloudflare 的 Worker 连不了
  Cloudflare 自己的地址段。
- **AAAA 是中继的事**：runtime 照问照转，不替中继说它没有 IPv6。连不了 IPv6 的中继自己对 AAAA 回答
  "没有这种记录"（Cloudflare 中继，第 7.1 节）；能连的（Node 中继在有 IPv6 的机器上）照常转给名字服务器。
- **`--dns '...; fake-ip'`**：guest 拿到 198.18.0.0/15 里的假地址，连接时名字交给中继解析
  （socks5h 式）。中继能解析、guest 自己解析不到的名字（只在中继那边的 hosts 里）要用它。
- **`remote:SERVER/tcp`**：换一个名字服务器。`remote:SERVER` 或 `/udp` 经 Wisp 被拒（启动时 125，
  "remote through a Wisp relay needs /tcp"），因为没有 UDP（第 5 节）。
- **停下、之后重做**：`dns_exchange` 以前在原地睡（`exchange_wait`），wasm 的 M:1 上不行。现在它是
  一个分步的交换（`DnsExchange`：连接/握手、发、读长度、读回答），需要等的时候把交换交给
  `kernel_park_keep` 再停下，重做的调用用 `kernel_park_reclaim` 取回接着做。只对 UDP 查询的发送
  这么做（那时调用还什么都没做）；guest 自己连 53 端口的 TCP 流（"stream answer path"）的写已经收下
  了字节，仍在原地等，所以在 wasm 上这条路径的转发还不能用（得到 SERVFAIL）。原生宿主上两条都照旧。
- 每次查询一条新的流，没有缓存，没有复用（另有一项工作在 core 里做 DNS 缓存和上游 TCP 连接复用）。

## 5. UDP

没有做。今天经 Wisp 出去的 UDP 数据报得到 `ENETUNREACH`（`configured_route` 对非 SOCKS5 的代理拒绝
数据报，和 HTTP CONNECT 一样）；QUIC 之类会退回 TCP。DNS 不受影响（第 4 节，走 TCP）。

要做时的形状：egress 的 UDP association 映射到 Wisp 的 UDP 流（类型 0x02）——每个
（socket，目的地）一条流，一个 DATA 一个数据报；宿主需要一个"按目的地发、带来源地收"的原语
（`KernelHostNet` 的又一个可选项），来源地要映射回 guest 发往的地址（fake-ip 的名字要换回假地址），
`receive_packet` 里和 SOCKS5 的 UDP 头同一个位置。Node 中继已经支持 UDP 流
（`server.mjs`，`tests/wisp/unit.mjs` 测了）；Cloudflare 中继以 CLOSE 0x41 拒绝，客户端该把它变成
`ENETUNREACH`。那时 `remote:SERVER/udp` 也就能经 Wisp。

## 6. 中继的能力

| 中继 | TCP | UDP | DNS 默认（`remote:8.8.8.8/tcp`） | `--dns remote:SERVER/tcp` | `--dns ...fake-ip` |
| --- | --- | --- | --- | --- | --- |
| Node（`server.mjs`） | 有，策略之内 | 服务端有；vmia 不用（第 5 节） | 可用 | 可用（SERVER 要过策略） | 可用，名字由中继的解析器（和 `--map`）解析 |
| Cloudflare Worker | 有，每个 WebSocket 同时至多 6 条 | 没有（CLOSE 0x41） | 可用，每次查询占 6 条之一直到结束 | 可用，SERVER 不能是 Cloudflare 的地址 | 可用，名字由 `connect()` 解析 |

## 7. Cloudflare Worker

`runtime/embed/wisp/cloudflare/`：`worker.mjs`（`connect()` of `cloudflare:sockets` 作每条流的 TCP），
`admit.mjs`（谁能进来、流能去哪里；纯函数，Node 测），`wrangler.jsonc`，`deploy.sh DOMAIN [ORIGIN...]`
（`npx -y wrangler@4 deploy --domain DOMAIN`，形状照 `runtime/embed/web/cloudflare/`）。本仓库不部署它。

**准入**（`admit`）：

- 不是 WebSocket 升级：426。
- 设了 `WISP_TOKEN`（Worker 的 secret：`npx -y wrangler@4 secret put WISP_TOKEN`）：URL 的
  `?token=` 必须相等（页面的 WebSocket 不能带自己的头），否则 401。
- 有 `Origin`（浏览器）：必须在 `ALLOWED_ORIGINS`（var，默认 `https://wisp.me`；`*` 为任意）里，否则
  403。没有 `Origin`（不是浏览器的客户端）：只有给了 token 才放进来，否则 403。Origin 只是浏览器对
  页面的说法，别的客户端可以随便填；认证只有 token。Origin 列表防的是别的网站借访问者的浏览器用中继。

**目的地**（`destinationAllowed`，拒绝为 CLOSE 0x48 → guest 的 `EACCES`）：不是公网的地址
（`policy.mjs`：回环、私网、链路本地、CGNAT、组播、文档地址等，IPv4 映射和 NAT64 按其 IPv4 判断），
只有本地网络知道的名字（`localhost`、`*.local`、`*.internal`、`*.home.arpa`、`*.lan`），像地址又不是
正常写法的（`2130706433`、`0x7f.1`），端口 25。Worker 不解析名字，名字解析到私网地址的情况由
`connect()` 自己拒绝。`ALLOW`（var）只给 `wrangler dev` 的测试放行 127.0.0.1，部署时为空。

**Cloudflare 的限制**：

- 一次调用同时至多 6 个出站连接，一个 WebSocket 是一次调用。`MAX_STREAMS`（默认 6）条之外的第 7 条
  CONNECT 立刻得到 CLOSE 0x49（throttled），guest 的 `connect` 得到 `ECONNREFUSED`，不排队、不会挂住；
  关掉一条之后新的又能开（`wrangler dev` 实测）。浏览器打开很多连接的程序会看到拒绝。
- CPU 时间按调用计（默认 30 s，Standard 计划最多 5 min），长时间大流量的会话会被结束。
- `connect()` 拒绝 Cloudflare 自己的地址段（Cloudflare 后面的站点不能用原始 TCP 连）、私网和回环、
  端口 25。原因能看出时是 CLOSE 0x48，否则 0x44。
- 没有 UDP。
- 连不了 IPv6：`connect()` 到 IPv6 地址一律失败（2026-12-08 在 proxy.wisp.me 上实测：同一个 Fastly
  主机 IPv4 通，IPv6 的流被关掉，guest 的 busybox wget 报 Permission denied，apk 走 IPv4 正常）。

### 7.1 中继自己回答的 DNS

`cloudflare/dns.mjs`：到端口 53 的 TCP 流上，中继按 DNS over TCP 的两字节长度拆出消息。一个问题、
IN AAAA 的标准查询由中继自己回答：NOERROR、没有记录（NODATA），立刻回去（RFC 7766 允许一条连接上
的回答乱序）；其余消息原样转给名字服务器。musl 拿到 A 和 AAAA 时先试 IPv6，没有 AAAA 回答，guest
就像在没有 IPv6 路由的机器上一样只用 IPv4。

为什么在中继而不在 runtime：能不能连 IPv6 是中继的事实，Wisp v1 没有办法把它告诉客户端。
runtime 的默认规则（`remote:8.8.8.8/tcp`）对每种中继都对；在 runtime 里写 `type=AAAA nodata` 等于
让所有中继都替 Cloudflare 的限制买单。

到名字服务器的连接在第一条要转发的消息时才建：只问了 AAAA 的流不占 6 个连接中的一个。连接被拒
（例如 `connect()` 拒绝的地址）时流以那个原因关闭，和直接连一样。

## 8. Node 中继

`node runtime/embed/wisp/server.mjs [--host H] [--port P] [--path PATH] [--token T] [--origin O]...
[--allow RANGE]... [--deny RANGE]... [--allow-port25] [--map NAME=ADDRESS]... [--max-streams N] [--quiet]`

默认监听 127.0.0.1:8090。名字由 Node 的解析器解析，每个地址都过策略（默认同第 7 节的地址策略和端口
25），`--allow`/`--deny` 加减范围。`--token` 同 Worker（`?token=`，定长比较）；`--origin` 给了时，带
`Origin` 的升级必须来自其中之一。消息最大 1 MiB，只收二进制；给客户端积压超过 4 MiB 时暂停读各条连接。
连接超时 10 s。作为模块：`startServer(options)`，`redirect` 选项把某个端点的流送到另一个端点（测试用，
把 8.8.8.8:53 送到本机的名字服务器）。

## 9. 测试

- `tests/wisp/unit.mjs`（Node，不用 `vmia.wasm`）：包的编解码；策略；Worker 的准入和目的地；
  Node 中继加客户端：按名字的流 1 MiB 双向、策略拒绝 → 13、没人监听 → 111、token 错 → 101、
  超过流数上限 → 111 且关掉一条后能再开、Origin、UDP 流。
- `tests/wisp/run.sh BUILD_DIR`（由 `tests/wasm/run.sh` 调，检查 V）：`fixture.mjs` 在 127.0.0.1 起 HTTP、
  echo、TCP 名字服务器和 Node 中继，guest 经中继：默认 DNS 得到真实地址；`--dns fake-ip` 下按只有中继
  知道的名字 wget、fake-ip 的回答、`nc -w 2` 回显；策略拒绝的目的地是 "Permission denied"；
  `remote:SERVER/tcp`；`remote:SERVER`（UDP）启动时被拒。经中继的结果没有原生的对照，期望值是 Linux
  对同样连接给的结果，写在脚本里。
- `tests/web/page.mjs`（检查 H）：无头 Chromium 打开 `?wisp=...&dns=...` 的页面，shell 里 wget 经 Node
  中继拿到本机 HTTP 服务器的回答。
- Cloudflare Worker：`wrangler dev`（本地 workerd，不需要账号）手动测过：6 条流开、第 7 条立刻
  CLOSE 0x49、2 MiB 回显完整、关一条后能再开、token 错 401。不在自动检查里（需要下载 wrangler）。
  workerd 把二进制消息给成 `Blob`，`worker.mjs` 按顺序转成字节。

## 10. 快照

Wisp 不加快照会默默丢掉的状态：egress 设置是 `RunSpec` 的，恢复时重新给；fake-ip 的表已在快照里
（`SNAPSHOT_DNS_MAP`）；中继上的流和代理连接一样是宿主状态，按 10-network.md "Snapshots and restore"
的规则，恢复后下一次使用报 `ECONNRESET`；停下的 DNS 交换（`DnsExchange`）属于停下的调用，和别的
`kernel_park_keep` 对象一样，调用重做或线程释放时收回。今天 wasm worker 不拍快照，原生宿主不接受
Wisp 设置，所以这些规则还没有机会被测。

## 11. 没有验证的

- 真实的 Cloudflare 部署（只用 `wrangler dev` 的本地 workerd 测过），以及经它访问公网。
- Chromium 以外的浏览器（Safari、Firefox）和真机。
- 公网上的 8.8.8.8：这台机器的测试都在本机，默认 DNS 由 `redirect` 送到本机的名字服务器。
- 别人的 Wisp 中继（没有每流 CONTINUE 的那种，走 `assumeOpenMs`）。
