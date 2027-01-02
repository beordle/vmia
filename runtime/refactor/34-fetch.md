# 34. 运行时自己取文件：HTTP/1.1 + TLS（Mbed TLS）+ 宿主的信任

`vmia shell` 第一次用时要取镜像（31-cli.md 第 2.1 节）。这件事原来调用宿主的 `curl`，现在由运行时自己做，
每个宿主同一份代码。本篇说为什么、怎么分层、拒绝什么、怎么证明它对。

## 1. 为什么不用宿主的程序或库

- **`curl` 程序**：Windows 10 以上自带，Linux 最小化容器、distroless 镜像里常常没有；调用外部程序也不是
  运行时该有的依赖。
- **libcurl / 宿主的 TLS 库**：Linux 的 `vmia` 是静态链接的程序（`tools/build_linux.sh`），静态程序没有
  `dlopen`（glibc 的静态 `dlopen` 要求系统 glibc 与编译时完全一致；musl 静态程序根本没有）。把系统的
  `ld.so` 拉进来借它的 `dlopen`（foreign-dlopen、Detour、`cosmo_dlopen` 一类）意味着进程里两套 libc、
  调用前后切线程指针，为取一个文件不值得。
- **各宿主原生的 HTTP（WinHTTP、NSURLSession）**：三套 HTTP 栈，重定向、错误、代理行为各不相同，只有
  Linux 能在这里测；Windows 10 上的 WinHTTP 没有 TLS 1.3；以后的 `vmia pull`（OCI 仓库的令牌、分层、
  续传）要写三遍。

所以：**HTTP 和 TLS 是运行时自己的，一份，在 `core/fetch/`；宿主只给原语**——TCP 连接、它对证书的信任、
它的代理设置。TLS 用 Mbed TLS 3.6（长期支持到 2027 年，Apache-2.0，纯 C，TLS 1.3，x86-64 用 AES-NI、
AArch64 用 Armv8 加密扩展），原样放在 `third_party/mbedtls/`（`UPSTREAM.txt`）。BearSSL 更小，但停在
2018 年、没有 TLS 1.3、AArch64 上 AES 只有软件实现。

镜像的完整性不靠 TLS：取哪个文件、它的 SHA-256 是钉死在 `cli/environment.c` 里的，取到的不符就丢掉。
TLS 管的是"连得上、不被看见"，不是"内容对"。

## 2. 分层

```
cli/install.c        取哪个 URL、写到哪（instance_file_*：整个出现或不出现）、校验 SHA-256、解包
core/fetch/fetch.c   取文件和文件的一段：跟重定向、NO_PROXY、长度限制
core/fetch/session.c 对一个服务器的请求：选代理、CONNECT 隧道、TLS、发请求、读响应、保留连接（第 9 节）
core/fetch/http.c    HTTP/1.1 响应的读取器：按到来的字节推进的状态机
core/fetch/url.c     URL 解析与相对引用的解析（RFC 3986）
core/fetch/tls.c     Mbed TLS 的客户端：握手、按宿主的方式验证证书链
core/fetch/fetch_host.h   宿主原语（第 3 节）
host/posix/fetch.c        POSIX 的 TCP 连接、读根证书文件
host/linux/fetch_trust.c  Linux：发行版的根证书文件在哪；没有自己的验证器
host/darwin/fetch_trust.c Darwin（macOS 与 iOS 同一份）：SecTrust、CFNetwork 的代理
host/win32/fetch.c        Windows：Winsock、CertGetCertificateChain、WinHTTP 读到的用户代理设置
```

`sources.txt` 的 `[fetch]` 节是 `core/fetch/` 与 Mbed TLS 的各个编译单元，带两条 `include`：
`third_party/mbedtls/vmia`（vmia 的配置 `mbedtls/mbedtls_config.h`）与 `third_party/mbedtls/include`。
上游的默认配置 `include/mbedtls/mbedtls_config.h` 有意不放进来，于是 Mbed TLS 的头文件只能找到 vmia 的
配置；`core/fetch/tls.c` 检查 `VMIA_MBEDTLS_CONFIG_H`，找错了就编译不过。Mbed TLS 的单元之间有同名的
`static` 函数，不能像 zstd 那样合成一个单元，所以逐个列在 `[fetch]` 里。

Apple ARM64 目标在编译器声明 SHA2 和 NEON 时启用 Mbed TLS 自带的
`MBEDTLS_SHA256_USE_ARMV8_A_CRYPTO_ONLY`。TLS 和 Mach-O 的 CodeDirectory
页哈希共用这个实现。验证的页范围、证书链和签名者匹配逻辑保持不变。
其他目标沿用原配置。检查 I 的 `test-darwin-sha256` 用 core 的独立实现对照
空输入、填充边界、未对齐地址和不同页长的摘要。

