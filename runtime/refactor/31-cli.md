# 一个命令行：`vmia`

本文是设计，还没有实施。它规定全部宿主上唯一的命令行入口 `vmia`，以及 `elfrun` 这个名字、它的各套命令行和 `ELFRUN_*` 环境变量怎样消失。项目没有上线，没有用户：不留别名，不留兼容期，旧格式的快照不再能恢复。

行号和文件名对应提交 `e112910d`（main）。

## 0. 结论

- **对外只有一个程序，叫 `vmia`，三个宿主上命令相同。** `elfrun`、`elfrun-linux`、`elfrun.exe`、`elfrun-arm64.exe` 这些名字从构建产物、测试、文档里全部删除。
- **删的是名字和命令行，不是进程结构。** 实例仍然是一个 broker 加它的 worker（[13-broker.md](13-broker.md)）。Linux 和 Windows 上它们是同一个可执行文件的不同角色；macOS 的 worker 因为沙箱权限按可执行文件签名，仍是 bundle 里单独的一个文件，但它没有命令行，用户不运行它。
- **配置走选项，不走环境变量。** 36 个 `ELFRUN_*` 和除 `VMIA_HOME` 外的 `VMIA_*` 全部删除：面向用户的成为 `vmia run` 的选项，调试用的收进 `--debug KEY[=VALUE]`。只保留一个环境变量 `VMIA_HOME`（状态目录）。`vmia run --help` 因此就是完整的文档。
- **命令行归 `cli/` 所有，只有一份。** 它把参数解析成与宿主无关的 `RunSpec`；每个宿主的 `host/<os>/` 只实现"按 `RunSpec` 启动一个实例"和"连到一个有名字的实例"。今天三处各自解析（`worker/linux_x86_64.c` 读环境变量、`host/win32/launcher.c` 的 `USAGE`、`host/darwin/launcher.c` 加 `cli/instances.c`）的局面结束。
- **控制通道只有一种协议，由 broker 应答。** Linux 的 FIFO（`ELFRUN_CONTROL`）、Windows 的命名管道（`--control NAME`）、macOS 的控制 socket 合成一个：帧格式和命令在 `core/instance/`，宿主只提供传输。`exec`、`snapshot`、`stop` 都经它。
- **快照只留一种格式**，即 [11-snapshot.md](11-snapshot.md) 的那一种（Linux 和 Windows 互相恢复的）。`legacy/` 的 `checkpoint`/`restore --session` 及其 S3 pager 不迁移格式，只迁移能力：按区间读的 `SnapshotSource` 接到新格式上。
- **Linux 宿主的定位改变。** `worker/linux_x86_64.c` 开头写着"Linux 宿主用于开发和验证，不是产品：没有 launcher"。统一之后 Linux 上的 `vmia` 是和另外两个宿主同等的入口。沙箱的结论不变：Linux worker 仍然只适合可信程序。

## 1. 今天有什么

七个可执行入口，两个名字，各有新旧两套：

| 产物 | 宿主 | 入口 | 怎样配置 |
| --- | --- | --- | --- |
| `elfrun-linux` | Linux | `worker/linux_x86_64.c` | `PROGRAM [ARG...]`、`--restore`；其余是环境变量 |
| `elfrun` | macOS | `host/darwin/launcher.c` | `run`、`instance`、`checkpoint`、`restore` 等子命令 |
| `elfrun`（Rosetta） | macOS | `host/darwin/rosetta_launcher.c` | `run`；`--embed` 在构建时内嵌一个 ELF |
| `elfrun.exe`、`elfrun-arm64.exe` | Windows | `host/win32/launcher.c` | `run` 加二十来个选项、`control NAME …` |
| `vmia` | macOS | `cli/vmia.c` | 按镜像运行：`run IMAGE`、`exec`、`ps` 等；内部去找或现场构建 `elfrun`（`cli/runtime_locate.c`） |
| `vmia`、`vmia.exe`（单文件 Alpine） | Linux、Windows | `legacy/linux/launcher.c`、`legacy/windows/launcher.c` | `shell`、`compile`、`checkpoint`、`restore` |
| `vmia`、`VMIA.app` | macOS | `legacy/cli/vmia.c` | 新 `vmia` 的命令加 `shell`、`audio`、`compile`、`perf` |

同一件事的三种说法：

| 事情 | Linux | macOS | Windows |
| --- | --- | --- | --- |
| guest 的根 | `ELFRUN_ROOT=DIR` | `--rootfs DIR` | `--rootfs PACK` 或 `--mount /=DIR` |
| 可写层 | `ELFRUN_ROOT_UPPER=DIR` | `vmia` 为每次运行复制一份 rootfs | `--rootfs-upper DIR`、`--rootfs-writable` |
| 网络出口 | `ELFRUN_EGRESS` | `ELFRUN_EGRESS`、`VMIA_PROXY` | `--egress`（默认取 `%ELFRUN_EGRESS%`） |
| 拍快照 | 往 FIFO 写 `snapshot FILE` | `elfrun checkpoint … SNAPSHOT -- ELF` | `elfrun control NAME snapshot FILE` |
| 恢复 | `--restore FILE` | `elfrun restore … SNAPSHOT` | `run --restore FILE` |
| 往运行中的实例里再启动程序 | 没有 | `run --instance SOCKET` | 没有 |

## 2. 命令

```
vmia                                   等于 vmia shell
vmia shell [选项] [--] [CMD [ARG...]]   默认环境里的 shell 或一条命令
vmia run   [选项] (IMAGE | --root DIR) [--] [CMD [ARG...]]
vmia exec  [选项] NAME CMD [ARG...]     在运行中的实例里再启动一个进程
vmia ps [-a]
vmia volume NAME [GUEST SIZE]          cloudfs 卷占多少本机的盘，改它的上限（63-cloudfs.md 第 10 节）
vmia stop NAME...
vmia wait NAME                         等它结束，打印原因（第 5.4 节）
vmia rm [-f] NAME...
vmia snapshot [--exit] [--same-cpu] NAME FILE   实例继续运行；--exit 在文件发布后结束它
vmia restore [选项] FILE               FILE 可以是本地路径或 s3://BUCKET/KEY
vmia compile [--template FILE] (--rootfs PAYLOAD | --snapshot FILE) -o NEW_FILE
vmia images | pull | import | commit   镜像管理
vmia device ...                        音频、摄像头、串口的列举和挂接
```

- `shell` 是 `run` 的简写：镜像是默认环境（内嵌的 Alpine，或 `$VMIA_HOME` 里的），home 和包持久化，分配终端。它不是另一条代码路径。
- `run` 的 `IMAGE` 和 `--root DIR` 二选一。`--root` 直接拿一个宿主目录当 guest 的 `/`，是今天 `ELFRUN_ROOT` 和测试的用法。两者必须给一个：宿主自己的根写作 `--root /`（只有 Linux 宿主有意义），不设隐含的默认值，否则 `vmia run NAME ...` 的第一个词是镜像还是程序就有歧义。
- `snapshot`、`exec`、`stop` 按名字找实例，所以只对带 `--name` 启动的实例有效（第 5 节）。
- `compile --snapshot` 是新的：把一个快照而不是 rootfs 打进单文件，启动即恢复。它依赖快照能引用内嵌镜像的身份（[11-snapshot.md](11-snapshot.md) 的"跨主机迁移"已经按镜像的 sha256 对上），排在最后。

`vmia --version` 输出 `vmia VERSION (COMMIT)`，在访问实例状态目录前返回。发布构建由 `tools/release_artifact.sh` 注入标签或 dry-run 版本以及当前 checkout 的 Git 提交。编译时未提供这两个值的构建显示 `vmia dev (unknown)`。发行工作流会下载并重新解包构建归档，再验收版本、许可文件和受支持宿主的 ELF 快照续跑。验收范围见 [RELEASE_SUPPORT.md](../../RELEASE_SUPPORT.md)。
Linux 恢复本地快照时，在进入宿主沙箱前只读打开显式指定的文件。恢复过程使用该文件描述符，guest 挂载的访问范围由原来的沙箱规则控制。

### 2.1 默认环境（`vmia shell`）

`vmia shell [选项] [--] [CMD [ARG...]]` 就是下面这条 `run`，由 `cli/environment.c` 的 `default_environment_spec` 改写 `RunSpec` 得到，之后与 `run` 走同一个 `start`、同一个 `run_spec_check`、同一个 `instance_run`：

```
vmia run [选项] --root $VMIA_HOME/images/default/rootfs:ro --upper $VMIA_HOME/packages \
         -v $VMIA_HOME/home:/root[:cache=revalidate] -w /root [--] (CMD [ARG...] | /bin/sh -l)
```

- **镜像。** 默认环境的根是 `$VMIA_HOME/images/default/rootfs`，只读，从不写它。它是目录还是 rootfs 包（`tools/pack_rootfs.py`）由命令行看路径上是什么来定（`instance_path_kind`，`RUN_ROOT_PACK`），所以在 Linux 和 Windows 上那里放一个包也行（macOS 还不收包，见第 3 步之后的 macOS 一节）。将来 `vmia compile` 内嵌的镜像（第 4 节最后一条）是同一个位置的另一个来源：有内嵌镜像的可执行文件不再需要下面的"取"。
- **第一次使用时取镜像。** `rootfs` 不在时，`cli/install.c` 取 Alpine 3.21.3 的 minirootfs（按 `instance_host.platform` 选 x86_64 或 aarch64），对照钉死在 `cli/environment.c` 里的 SHA-256（Alpine 在每个文件旁边发布的 `.sha256`，x86_64 的与 AGENTS.md 相同），不符就删掉并报错，相符才解开。下载放在 `$VMIA_HOME/cache/downloads/`，解开后删除。取哪个文件、校验什么是命令行的规则，与宿主无关；"取一个 URL"由运行时自己做（`core/fetch/`，设计见 `34-fetch.md`），宿主只给套接字、证书信任和系统代理这几个原语；写文件用 `core/instance/launch.h` 的 `instance_file_*`（另有 `instance_path_kind`、`instance_make_directory`）。
- **解包归运行时自己。** 镜像的包由 vmia 自己读，不调用宿主的 `tar`，也不链接宿主的库：
  - **格式。** tar（POSIX pax、ustar、GNU 的长名字和 base-256 数字、老的 V7），未压缩，或用 **zstd**（RFC 8878）或 **gzip**（RFC 1952）压缩，按开头的魔数分辨，`.tar`、`.tar.zst`、`.tar.gz` 都收；xz、bzip2 报"不读，请用 zstd 或 gzip"。vmia 自己做的镜像用 zstd：同一个 Alpine，zstd -19 解开约 0.04 秒，gzip 约 0.2 秒（本机，导入一次的总时间）。
  - **分层。** 读包在 `core/util/`，与宿主无关、只用标准头文件，单元测试 `tests/core/test_archive.c`：`archive.h`（分辨压缩，流式解压，接到 tar 上）、`inflate.h`（gzip 和 DEFLATE，自己写的，每个成员的 CRC-32 和长度都校验）、`tar.h`（流式，从不把包或文件整个放进内存）。zstd 的解码器是上游的，原样 vendor 在 `third_party/zstd/`（见下一条）。写文件是宿主原语：命令行把条目一个一个交给 `instance_tree_begin`、`_add`、`_write`、`_end_file`、`_commit`（`core/instance/launch.h`），宿主只负责建它们。
  - **安全。** 包里的名字在 `core/util/tar.c` 里规整成相对路径（去掉开头的 `/`、`.` 和空的部分），带 `..` 的整个包拒绝，不裁剪。POSIX 宿主（`host/posix/state_dir.c`）写每个条目时都从镜像目录逐级 `openat(O_NOFOLLOW)` 打开它的父目录，文件用 `O_CREAT|O_EXCL|O_NOFOLLOW` 创建，硬链接用不跟随的 `linkat`：从不经过任何符号链接，包括包自己刚建的那些。所以"先放一个指向外面的链接，再经它写文件"的包写不到镜像目录外面（`tests/linux` 的 `shell-import-evil`）。不保留属主（文件归调用者），去掉 set-user-ID 和 set-group-ID，保留粘滞位；设备节点不建（`/dev` 由实例自己提供）；目录的权限和时间在全部写完后才设置（只读目录里也能先写进去）。写进镜像旁边的临时目录，`commit` 时一次改名到位，失败或中断都不留半个镜像。
  - **为什么 vendor zstd，而 gzip 自己写。** zstd 的解码（FSE、Huffman、序列执行）复杂得多，自己写的风险和维护成本都不值得；上游的解码器是 BSD 许可、纯 C、不依赖别的库。`third_party/zstd/lib/` 是上游 `build/single_file_libs/zstddeclib-in.c` 拼接的那些文件，从发布包原样拷来，不改一个字节；`third_party/zstd/zstd_decoder.c` 是 vmia 自己的唯一编译单元，用 `#include` 把它们拼起来，设置与 `zstddeclib-in.c` 相同（不用汇编、不支持旧格式），并关掉上游代码在 vmia 的警告级别下的警告。版本、发布包的 SHA-256 和这些文件的摘要记在 `third_party/zstd/UPSTREAM.txt`，更新方法也在那里。`tools/layout_rules.txt` 的 `vendored` 一行告诉目录检查：这些 `.c` 不是独立的编译单元。DEFLATE 小而稳定（RFC 1951 不到十页），自己写的 inflate 约 400 行，按码长做规范 Huffman 解码，不建表，恶意输入改不坏任何表。
  - **取由运行时自己做。** 早先 POSIX 宿主调用宿主的 `curl`，这使静态的 vmia 依赖一个外部程序，Windows 和 iOS 上也没有等价物。现在 `core/fetch/` 自带 HTTP/1.1 客户端和内嵌的 Mbed TLS，证书由宿主的信任决定（Linux 读系统的 CA 包，macOS/iOS 用 `SecTrust`，Windows 用 CryptoAPI 的链校验），见 `34-fetch.md`。没有网络的机器仍用 `vmia import` 装手里的包。
  - **Windows** 上还没有写目录树：Windows 的 `--root` 收的是 rootfs 包，把 tar 转成那种包（而不是解成目录）是下一步，现在 `instance_tree_begin` 报"此宿主上还没有"。
