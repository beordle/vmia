# cloudfs：状态放在外面的目录

目标场景：一台机器上跑上万个 coding agent（先考虑 Codex），每个实例只托管 agent 进程和它的会话数据（SQLite、
JSONL）。vmia 是无状态的：会话数据的真身在对象存储和元数据引擎里，本地盘只用来加速，随时可以丢。

```sh
vmia run --root ROOT -v STORE:/root/.codex:cloudfs=2G PROGRAM   # Linux x86-64 宿主
```

`STORE` 是一个会话的存储目录，第一次用时自动建立。guest 看到的是普通的可写目录；`2G` 是这个目录在本机最多占的
空间，写满时得到 `ENOSPC`，由 vmia 自己执行，不依赖宿主的配额、FUSE、root 权限或特定的文件系统。

`STORE` 里有名为 `remote` 的文件时，会话的真身在它写明的服务器上（第 8 节）：任何一台机器用同样的 `remote` 都能接着
跑，`STORE` 本身可以随时删掉。没有这个文件时，会话就保存在 `STORE` 里，只供一台机器用。

## 1. 承诺

| 情况 | 结果 |
| --- | --- |
| `fsync`、`fdatasync`、`msync(MS_SYNC)`、`O_SYNC` 写返回 0 | 数据已进对象存储，元数据已提交。没有 `STORE/remote` 时，只是落在 `STORE` 所在的盘上 |
| 实例的进程全部被杀，机器没重启 | 已完成的 `write` 不丢（工作文件和写入日志还在本机） |
| 本机工作目录丢失 | 回到最近一次提交：默认第一次改动后 30 秒内，或累计 8 MiB，或 `fsync`。恢复出来的是某一个时刻的全部文件 |
| 存储或网络故障 | 后台一直重试；`fsync` 等着，不会假装成功；普通写照常 |
| 别的实例打开了同一个会话 | 本实例的下一次提交被拒绝，从此写操作返回 `EIO`，整个实例随即被结束，状态是 125。只停写不够：实测 Codex 在写失败后仍会继续请求模型、执行工具 |

切点在卷的锁里取，所以只落在完整的 `write` 之间，不会把一次写切成两半，也不会乱序。cloudfs 不理解文件内容，
SQLite 和 JSONL 走同一条路径。

本机还没有任何改动要提交时，实例不会知道自己被接管了：它不发心跳，只在提交时才问。

## 2. 结构和所有权

```
guest 的写 ─ core/fs/hostfs ─ host/linux/cloudfs_mount.c ─ host/posix/dir_fs.c ─ 工作文件（宿主普通文件）
                                     │ 先记日志、再计用量、再写
                                     └─ CloudfsLog ─┐
broker 进程：host/linux/cloudfs_commit.c ────────────┴─ core/fs/cloudfs/remote.c ─ CloudfsObjects、CloudfsMetadata
```

- `core/fs/cloudfs/`：可移植的部分。`backend.h` 是三个接口，`image` 是数据包格式和内存里的版本，`remote` 是提交协议、
  合并和清理，`local_log` 是本机的写入日志。这里不碰宿主文件，也不知道 Linux worker。
- `core/fs/cloudfs/http_store`：对象存储和元数据引擎在服务器上的实现（第 8 节），经 `core/fetch/session` 发请求。
- `host/posix/cloudfs_store`：两者的目录实现。`host/posix/cloudfs_servers`：读 `STORE/remote` 和凭证，让一个进程里的请求
  一个一个地发，暂时的失败先自己重试几次。
- `host/linux/cloudfs_mount.c`：每个 guest 进程都有的一侧。`host_file` 只有一个通用守卫（`HostFileGuard`：写前、写后、
  sync、stat、statfs），它不认识 cloudfs。mmap、`-shm`、文件锁和传递描述符都沿用宿主文件，不需要另外实现。
- `host/linux/cloudfs_commit.c`：broker 独有的一侧，打开会话、取切点、提交、合并。只有它访问远端。
- 两侧之间只有 `CloudfsShared`（一块共享内存）和工作目录。guest 进程被沙箱限制在 `work/任期/files` 里，碰不到日志和
  存储。

## 3. 三个接口（`core/fs/cloudfs/backend.h`）

- **写入日志 `CloudfsLog`**：追加、等待、取切点、按序重放、截断，并声明自己的记录能扛住什么。本机实现是一个映射的环形
  文件，只记“哪个文件的哪一段变了”，数据就在工作文件里，声明为 `CLOUDFS_SURVIVES_PROCESS`。环满了不报错，而是记成
  “任何东西都可能变了”，下一次切点改为比较全部内容。以后换成多副本日志（如 5 写 3）时声明
  `CLOUDFS_SURVIVES_MACHINE`，`fsync` 等到日志确认就可以返回。