## 3. 宿主原语（`core/fetch/fetch_host.h`）

- **TCP 连接**：`fetch_socket_connect/send/receive/close`。名字的每个地址依次试，单个地址至多 10 秒，
  总共 `FETCH_CONNECT_SECONDS`（30 秒）；连上后收发 `FETCH_IDLE_SECONDS`（60 秒）没有动静算失败。
- **信任**，宿主二选一，`fetch_trust_roots` 说是哪一种：
  - 有根证书文件的（Linux 及 Darwin 以外的 POSIX）：给出文件的字节，Mbed TLS 在握手里对照它们验证。
    Linux 按 Go 的 `crypto/x509` 的顺序找发行版的捆绑文件，都没有再读 `/etc/ssl/certs`。
  - 有自己验证器的（Windows、Darwin）：不给文件，握手完成后、请求的第一个字节发出之前，
    `fetch_trust_verify` 判断服务器送来的链。系统验证器知道文件里没有的根：Windows 按需下载的根、
    组策略装的企业 CA；Darwin 钥匙串里的、描述文件装的。Windows 不在线查吊销（与浏览器一样）。
  - `SSL_CERT_FILE`、`SSL_CERT_DIR` 在每个宿主上都算数：设了就读它们、由 Mbed TLS 验证，不管宿主平时
    怎么做（与 OpenSSL、curl、Go 一致）。做 TLS 检查的企业代理、测试用的私有 CA 都靠它。
  - Mbed TLS 在"宿主验证"模式下仍然检查服务器持有它所出示证书的私钥（CertificateVerify）。
- **代理**：`fetch_system_proxy` 给出宿主设置里 https URL 的代理。Linux 没有这种设置（只有环境变量）；
  Windows 读用户的代理设置（WinHTTP 的 `WinHttpGetIEProxyConfigForCurrentUser`，按 `https=` 项或通用项，
  遵守绕过列表与 `<local>`）；Darwin 用 `CFNetworkCopyProxiesForURL`。自动配置脚本（PAC）与自动探测不跟。

## 4. 协议：接受什么、拒绝什么

**TLS**：1.3 或 1.2；只做客户端；发送服务器名（SNI）并核对；密钥交换 ECDHE（X25519、P-256、P-384）；
AES-GCM 与 ChaCha20-Poly1305；签名 ECDSA、RSA PKCS#1 v1.5 与 RSA-PSS（TLS 1.3 的 RSA 服务器必须用 PSS，
少了它握手会被对方以 alert 断开）。没有重协商、会话票据、压缩。

**HTTP/1.1 客户端**（`core/fetch/http.h` 逐条写明）：取文件时每个连接只发一个 GET，带 `Connection: close` 与
`Accept-Encoding: identity`（保留连接的请求见第 9 节）。这一条本身就排除了请求走私：走私要在同一个连接上让两方对消息边界的理解
不一致，这里连接上只有一个响应。读取器还：

- 只认 `HTTP/1.1`、`HTTP/1.0` 状态行；跳过至多 16 个 1xx，拒绝 101。
- 头部字段：名字必须是 token 并紧跟 `:`；拒绝折行（obs-fold）、裸 CR、NUL、除 HTAB 外的控制字符。
  一行至多 8 KiB，整个头至多 64 KiB、128 个字段，都放在一块固定的缓冲区里，不按字段分配。
- 正文长度按 RFC 9112 第 6.3 节：204、304（以及 CONNECT 的 2xx）没有正文；`Transfer-Encoding` 只认
  `chunked`，别的编码拒绝，HTTP/1.0 带 chunked 拒绝，同时有 `Content-Length` 时以 TE 为准；
  `Content-Length` 的每次出现、列表的每一项必须是同一个数，否则拒绝；都没有就读到连接结束。
- 分块大小至多 15 位十六进制（小于 2^60），不会溢出；分块数据后必须正好是 CRLF；尾部字段读完丢弃，
  也受 64 KiB 的限制。
- 从不读过响应的结尾：CONNECT 的回答之后就是隧道里服务器的字节，交给 TLS。
- 长度没读够连接就断了，是截断；读到连接结束的正文，只有 TLS 的 close_notify 才算结束，否则也是失败。