- **离线。** `vmia import ARCHIVE [default]` 从调用者手里的包（tar，未压缩或 zstd、gzip 压缩）装同一个镜像，不联网，不校验摘要（文件是调用者给的）。已经有镜像时拒绝，要换先删掉 `images/default/rootfs`。镜像名今天只能是 `default`：`run IMAGE` 还没有（第 6 节）。测试把 `images/default/rootfs` 做成指向测试 rootfs 的符号链接，或 `import` 一个现做的包，都不联网。
- **取镜像走宿主的网络。** 下载由 vmia 进程自己做，用的是调用者的网络设置，不是 guest 的 `--egress`：读 `HTTPS_PROXY`/`https_proxy`、`NO_PROXY`/`no_proxy`、`SSL_CERT_FILE`、`SSL_CERT_DIR`（这几个变量是业界约定的名字，只在取镜像时读，不进 `RunSpec`）；没有设代理时用系统代理（Windows 的 IE 设置、macOS 的 CFNetwork）。第 8 节第 1 项（桌面应用的代理放在哪）不受影响。
- **持久层。** home 是 `$VMIA_HOME/home`，挂在 `/root`（用户自己给了 `-v …:/root` 时由它代替）；宿主可能在 guest 运行时改它，所以在有 `cache=` 的宿主上它是 `cache=revalidate`。根上其余的改动（`apk add` 装的包、`/etc`、`/var`，也包括 `/tmp`）进 `$VMIA_HOME/packages`，即 `--upper`。两层都在第一次使用时创建，权限 0700。这与 `legacy/` 的 home/packages 划分相同，但不再有 legacy 自己的 whiteouts 目录：删除由 overlay 的上层记录（`core/fs/overlayfs.c`）。
- **程序。** 没有 CMD 时是 `/bin/sh -l`：登录 shell 读 Alpine 的 `/etc/profile`（提示符、`/etc/profile.d`），读调用者的标准输入（`-i`），调用者的标准输入是终端时也用这个终端（`-t`；Linux 宿主上 guest 本来就以调用者的终端为控制终端）。标准输入不是终端（管道、文件）时不分配终端，和 `ssh`、`docker run` 一样：shell 不是交互的，读完命令到 EOF 就结束（宿主原语 `instance_input_terminal`，`core/instance/launch.h`）。显式的 `-t` 照样分配终端；这时宿主的标准输入到了 EOF，终端这边并不知道，交互 shell 会停在光标查询上，这一点还没做（`ssh -tt` 会把 EOF 转成终端上的 EOF 字符）。有 CMD 时直接运行它，不经 shell，与 `run` 相同。
- **程序名按 PATH 找。** `vmia shell apk add tree` 要能用，所以实例的第一个程序像 `execvp` 一样找：不含 `/` 的名字在 guest 环境的 `PATH` 里找（`core/task/sys_exec.h` 的 `kernel_exec_search`），`run` 也因此如此。Linux、Windows（`host/win32/image.c`）和 macOS（`host/darwin/darwin_guest.c`）的第一个程序都用它，`vmia exec` 的进程也是（`kernel_process_enter_outside`）。
- **接受的选项**与 `run` 相同，只是 `--root`、`--upper` 和镜像名不行（它们就是默认环境本身），`-w` 覆盖 `/root`，`-v` 加在 home 之外。`--name` 可以给，快照也拍得了；恢复时要把上面的 `--root`、`--upper`、`-v` 原样给 `vmia restore`，`restore` 还没有"默认环境"的简写。
- **已知的限制。** 同时开两个 `vmia shell` 共用 `packages`，而 `--upper` 的名字缓存是 `trust`（"只有本实例改它"），所以一个实例新建的文件另一个可能要重启后才看见；home 是 `revalidate`，没有这个问题。

### `run` 的选项

写法沿用 macOS 的 `vmia run` 已有的，语义取三处里最完整的。

| 选项 | 含义 | 今天 |
| --- | --- | --- |
| `--name NAME` | 给实例起名，使它能被 `exec`/`snapshot`/`stop` 找到 | Windows `--control NAME`，Linux `ELFRUN_CONTROL`，macOS 控制 socket 路径 |
| `-i`、`-t`、`-d`、`--rm` | 标准输入、终端、后台、结束后删除可写层 | macOS `vmia run` |
| `--tty-size COLSxROWS` | `-t` 给的终端由 vmia 自己造时（wasm 宿主的控制台，39-terminals 第 4 节）它的大小，默认 80x24；终端是调用者自己的时（Linux、macOS、Windows）忽略，大小就是那个终端的 | 新增 |
| `--root DIR[:ro\|:immutable]` | 宿主目录作根 | `ELFRUN_ROOT`、`ELFRUN_ROOT_CACHE`、`--mount /=DIR` |
| `--root-source URL` | 根的包发布在哪里，快照记下它，`vmia restore` 不给 `--root` 时从那里取（11-snapshot.md"根从哪里来"） | |
| `--upper DIR` | 根之上的可写层 | `ELFRUN_ROOT_UPPER`、`--rootfs-upper` |
| `-v HOST:GUEST[:ro\|:rw\|:immutable]` | 挂载宿主目录 | `--mount /GUEST=HOST`、macOS `-v` |
| `-w DIR`、`-e NAME[=VALUE]`、`--env-host` | 工作目录、环境变量 | 见"guest 的环境变量" |
| `--user UID[:GID]`、`--allow-setuid` | guest 的身份 | `ELFRUN_USER`、`ELFRUN_ALLOW_SETUID`、`ELFRUN_FAKEROOT` |
| `--platform linux/amd64\|linux/arm64` | guest 的架构，宿主支持两种时选择 | macOS `--platform` |
| `--cpu BASELINE`、`--insn-policy POLICY` | guest 看到的 CPU | `ELFRUN_CPU`、`ELFRUN_INSN_POLICY`、Windows 同名选项 |
| `--isa aarch64` | x86-64 进程可以经 `/dev/vmia-isa` 在自己的线程上执行 AArch64 代码（60-native-bridge.md）；只有 `vmia run` 收，只有 x86-64 Linux 宿主有（`RunHost.isa_aarch64`），别的宿主拒绝；默认没有这个设备 | 新增 |
| `--egress SETTING`、`--dns RULES` | 网络出口和 DNS（WebAssembly 上还有 `wss://` 的 Wisp 中继，40-wisp.md） | `ELFRUN_EGRESS`、`ELFRUN_DNS`、`VMIA_PROXY` |
| `-p [ADDR:]HOST:GUEST[/tcp\|/udp]` | 发布端口 | `ELFRUN_PUBLISH` |
| `--gui`、`--audio`、`--serial HOST GUEST` | 显示、音频、串口 | macOS `--gui`，Windows `--audio`、`--serial`；`--serial` 三个宿主都有，各宿主的做法见 `runtime/README.md` 的 "Host serial ports" |
| `--sandbox appcontainer\|none` | 宿主沙箱；宿主没有的取值是错误 | Windows `--sandbox` |
| `--record /PATH`、`--record-full`、`--record-tid N` | macOS 和 Linux 的[共享跟踪](tracing.md)，用 `vmia trace waits`、`timeline`、`export` 查询 | 无 |
| `--trace[=CATEGORIES]` | 系统调用跟踪 | `ELFRUN_TRACE`、Windows `--trace` |
| `--debug KEY[=VALUE]` | 调试开关，可重复 | 见第 3 节 |

`restore` 接受其中只属于新宿主环境的那些（`--name`、`--root`、`--upper`、`-v`、`--egress`、`--dns`、`-p`、`--user`、`--trace`、`--record` 及其选项、`--debug`），加上 `--remap /GUEST`（今天的 `ELFRUN_SNAPSHOT_REMAP`）。程序、参数、环境变量和 CPU 都在快照里。根由 `--root DIR` 起的实例，恢复时要再给一次 `--root`：快照记的是根的种类和各层，不是宿主路径。根是按摘要记下的 rootfs 包时可以不给：`restore` 用 `$VMIA_HOME/packs` 里的，或从快照记的 URL 取一次（11-snapshot.md"根从哪里来"）。

`--same-cpu`（今天的 `ELFRUN_SNAPSHOT_SAME_CPU`）是**拍**快照时的许可，属于 `vmia snapshot`：它允许给一个看见宿主 CPU（`--cpu host`）的实例拍一份只能在同样 CPU 上恢复的快照。恢复时没有什么可选的，快照自己带着它的 CPU。

不带 `--cpu` 启动的实例看到的是宿主完整支持的最好的命名基线（`abi/cpu_model.h` 的 `guest_cpu_default_baseline`，多数机器上是 `x86-64-v3-crypto`），所以任何实例都能拍快照并在别的机器上恢复，与有没有 `--name` 无关。`--cpu host` 给 guest 宿主自己的 CPU，这样的实例只有 `vmia snapshot --same-cpu` 能拍。（本文最初写的是"`--name` 隐含 `x86-64-v2`"；默认基线在 main 上先落地了，更一致，按它来。）

### guest 的环境变量

今天三处不同：Linux 把调用者的环境原样给 guest；Windows 给调用者的环境，但 `PATH`、`HOME` 换成 Linux 的值；macOS 的 `vmia run` 只给 `-e` 列出的。

统一为 macOS 的做法：guest 从一份固定的默认值开始（`PATH`、`HOME`、`TERM` 取调用者的、`LANG`），`-e NAME=VALUE` 设置，`-e NAME` 从调用者传入，`--env-host` 传入全部。理由是宿主的环境变量对 Linux 程序大多没有意义（Windows 的 `Path`、macOS 的 `DYLD_*`），而且会泄漏进快照。

umask 也不取调用者的：guest 的第一个进程从 022 开始（`core/fd/files.c` 的 `kernel_files_init`；Linux worker 自己的 umask 是 0，`worker/linux_x86_64.c`，guest 的 umask 由 core 扣），每个宿主都一样。这和原生不同：原生的子进程继承调用者的 umask，umask 为 077 的用户在原生下建的文件是 0600，在 vmia 下是 0644。是否改为继承（`RunSpec` 带上调用者的 umask，快照照旧记 guest 自己的）还没有定，没有实现。`tests/external` 的每个用例原生和 worker 下都以 022 启动（`backends.py` 的 `execute`），所以 U 看不出这个差别。

## 3. 环境变量的去向

`VMIA_HOME` 保留：它决定状态放在哪里，要在解析任何命令之前知道。其余全部删除。

