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
  `?dns=RULES` 是 shell 的 `--dns`。wisp.me 用 `--wisp wss://proxy.wisp.me/ --wisp-ticket /ticket` 构建（用户的决定：默认联网）。
- 公开的中继不是开放代理（第 7.2、7.3 节）：进来要页面网站签发的短期票据（或运营者的 token），
  每个客户端（IPv4 地址或 IPv6 的 /64）每分钟的连接数有上限，一个会话的字节和时长有上限，目的地只有
  公网地址和端口 53、80、443、9418。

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
`admit.mjs`（谁能进来、流能去哪里、会话的上限；纯函数，Node 测），`wrangler.jsonc`（vars、限流绑定
`CONNECTS`），`deploy.sh DOMAIN [ORIGIN...]`（`npx -y wrangler@4 deploy --domain DOMAIN`，形状照
`runtime/embed/web/cloudflare/`；部署后说两个 secret 各有没有），`set_ticket_secret.sh`（7.2 节）。
本仓库不部署它。

**准入**和**目的地**见 7.2、7.3 节。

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

### 7.2 准入：页面网站签发的票据

2026-12 以前中继只看 `Origin`：浏览器之外的客户端可以随便填 `Origin`，所以 `wss://proxy.wisp.me/`
实际上是给任何人用的 TCP 代理（只挡私网地址和 25 端口）。现在：

- **票据**（`runtime/embed/wisp/ticket.mjs`，两个 Worker 共用这一份）：
  `EXPIRY "." base64url(HMAC-SHA256(secret, "vmia-wisp-ticket/1 EXPIRY CLIENT"))`。EXPIRY 是秒，
  有效 120 秒；CLIENT 是 `clientKey(地址)`：IPv4 地址本身，IPv6 地址的 /64（同一个用户的地址在 /64 里
  会变，一台机器想要多少个 /64 内的地址都有）。密钥 `WISP_TICKET_SECRET` 是两个 Worker 各自的 secret
  绑定，值相同，至少 32 字节；`runtime/embed/wisp/cloudflare/set_ticket_secret.sh` 生成一个新的
  （32 个随机字节的 base64），经管道交给两个 Worker 的 `wrangler secret put`，不落在命令行和文件里。
  两边不共享别的东西：没有存储，Worker 之间不互相调用。
- **签发**：页面的 Worker（`runtime/embed/web/cloudflare/site.mjs`）`GET /ticket` 回答
  `{ticket, expires}`（`cache-control: no-store`，没有 CORS 头：别的网站的页面读不到），按
  `cf-connecting-ip` 的 `clientKey` 签；每个客户端每分钟至多 30 张（限流绑定 `TICKETS`）。没有密钥时 503。
- **出示**：页面在用网站默认的中继时（`site.json` 的 `wisp` 和 `ticket`，`build_web.sh --wisp URL
  --wisp-ticket /ticket` 写的）把 `ticket` 的 URL 交给 worker，`WispNetwork({ticket})` 每开一个
  WebSocket 之前取一张新的，放进 URL 的 `?ticket=`（页面的 WebSocket 不能带自己的头）。会话可以活得
  比票据长：票据只在升级时查。中继结束了一个会话（到了上限，或断了）以后，下一次连接开新的
  WebSocket、取新的票据。票据不进 vmia 的 `--egress`，所以不进快照。`?wisp=` 换成别的中继时不取票据
  （那是别人的中继，用它自己的 token）。
- **查验**（`cloudflare/admit.mjs` 的 `admit`，依次）：不是 WebSocket 升级 426；这个客户端这一分钟的
  升级超过限流绑定 `CONNECTS`（30 次）429；`?token=` 等于 `WISP_TOKEN`（可选的 secret，给不是浏览器的
  客户端，定长比较）或者 `?ticket=` 对这个客户端有效，否则 401（没有、过期、别的地址的、改过的、
  寿命比签发的还长的都是 401）；两个 secret 都没有时谁也不放（503），不再是谁都放；有 `Origin` 时
  它必须在 `ALLOWED_ORIGINS` 里，否则 403。仓库的 `wrangler.jsonc` 里不再有 `null`。
- **票据挡住什么、挡不住什么**：任何人都可以为自己的地址取票据，脚本和页面一样。票据保证的是每个
  会话都经过了网站的计数（签发的限流），而且绑在中继再计一次的同一个客户端上；它分不出人和程序。
  一个被放进来的客户端能做多少，由 7.3 节的上限和端口决定。要分出人来需要人机验证（例如 Turnstile）
  在签发前，没有做：它要第三方的脚本，页面的 CSP 和离线使用都要改。