**取**：只取 https，每一跳都是；重定向至多 10 次（301、302、303、307、308），到 http 的拒绝；URL 带
用户信息的拒绝（不把凭据发给服务器）。代理只支持 `http://`（用 CONNECT），它的 URL 里有用户信息时发
`Proxy-Authorization: Basic`。正文边到边写进 ByteSink，至多 `FetchSettings.max_bytes`；失败时已写的
由调用者丢掉（`instance_file_abort`）。

## 5. 设置从哪来

`cli/install.c` 读约定俗成的环境变量：`HTTPS_PROXY`/`https_proxy`、`NO_PROXY`/`no_proxy`、
`SSL_CERT_FILE`、`SSL_CERT_DIR`。环境里没有代理才用宿主的设置（`fetch_system_proxy`）。`NO_PROXY` 是
逗号或空格分开的列表：`*` 表示全部；名字匹配它自己及其子域（前导的 `.` 或 `*.` 忽略）；
`地址/位数`（IPv4 或 IPv6）匹配网段内的地址（`fetch_no_proxy_matches`）。取镜像走调用者的网络设置，
不是 guest 的 `--egress`。

## 6. 名字解析与静态链接

`host/posix/fetch.c` 用 `getaddrinfo`。Linux 的 `vmia` 静态链接 glibc 时，链接器会提醒静态程序的
`getaddrinfo` 可能要在运行时加载 NSS 模块；实测 glibc 2.39 的静态版自带 files 与 dns 两种来源，读
`/etc/nsswitch.conf`、`/etc/resolv.conf`、`/etc/hosts` 自己查询，不加载任何 `libnss_*`；配置里别的
来源（mdns、sss 等）加载不了就跳过。链接 musl 时 `getaddrinfo` 是 musl 自己的解析器，没有 NSS。

## 7. 怎么证明它对

- `tests/core/test_http.c`：每条规则一个用例，每个用例整块喂、逐字节喂、在每个位置切成两段喂，结果
  （状态、错误、正文、读走的字节数）必须完全相同；随机生成的合法响应（分块、扩展、尾部字段、LF 或
  CRLF、1xx）必须逐字节读回；随机变异的响应无论读成什么，读走的、交出的都不超过给的，并且切法不影响
  结果。整套在 AddressSanitizer、UndefinedBehaviorSanitizer、LeakSanitizer 下跑。
  往读取器里注入已知的 bug（去掉 Content-Length 一致性检查、放宽分块位数、越过正文长度、让
  Content-Length 压过 chunked），测试都会失败；去掉折行检查不会，因为以空格开头的行同样被"名字必须是
  token"拒绝，是两道防线。
- 在本仓库的开发容器里实测（2026-12）：经 CONNECT 代理取 dl-cdn.alpinelinux.org（TLS 1.3，真实证书）；
  经 `NO_PROXY` 直连取 pypi.org，跟随 301；第一次 `vmia shell` 从取到运行 0.96 秒；代理拒绝的主机、
  http URL、未受信任的链都报出原因。
- Windows（`host/win32/fetch.c`）、Darwin（`host/darwin/fetch_trust.c`）：**只编译过**。Darwin 用
  `tools/macos-sdk-stubs` 里 CoreFoundation、Security、CFNetwork 的声明桩做类型检查（check B），
  没有 Darwin 程序链接它，直到 macOS 的 `vmia` 成为共用的命令行（31-cli.md 第 6 节）。

## 8. 还没有的

- Windows 上把镜像写成 ELFROOT3 包（`instance_tree_*` 在 Windows 上还是占位），所以 Windows 取得到镜像
  还解不开。
- PAC 与代理自动探测；SOCKS 代理；HTTPS 代理（到代理本身的 TLS）。
- `vmia pull`（OCI 仓库）会在这一层之上加令牌、分层与续传。

## 9. 保留连接的请求（`core/fetch/session.h`）

vmia 向 HTTP 服务器要的一切都从这里走：取文件、按范围读快照、cloudfs 的两个存储（63-cloudfs.md 第 8 节）。一个会话对一个
服务器，一次一个请求，上一个的回答读完才发下一个，不做流水线。方法、额外的头、正文由调用者给；2xx 的正文和其他状态的正文
各有一个去处，没有人要的正文不读，连接随之关掉。

- 回答的结尾以 `http.c` 判断的为准。回答之后多出来的字节没有请求对应，连接就不再用，所以不会把它当成下一个回答。
- 服务器会关掉闲置的连接。请求发在保留的连接上、一个字节的回答都没有就断了，换新连接再发一次；所以只能发“到两次也没关系”
  的请求。其他失败都交给调用者。
- 一个 `FetchClient` 的会话共用设置、根证书和随机数发生器。Mbed TLS 没有编入线程支持，所以同一进程里的 https 请求要由
  调用者保证一次一个。