| 今天 | 以后 |
| --- | --- |
| `ELFRUN_ROOT`、`ELFRUN_ROOT_UPPER`、`ELFRUN_ROOT_CACHE`、`ELFRUN_WRITABLE_ROOT` | `--root`、`--upper` |
| `ELFRUN_CPU`、`ELFRUN_INSN_POLICY` | `--cpu`、`--insn-policy` |
| `ELFRUN_EGRESS`、`ELFRUN_DNS`、`ELFRUN_PUBLISH`、`VMIA_PROXY`（`legacy/` 里还有 `VMIA_DNS_PROXY`、`VMIA_DOH_URL`、`VMIA_DOH_CA_FILE`） | `--egress`、`--dns`、`-p` |
| `ELFRUN_USER`、`ELFRUN_ALLOW_SETUID`、`ELFRUN_FAKEROOT` | `--user`、`--allow-setuid` |
| `ELFRUN_CONTROL` | `--name` |
| `ELFRUN_SNAPSHOT_REMAP` | `restore --remap` |
| `ELFRUN_SNAPSHOT_SAME_CPU` | `snapshot --same-cpu` |
| `ELFRUN_TRACE` | `--trace`（`core/trace.c` 只解析给它的文本） |
| `ELFRUN_GDB` | `--debug gdb=PORT`（`40-vdebug.md`） |
| `VMIA_TZ` | `-e TZ=…` |
| `VMIA_SCALE`、`VMIA_GUI_GEOMETRY`、`VMIA_NO_XWAYLAND`、`VMIA_XVFB_SCREEN`、`VMIA_WINE_LEGACY_POPUPS` | `--gui` 的参数：`--gui[=scale=N,geometry=WxH,xwayland=off,…]` |
| `VMIA_GUI_DUMP_PNG`、`VMIA_WL_DEBUG` | `--debug gui-dump-png=FILE`、`--debug wayland` |
| `VMIA_REPO`、`VMIA_ROSETTA_WORKER` | 删除：只为找到或现场构建 `elfrun` 而存在 |
| `ELFRUN_ENGINE` | 删除：只有一个引擎 |
| `ELFRUN_CACHE_DIR`、`ELFRUN_INSTANCE_TMP` | 在 `$VMIA_HOME` 之下，不可配置；测试用 `VMIA_HOME` 隔离 |
| `ELFRUN_WAYLAND_SOCK`、`ELFRUN_VIRGL_SOCK`、`ELFRUN_TRAY_SOCK` | 不再是用户可见的配置：`--gui` 时由 `cli/` 放进 `RunSpec` |
| `ELFRUN_SHADOW_STATS`、`_TRACE`、`_SHARE`、`_BANKS`、`_CHECKED`、`_FAULTS`、`_PERFMAP`，`ELFRUN_SYSCALL_STATS`、`ELFRUN_SECCOMP_TRACE`、`ELFRUN_COMPAT_TRACE`、`ELFRUN_CODE_WRITE_WATCH`、`ELFRUN_TRANSLATION_CACHE_LIMIT`、`ELFRUN_TEST_HOOKS`、`ELFRUN_UNSAFE_NO_SECCOMP` | `--debug shadow-stats`、`--debug translation-cache-limit=N` 等 |

**调试开关的所有权。** 今天每个开关由用它的那个文件自己 `getenv`，没有一处能列出全部。改为：`RunSpec` 带一张 `KEY=VALUE` 的表，读开关的代码向一个注册表声明自己的键、类型和一行说明（`core/util/` 里一个小接口，引擎和宿主的开关在各自的层里注册）。`vmia run --debug help` 打印这张表。未知的键、缺了值或不要值却给了值，是 vmia 看不懂的命令行：说出是哪个开关，以 2 结束（`cli/main.c`、`vmia.wasm` 的 `cli/embed.c`；起初是 125，与宿主不接受一个设置时混在一起，检查 L 的 `debug-unknown`、`debug-missing-value` 和检查 V 的同名两项）。值写错了也是：开关表里每一项的值的写法（`DebugOptionInfo.value`）就是它的格式，`debug_options_set` 在解析时按它查，
各宿主同一份（`core/util/debug_options.h`）。格式是一个或几个以 `|` 分开的选项，每个选项是一串：小写的词、数字、`-`、
`:` 和 `,` 照写；`[...]` 是里面的或者什么都没有（`[N]`：可以不给值，`aot-jit`；`linear[:GIB]`）；大写的名字是一个值，到下一个
`:`、`,` 或结尾（`gui-tap` 的 `X,Y` 是两个十进制数；合并 main 之前 `,` 不是分隔，`gui-tap=10,20` 被当作一个不是数的值拒绝，检查 L 的 `shadow-android-screen` 因此失败）：`PORT` 是 1 到 65535 的十进制数，`BYTES` 是 C 写法的数（十进制、`0x` 十六进制或 `0` 开头的八进制），
`FILE`、`PATH`、`DIR` 是任意文本（值余下的全部），别的名字（`N`、`MIB`、`COUNT`、`GIB`、`SHIFT`……）是十进制数；
数都不带符号、空格和后缀，超过 64 位的拒。同一个键在两张表里时（macOS 的 `engine`：`jit|threaded|threaded-only`
和 `auto|shadow|hv`）两种写法都收。表里所有的开关都是这样查的，没有留给读者查格式的。

格式说不出的，是读它的层查的范围和组合，不对时各层的结果不同，照实列出：`jit-budget`（`vmia.wasm`，0 到 4096，
39-aot.md 10.14）以 2 结束；`window` 的范围（`linear:GIB` 是 4 的倍数、`SHIFT` 是 21 到 40、至多 65536 GiB，
`window_setting_parse`）和 `shadow-banks` 的范围（`COUNT` 2 到 256，`BYTES` 16528 到 64 MiB，shadow 引擎创建时）
以 125 结束，和 worker 不接受的别的设置（`-p`、`--user`）一样，是起 worker 之后才知道的（`shadow-banks` 的原因由引擎
给出，`x86_shadow_init_why`，Linux、macOS 和 Windows x64 的 worker 都把它打在 stderr 上；Windows 的那一处只编过，没跑）；macOS 的 `hv-vcpus`
超出 1 到 16 时被忽略，用默认值（只编过，没跑）。起初只有未知的键和缺值、多值是 2：`gdb=abc`、`gdb=99999999`
要到 shadow 引擎起来时才被拒，以 125 结束；`translation-cache-limit=abc`、`aot=bogus` 不报错，当作默认值；
`window=bogus` 以 125 结束，`shadow-banks=abc` 被忽略；`aot-jit` 不给值反而被拒。检查 E（`tests/cli/test_command.c`
的 `typed` 表，逐项收或拒，含方括号、几个选项和文本）、L（`debug-not-a-port`、`debug-port-too-large`、
`debug-not-bytes`、`debug-window-not-its-format`、`debug-banks-not-its-format`、`debug-banks-out-of-range`）、
V（`debug-not-one-of`：`aot=bogus`）。`check_layout.sh` 的第 7 条规则：`runtime/` 里每一处读环境变量（`getenv`、`secure_getenv`、`_wgetenv`、`GetEnvironmentVariable`）都要在 `tools/environment_known.txt` 里有一行，那里也不能有没有对应调用的行。表里有两类：宿主的事实（`VMIA_HOME`、`HOME`、`TMPDIR`、`LOCALAPPDATA`、代理和证书的变量），可以加，要写理由；macOS 的启动器、显示和 worker 在第 4 步之前读的设置，只删不加。第 4 步的前一半做完后，第二类只剩 `display/` 的四行（`--gui` 到来时删）；今天 `display/` 只剩 `VMIA_SCALE`（等 `--gui=scale=N`），另有 Darwin personality 的一组（见第 8 节）。客户代码（`guest/darwin/`，模拟 iOS 程序加载的库）读的是 guest 自己的环境，不是 vmia 的设置，也列在表里，单独一节。

`RunSpec` 怎样到达 worker：Linux 上 launcher、broker 和第一个 worker 是同一个进程 fork 出来的，直接在内存里；另两个宿主的 worker 是另一个宿主进程，交给它的是同一种记录，**启动记录**（`core/instance/worker_start.h` 的 `WorkerStart`：`argv`、`env`、`--debug`、`-p`、`-w`、`--user`、`--trace`、`--cpu`、`--insn-policy`、`--egress`、`--dns`、`--remap`、`--allow-setuid`、是否恢复、是否报告已运行），编码和解码只在 core 里有一份（`worker_start_encode`、`worker_start_decode`，实例共有的设置由 `worker_start_of_instance` 从 `RunSpec` 取）。宿主只管送字节：macOS 写成文件作为 worker 的描述符 7，Windows 放在只读 section 里句柄和挂载路径之后（`host/win32/worker_options.c`；`WindowsWorkerOptions` 只剩宿主的东西：句柄、挂载、broker 的管道名、沙箱、快照序号）。fork 和 `execve` 出来的进程从实例继承，不重新解析。

## 4. 所有权

```
cli/            命令行：解析、帮助、子命令分派、镜像和实例的目录（$VMIA_HOME）
  ↓ RunSpec / 控制请求
host/<os>/      instance_start(RunSpec)、instance_connect(NAME)：broker、worker 的启动，控制通道的传输
  ↓
core/instance/  控制通道的帧和命令；实例的共享状态
worker/         组装一个 guest 进程；不解析命令行
```

- `cli/` 今天只在 macOS 构建，而且依赖 Cocoa（`display/`）。把它分成与宿主无关的部分（解析、`RunSpec`、镜像目录、实例目录）和 `--gui` 需要的显示部分；后者仍然只在有显示实现的宿主上链接。
- `worker/*.c` 不再有 `main` 解析参数的部分。每个宿主的 `main` 在 `cli/vmia.c`，它在"我是被启动成 worker 的"这一种情况下（Windows 的 section 句柄、macOS 的 bundle 内可执行文件）直接进入 worker。
- **宿主不持有命令行的规则。** 每个宿主只陈述一张能力表（`RunHost`，`core/instance/launch.h` 的 `instance_host`）：guest 平台、`--sandbox` 的取值（第一个是默认）、有没有空根、收不收 rootfs 包、`cache=`、`-p`、`-d`、显示、音频、串口。由它推出的一切在 `core/instance/run_spec.c`，对所有宿主是同一份：`run_spec_check`（哪个设置这个宿主不接受，报错的措辞也只有一处）、`run_spec_trace`、`run_spec_sandbox`、`run_spec_empty_root`、`run_spec_remap`、`run_spec_environment`。`cli/main.c` 在调用 `instance_run` 之前做检查并设置调试开关，所以宿主拿到的 `RunSpec` 已经是它能启动的。宿主自己还要报的只有它才知道的事：路径在不在、基线是不是它这个架构的、文件读不读得了。DNS 规则文件"至多 1 MiB、是文本"的规定在 `core/net/dns.h`（`kernel_dns_rules_file_wrong`），读文件是宿主的。
- `cli/runtime_locate.c` 删除：没有第二个程序要找。macOS 上 Rosetta 的 x86-64 worker 是同一个通用二进制的另一个切片（`build_rosetta_macos.sh` 今天已经这样做 launcher）。
- 构建期内嵌（今天的 `--embed`、单文件 Alpine 的尾部载荷、Windows 的 PE 节）统一由 `vmia compile` 产生，运行时只有一处读它（`core/fs/imagefs.h` 的镜像，加一个"载荷在自身文件里的什么位置"的宿主原语）。

## 5. 有名字的实例和控制通道

实例今天在三个宿主上都已经有一个不运行 guest 代码的进程（Linux 的 broker、Windows 的 launcher、macOS 的 supervisor）。缺的是从外面按名字找到它的统一入口：Linux 只有一个只接受快照命令的 FIFO，而且由 worker 自己的线程应答，所以只对单进程成立。

- **名字到端点。** `--name NAME` 让 broker 在 `$VMIA_HOME/run/` 下登记：Linux 和 macOS 是一个 Unix socket（权限 0600），Windows 是命名管道加一个记录文件。`vmia ps` 列这个目录并探测端点是否还活着。不带 `--name` 的实例不登记，进程数和行为与今天相同。
- **协议在 core。** 帧格式沿用 Windows 控制通道已有的（一字节种类、四字节长度；`host/win32/control.h`），搬到 `core/instance/control.{h,c}`，与 broker 的成员通道（`core/instance/broker.h`）分开：成员通道只有实例内部的进程能用，控制通道是实例对外的。
- **命令。** `exec`（带参数、环境、工作目录和三个标准流）、`snapshot`、`snapshot-exit`（保留今天"发布确认之后才退出"的两段式）、`stop`、`signal`、设备的 attach/detach/select。
- **由 broker 应答。** 快照的协调本来就计划移进 broker（[13-broker.md](13-broker.md) 第 11 节第一行），这里是它的前提：broker 收到 `snapshot`，经成员通道让各 worker 冻结并交出状态。单进程实例今天的路径是它的特例。
- **`exec` 在 Linux 和 Windows 上是新能力。** 实例里多一个进程，它在 guest 里没有父进程（ppid 0），自成一个会话（`nsenter` 带进来的进程就是这样被看到的）。macOS 的 `run --instance` 已经是这个语义。设计见 5.1。