- **两个地址族**：页面的网站和中继各自看到浏览器的地址。双栈的浏览器若对一个用 IPv6、对另一个用 IPv4，
  票据对不上（401，guest 得到 `ENETUNREACH`）。两个域名都在 Cloudflare 后面、都有 A 和 AAAA，浏览器
  通常对两者用同一族；没有在真实网络上量过它有多常见。
- **单文件 HTML**（39-terminals.md 第 7 节）：`file://` 的页面 `Origin` 是 `null`，也没有网站可以
  签发票据，所以它不再能用 `wss://proxy.wisp.me/` 作默认中继：它没有网络，除非给它一个自己的中继
  （`--wisp`，例如带 `?token=` 的 Node 中继或另一个运营者的）。
- **Node 中继**（第 8 节）用同一份 `ticket.mjs`：`--ticket-secret-file FILE` 和 `--token` 二者之一给了
  时，升级必须带有效的票据（按 socket 的对端地址）或 token；都没给时照旧谁都放（127.0.0.1 上自己用）。

### 7.3 目的地、一个会话的上限、速率

- **端口**：`PORTS`（var，默认 `53,80,443,9418`：TCP 上的 DNS、HTTP、HTTPS、git；`policy.mjs`
  的 `RELAY_PORTS`），`*` 为除 25 以外的任何端口。别的端口的 CONNECT 得到 CLOSE 0x48（guest 的
  `EACCES`）。SSH（22）、SMTP 提交（587）、IRC 等都不在里面：开放这些端口的中继正是被滥用的那种
  （扫描、垃圾邮件、暴力破解）。Node 中继默认任何端口（除 25），`--ports LIST` 同样收窄。
- **地址**：不是公网的地址一律拒绝（`policy.mjs` 的 `NOT_PUBLIC`，`tests/wisp/unit.mjs` 逐个查）：
  IPv4 的 0/8、10/8、100.64/10、127/8、169.254/16、172.16/12、192.0.0/24、192.0.2/24、192.88.99/24、
  192.168/16、198.18/15、198.51.100/24、203.0.113/24、224/4、240/4（含 255.255.255.255）；IPv6 的
  ::/96（::、::1 和 IPv4 兼容地址）、100::/64、2001::/23（含 Teredo）、2001:db8::/32、3fff::/20、
  2002::/16（6to4，里面可以是任何 IPv4 地址）、5f00::/16、fc00::/7、fec0::/10、fe80::/10、ff00::/8、
  64:ff9b:1::/48；IPv4 映射（`::ffff:a.b.c.d`）和 64:ff9b::/96 的 NAT64 按其 IPv4 判断。2026-12 加上的是
  ::/96、3fff::/20、2002::/16、5f00::/16、fec0::/10、64:ff9b:1::/48。名字：`localhost`、`*.local`、
  `*.internal`、`*.home.arpa`、`*.lan` 拒绝，像地址又不是正常写法的（`2130706433`、`0x7f.1`、
  `0177.0.0.1`、`127.1`）拒绝；别的名字交给 `connect()`，解析到私网和 Cloudflare 自己地址的由它拒绝。
- **一个会话的上限**（`session.mjs`，两种中继共用）：`MAX_SESSION_BYTES`（默认 256 MiB，两个方向
  的 DATA 合计）和 `MAX_SESSION_SECONDS`（默认 30 分钟）。到了任何一个，会话结束：所有流的连接
  中止，WebSocket 以 1008 关闭，原因写着哪个上限。Wisp v1 没有办法在流上说这个，guest 看到的是开着的
  流 `ECONNRESET`，下一次 `connect` 开新的 WebSocket（新的票据，计入速率）。256 MiB 够 `apk add`
  几个大包（python3 和它的依赖约 50 MiB），30 分钟够一次交互；它们限的是一次调用的代价（Cloudflare
  按调用计 CPU 时间），不是一个客户端的总量。
- **速率**：每个客户端（`clientKey`）每分钟至多 30 次升级（`CONNECTS`）和 30 张票据（页面网站的
  `TICKETS`）。页面只在第一次联网和会话结束后才开新的 WebSocket，所以正常使用每分钟一两次；30 是为了
  一个 NAT 后面（办公室、学校、运营商级 NAT）的许多人。限流绑定是按位置近似计数的（Cloudflare 的文档
  这么说），不是精确的全局计数。
- **一个客户端的总量没有上限**：它最多每分钟 30 个会话，每个 256 MiB。按客户端记字节需要一个有状态的
  计数（Durable Object），没有做；同时打开的会话数也一样。

## 8. Node 中继

`node runtime/embed/wisp/server.mjs [--host H] [--port P] [--path PATH] [--token T] [--ticket-secret-file FILE]
[--origin O]... [--allow RANGE]... [--deny RANGE]... [--allow-port25] [--ports LIST] [--map NAME=ADDRESS]...
[--max-streams N] [--max-session-bytes N] [--max-session-seconds N] [--quiet]`