- **元数据引擎 `CloudfsMetadata`**：打开（任期加一）、读清单、提交。对实现（以及它前面的代理）的要求写在头文件里：单个会话
  内线性一致；旧任期的提交一律拒绝；提交要么全做要么不做；返回成功即已落盘；同一个提交重发得到同样的结果。
  不要求跨会话事务、时钟、租约或通知。
- **对象存储 `CloudfsObjects`**：写、按范围读、删、列举。对象写一次后不再改，不需要条件写，最终一致的存储也够用。
  列举只用来清理孤儿，漏掉一些没有关系。

## 4. 数据包格式（版本 2）

一次提交是一个对象，名字是 `会话/任期<<32|序号`：

1. 数据块：改动过的 4 KiB 块，全零的块不存。每 256 块（1 MiB）压成一个 zstd 帧（1 级）；
2. 索引，也是一个 zstd 帧：改动过的文件（id、属性、大小、每段连续块在哪个帧的第几块、每块一个 64 位 XXH64 校验），名字有
   变化时带完整的名字表，最后是帧表（每帧在哪个包的什么位置）；
3. 64 字节结尾：魔数、格式版本、索引的位置和长度、压缩后索引的 SHA-256。清单里也有这个摘要。

1 MiB 一帧是量出来的：SQLite 反复重写同样的页，帧太小就看不到前一份。Codex 的包（假模型，18 MB 原始数据）64 KiB 一帧压到
1/10.5，1 MiB 一帧 1/18，整包一帧 1/20.7。1 级单核约 1.5 GB/s，3 级只多压 3%。按一万个会话、每分钟一轮估算，压缩前约
240 MB/s，共用约 0.16 个核，压缩后约 13 MB/s。真实会话的内容重复少，压缩率会低一些，还没有测过。

块和它现在的校验相同就不再写。恢复和合并时每块都验校验。别的版本的格式报 `EPROTONOSUPPORT`，不会猜着读。
读的时候一帧只取一次，相邻的帧合成一个请求（至多 4 MiB）。

包超过 64 个，或大部分块已没人引用时，合并成一个带完整索引的检查点包。打开只需读最后一个检查点和它之后的包。检查点的索引
可能提到后来已经删掉的包：那里的块都被更晚的索引换掉了，读完全部索引后再确认没有缺失。

## 5. 提交协议

1. 持锁：取日志切点，重放得到改过的块，把它们抄到 `pack`。名字变过时扫一遍目录树，顺便核对用量。放锁。
2. 写 `state.new`（工作文件和版本里文件的对应关系）。
3. 上传对象；成功后向元数据引擎提交 `(任期, 基础版本, 新包, 去掉的包)`。
4. `state.new` 改名为 `state`，截断日志，删掉不再引用的对象。

第 3 步之前崩溃只会留下孤儿对象，由后来的打开者清理（只删更早任期的）。共享可写映射的文件改动看不见，每个提交间隔整体比较一次。

打开时先让任期加一。本机最近的工作目录如果没有别的进程持有、机器没有重启过、`state` 对得上当前版本的最后一个包，就直接接着
用，否则从存储恢复全部文件。

用量由写入者先记账再写，释放由 broker 数出来。删掉但还开着的文件仍计入用量，关掉后归还。

## 6. 检查

- `tests/core/test_cloudfs_remote.c`：提交、重发、接管、合并、损坏的包，用会出错的内存存储；`test_cloudfs_log.c`：日志。
- `tests/linux/cloudfs.{c,sh}`（检查 L）：文件语义和用量上限；反复 `kill -9` 整个实例，分别保留和丢掉工作目录；接管；存储故障。
  `servers`、`moved` 两项用 `cloudfs_servers.py`，它是模拟的元数据代理和会核对签名的 S3：两个 `STORE` 当两台机器轮流接手
  同一个会话，同时服务器随机丢回答、断连接；从另一台机器接管；服务器全部拒绝时 `fsync` 等着。
- 手工跑过 Codex 0.180.0 加本地假模型：对话中途杀掉实例共 8 次（一半同时丢掉工作目录），每次都能恢复同一会话并继续，标题和目标都在。
  接上模拟的服务器后又杀了 5 次，每次都换到另一个 `STORE` 接着聊，结果相同。