### 5.1 `vmia exec`

```
vmia exec [-i] [-w DIR] [-e NAME[=VALUE]]... [--env-host] [--user UID[:GID]] NAME PROGRAM [ARG...]
```

**协议**（`core/instance/control.h`，与宿主无关）。客户端发 `exec` 这一行，然后一个 `CONTROL_REQUEST` 帧：参数、环境、可选的工作目录和用户（`ControlExec`，`kernel_control_exec_encode`；上限 `CONTROL_REQUEST_BYTES`、`CONTROL_EXEC_STRINGS`，解码对每个字节都做检查）。三个标准流不在帧里：它们是宿主的句柄，随帧由传输带过去（Linux 是帧头上的 `SCM_RIGHTS`；Windows 是 `exec` 这一行之后、帧之前的三个句柄值，各八字节，是它们在客户端进程里的值，由读这一行的启动器从客户端复制进 worker，见下表）。答复只有两种：没有进程起来时是 `CONTROL_FAILED`（为什么，文本）；起来了就什么都不答，直到它结束时一个 `CONTROL_EXITED`：四字节，Linux 的 wait status。客户端用 `kernel_control_exec_wait` 等，用 `kernel_control_shell_status` 换成 shell 的 `$?`（`exit 7` 是 7，被 SIGKILL 是 137）。实例先于进程结束时客户端读到连接关闭，报"the instance ended before the process did"并以 125 返回。进程随实例一起结束时（`vmia stop`，或 pid 1 结束后 broker 结束其余成员）也是这样：pid 1 的结束先于其余成员的结束记进进程表，回报的一方见到它（`kernel_instance_ending`）就不发 `CONTROL_EXITED`，只关连接，所以客户端总是得到 125，不取决于宿主拆实例时成员和回报方谁先走。起初没有这一步，Linux 上负载高时客户端偶尔得到 137（被 SIGKILL，check L 的 `exec-named`）。Linux 的 zygote 用了它；Windows（`host/win32/control.c`）和 macOS（`host/darwin/launch.c`）的回报方拿不到 core 的实例，还没有用，它们仍按各自拆实例的先后。

**语义归 core。** 新进程的 pid 由 `kernel_process_reserve_outside` 在实例的进程表里预留：父 pid 0、退出信号 SIGCHLD（没有人收）、自己的会话和进程组，不在任何人的子进程里，所以实例里谁也等不到它，它结束时只有 exec 的客户端知道。程序像 `execvp` 一样在 guest 的 `PATH` 里找（`kernel_exec_search`），在 guest 的文件系统里打开，与 `execve` 同一条路。两个宿主共用的两步都在 `core/task/sys_process.c`：收请求的一方用 `kernel_process_admit_outside`（解码、检查 `--user`、预留 pid，失败时给客户端的原因），新 worker 用 `kernel_process_enter_outside`（身份、工作目录、打开程序；失败时给出 "-w DIR" 或 "cannot run PROGRAM"，宿主在后面接上 errno 的说明，打印在客户端的标准错误上，以 125 结束）。

**环境是调用者的，不是实例的。** 默认四个变量加 `-e`、`--env-host`，与 `vmia run` 完全一样（`run_spec_environment`），由宿主的 `instance_exec` 组装（Windows 的环境是 UTF-16，所以不在 `cli/`）。不取实例的环境（实例的第一个进程的环境在 guest 里会变），给一个可预期的环境更好。`-w` 缺省是 `/`，`--user` 缺省是实例启动时的身份（`kernel_cred_initial`）。

**标准流。** 不带 `-i` 时标准输入是 `/dev/null`，带 `-i` 是调用者的；标准输出和标准错误总是调用者的。三个句柄在新进程里是普通的宿主文件（`host_file_open`），与 `vmia run` 的第一个进程相同。`-t`（给新进程一个终端）还没有：它需要一个 pty 由客户端转发，报"not available yet"。

**每个宿主的原语。** 协议、预留 pid、打开程序都在 core；宿主只负责"在实例里 fork 出一个能跑 guest 的进程，并在它结束时把 wait status 交回客户端"：

| 宿主 | 新进程从哪里来 | 状态 |
| --- | --- | --- |
| Linux | 第一个进程的控制线程预留 pid，请 zygote（`host/linux/zygote.c`，`linux_zygote_spawn`）fork；zygote 留着客户端的连接，它的回收者看到这个子进程结束时写 `CONTROL_EXITED`（`LinuxProcessHost.ended`）。所以 guest 被 SIGKILL 也有答复，第一个进程不用等它。 | 已实现，`tests/linux` 的 `exec-named` |
| Linux，guest 窗口（`--debug window`） | 多个 guest 进程在一个宿主进程里，没有 zygote | 报"not available in a guest window" |
| Windows | 启动器（实例的 broker）读出 `exec` 这一行和三个句柄值，用 `GetNamedPipeClientProcessId` 认出客户端进程，把三个句柄从客户端 `DuplicateHandle` 进第一个 worker，连同连接一起交过去，与快照、设备命令同一条路（`host/win32/control.c`）。第一个 worker 的控制线程（`windows_control_exec`）预留 pid，像 vfork 子进程的 `execve` 起干净 worker（`start_exec`）那样起一个新 worker：同一个 fork 快照格式，带 worker 的设置和实例（`PART_PROCESS` 等），把请求（`PART_REQUEST`）放在 exec 记录的位置，三个句柄是新进程的标准句柄（`windows_snapshot_streams`，`STARTF_USESTDHANDLES`），所以它的 0、1、2 由 `windows_files_install_standard` 装上，它自己的错误信息也写到客户端的标准错误（`host/win32/shadow_x86_64.c` 的 `spawn_outside`、`start_outside`）。新进程是第一个 worker 起的，所以在实例的 job 里，`stop` 结束它，broker 报告它的结束。第一个 worker 留着新进程的句柄和连接的副本，一条线程等它结束，从退出码得出 wait status（`windows_wait_status`，与 broker 报给进程表的是同一个换算）写 `CONTROL_EXITED`：不管是 guest 自己退出、被信号结束还是被 `TerminateProcess`，都有答复。`stop` 先结束第一个 worker 再结束 job 里其余的进程，所以 exec 的客户端得到的是"实例先结束了"（125），不是 137。 | 已实现，wine 下 `tools/wine_smoke.sh` 的 exec-named（`tests/linux/exec.c`），带和不带 `--debug window` 都过；真 Windows 上没有运行过 |
| macOS | `vmia run` 进程的控制线程收下请求和三个标准流，写一条新的启动记录（`launch.c` 的 `exec_command`、`member_record`），经 supervisor 的 `START` 起一个成员，一条线程等它结束后写 `CONTROL_EXITED`（第 7 节"进度"第 4 步） | 只编译过 |
| Windows ARM64 | 与 x64 是同一个 worker（`host/win32/guest.c`，06-hosts.md 6.5），走同一条路：第一个 worker 预留 pid、起干净 worker（`spawn_outside`）。低地址窗口下 fork 拒绝，exec 起的新 worker 不受此限 | 只链接过（检查 D），没有运行过 |
| 单进程宿主（iOS、wasm） | 实例自己的调度器里多一个任务 | 还没有 |

**标准流只属于这条命令。** 第一个进程的控制线程办命令时，手里有客户端的连接和三个标准流，都是宿主描述符；guest 的 fork 是宿主的 fork，那一刻别的线程 fork 出的子进程会连它们一起继承，而且 worker 的 fork 不经过 exec，close-on-exec 管不到。子进程活多久，调用者的管道就多久读不到结尾（安卓的 init 起服务时就会这样）。所以这些描述符登记在 `PosixControlCommand` 里（`host/posix/control.h`）：在一把锁下收进来、在同一把锁下关掉，fork 前后也拿这把锁，子进程关掉登记着的全部描述符。check L 的 `exec-fork`：第一个进程不停 fork 出长寿的子进程，同时跑 40 次 `vmia exec`，每次的输出管道都要读到结尾。macOS 用同一个结构，只编译过。

**为什么不是 broker 来 fork。** Linux 上 worker 的状态（挂载表、引擎、翻译缓存的映射）靠 fork 继承，broker 没有这些；zygote 本来就是为 `vfork`+`execve` 从第一个进程的状态里 fork 新成员的，exec 只是它的第二种请求，不需要新的进程角色。

**Windows 上为什么也不是启动器起 worker。** 启动器有 `RunSpec` 和 job，但新 worker 需要的是实例此刻的状态：进程表的 section、broker 的管道名、挂载的来源、出口和 DNS 设置、CPU 基线与指令策略、调试开关、时钟偏移。这些第一个 worker 已经为每个 fork 子进程写进快照（`snapshot_worker`），vfork 子进程的 `execve` 也用同一份起干净 worker；启动器要起就得把它们重新拼一遍，`--root` 的包和 `-v` 的句柄还得再给一份。让第一个 worker 来起，复用的是已有的 `start_exec` 路径，新进程自动进 job，句柄的继承也是已有的机制；启动器只多做传输该做的一件事：把客户端的句柄复制过来（AppContainer 里的 worker 打不开客户端进程）。答复也就落在起进程的那一方，与 Linux 上 zygote 答复同理。

### 5.2 `vmia run -d`

`-d` 的意思和 Docker 的相同：命令在实例跑起来之后就返回，实例不再属于调用者的终端。三个宿主做法相同，只是"另起一个进程"的原语不同；共同的规则在 `core/instance/launch.h` 的 `instance_run` 注释里。

- **名字和日志由命令行定。** 不跟调用者的实例只能凭名字找到，所以 `-d` 没有 `--name` 时 `cli/main.c` 起一个：`vmia-` 加 12 个十六进制数字（`host_random_bytes`，`core/host_sync.h`：宿主的随机数，`getrandom`、`arc4random_buf`、`BCryptGenRandom`）。guest 的标准输入是空的（`/dev/null`、`NUL`），标准输出和错误，连同 vmia 自己的诊断，写进 `$VMIA_HOME/logs/NAME.log`（`RunSpec.log`，每次运行截断重写）。还没有 `vmia logs`：日志就是这个文件。
- **什么时候算"跑起来"。** 第一个进程的程序已经找到、装好、马上要执行（恢复时是快照已经装好、马上要继续），并且实例的名字已经在应答。这时调用者打印名字、以 0 退出，`vmia ps`、`exec`、`stop`、`snapshot` 立刻可用。cloudfs 的存储连不上时会一直等，`-d` 也就不返回。在这之前失败（程序不存在、根打不开、名字被占用）是命令本身的失败：日志里的内容转到调用者的标准错误，退出码是实例的（通常 125），与不带 `-d` 时看到的一样。
- **"跑起来"由离程序最近的那一方说。** 调用者和实例之间是一个管道，实例在上面写一个字节；在它写之前所有持有写端的进程都结束了，调用者读到 EOF，就是失败。Linux：`instance_run` 一开始 `fork`（`host/posix/detach.c` 的 `posix_detach`），子进程 `setsid`、换掉标准流后照常启动实例，worker 在 `linux_program_install` 之后（恢复时在 `start_control` 之后）调 `posix_detach_ready`；zygote 是在这之前 fork 的，也持有写端，但它随实例结束，不影响失败时的 EOF。macOS：同样的 `posix_detach`，但程序是 sandbox 里的 worker 装的，所以写端经 supervisor 交给第一个 worker（请求的 `options` 位 `OPTION_READY`，描述符排在最后，worker 里是 `WORKER_READY_FD`，启动记录里的 `ready` 告诉它有这个描述符），worker 在找到程序、装好之后（`worker_start_ready`；恢复时在 `fixed_native_restore` 装好快照之后）写。Windows 没有 fork：调用者以 `vmia.exe --detached READY NAME 原来的命令行` 起自己的一个副本（`host/win32/launcher.c` 的 `start_detached`），`DETACHED_PROCESS`、新的进程组、尽量脱离调用者的 job，标准句柄是 `NUL` 和日志，只继承这三个句柄；副本照常解析命令行（名字用 `instance_detached_name` 交回，不再另起），把写端复制进第一个 worker 的选项（`WindowsWorkerOptions.ready`），worker 在进入 guest 之前写（`windows_worker_ready`）。
- **测试。** `tests/linux/run.sh` 的 `detached`；wine 下 `tools/wine_smoke.sh` 的 detached；macOS 只编译过。