默认监听 127.0.0.1:8090。名字由 Node 的解析器解析，每个地址都过策略（默认同第 7.3 节的地址策略和端口
25，任何别的端口；`--ports` 收窄），`--allow`/`--deny` 加减范围。`--token` 同 Worker（`?token=`，定长
比较），`--ticket-secret-file` 收同一种票据（7.2 节，按对端地址），二者之一给了就必须带其一；
`--origin` 给了时，带 `Origin` 的升级必须来自其中之一。`--max-session-bytes`、`--max-session-seconds`
同 Worker 的上限（默认没有）。消息最大 1 MiB，只收二进制；给客户端积压超过 4 MiB 时暂停读各条连接。
连接超时 10 s。作为模块：`startServer(options)`，`redirect` 选项把某个端点的流送到另一个端点（测试用，
把 8.8.8.8:53 送到本机的名字服务器）。

## 9. 测试

- `tests/wisp/unit.mjs`（Node，不用 `vmia.wasm`）：包的编解码；策略（新加的范围、端口白名单）；
  `clientKey`（IPv6 的 /64）；票据（有效、过期、别的地址、别的密钥、改过的、寿命过长、密钥太短）；
  Worker 的准入（票据、token、Origin、`null`、没有密钥时 503、限流按 /64）和目的地（`PORTS`）；
  会话的字节上限和时长上限（1008）；客户端每个 WebSocket 取票据（取不到的、别的地址的 → `ENETUNREACH`）；
  Node 中继的 `--ports`；
  Node 中继加客户端：按名字的流 1 MiB 双向、策略拒绝 → 13、没人监听 → 111、token 错 → 101、
  超过流数上限 → 111 且关掉一条后能再开、Origin、UDP 流。
- `tests/wisp/run.sh BUILD_DIR`（由 `tests/wasm/run.sh` 调，检查 V）：`fixture.mjs` 在 127.0.0.1 起 HTTP、
  echo、TCP 名字服务器和 Node 中继，guest 经中继：默认 DNS 得到真实地址；`--dns fake-ip` 下按只有中继
  知道的名字 wget、fake-ip 的回答、`nc -w 2` 回显；策略拒绝的目的地是 "Permission denied"；
  `remote:SERVER/tcp`；`remote:SERVER`（UDP）启动时被拒。经中继的结果没有原生的对照，期望值是 Linux
  对同样连接给的结果，写在脚本里。
- `tests/web/page.mjs`（检查 H）：无头 Chromium 打开 `?wisp=...&dns=...` 的页面，shell 里 wget 经 Node
  中继拿到本机 HTTP 服务器的回答。
- Cloudflare Worker：2026-12-14 的票据、限流、上限只有上面的单元测试（Node 里，限流绑定是替身），
  没有在 workerd 或 Cloudflare 上跑过（见第 11 节）。以前 `wrangler dev`（本地 workerd，不需要账号）手动测过：6 条流开、第 7 条立刻
  CLOSE 0x49、2 MiB 回显完整、关一条后能再开、token 错 401。不在自动检查里（需要下载 wrangler）。
  workerd 把二进制消息给成 `Blob`，`worker.mjs` 按顺序转成字节。

## 10. 快照

Wisp 不加快照会默默丢掉的状态：egress 设置是 `RunSpec` 的，恢复时重新给；fake-ip 的表已在快照里
（`SNAPSHOT_DNS_MAP`）；中继上的流和代理连接一样是宿主状态，按 10-network.md "Snapshots and restore"
的规则，恢复后下一次使用报 `ECONNRESET`；停下的 DNS 交换（`DnsExchange`）属于停下的调用，和别的
`kernel_park_keep` 对象一样，调用重做或线程释放时收回。今天 wasm worker 不拍快照，原生宿主不接受
Wisp 设置，所以这些规则还没有机会被测。

## 11. 没有验证的

- 票据、`CONNECTS` 限流、会话上限、端口白名单在真实的 Cloudflare 上（和 `wrangler dev` 里）：没有部署，
  这台机器上 `wrangler dev` 也没有跑（见 39-terminals.md 6.3 节的记录）。限流绑定的真实计数没有测过。
- 双栈浏览器对页面网站和中继用不同地址族时票据对不上的频率。

- 真实的 Cloudflare 部署（只用 `wrangler dev` 的本地 workerd 测过），以及经它访问公网。
- Chromium 以外的浏览器（Safari、Firefox）和真机。
- 公网上的 8.8.8.8：这台机器的测试都在本机，默认 DNS 由 `redirect` 送到本机的名字服务器。
- 别人的 Wisp 中继（没有每流 CONTINUE 的那种，走 `assumeOpenMs`）。