- 手工核对过：同一个请求的签名与 botocore 算出的一致；对 moto 的 S3 能写、能读、能列举；元数据代理和对象存储都走 HTTPS
  （自签的 CA，写在 `roots` 里）也能用，不信任的证书会被拒绝。没有对真实的 COS 跑过。

写入路径的开销（同一台 4 核容器，交替跑三次，与普通 `-v` 比）：1000 字节追加写 3.1 → 4.9 µs；SQLite（WAL、
`synchronous=NORMAL`）每次提交约 28 → 39 µs。

## 7. 没有做的

- 按需恢复和本地淘汰。现在打开时恢复全部文件，所以会话大小不能超过上限。读索引也是一个包一个请求，依次发出：包最多时有
  64 个，每个来回 20 毫秒就要一秒多。
- 单个对象至多 5 GB（S3 一次 PUT 的上限），没有分段上传。一次提交通常不到 8 MiB，合并时才可能大。
- `https` 的服务器让每个实例多一份受信任的根证书在内存里；`roots` 只写需要的那一个可以省下它。
- 快照：带 cloudfs 卷的实例不能拍快照，也不能用于 `vmia restore`。
- 失去写入权后，已经建立的共享可写映射还能写内存和本机文件，只是不会再提交。
- `O_TMPFILE` 和按描述符 `linkat` 返回 `EOPNOTSUPP`；两个文件之间的 `copy_file_range` 返回 `EXDEV`，程序会退回普通读写。
- 其他宿主：macOS 和 Windows 只编译共用的部分，`cloudfs=` 会被拒绝。

## 8. 服务器：`STORE/remote`

```
session     agent-42                                          # 谁的状态：字母、数字、- _ .
metadata    https://meta.internal/v1                          # 元数据代理
objects     https://BUCKET.cos.ap-guangzhou.myqcloud.com      # 桶；也可以是 https://HOST/BUCKET
prefix      brains                                            # 对象名的前缀，可省
region      ap-guangzhou                                      # 签名用，省略是 us-east-1
credentials /run/secrets/cloudfs                              # 省略是 STORE/credentials
proxy       http://proxy.internal:3128                        # 去 https 服务器的代理，可省
roots       /etc/internal-ca.pem                              # 代替宿主信任的根证书，可省
```

凭证文件有 `access-key`、`secret-key`、`session-token`（临时密钥才有）、`metadata-token` 几行。凭证从哪来不归 cloudfs 管：
每个请求前重新读这个文件，用完即清，所以可以随时用改名的方式换掉它。guest 看不到 `STORE`，broker 和第一个进程分开之前也会
关掉连接、清掉 TLS 的状态。

**元数据代理的协议。** 只有三个请求，后面用什么引擎、中间有几层，cloudfs 都不知道。`metadata-token` 有值时带
`Authorization: Bearer`。

| 请求 | 回答 |
| --- | --- |
| `POST …/sessions/会话/open` | `{"term","version","committed_term","log_position","pack_count"}`：任期已加一，其余是当前的，新会话都是 0 |
| `GET …/sessions/会话/versions/版本/packs?first=N&count=M` | `{"packs":[包…]}`：按提交的顺序，从第 N 个起至多 M 个 |
| `POST …/sessions/会话/commits`，正文 `{"term","base_version","commit","log_position","added":包,"removed":[id…]}` | `{"version"}` |

包是 `{"id","size","flags","blocks","digest"}`，代理原样保存，不用理解。数都写成十进制字符串，因为很多 JSON 库存不下 64 位
整数；回答里写成数字也认。`digest` 是十六进制。

代理要做到第 3 节对元数据引擎的全部要求。用普通数据库时，提交是一个事务：锁住会话那一行；`commit` 与上次的相同就直接回答上次
的版本；任期不同回 `409 {"error":"stale_term"}`；版本不同回 `409 {"error":"stale_version"}`；否则改包的列表，版本加一，记下
`commit`、`log_position` 和 `committed_term`，落盘后再回答。

只有这两个 `409` 会让实例放弃会话。别的回答和没有回答都当作暂时的故障，一直重试，所以中间的网关出错不会误停实例。
`tests/linux/cloudfs_servers.py` 的 `metadata` 函数是一个完整的参考实现。

**对象存储。** 只用 `PutObject`、带范围的 `GetObject`、`DeleteObject` 和第一版的 `ListObjects`，签名是 AWS Signature
Version 4，正文的 SHA-256 也签进去，所以传坏的正文会被服务器拒绝。不用条件写，也不用分段上传。