### 5.3 从别处的 URL 恢复：先问

`vmia restore` 的快照可以是 URL（`https://`、`http://`、`tcp://`，`core/snapshot/http_source.c`、
`postcopy.c`）。恢复出的程序以调用者的账号和权限运行，Linux worker 没有沙箱，所以别人给的快照等于别人给的
程序。规则（`cli/command.c` 的 `vmia_restore_remote_host`，`cli/main.c` 的 `restore_trusted`，每个宿主相同）：

- 快照是 URL、主机不是本机回环（`localhost`、`127.0.0.0/8`、`[::1]`）时，先在 stderr 写出主机名和
  "this runs a program from a snapshot with your account's permissions; only restore snapshots you made or
  trust"，标准输入是终端（`instance_input_terminal`）时问 `Restore it? [y/N]`，只有 `y`/`yes` 继续；
- 标准输入不是终端时拒绝，状态 125，除非给了 `--yes`；`--yes` 不问；
- 本地文件和回环地址照旧，不问。

主机名取自 URL 的 authority：去掉 `user@` 和端口，小写；`http://127.0.0.1.evil.example/` 不算回环。
一行安装脚本的 `--restore URL`（`install.sh`、`install.ps1`，`51-release.md` 第 3.1 节）在下载任何东西之前
按同样的规则问（它只收 https），问过以后以 `vmia restore --yes` 运行，不问第二次。验证：`tests/cli` 的
`test_restore_trust`，以及本机手工在伪终端里答 n 和 y、无终端时被拒；Windows 和 macOS 只编译过。

### 5.4 `vmia wait`：实例为什么结束

退出码说不清原因：会话被接管和根本没启动都是 125。上层要按原因决定怎么办，但不该去猜日志。`vmia wait NAME` 连着控制通道，实例结束时得到一行
`STATUS REASON [MESSAGE]`：

| REASON | 意思 |
| --- | --- |
| `exited` | 第一个进程自己退出 |
| `killed` | 第一个进程被信号结束 |
| `stopped` | 有人用了 `vmia stop` |
| `not-started` | 按给的参数启动不了，例如卷打不开、快照和会话不匹配 |
| `taken-over` | 它的某个 cloudfs 会话被别的实例打开了 |
| `unsaved` | 结束了，但有些改动只在这台机器上 |

`STATUS` 与实例自己的退出状态相同（信号是 128 加信号的编号）。前两列是协议，不会改；`MESSAGE` 是给人看的。得到这一行时 `vmia wait` 返回 0；
没有这个实例返回 1；实例没说原因就没了（例如 broker 被 `kill -9`）返回 125。

- **很早就应答。** Linux 上名字在打开 cloudfs 卷之前就占好，那时 broker 还没有：一个临时的线程先应答 `wait`、`stop`、`volume`，卷打开后连同
  已经连上的客户端一起交给 broker（`host/linux/instance_control.{h,c}`）。其他命令答复“还没有启动”。
- **很快就失败的赶不上。** 实例在客户端连上之前就结束的话，没有人可以告诉：`vmia wait` 说没有这个实例，原因只在标准错误里。会话被接管只可能发生在取得会话之后，
  所以一直连着的上层不会错过它。
- **broker 开始之后的启动失败**（例如程序不存在）算第一个进程退出，即 `125 exited`。
- **原因只在一处说。** broker 在 `end_instance`；在它之前是 worker 的 `end_start`，所有启动失败都走那里。格式在 `core/instance/control.h`（`ControlEnd`）。
- 目前只有 Linux，而且不包括 broker 在进程内的实例（`--debug window`）。macOS 和 Windows 会答复不认识这个命令。

## 6. 镜像和状态目录

`$VMIA_HOME` 默认是 `~/.vmia`（macOS、Linux）和 `%LOCALAPPDATA%\VMIA`（Windows）。Linux 今天的 `$XDG_DATA_HOME/vmia` 改为同一个默认值，三个宿主的文档只需写一处。

```
$VMIA_HOME/
  images/NAME/        镜像
  containers/NAME/    一次 run 的可写层和元数据
  run/NAME            运行中实例的控制端点
  cache/              翻译缓存（30-persistent-translations.md）
  home/, packages/    默认环境（vmia shell）的持久层：/root，和根之上的可写层
  images/default/rootfs   默认环境的镜像（第 2.1 节）
  cache/downloads/    取默认镜像时的下载，解开后删除
```

镜像管理（`pull`、`import`、`commit`）今天只有 macOS 有，镜像是目录。本设计只统一命令行：Linux 和 Windows 第一步只认内嵌镜像、`--root DIR` 和 `import` 进来的包（`ELFROOT3`，`core/fs/imagefs.h`）。镜像仓库和按需拉取放到对象存储那一项里一起设计，届时镜像的存储形态会变，现在不把 macOS 的目录式镜像搬到另外两个宿主上。

## 7. 实施步骤

每一步结束时 `check_build.sh --all-quick` 通过，仓库里没有两套并存的入口。

1. **`RunSpec` 和解析器**（`cli/`，与宿主无关的部分），带单元测试：每个选项、每种错误。调试开关的注册表。此时还没有调用者。**已完成。**
2. **Linux。** `worker/linux_x86_64.c` 的 `main` 和它读的全部环境变量换成 `RunSpec`；产物改名 `vmia`；`tools/build_linux.sh`、`check_build.sh`、`tests/linux`、`tests/perf`、`tests/apps`、`tests/external`、`tests/net`、`tests/migrate`、CI 一起改。控制通道搬进 core，由 broker 应答，替换 FIFO。`vmia exec`。在本机完整验证。分两次提交，见下面的"进度"。
3. **Windows。** `host/win32/launcher.c` 的解析换成 `cli/` 的；`--control` 变成 `--name`；控制通道用 core 的；产物改名 `vmia.exe`。wine 下验证（检查 S、N、M）。**已完成**，见下面的"进度"。
4. **macOS**（已完成，见下面的进度）。`host/darwin/launcher.c` 并入 `cli/`，删除 `runtime_locate.c`；`cli/instances.c` 的实例目录成为三个宿主共用的那一份。这一步也收掉窗口开关在 macOS 上的桥：worker 的 `window_from_environment`（`worker/darwin_aarch64.c`，把启动器传来的 `ELFRUN_WINDOW*` 拼成 `--debug window` 的文本）换成 `window_setting_from_debug`，`host/darwin/process.c` 不再转发这些变量（22-single-process.md 第 16 节开头）；解析本身已经是各宿主共用的 `core/instance/window_setting.h`。**在这台机器上只能编译**（检查 B、G），需要在 Mac 上运行 `tests/elf-runtime` 和 `tests/gui`。
5. **从 `legacy/` 迁能力**：`shell` 的默认环境和持久层、`compile`、S3 的 `SnapshotSource`、macOS 应用的打包。每迁完一项删掉 `legacy/` 里对应的部分，最后删掉 `legacy/` 和 `tests/legacy/`。
6. **`compile --snapshot`。**

第 2 步最大：仓库里（不算 `legacy/` 和 `archive/`）约 110 个文件提到 `elfrun`，其中 37 个是测试脚本；105 个文件提到 `ELFRUN_*`。它是机械的，但必须和入口的改动在同一步里，否则测试在中间状态下不能运行。

### 进度

**第 2 步的前一半已完成**（`check_build.sh` 的 E、L、R 通过；A、B、G、W、X 的失败在改动之前就有，与本步无关）：

- Linux 的产物是 `vmia`（`cli/main.c` 解析，`worker/linux_x86_64.c` 实现 `core/instance/launch.h` 的 `instance_run(const RunSpec *)`）。worker 不再从环境变量读任何设置（只在 `VMIA_HOME` 没有设时用 `HOME` 求默认的状态目录）；`run`、`restore`、`snapshot`、`stop`、`ps`、`device` 可用，`-v` 在 Linux 上是新实现的。`rm`、镜像、`-d`、`--gui` 报"此宿主上还没有"并以 125 退出。`exec`（5.1）、`shell`（2.1）和 `-d`（5.2）后来实现了。
- 控制通道的协议在 `core/instance/control.{h,c}`（单元测试 `tests/core/test_control.c`），Linux 和 macOS 的传输在 `host/posix/control.{h,c}`：`$VMIA_HOME/run/NAME` 下的 Unix socket。快照经通道流回客户端，由客户端写 `FILE.partial`、`fsync`、改名发布，实例从不替客户端打开宿主路径。FIFO 和 `ELFRUN_CONTROL` 已删除。
- **名字和端点归 broker。** 实例在有任何进程之前先占名字，broker 持有监听 socket，在自己的 `poll` 循环里收客户端的命令行（从不等某个客户端：不说话的客户端只占一个位置），实例结束时删掉 socket。`stop` 不管 guest 在做什么都要结束实例：broker 把它交给第一个进程，由它先存下共享的翻译（30-persistent-translations.md 第 4.1 节）再像 SIGKILL 那样结束 pid 1；交不过去，或 10 秒后 pid 1 还在，broker 自己杀。其余命令（快照、设备）连同连接一起经一对 socket 交给实例的第一个进程（`posix_control_hand`/`posix_control_take`，协议上是 `kernel_control_serve_command`）：今天只有它能冻结 guest。`vmia ps` 列出 `$VMIA_HOME/run` 里有应答的名字，并清掉死实例留下的 socket。
- 调试开关在各自的层里登记（`x86_shadow_debug_options`、`linux_shadow_debug_options`、`linux_interp_debug_options`（`interp`、`interp-stats`，37 第 9 节）、`linux_syscall_filter_debug_options`、`host_file_debug_options`、worker 的 `test-hooks`），`vmia run --debug help` 列出全部。
- 测试、性能和应用脚本、CI 全部改用新命令行；测试自己的变量改名为 `VMIA_TEST_ROOTFS`、`SMOKE_TEST_HOOKS`、`LINUX_TEST_NO_SHARE`。guest 的主机名从 `elfrun` 改为 `vmia`。

**第 2 步的后一半还没做：**

- 快照仍由第一个进程自己拍，所以仍只对单进程实例成立。多进程快照是 broker 经成员通道让各 worker 冻结并交出状态（[13-broker.md](13-broker.md) 第 11 节），端点已经在 broker，客户端和协议不用再变。
- `vmia rm`。`-d` 后来在三个宿主上实现了（5.2）。`vmia exec` 在 Linux 上已实现（5.1）：第一个进程收下请求，由 zygote fork，标准流经控制通道用 `SCM_RIGHTS` 传进去；Windows 后来也实现了（第 3 步）；`-t` 还没有。
- `core/` 不再读环境：`core/trace.c` 的 `ELFRUN_TRACE` 回退已删除，`linux_trace_parse` 只解析给它的文本。读环境的地方都列在 `tools/environment_known.txt`，`check_layout.sh` 检查（第 3 节）；macOS 的那些行在第 4 步删掉。
- macOS 的 worker 不再从环境读调试开关：起初由启动器把 `ELFRUN_SHADOW_*`、`ELFRUN_GDB`、`ELFRUN_WINDOW*` 换成 worker 命令行上的 `--debug=`，第 4 步之后经启动记录（`WorkerStart`，第 3 节）。原来做这件事的 `worker/unmigrated_debug.h` 已删除。
- 其余设计文档里凡是写 Linux、Windows worker 的 `ELFRUN_*` 变量和旧选项的地方，按第 3 节的表读；各篇在下次改到它们时更新。

**第 5 步的第一项（`shell` 的默认环境和持久层）在 Linux 上已完成**（设计见第 2.1 节）：

- `vmia shell` 和单独的 `vmia` 在 Linux 上可用：`cli/environment.c`（与宿主无关，`tests/cli` 测它）把它改写成一条 `run`，`cli/install.c` 准备 `$VMIA_HOME` 里的文件，宿主只提供 `core/instance/launch.h` 的四个原语（`host/posix/state_dir.c`、`host/win32/state_dir.c`）。`vmia import ARCHIVE [default]` 从文件装默认镜像。
- 第一个程序和 `vmia exec` 的进程按 `PATH` 找（`kernel_exec_search`），三个宿主都是；macOS 的只编译过。
- **验证情况。** 本机运行过：`tests/linux/run.sh` 的 `shell-*`（命令、home 和 `/usr` 下的文件跨两次运行保留、镜像本身不变、登录 shell、`import`），手工在伪终端里开交互的登录 shell，以及第一次使用时真的从 Alpine 的 CDN 取镜像、校验、解开、运行。**只编译过**：Windows（检查 C）的 `host/win32/state_dir.c`；Windows 上 `vmia shell` 要手工放镜像，没有运行过。macOS 的 `vmia` 在第 4 步接上了 `cli/main.c`，但 `vmia shell` 要 `--upper`，macOS 还没有，所以报“此宿主上还没有”。
- legacy 里对应的部分（`legacy/linux/launcher.c` 的 shell、`legacy/linux/state.c` 的 home/packages/whiteouts）还没有删：单文件可执行文件的内嵌 Alpine 要等 `vmia compile`（第 5 步的第二项）迁过来，在那之前 `README.md` 里的单文件 `vmia` 仍是 legacy 的。

**第 4 步（macOS）**：main 上曾另做过一种（supervisor 起单独的 worker 程序，经 `WorkerSpec` 交设置）。两边合并时取了下面"第 4 步（macOS）已完成"的做法：`vmia` 本身就是 worker，设置经 core 的启动记录（`WorkerStart`）；控制通道的 POSIX 传输（`host/posix/control.c`）、`darwin_guest_serve_control` 和快照两边本来就相同。

**第 3 步（Windows）已完成，与设计不同或设计没有写到的地方：**

- 产物是 `vmia.exe`、`vmia-arm64.exe`、`vmia-engine-test.exe`。`wmain` 把命令行和 `VMIA_HOME` 转成 UTF-8 后进入 `cli/main.c` 的同一个 `main`；`host/win32/launcher.c` 实现 `core/instance/launch.h`。启动器只读 `VMIA_HOME` 一个变量，worker 的 Windows 环境是空的。内部角色是 `--worker`、`--fork`、`--probe`、`--check-isolation FILE`，不在帮助里。
- **程序永远是 guest 路径。** 旧命令行的"宿主 ELF 加 `--interp`、`--exec`、`--argv0` 逐个批准"没有了：worker 用 `kernel_exec_open` 在 guest 的文件系统里打开程序和解释器，`execve` 同理。要运行宿主上的一个 ELF，把它所在的目录用 `-v` 挂进去。
- **根。** 见下面"根的种类"：Windows 收全部三种根和两种根上的 `--upper`。其他镜像名报"this vmia carries no images yet"（125），内嵌镜像等第 5 步。`-v HOST:GUEST[:ro|immutable]` 至多八个。恢复快照时根用同一个选项给出（`vmia restore --root PACK FILE`）。
- **名字。** `--name NAME` 是记录文件 `STATE_DIR\run\NAME`（内容是启动器的 pid；启动器持有它并且不许别人写，所以它就是占名的锁，关闭即删除）加命名管道 `\\.\pipe\vmia-<状态目录全路径的散列>-NAME`（只有本用户能连）。`ps` 列记录并探测管道。占名不靠"第一个管道实例"标志，wine 不执行它。
- **名字和端点归启动器**（它是实例的 broker），与 Linux 相同，与第 5 节一致（`host/win32/control.{h,c}`）。启动器在实例有进程之前占名；每个客户端一条线程（至多 8 个同时，不说话的客户端只占一个位置），读出命令行。`stop` 由启动器自己执行：先答复，再 `TerminateJobObject` 结束实例的全部进程，`vmia run` 以 137 返回，不管 guest 在做什么。其余命令（快照、设备）要冻结 guest 或用到实例的设备，只有第一个 worker 能做：启动器把这条连接的句柄复制进 worker（`DuplicateHandle`，相当于 Linux 的 `SCM_RIGHTS`），连同命令行经一条 worker 启动时继承的匿名管道交过去，worker 用 `kernel_control_serve_command` 直接答复客户端。worker 的 `ControlHost.stop` 是空的。在 wine 下验证过：把 worker 用 SIGSTOP 冻住、同时挂着一个快照请求，`stop` 仍然结束实例，那个快照请求得到"实例没有答复就走了"。整会话快照（多进程）保留原有实现，经同一条通道；成员抓取失败的原因现在回给请求快照的客户端（原来只打在 guest 的标准错误上，客户端看到的是"cannot capture session guest N"）。
- **`vmia device`**（第 8 节第 2 项就此确定）：`vmia device list` 列宿主的设备（Windows 上是音频端点；Linux 上还没有可列的），`vmia device NAME WORDS...` 把词用空格连成一条命令经控制通道交给实例：`camera-attach|detach`、`audio-attach|detach`、`audio-select output|input ID`。命令的含义归实例里拥有那个设备的层，命令行不认识它们。
- 调试开关：引擎的 `shadow-banks`、`shadow-faults`、`shadow-unchecked`，`host/win32/memory.c` 的 `no-placeholders`，worker 的 `shadow-stats`、`shadow-trace`、`shadow-no-share`。fork 出来的进程经 `ForkProcess` 继承，不重新解析。
- 在 Windows 上报错的：`--gui`、`--root` 的 `cache=` 模式、不是本机架构的 `--platform`；`rm` 与 Linux 相同，还没有；`shell` 编译了但没有运行过，镜像要手工放（2.1）。`exec` 已实现（5.1 的表）：第一个 worker 预留 pid、像 `start_exec` 那样起新 worker 并在它结束时答复，启动器把客户端的三个标准句柄复制进第一个 worker；wine 下验证过（`tools/wine_smoke.sh` 的 exec-named），真 Windows 上没有运行过，控制台句柄作为标准流复制进 AppContainer 里的 worker 这一点也只在 wine 的管道上走过。这些现在由能力表和 `run_spec_check` 决定（第 4 节），不在启动器里。
- **两个宿主今天仍然不同、而且该不同的**（能力表里写明的）：Linux 没有音频，沙箱只有 `none`；Windows 没有 `cache=`（`-p` 在 Linux、Windows x64 和 macOS 上都走 core 的 loopback 表：x64 wine 下验证过，macOS 只编译过，见 10-network.md "Published ports"；Windows ARM64 没有），默认沙箱是 `appcontainer`。原来**不该不同**的根已经收拢（下面"根的种类"）。启动通道已经收拢：两个宿主送的是同一种启动记录（第 3 节末）。
- **根的种类**是 `RunSpec` 的概念（`RunRootKind`），对每个宿主相同：`RUN_ROOT_DIRECTORY`（`--root DIR`）、`RUN_ROOT_PACK`（`--root FILE`，rootfs 包，`core/fs/imagefs.h`）、空根（镜像名 `scratch`，和不给 `--root` 的恢复）。`--root` 给的是哪一种，由 `cli/main.c` 在检查之前看路径上是什么来定（`instance_path_kind`，跟随符号链接；不在的路径留给宿主打开时报）。规则只有 `run_spec_check` 一份：包从不被写，所以 `:immutable` 和 `cache=` 不能给包；`--upper` 只配目录根或包根；能力表的 `empty_root`、`pack_root` 说宿主有没有。根怎样组装也只有一份，`core/fs/root.h`（`kernel_root_mount`）：宿主只打开（目录成 `hostfs` 层、`:immutable` 再包 `indexfs`；包映射进来并给出宿主句柄；`--upper` 的目录成一层），core 决定挂什么——目录照原样（`:ro` 只读），有 `--upper` 时上层叠在目录上、目录不再被写；包有 `--upper` 时上层叠在包上，没有时叠一层内存 tmpfs，`:ro` 且没有 `--upper` 时就是包本身；空根是一个 tmpfs。内存 tmpfs 是实例名为 `/` 的那个（`kernel_tmpfs_attach`），各进程共见，快照记下、恢复填回。`/tmp` 只在根是宿主目录时用目录自己的，其余是 tmpfs（`kernel_root_builtins`）。由此 `:ro` 加 `--upper` 在每个宿主上都是同一个意思（下层不写、改动进上层，`vmia shell` 就是这样），Windows 原来"包上 `:ro` 与 `--upper` 冲突"的拒绝去掉了（它会让 `vmia shell` 的根是包时起不来）。Linux worker 为此新收了包根和空根：包用 `mmap` 映射，描述符就是 `KernelImageFs.host_file`；guest 对包里文件的 `mmap` 是一份拷贝（`MmSource.contents`，`host/linux/memory.c` 的 `linux_memory_copy_in`，与 Windows 的做法相同；包从不变，所以拷贝和映射看到的一样）。Windows 新收了目录根上的 `--upper`。Linux 上跑过：包根（改动在内存、`:ro`、`--upper`、`apk`、快照后在新 worker 里恢复且内存里的改动还在）、空根（`scratch` 加 `-v`、快照、不带 `--root` 的恢复）。Windows 只在 wine 下跑了检查 S，目录根加 `--upper` 没有专门的 wine 用例。
- **验证情况。** wine 下运行过：检查 S（`wine_smoke.sh`）、N、M、R，以及手工的 `--name`/`ps`/`snapshot`/`stop`/`restore`/`device list`。**只编译过**：ARM64 的 `vmia-arm64.exe`。**没有运行过**：真 Windows 上的任何东西（AppContainer 路径 wine 不走）、`tests/elf-runtime` 里走 Windows 启动器的脚本（`suite.py`、`baseline_probe.py`、`serial_probe.py`、`usb_camera.py`、`windows_audio_hotplug.py`、`windows_session_checkpoint.py`，需要 Windows 或 CrossOver，只改了命令行并通过 `py_compile`）。

**第 4 步（macOS）已完成，与设计不同或设计没有写到的地方：**

- **一个程序。** 设计说 macOS 的 worker "仍是 bundle 里单独的一个文件"。实际做法更简单：`vmia` 本身就是 worker，`build.sh` 把同一个可执行文件复制进 `ELFRuntimeWorker.app`，只给 bundle 签沙箱权限。`cli/main.c` 的 `main` 先调 `core/instance/launch.h` 新增的 `instance_role`：Darwin 上以 `--vmia-worker` 启动、并且带着启动记录的进程进入 worker（`darwin_worker_main`），其余是命令行；Linux 和 Windows 的 `instance_role` 返回 -1（Windows 的角色仍由 `wmain` 分）。Rosetta 用的不是通用二进制的切片，而是单独构建的 x86-64 `vmia`（目标 `darwin-x86_64-vmia`），它自己就是自己的 worker，运行 `linux/amd64`；AArch64 的 `vmia`（`darwin-vmia`）运行 `linux/arm64`。`--platform` 因此由用哪个 `vmia` 决定。
- **`RunSpec` 怎样到 worker**（第 3 节末）：`vmia` 把属于进程的那部分写成启动记录（core 的 `WorkerStart`，第 3 节末；读文件和报告就绪在 `host/darwin/worker_start.c`），作为一个文件交给 supervisor，supervisor 不解析它，原样作为 worker 的描述符 7（`WORKER_START_FD`）交下去。worker 的环境是空的。`host/darwin/process.c` 不再转发任何变量，`window_from_environment` 换成了 `window_setting_from_debug`；`darwin_guest.c` 的出口只来自 `DarwinGuestSettings`（`VMIA_PROXY` 这个桌面应用的名字没有了），`rootfs.c` 的 `ELFRUN_WRITABLE_ROOT`、`ELFRUN_ROOT_CACHE` 成了 `RootfsConfig` 的字段，supervisor 的出口设置由 `vmia` 直接给（`InstanceSettings`）。
- **调试开关**：`fixed_native.c` 登记 `shadow-stats`、`shadow-trace`、`shadow-share`、`shadow-unchecked`（原 `ELFRUN_CODE_WRITE_WATCH=0`，与 x86 引擎同名同义）、`seccomp-trace`；x86-64 worker 登记 `shadow-trace`、`compat-trace`。原来 `launch.c` 登记的 `checkpointable` 删掉了（见"快照"）。
- **挂载**：worker 在沙箱里打不开宿主目录，所以每个宿主目录仍由 supervisor 拿着（`DirFs`），worker 经 broker 通道问（`rootfs.h`、`proxy_fs.c`）。但挂载的是什么、挂在哪、怎么叠，和 Linux 一样由 `RunSpec` 决定、在 core 的挂载表里组装：`rootfs_config_from_spec`（`rootfs.c`，iOS worker 也用它）把 `--root`、`--upper` 和每个 `-v` 排成一张表（至多 `ROOTFS_MOUNT_MAX` 个，带 `ROOTFS_WRITABLE`、`ROOTFS_IMMUTABLE`、`ROOTFS_UPPER` 标志），supervisor 在根（和它的上层）之后加上自己的 `/tmp`（`ROOTFS_SCRATCH`，恢复时重新绑定；有 `-v …:/tmp` 时不加）。worker 用 `ROOTFS_MOUNTS` 逐个问（请求的 `flags` 是序号，回答是总数、这一个的前缀和标志），每个经 `hostfs`（`:immutable` 再包一层 `indexfs`）挂到它的前缀；`ROOTFS_UPPER` 的那一个和它前面同前缀的挂载用 core 的 `kernel_overlayfs` 叠成一个挂载，与 Linux worker 的 `mount_file_systems` 相同。为此 `proxy_fs` 补上了 overlay 要求每一层都有的两样：`lookup`（新请求 `ROOTFS_LOOKUP`：一个名字，`lstat` 的结果，目录时连同它的描述符；launcher 拒绝含 `/`、`.`、`..` 的名字）和 `concurrent`（每个请求有自己的应答 socketpair，broker 通道是 `SOCK_DGRAM`，整条报文进出，所以一个进程的线程可以同时问，launcher 依次答）。overlay 上（和 tmpfs 上一样）的 Unix socket 由 core 在文件系统里建节点、按 inode 交给 launcher（`GuestSockets.local_by_path`：只有 launcher 目录本身的路径按路径命名）。`-w`（`exec -w` 同样）是启动记录里的 `cwd`，worker 在找程序之前 `kernel_files_chdir`。于是 `vmia shell`（`--root …:ro --upper … -v home:/root -w /root`）在 macOS 上也能用，取镜像和解包本来就是共用的 `cli/`、`core/fetch/`、`core/util/archive.c`。
- **名字**：控制通道的传输从 `host/linux/` 挪到 `host/posix/control.{h,c}`，两个宿主共用；macOS 没有 `/proc/self/fd`，socket 用目录的真实路径（`F_GETPATH`）命名，所以 `$VMIA_HOME/run/NAME` 的全路径不能超过 103 字节，超过时报错。应答在 `vmia run` 进程的一条线程里（supervisor 是它的子进程）：`stop` 经 supervisor 杀掉成员；`device NAME camera-attach|detach` 是 supervisor 已有的模拟摄像头；`vmia ps` 读 `LOCAL_PEERPID`。
- **快照**：和 Linux 一样，有名字的实例的第一个进程都能拍，用不着开关；能不能拍由 core 在拍的那一刻判断（`kernel_snapshot_take`：实例里还有别的进程、FUSE 挂载、AF_UNIX socket 等），拍不了时进程照跑，客户端得到原因（`no snapshot: ...`）。
  - **门**：有名字时 `vmia run` 给第一个进程一对 socket：镜像流（`WORKER_CHECKPOINT_FD`，`checkpoint_channel.h`）和门（`WORKER_CHECKPOINT_CONTROL_FD`，`process.h` 的 `CHECKPOINT_*`）。`vmia snapshot N FILE` 在门上发 `CHECKPOINT_SAVE`（`--same-cpu` 时发 `CHECKPOINT_SAVE_SAME_CPU`，即 `KernelSnapshotSave.same_cpu_only`），worker 冻结 guest、把镜像经流交给 `vmia run`，再经控制通道交给客户端；不带 `--exit` 时答 `CHECKPOINT_ABORT`，guest 接着跑，`--exit` 时客户端发布文件后答 `CHECKPOINT_COMMIT`，guest 以 0 结束。拍不了时流以 `CHECKPOINT_STREAM_CANCEL` 结束，后面跟一个长度至多 `CHECKPOINT_REASON_MAX` 的原因，`vmia run` 原样转给客户端（原来只说"原因在 worker 的标准错误上"）。
  - **supervisor 的 START**：原来三种操作（`START`、`START_CHECKPOINT`、`START_RESTORE`）合成一个 `START`，`Request.options` 的位说带了哪些可选描述符：`OPTION_RESTORE`（快照文件，worker 的 `WORKER_RESTORE_FD` = 9）、`OPTION_SNAPSHOTS`（流和门）、`OPTION_READY`（`-d`），按这个次序跟在五个固定描述符后面（`instance.c` 的 `start_fds`）。于是恢复出来的进程同样带着门，可以再拍。
  - **fork**：原来"能拍的进程不 fork"（`darwin_guest_set_checkpointable`）是 broker 模型之前留下的限制，删掉了：fork 出的子进程本来就进实例的进程表（`JOB_FORK`），子进程在 `fixed_native_fork_child` 里关掉继承来的流和门（快照只拍第一个进程）；子进程在时拍，core 说"the instance has another process (pid N)"。`vmia exec` 也不再拒绝。
  - **内存**：快照只能拍 core/mm 管的内存。没有 `--debug window` 时，内存在哪由进程和程序在安装时决定（`window_memory.h` 的 `darwin_space_fit`，启动和每次 execve 都走）：能拍的进程（`DarwinGuestSpace.snapshots`，worker 按有没有门设）的位置无关程序进 0x8000000000 的 8 GiB 预留；固定地址的程序（地址低，那里是 macOS 自己的）和其余进程的程序进宿主自己的内存，和以前一样；预留拿不到时也留在宿主内存。宿主内存里的不能拍，拍时说明原因并建议 `--debug window`。原来固定地址程序在可拍进程里直接被拒绝执行。恢复总是进预留（或窗口）。fork 出的子进程不能拍（`snapshots` 清零），它的下一个程序回到宿主内存。把改动限在能拍的进程上，是因为预留这条路径还没在 Mac 上跑过，而且它把 guest 内存限在 8 GiB。
  - **标准流**：每个进程的标准流都按快照能记的文件装（`darwin_standard_file` 记下它是第几个标准流），不再分两种；新进程直接包宿主的 0–2，不再另复制一份，恢复时才各复制一份。
  - **CPU**：worker 在装第一个程序前选定 CPU（`fixed_native_choose_cpu`）：`--cpu` 指定的基线，否则 `guest_cpu_default_baseline`（命名的基线，可以换机器恢复）；原来可拍的进程被固定成 `armv8-crypto-lse`，其余的看宿主。`--cpu` 因此在 AArch64 worker 上也收了（`--insn-policy` 仍不收）。`--cpu host` 的实例要 `vmia snapshot --same-cpu`。
  - **门归宿主，不归引擎**：读门、拍、经流送出、等发布的那一套从 `fixed_native.c` 挪到 `host/darwin/snapshot_gate.{h,c}`，两个引擎共用；引擎只交 `DarwinSnapshotEngine.prepare`：它的内存（`MmSpace`）、CPU 和指令集、线程的 TLS，不能拍时说原因。有没有门由 worker 判断（只有 macOS worker 的描述符是这样排的；iOS 的 worker 在 app 里，描述符 5、6 可能是 app 自己的），`fixed_native_run`、`fixed_native_restore` 接一个 `snapshots` 标志。fork 的子进程关掉继承的门（`darwin_snapshot_gate_forked`）。
  - **x86-64 的 `vmia`**（Rosetta）也拍、也恢复（`instance_host.snapshot` 为 true）。线程在系统调用结束和安全点停下（`kernel_signal_park`，和 AArch64、Linux 一样）。这个宿主不像 Linux 那样把线程从翻译代码里"拨"出来（`x86_shadow_steer`，要靠单步陷阱，Rosetta 下没验证过），所以有门的进程从一开始就让翻译代码轮询安全点（`reset_shadow(1)`，多线程进程本来就这样），否则一个不做系统调用的线程永远停不下来；代价是单线程的有名实例每个块多一次检查，没在 Mac 上量过。内存是 core/mm 的、在 guest 自己的地址上（`darwin_x86_memory_view`），恢复时在原地址重新映射；为此能拍的进程（`DarwinX86Memory.snapshots`）的主线程栈从宿主随便给的地址（`mmap(NULL)`）挪进了 guest 的 arena（`mm_place_in`，守护页是 core/mm 知道的区域），和 core 的布局（`core/mm/mm.h`）一致，否则恢复进程自己的内存（比如映射进来的快照文件）可能正好占着那里。其余进程的栈照旧，等 arena 里的栈在 Mac 上验证过再统一。恢复：`restore_snapshot` 先恢复内存、文件和线程记录，再按快照记下的 CPU 设好指令策略、启动引擎，各线程取回寄存器（`x86_shadow_thread_restore`），第一个在当前宿主线程上接着跑。
  - `RunHost` 新加的 `snapshot` 位说一个宿主拍不拍快照：没有它的宿主 `run_spec_check` 拒绝 `vmia restore`，`vmia run` 不给第一个进程门。现在 Linux、Windows x64、Windows ARM64、macOS 两种 `vmia` 都是 true。
  - 旧的 `elfrun checkpoint`（启动时给定文件、`SIGUSR2` 触发）早已删除。以上在 macOS 上只经过编译（检查 B、G）。
- **exec**：`vmia exec` 的客户端（`instance_exec`、`instance_request`、`instance_list`、默认状态目录）从 `worker/linux_x86_64.c` 挪到 `host/posix/launch_client.c`，Linux 和 macOS 共用。macOS 的 `ControlHost.exec`（`launch.c`）取下请求和三个标准流，把它连同这次运行的其余设置（`--debug`、`--trace`、`--cpu`、`--egress` 等，不含恢复）写成一条新的启动记录，在一条线程里经 supervisor 的 `START` 起一个成员：它在实例里没有父进程，有自己的会话，和 Linux 的一样。进程结束时那条线程回 `CONTROL_EXITED`。为此 supervisor 的应答从 shell 式的状态改成了 Linux 的 wait status（`instance.c` 的 `linux_wait_status`：worker 正常退出就是 guest 的状态，死于信号就是 guest 致命信号的 Darwin 编号，换回 Linux 的编号），`instance_member` 把它交给调用者，`vmia run` 再用 `kernel_control_shell_status` 换成退出码。实例结束时 `vmia run` 等这些线程把应答发完再退出。请求里的 `cwd`（`-w`）写进启动记录。
- **终端**：supervisor 把每个 worker 放进自己的进程组，读调用者的终端会被 `SIGTTIN` 停住。旧的 Docker 式 CLI 在 `cli/gui.c` 里用伪终端代理绕过它；现在 `launch.c` 做同样的事：标准流里是终端的那些换成一个伪终端的从端，`vmia` 在两端之间搬字节，读终端时把它设成 raw，并转发窗口大小（`SIGWINCH`）。
- **删除的**：`host/darwin/launcher.c`（`elfrun`）、`cli/vmia.c`、`cli/images.c`（调宿主的 `curl`、`tar`）、`cli/instances.c`（调 `cp -cR`）、`cli/runtime_locate.c`（现场跑构建脚本）、`cli/gui.c`、`cli/cli.h`、`macos/build_cli.sh`、目标 `darwin-worker`、`darwin-launcher`、`darwin-cli`、`darwin-fetch`、`darwin-x86_64-worker`。`display/`（Wayland 合成器）留着，但没有程序链接它，检查 B 仍编译它；`--gui` 接上时回来。现在三个宿主的 `vmia` 都不运行任何外部程序。
- **在 macOS 上还没有的**（`run_spec_check` 或 `launch.c` 明确报错，125）：`--gui`、`--audio`、`cache=`、具名镜像（与 Linux 相同：只有默认环境）、rootfs 包根和空根（`RunHost.pack_root`、`empty_root` 为 false）。规则和组装已经在 core（第 3 步的"根的种类"），缺的是宿主的两样：supervisor 把包的描述符经 `ROOTFS_MOUNTS` 交给 worker（应答本来就能带描述符），worker 映射后交给 `kernel_root_mount`；Darwin 的映射原语按 `MmSource.contents` 拷贝。macOS 的根今天仍由 `proxy_fs_mount` 按表叠，目录根的规则与 core 相同，换成 `kernel_root_mount` 要在 Mac 上验证，所以和包根一起做。
- **测试脚本**：`tests/elf-runtime` 里 macOS 的部分（`suite.py`、`baseline_probe.py`、`serial_probe.py`、`usb_camera.py`、`bun_jsc.py`、`claude_startup.py`、`macos_x64_wine.py`、`rosetta_smoke.sh`、`macos_arch_smoke.sh`）和 CI 的 `platform-baseline.yml` 改用 `vmia`：`--rootfs DIR` 成了 `--root DIR:ro`，环境变量成了 `--debug` 开关和 `--egress`，旧的 `elfrun instance` 成了 `backends.py` 的 `MacosInstance`（`vmia run --name`，首进程是读到标准输入结束为止的 `/bin/busybox cat` 或实例探针新加的 `hold` 模式，其余进程 `vmia exec -i`，状态目录是临时的 `VMIA_HOME`）。只需要私有 `/tmp` 的用例不再要命名实例：每次 `vmia run` 本身就是一个实例。`--check wow64-gui` 需要显示，暂时去掉。`tests/gui/e2e` 测的是兼容运行时打包的 VMIA.app（`runtime/legacy/`），不受影响。
- **验证情况。** **只编译过**：检查 B（全部 Darwin 文件为 aarch64-macos 编译）和 G（AArch64 和 x86-64 的 `vmia` 用 zig 链接，未定义的只剩 CoreFoundation、CFNetwork、Security、IOKit 的符号；iOS worker 编译并链接）。在 Mac 上没有运行过任何东西：`build.sh`、`build_rosetta_macos.sh`、沙箱里的 worker、终端代理、快照、exec，都需要在 Mac 上跑 `tests/elf-runtime` 和手工检查；改过的测试脚本也只在 Linux 上做过语法检查（pyflakes、`sh -n`），实例探针的 `hold` 模式在 Linux worker 上跑过。检查 G 的 iOS 部分原来因为 zig 0.15 把 `any-darwin-any` 改名为 `any-macos-any` 而找不到头文件，修好后暴露出 `mkfifoat` 要 iOS 16：检查现在按 iOS 17.4 编译，这是运行时已经依赖的版本（`os_sync_wait_on_address`，06-hosts.md）。

## 8. 没有定的

1. **默认环境的代理。** `VMIA_PROXY` 删除后，双击启动的桌面应用没有地方写 `--egress`（命令行上的 `vmia shell --egress …` 可以；第一次使用时取镜像走宿主自己的网络设置，见第 2.1 节）。需要 `$VMIA_HOME/config` 之类的持久设置，还是由应用的界面在启动时给出？倾向后者，配置文件等到真的需要时再加。
2. **`vmia device`** 的形状在第 3 步定了（见"进度"）：`device list` 和 `device NAME WORDS...`。macOS 的 `serial-list` 在第 4 步成为 `vmia device list`；`instance-camera` 成为 `vmia device NAME camera-attach|detach`，要等 macOS 的实例有名字。
3. **Linux 上的 AArch64 worker** 基线里只有一个用例通过，没有构建脚本。命令行为它留了 `--platform`，本文不涉及它的实现。

### 已有实验环境变量的迁移范围

58c7fa0c 已有一批未登记的 Darwin 引导、worker 进程间传递与调试开关。
environment_known.txt 逐文件记录原有读取点及模拟器提供的环境信息。
这些兼容项还需迁移到 RunSpec、启动记录和调试选项。不得新增环境变量设置，
移除读取时同时删除清单项。布局检查会拒绝未登记的读取和过期条目。

已迁移的（macOS 只编译过）：

| 变量 | 今天 |
| --- | --- |
| `VMIA_SNAP_PROF` | `--debug snapshot-profile`（`host/posix/snapshot_session.c`） |
| `VMIA_GUI_DUMP_PNG` | `--debug gui-dump-png=FILE`（`display/gui_darwin.c`；`--gui=framebuffer` 时启动器交给查看器 `vmia display CONTROL --dump-png FILE`） |
| `ELFRUN_SHADOW_SHARE` | `--debug shadow-share=auto\|dual\|jit\|off` |
| `ELFRUN_SHADOW_TRACE` | `--debug shadow-trace` |
| `VMIA_DIAG_DIR` | worker 的 `--debug darwin-diag-dir=DIR`，`vmia inspect-darwin --dir DIR` |
| `VMIA_DARWIN_HOST_GPU` | `--debug darwin-host-gpu`（`host/darwin/guest_primitives.c`） |
| `ELFRUN_TRACE`（`guest_primitives.c`） | `--debug darwin-service-trace`，它本是其别名 |
| `ELFRUN_SYSCALL_STATS` | 删除：已没有代码打印这些统计 |
| `ELFRUN_ROOT_UPPER` | `vmia boot-darwin --upper DIR` 放进 `RootfsConfig`，不再经环境传给 `rootfs_init` |

macOS 的 worker 由 `host/darwin/process.c` 以固定的环境启动，所以 worker 里读的变量
（上表前几行）原本就到不了 worker；`--debug` 经启动记录到达每个 worker。

留下的都属于 Darwin personality（`48-personality.md`，待评审），随它的设计迁移：
`vmia boot-darwin` 没有 `--debug`，它的 worker 只从 supervisor 的环境
（`process.c` 转交的几个变量）得到这些设置，改成开关要先定 `boot-darwin` 的启动记录带什么。

- `ELFRUN_GRAPHICS`、`ELFRUN_UNSANDBOXED`：`boot-darwin` 自己设置，经 `process.c`
  交给 worker；后者与 `--unsafe` 的关系要定。
- `ELFRUN_LAUNCHD_PLIST`、`ELFRUN_LAUNCHD_ALLOW`、`ELFRUN_DARWIN_INIT`：Mach-O 引导的设置；
  `ELFRUN_DARWIN_INIT` 在 macOS 上到不了 worker，只有 iOS 应用的环境能给。
- `ELFRUN_OSLOG_STDERR`、`ELFRUN_TRACE_PROC`：`boot-darwin` 的 worker 的诊断，经 `process.c` 转交。
- `ELFRUN_TRACE`（`rootfs.c`、`instance.c`）：`boot-darwin` 的 supervisor 的跟踪。
- `ELFRUN_CACHE_DIR`、`ELFRUN_SHADOW_CACHE_READ`、`ELFRUN_SHADOW_CACHE_WRITE`：翻译缓存的目录和
  描述符交接；按第 3 节放到 `$VMIA_HOME` 之下，交接要进启动记录（worker 不能只看描述符在不在，
  见 `DARWIN_HANDOFF.md` 的 `833599b8`）。
- `VMIA_GPU_TRACE`：虚拟 Metal 服务（`gpu_metal.m`，在 supervisor 里）的跟踪。

## 9. 一套命令行，四层（2026-12）

第 0 至 7 节把 Linux 和 Windows 的命令行收成了一份（`cli/command.c`，`RunSpec`，`RunHost` 加 `run_spec_check`）。本节把还在这份之外的入口也收进来，并写下以后不再分叉的规则。

### 9.1 四层

| 层 | 是什么 | 只有一个来源 |
| --- | --- | --- |
| 1. 公开语法 | 动词（`run`、`shell`、`exec`、`snapshot`、`restore`、`ps`、`stop`、`import`……）、选项、帮助文本；解析成 `RunSpec` | `cli/command.c` 的选项表和 `vmia_usage` |
| 2. 宿主能力 | 一个宿主接受哪些设置。每个选项在每个宿主上都**认得**；不接受时只有一种报错：`vmia: SETTING is not available on this host (HOST): WHY`，退出码 125 | `RunHost`（`core/instance/run_spec.h`），检查在 `run_spec_check` |
| 3. 嵌入层 | Node、浏览器页面这类把 `vmia.wasm` 嵌进去的程序。它们提供宿主原语（读文件、网络、终端），**不发明 vmia 的设置** | `vmia` 的命令行本身；页面的 JS API 是同一个 `RunSpec` 的 JSON 形 |
| 4. 内部角色 | worker、fork 出的子进程、探针这些"被启动成某个角色"的入口 | 一个保留的入口（9.4），不出现在帮助里 |

规则：

- 一个设置要么是公开语法（第 1 层），要么是调试开关（`--debug KEY[=VALUE]`，`core/util/debug_options.h`）。宿主和嵌入层都不加自己的 vmia 设置。
- 宿主之间的差异只出现在 `RunHost` 里。宿主代码不写"这个选项这里不行"的报错；构建期才知道的缺项（例如 Linux 交叉编译的 macOS 版没有 Cocoa、没有 Metal）也是 `RunHost` 的字段在那个构建里为假，报错仍由 `run_spec_check` 给出。
- `vmia info`（`--json` 给机器读）打印本宿主的 `RunHost`：平台、沙箱、哪些能力有。它是能力表（49-results.md）和一致性检查（9.5）的数据来源。

### 9.2 今天的偏离

| 位置 | 偏离 | 去向 |
| --- | --- | --- |
| `embed/js/node.mjs` | 自己的一套前置选项：`--image NAME=PACK`、`--image-file`、`--snapshot`、`--snapshot-out`、`--snapshot-on-output`；还抄了一份"哪些选项带参数"的清单（`withValue`），已经漏了 `--record`、`--record-tid`、`--standby` | 9.3 |
| `host/darwin/launch.c` 的 `unsupported()` | 构建期缺项自己报错（"not in this build"） | 成为 `RunHost` 字段，由 `run_spec_check` 报 |
| `host/win32/launcher.c` | `--worker`、`--fork`、`--probe`、`--check-isolation`、`--detached` 和公开选项在同一层 | 9.4 |
| Linux 的 `instance_role`（`worker/linux_x86_64.c`） | 同上，形状各异 | 9.4 |
| Darwin 人格：`boot-darwin`、`snapshot-darwin`、`exec-darwin`、`inspect-darwin`、`trace-darwin`、`boot-ios` | 公开动词的第二套，各自手写解析 | 并进 `run`、`snapshot`、`exec`、`stop`：人格由程序格式定（或 `--personality`），见 48-personality.md；等那篇定稿再做 |

### 9.3 嵌入层

- `node.mjs` 接受的就是 `vmia` 的命令行：`--root FILE.pack` 时由嵌入层读这个文件（今天的 `--image`、`--image-file` 的事），`restore FILE` 时由嵌入层读快照（今天的 `--snapshot`）。
- 只有嵌入层才有的事（用哪个模块 `--wasm`、`--sdk`；提前翻译的代码 `--aot*`；什么时候存一份快照、存到哪里），是嵌入层自己的选项：写在 `vmia` 命令之前，名字不与 `vmia` 的任何选项相同，帮助里单列一节。
- "哪些选项带参数"不在 JavaScript 里再写一份：由 `vmia.wasm` 导出选项表（与 `cli/command.c` 同一份数据），嵌入层从它读。
- 页面（`embed/web/`）同样经由 `vmia.mjs`，不另有一套。

### 9.4 内部角色

- 一个可执行文件被启动成内部角色时，第一个参数是保留字 `__vmia-internal`，后面是角色名和它的参数，例如 `vmia __vmia-internal worker HANDLE`。能用启动记录（`core/instance/worker_start.h`）的就用启动记录，不用参数。
- 保留字不出现在帮助里；`cli/command.c` 见到它以外的未知动词照常报错。
- 角色名在一张表里（每个宿主的入口各一张），新增角色不会和公开选项撞名。

### 9.5 用检查守住

- **一致性检查**：一份命令行用例表（每个选项、常见组合、错误写法），在 Linux、Windows（CI 的 Windows 真机）、Node 上逐条解析，比较三样：解析出的 `RunSpec`（`vmia --debug print-spec`，只解析不启动）、帮助文本、不接受时的报错格式。三者在三个宿主上必须相同；宿主之间唯一允许的差别是 `RunHost` 推出来的"不接受"。
- **静态检查（A）**：`cli/` 之外出现解析选项的代码（`strcmp(argv[...], "--...")`、`process.argv` 上的选项名）就失败，内部角色的入口表除外；嵌入层的选项名与 `cli/command.c` 的选项表重名就失败。

### 9.6 顺序

1. 本节（设计）。
2. `RunHost` 收下 macOS 交叉构建的缺项；`vmia info`；一致性检查和静态检查。
3. 嵌入层：`node.mjs` 改用 `--root FILE.pack`、`restore FILE`，选项表由 `vmia.wasm` 导出；页面跟着改。
4. 内部角色收到 `__vmia-internal` 下。
5. Darwin 人格并进公开动词（48-personality.md 定稿之后）。

首发前做 1 至 4：公开出去的命令行一开始就是一份。没有用户，不留别名。
