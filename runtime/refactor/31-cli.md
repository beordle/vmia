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
vmia stop NAME...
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

### 2.1 默认环境（`vmia shell`）

`vmia shell [选项] [--] [CMD [ARG...]]` 就是下面这条 `run`，由 `cli/environment.c` 的 `default_environment_spec` 改写 `RunSpec` 得到，之后与 `run` 走同一个 `start`、同一个 `run_spec_check`、同一个 `instance_run`：

```
vmia run [选项] --root $VMIA_HOME/images/default/rootfs:ro --upper $VMIA_HOME/packages \
         -v $VMIA_HOME/home:/root[:cache=revalidate] -w /root [--] (CMD [ARG...] | /bin/sh -l)
```

- **镜像。** 默认环境的根是 `$VMIA_HOME/images/default/rootfs`，只读，从不写它。它是什么由宿主打开时判断，命令行不看：Linux 上是目录；Windows 的 `--root` 也收 rootfs 包，所以那里放一个包（`tools/pack_rootfs.py`）也行。将来 `vmia compile` 内嵌的镜像（第 4 节最后一条）是同一个位置的另一个来源：有内嵌镜像的可执行文件不再需要下面的"取"。
- **第一次使用时取镜像。** `rootfs` 不在时，`cli/install.c` 取 Alpine 3.21.3 的 minirootfs（按 `instance_host.platform` 选 x86_64 或 aarch64），对照钉死在 `cli/environment.c` 里的 SHA-256（Alpine 在每个文件旁边发布的 `.sha256`，x86_64 的与 AGENTS.md 相同），不符就删掉并报错，相符才解开。下载放在 `$VMIA_HOME/cache/downloads/`，解开后删除。取哪个文件、校验什么是命令行的规则，与宿主无关；"取一个 URL"由运行时自己做（`core/fetch/`，设计见 `34-fetch.md`），宿主只给套接字、证书信任和系统代理这几个原语；写文件用 `core/instance/launch.h` 的 `instance_file_*`（另有 `instance_path_exists`、`instance_make_directory`）。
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
- **程序。** 没有 CMD 时是 `/bin/sh -l`：登录 shell 读 Alpine 的 `/etc/profile`（提示符、`/etc/profile.d`），读调用者的标准输入和终端（`-i`、`-t`；Linux 宿主上 guest 本来就以调用者的终端为控制终端）。有 CMD 时直接运行它，不经 shell，与 `run` 相同。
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
| `--upper DIR` | 根之上的可写层 | `ELFRUN_ROOT_UPPER`、`--rootfs-upper` |
| `-v HOST:GUEST[:ro\|:rw\|:immutable]` | 挂载宿主目录 | `--mount /GUEST=HOST`、macOS `-v` |
| `-w DIR`、`-e NAME[=VALUE]`、`--env-host` | 工作目录、环境变量 | 见"guest 的环境变量" |
| `--user UID[:GID]`、`--allow-setuid` | guest 的身份 | `ELFRUN_USER`、`ELFRUN_ALLOW_SETUID`、`ELFRUN_FAKEROOT` |
| `--platform linux/amd64\|linux/arm64` | guest 的架构，宿主支持两种时选择 | macOS `--platform` |
| `--cpu BASELINE`、`--insn-policy POLICY` | guest 看到的 CPU | `ELFRUN_CPU`、`ELFRUN_INSN_POLICY`、Windows 同名选项 |
| `--egress SETTING`、`--dns RULES` | 网络出口和 DNS | `ELFRUN_EGRESS`、`ELFRUN_DNS`、`VMIA_PROXY` |
| `-p [ADDR:]HOST:GUEST[/tcp\|/udp]` | 发布端口 | `ELFRUN_PUBLISH` |
| `--gui`、`--audio`、`--serial HOST GUEST` | 显示、音频、串口 | macOS `--gui`，Windows `--audio`、`--serial` |
| `--sandbox appcontainer\|none` | 宿主沙箱；宿主没有的取值是错误 | Windows `--sandbox` |
| `--trace[=CATEGORIES]` | 系统调用跟踪 | `ELFRUN_TRACE`、Windows `--trace` |
| `--debug KEY[=VALUE]` | 调试开关，可重复 | 见第 3 节 |

`restore` 接受其中只属于新宿主环境的那些（`--name`、`--root`、`--upper`、`-v`、`--egress`、`--dns`、`-p`、`--user`、`--trace`、`--debug`），加上 `--remap /GUEST`（今天的 `ELFRUN_SNAPSHOT_REMAP`）。程序、参数、环境变量和 CPU 都在快照里。根由 `--root DIR` 起的实例，恢复时要再给一次 `--root`：快照记的是根的种类和各层，不是宿主路径。

`--same-cpu`（今天的 `ELFRUN_SNAPSHOT_SAME_CPU`）是**拍**快照时的许可，属于 `vmia snapshot`：它允许给一个看见宿主 CPU（`--cpu host`）的实例拍一份只能在同样 CPU 上恢复的快照。恢复时没有什么可选的，快照自己带着它的 CPU。

不带 `--cpu` 启动的实例看到的是宿主完整支持的最好的命名基线（`abi/cpu_model.h` 的 `guest_cpu_default_baseline`，多数机器上是 `x86-64-v3-crypto`），所以任何实例都能拍快照并在别的机器上恢复，与有没有 `--name` 无关。`--cpu host` 给 guest 宿主自己的 CPU，这样的实例只有 `vmia snapshot --same-cpu` 能拍。（本文最初写的是"`--name` 隐含 `x86-64-v2`"；默认基线在 main 上先落地了，更一致，按它来。）

### guest 的环境变量

今天三处不同：Linux 把调用者的环境原样给 guest；Windows 给调用者的环境，但 `PATH`、`HOME` 换成 Linux 的值；macOS 的 `vmia run` 只给 `-e` 列出的。

统一为 macOS 的做法：guest 从一份固定的默认值开始（`PATH`、`HOME`、`TERM` 取调用者的、`LANG`），`-e NAME=VALUE` 设置，`-e NAME` 从调用者传入，`--env-host` 传入全部。理由是宿主的环境变量对 Linux 程序大多没有意义（Windows 的 `Path`、macOS 的 `DYLD_*`），而且会泄漏进快照。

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

**调试开关的所有权。** 今天每个开关由用它的那个文件自己 `getenv`，没有一处能列出全部。改为：`RunSpec` 带一张 `KEY=VALUE` 的表，读开关的代码向一个注册表声明自己的键、类型和一行说明（`core/util/` 里一个小接口，引擎和宿主的开关在各自的层里注册）。`vmia run --debug help` 打印这张表；未知的键是错误。`check_layout.sh` 的第 7 条规则：`runtime/` 里每一处读环境变量（`getenv`、`secure_getenv`、`_wgetenv`、`GetEnvironmentVariable`）都要在 `tools/environment_known.txt` 里有一行，那里也不能有没有对应调用的行。表里有两类：宿主的事实（`VMIA_HOME`、`HOME`、`TMPDIR`、`LOCALAPPDATA`、代理和证书的变量），可以加，要写理由；macOS 的启动器、显示和 worker 在第 4 步之前读的设置，只删不加。第 4 步的前一半做完后，第二类只剩 `display/` 的四行（`--gui` 到来时删）。

**macOS 的 worker 怎样拿到开关。** 和其余设置一样经 `WorkerSpec`（`core/instance/worker_spec.h`，见下一段）：`vmia run --debug` 的每一项是其中一条 `debug=`，worker 用 `debug_options_set` 按自己的表收下（x86-64：`x86_shadow_debug_options`、`gdb_rsp_debug_options`、`darwin_x86_debug_options`；AArch64：`window_debug_options`、`gdb_rsp_debug_options`、`fixed_native_debug_options`），不认识的开关拒绝启动。启动器不链接 worker，所以这些表放在只有表的文件里（`engine/shadow/switches.c`、`host/darwin/switches.c`），启动器按同一张表先检查、`--debug help` 列出，与 Linux、Windows 一样在开始之前就拒绝未知的开关。

`RunSpec` 怎样到达 worker：Linux 上 launcher、broker 和第一个 worker 是同一个进程 fork 出来的，直接在内存里；Windows 已经有只读 section（`host/win32/worker_options.h`），把 `WindowsWorkerOptions` 里与宿主无关的部分换成 `RunSpec`；macOS 的 worker 是 supervisor 在 App Sandbox 里 `posix_spawn` 的另一个程序，没有参数、环境是空的，拿到的是一个只读文件描述符（`WORKER_SPEC_FD`）上的 `WorkerSpec`：`RunSpec` 里属于一个 guest 进程的那部分（身份、跟踪、CPU、出口与 DNS、调试开关、guest 的环境和参数，或要恢复的快照），以 NUL 分隔的 `KEY=VALUE` 编码，`worker_spec_decode` 拒绝未知的键、重复的键和程序与快照都给或都不给的规格（`tests/core/test_worker_spec.c`）。根和卷不在其中：它们是 supervisor 打开、经 broker 交给 worker 的宿主目录（`host/darwin/rootfs.h`）。fork 和 `execve` 出来的进程从实例继承，不重新解析。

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
- **宿主不持有命令行的规则。** 每个宿主只陈述一张能力表（`RunHost`，`core/instance/launch.h` 的 `instance_host`）：guest 平台、`--sandbox` 的取值（第一个是默认）、有没有空根、`cache=`、`-p`、`-d`、显示、音频、串口。由它推出的一切在 `core/instance/run_spec.c`，对所有宿主是同一份：`run_spec_check`（哪个设置这个宿主不接受，报错的措辞也只有一处）、`run_spec_trace`、`run_spec_sandbox`、`run_spec_empty_root`、`run_spec_remap`、`run_spec_environment`。`cli/main.c` 在调用 `instance_run` 之前做检查并设置调试开关，所以宿主拿到的 `RunSpec` 已经是它能启动的。宿主自己还要报的只有它才知道的事：路径在不在、基线是不是它这个架构的、文件读不读得了。DNS 规则文件"至多 1 MiB、是文本"的规定在 `core/net/dns.h`（`kernel_dns_rules_file_wrong`），读文件是宿主的。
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

**协议**（`core/instance/control.h`，与宿主无关）。客户端发 `exec` 这一行，然后一个 `CONTROL_REQUEST` 帧：参数、环境、可选的工作目录和用户（`ControlExec`，`kernel_control_exec_encode`；上限 `CONTROL_REQUEST_BYTES`、`CONTROL_EXEC_STRINGS`，解码对每个字节都做检查）。三个标准流不在帧里：它们是宿主的句柄，随帧由传输带过去（Linux 是帧头上的 `SCM_RIGHTS`；Windows 是 `exec` 这一行之后、帧之前的三个句柄值，各八字节，是它们在客户端进程里的值，由读这一行的启动器从客户端复制进 worker，见下表）。答复只有两种：没有进程起来时是 `CONTROL_FAILED`（为什么，文本）；起来了就什么都不答，直到它结束时一个 `CONTROL_EXITED`：四字节，Linux 的 wait status。客户端用 `kernel_control_exec_wait` 等，用 `kernel_control_shell_status` 换成 shell 的 `$?`（`exit 7` 是 7，被 SIGKILL 是 137）。实例先于进程结束时客户端读到连接关闭，报"the instance ended before the process did"并以 125 返回。

**语义归 core。** 新进程的 pid 由 `kernel_process_reserve_outside` 在实例的进程表里预留：父 pid 0、退出信号 SIGCHLD（没有人收）、自己的会话和进程组，不在任何人的子进程里，所以实例里谁也等不到它，它结束时只有 exec 的客户端知道。程序像 `execvp` 一样在 guest 的 `PATH` 里找（`kernel_exec_search`），在 guest 的文件系统里打开，与 `execve` 同一条路。两个宿主共用的两步都在 `core/task/sys_process.c`：收请求的一方用 `kernel_process_admit_outside`（解码、检查 `--user`、预留 pid，失败时给客户端的原因），新 worker 用 `kernel_process_enter_outside`（身份、工作目录、打开程序；失败时给出 "-w DIR" 或 "cannot run PROGRAM"，宿主在后面接上 errno 的说明，打印在客户端的标准错误上，以 125 结束）。

**环境是调用者的，不是实例的。** 默认四个变量加 `-e`、`--env-host`，与 `vmia run` 完全一样（`run_spec_environment`），由宿主的 `instance_exec` 组装（Windows 的环境是 UTF-16，所以不在 `cli/`）。不取实例的环境（实例的第一个进程的环境在 guest 里会变），给一个可预期的环境更好。`-w` 缺省是 `/`，`--user` 缺省是实例启动时的身份（`kernel_cred_initial`）。

**标准流。** 不带 `-i` 时标准输入是 `/dev/null`，带 `-i` 是调用者的；标准输出和标准错误总是调用者的。三个句柄在新进程里是普通的宿主文件（`host_file_open`），与 `vmia run` 的第一个进程相同。`-t`（给新进程一个终端）还没有：它需要一个 pty 由客户端转发，报"not available yet"。

**每个宿主的原语。** 协议、预留 pid、打开程序都在 core；宿主只负责"在实例里 fork 出一个能跑 guest 的进程，并在它结束时把 wait status 交回客户端"：

| 宿主 | 新进程从哪里来 | 状态 |
| --- | --- | --- |
| Linux | 第一个进程的控制线程预留 pid，请 zygote（`host/linux/zygote.c`，`linux_zygote_spawn`）fork；zygote 留着客户端的连接，它的回收者看到这个子进程结束时写 `CONTROL_EXITED`（`LinuxProcessHost.ended`）。所以 guest 被 SIGKILL 也有答复，第一个进程不用等它。 | 已实现，`tests/linux` 的 `exec-named` |
| Linux，guest 窗口（`--debug window`） | 多个 guest 进程在一个宿主进程里，没有 zygote | 报"not available in a guest window" |
| Windows | 启动器（实例的 broker）读出 `exec` 这一行和三个句柄值，用 `GetNamedPipeClientProcessId` 认出客户端进程，把三个句柄从客户端 `DuplicateHandle` 进第一个 worker，连同连接一起交过去，与快照、设备命令同一条路（`host/win32/control.c`）。第一个 worker 的控制线程（`windows_control_exec`）预留 pid，像 vfork 子进程的 `execve` 起干净 worker（`start_exec`）那样起一个新 worker：同一个 fork 快照格式，带 worker 的设置和实例（`PART_PROCESS` 等），把请求（`PART_REQUEST`）放在 exec 记录的位置，三个句柄是新进程的标准句柄（`windows_snapshot_streams`，`STARTF_USESTDHANDLES`），所以它的 0、1、2 由 `windows_files_install_standard` 装上，它自己的错误信息也写到客户端的标准错误（`worker/win32_x86_64.c` 的 `spawn_outside`、`start_outside`）。新进程是第一个 worker 起的，所以在实例的 job 里，`stop` 结束它，broker 报告它的结束。第一个 worker 留着新进程的句柄和连接的副本，一条线程等它结束，从退出码得出 wait status（`windows_wait_status`，与 broker 报给进程表的是同一个换算）写 `CONTROL_EXITED`：不管是 guest 自己退出、被信号结束还是被 `TerminateProcess`，都有答复。`stop` 先结束第一个 worker 再结束 job 里其余的进程，所以 exec 的客户端得到的是"实例先结束了"（125），不是 137。 | 已实现，wine 下 `tools/wine_smoke.sh` 的 exec-named（`tests/linux/exec.c`），带和不带 `--debug window` 都过；真 Windows 上没有运行过 |
| macOS | 实例有了名字（第 4 步的后一半，见第 7 节“进度”），`exec` 这一行由 supervisor 答“not available on macOS yet”。要做的与 Windows 同构：supervisor 收下客户端的三个描述符（`SCM_RIGHTS`，与 Linux 的 `posix_control_request` 同一条路），交给第一个 worker，由它像 `fork` 那样起新成员 | 还没有 |
| 单进程宿主（iOS、wasm） | 实例自己的调度器里多一个任务 | 还没有 |

**为什么不是 broker 来 fork。** Linux 上 worker 的状态（挂载表、引擎、翻译缓存的映射）靠 fork 继承，broker 没有这些；zygote 本来就是为 `vfork`+`execve` 从第一个进程的状态里 fork 新成员的，exec 只是它的第二种请求，不需要新的进程角色。

**Windows 上为什么也不是启动器起 worker。** 启动器有 `RunSpec` 和 job，但新 worker 需要的是实例此刻的状态：进程表的 section、broker 的管道名、挂载的来源、出口和 DNS 设置、CPU 基线与指令策略、调试开关、时钟偏移。这些第一个 worker 已经为每个 fork 子进程写进快照（`snapshot_worker`），vfork 子进程的 `execve` 也用同一份起干净 worker；启动器要起就得把它们重新拼一遍，`--root` 的包和 `-v` 的句柄还得再给一份。让第一个 worker 来起，复用的是已有的 `start_exec` 路径，新进程自动进 job，句柄的继承也是已有的机制；启动器只多做传输该做的一件事：把客户端的句柄复制过来（AppContainer 里的 worker 打不开客户端进程）。答复也就落在起进程的那一方，与 Linux 上 zygote 答复同理。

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
4. **macOS。** 前一半已完成，见“进度”。`host/darwin/launcher.c` 并入 `cli/`，删除 `runtime_locate.c`；`cli/instances.c` 的实例目录成为三个宿主共用的那一份。这一步也收掉窗口开关在 macOS 上的桥：worker 的 `window_from_environment`（`worker/darwin_aarch64.c`，把启动器传来的 `ELFRUN_WINDOW*` 拼成 `--debug window` 的文本）换成 `window_setting_from_debug`，`host/darwin/process.c` 不再转发这些变量（22-single-process.md 第 16 节开头）；解析本身已经是各宿主共用的 `core/instance/window_setting.h`。**在这台机器上只能编译**（检查 B、G），需要在 Mac 上运行 `tests/elf-runtime` 和 `tests/gui`。
5. **从 `legacy/` 迁能力**：`shell` 的默认环境和持久层、`compile`、S3 的 `SnapshotSource`、macOS 应用的打包。每迁完一项删掉 `legacy/` 里对应的部分，最后删掉 `legacy/` 和 `tests/legacy/`。
6. **`compile --snapshot`。**

第 2 步最大：仓库里（不算 `legacy/` 和 `archive/`）约 110 个文件提到 `elfrun`，其中 37 个是测试脚本；105 个文件提到 `ELFRUN_*`。它是机械的，但必须和入口的改动在同一步里，否则测试在中间状态下不能运行。

### 进度

**第 2 步的前一半已完成**（`check_build.sh` 的 E、L、R 通过；A、B、G、W、X 的失败在改动之前就有，与本步无关）：

- Linux 的产物是 `vmia`（`cli/main.c` 解析，`worker/linux_x86_64.c` 实现 `core/instance/launch.h` 的 `instance_run(const RunSpec *)`）。worker 不再从环境变量读任何设置（只在 `VMIA_HOME` 没有设时用 `HOME` 求默认的状态目录）；`run`、`restore`、`snapshot`、`stop`、`ps`、`device` 可用，`-v` 在 Linux 上是新实现的。`rm`、镜像、`-d`、`--gui` 报"此宿主上还没有"并以 125 退出。`exec`（5.1）和 `shell`（2.1）后来实现了。
- 控制通道的协议在 `core/instance/control.{h,c}`（单元测试 `tests/core/test_control.c`），Linux 的传输在 `host/posix/control.{h,c}`：`$VMIA_HOME/run/NAME` 下的 Unix socket。快照经通道流回客户端，由客户端写 `FILE.partial`、`fsync`、改名发布，实例从不替客户端打开宿主路径。FIFO 和 `ELFRUN_CONTROL` 已删除。
- **名字和端点归 broker。** 实例在有任何进程之前先占名字，broker 持有监听 socket，在自己的 `poll` 循环里收客户端的命令行（从不等某个客户端：不说话的客户端只占一个位置），实例结束时删掉 socket。`stop` 由 broker 自己执行，所以不管 guest 在做什么都能结束实例。其余命令（快照、设备）连同连接一起经一对 socket 交给实例的第一个进程（`posix_control_hand`/`posix_control_take`，协议上是 `kernel_control_serve_command`）：今天只有它能冻结 guest。`vmia ps` 列出 `$VMIA_HOME/run` 里有应答的名字，并清掉死实例留下的 socket。
- 调试开关在各自的层里登记（`x86_shadow_debug_options`、`linux_shadow_debug_options`、`linux_interp_debug_options`（`interp`、`interp-stats`，37 第 9 节）、`linux_syscall_filter_debug_options`、`host_file_debug_options`、worker 的 `test-hooks`），`vmia run --debug help` 列出全部。
- 测试、性能和应用脚本、CI 全部改用新命令行；测试自己的变量改名为 `VMIA_TEST_ROOTFS`、`SMOKE_TEST_HOOKS`、`LINUX_TEST_NO_SHARE`。guest 的主机名从 `elfrun` 改为 `vmia`。

**第 2 步的后一半还没做：**

- 快照仍由第一个进程自己拍，所以仍只对单进程实例成立。多进程快照是 broker 经成员通道让各 worker 冻结并交出状态（[13-broker.md](13-broker.md) 第 11 节），端点已经在 broker，客户端和协议不用再变。
- `vmia rm`、`-d`。`vmia exec` 在 Linux 上已实现（5.1）：第一个进程收下请求，由 zygote fork，标准流经控制通道用 `SCM_RIGHTS` 传进去；Windows 后来也实现了（第 3 步）；`-t` 还没有。
- `core/` 不再读环境：`core/trace.c` 的 `ELFRUN_TRACE` 回退已删除，`linux_trace_parse` 只解析给它的文本。读环境的地方都列在 `tools/environment_known.txt`，`check_layout.sh` 检查（第 3 节）；macOS 的那些行在第 4 步删掉。
- macOS 的 worker 不再从环境读调试开关：起初由启动器把 `ELFRUN_SHADOW_*`、`ELFRUN_GDB`、`ELFRUN_WINDOW*` 换成 worker 命令行上的 `--debug=`，第 4 步之后经 `WorkerSpec`（第 3 节）。原来做这件事的 `worker/unmigrated_debug.h` 已删除。
- 其余设计文档里凡是写 Linux、Windows worker 的 `ELFRUN_*` 变量和旧选项的地方，按第 3 节的表读；各篇在下次改到它们时更新。

**第 5 步的第一项（`shell` 的默认环境和持久层）在 Linux 上已完成**（设计见第 2.1 节）：

- `vmia shell` 和单独的 `vmia` 在 Linux 上可用：`cli/environment.c`（与宿主无关，`tests/cli` 测它）把它改写成一条 `run`，`cli/install.c` 准备 `$VMIA_HOME` 里的文件，宿主只提供 `core/instance/launch.h` 的四个原语（`host/posix/state_dir.c`、`host/win32/state_dir.c`）。`vmia import ARCHIVE [default]` 从文件装默认镜像。
- 第一个程序和 `vmia exec` 的进程按 `PATH` 找（`kernel_exec_search`），三个宿主都是；macOS 的只编译过。
- **验证情况。** 本机运行过：`tests/linux/run.sh` 的 `shell-*`（命令、home 和 `/usr` 下的文件跨两次运行保留、镜像本身不变、登录 shell、`import`），手工在伪终端里开交互的登录 shell，以及第一次使用时真的从 Alpine 的 CDN 取镜像、校验、解开、运行。**只编译过**：Windows（检查 C）的 `host/win32/state_dir.c`；Windows 上 `vmia shell` 要手工放镜像，没有运行过。macOS 的 `vmia` 在第 4 步接上了 `cli/main.c`，但 `vmia shell` 要 `--upper`，macOS 还没有，所以报“此宿主上还没有”。
- legacy 里对应的部分（`legacy/linux/launcher.c` 的 shell、`legacy/linux/state.c` 的 home/packages/whiteouts）还没有删：单文件可执行文件的内嵌 Alpine 要等 `vmia compile`（第 5 步的第二项）迁过来，在那之前 `README.md` 里的单文件 `vmia` 仍是 legacy 的。

**第 4 步（macOS）的前一半已完成：一个命令行，worker 不读环境。**

- macOS 的产物是 `vmia`：`cli/main.c` 解析，`host/darwin/launch.c` 实现 `core/instance/launch.h`，与 Linux、Windows 同一个 `main`。两种构建：`runtime/build.sh` 的 `vmia` 起 App Sandbox 里的 AArch64 worker（`ELFRuntimeWorker.app`），`build_rosetta_macos.sh` 用 `-DVMIA_DARWIN_X86_64_WORKER` 构建的 `vmia` 起旁边的 x86-64 worker（`vmia-worker`，Rosetta 运行）。各自的能力表（平台、沙箱、串口）和调试开关表在 `launch.c` 里，按构建选一份。旧的 `elfrun`（`host/darwin/launcher.c`）、`cli/vmia.c` 和它的 `images.c`、`instances.c`、`runtime_locate.c`、`gui.c`、`cli.h`，以及 `macos/build_cli.sh`、`build_standalone_macos.sh` 都删除了；`sources.txt` 的 `darwin-launcher` 目标就是 `vmia`。
- 实例仍是原来的结构：启动器 fork 出 supervisor（`host/darwin/instance.c`，`instance_private_start`），经一个只有本用户能到达的私有 socket 请它起第一个成员；supervisor 持有 broker、根和卷、串口、出口的拨号（`InstanceConfig`），`posix_spawn` worker。`instance_member` 把 `WorkerSpec` 写进一个文件交给 supervisor，supervisor 先解码检查一遍，再把它作为 worker 的 `WORKER_SPEC_FD`（第 3 节）；worker 的参数只有它自己的路径，环境为空。`host/darwin/worker_start.c` 是两个 worker 共用的开头：读规格，设开关、身份、跟踪、出口和 DNS。出口的文本（可能带代理的口令）在 worker 用过之后抹掉。
- **不再读环境。** `host/darwin/`、`worker/darwin_*.c` 里的 `ELFRUN_*`、`VMIA_PROXY` 等全部删除：用户的设置是 `vmia run` 的选项，调试用的是 `--debug`（`shadow-trace`、`shadow-stats`、`shadow-share`、`seccomp-trace`、`no-code-write-watch`、`compat-trace` 等，`host/darwin/switches.c`）。默认状态目录（`$HOME/.vmia`）由 `host/posix/state_dir.c` 求，Linux 和 macOS 共用。`tools/environment_known.txt` 剩下宿主的事实，和 `display/` 的四行。诊断前缀和临时目录名从 `elfrun` 改为 `vmia`。
- **对应关系。** 旧的 `--rootfs DIR`（只读）是 `--root DIR:ro`，`--rootfs-rw DIR` 是 `--root DIR`，`--home DIR` 是 `-v DIR:/root`，`--bind-ro|--bind-rw HOST GUEST` 是 `-v HOST:GUEST[:ro]`，`--serial` 不变，`serial-list` 是 `vmia device list`，`ELFRUN_GDB=PORT` 是 `--debug gdb=PORT`。`tests/elf-runtime`（`backends.py`、`suite.py`、`baseline_probe.py`、`bun_jsc.py`、`claude_startup.py`、`serial_probe.py`、`usb_camera.py`、`macos_x64_wine.py`、两个 smoke 脚本）、`tests/vdebug` 的两个 macOS 脚本和 CI 的 `platform-baseline.yml` 跟着改了；`baseline_probe.py` 的 `--vmia` 删除，Rosetta 的 Wine、strace、perf 用例直接用 `--worker` 给的 `vmia`。
- **还没做（第 4 步的后一半）：** `vmia exec`（`tests/elf-runtime` 里共用一个实例的用例因此仍记为 SKIP）；`--upper`（所以 `vmia shell` 不可用）、`-w`、`-v` 的 `:immutable`、`/root` 之外的第二个卷；镜像名；`--gui`（`display/` 编进 `[macos-display]` 但没有程序链接它，`macos_x64_wine.py --check wow64-gui` 被拒绝）；AArch64 构建上的 `--cpu`、`--insn-policy`；x86-64 worker 的快照恢复；单文件的桌面构建（第 5 步）。
- **验证情况。** 本机做到的：`worker_spec` 的单元测试（ASan 下），`tests/cli`（`--name` 的能力规则），检查 A（没有未登记的环境读取）、B（编译）、G（两个 worker 链接；`vmia` 的两种构建链接，未定义的符号只剩 CoreFoundation、Security、IOKit 自己的），`tests/elf-runtime` 的 Python 脚本 `py_compile`，`fixtures/darwin_spawn_control.c` 为 aarch64-macos 编译。**只编译过**：macOS 上的一切，没有在 Mac 上运行过 `vmia`、`tests/elf-runtime`、`tests/vdebug` 的 macOS 脚本或 `tests/gui`。

**第 4 步的后一半：macOS 的实例有了名字。**

- **传输是 POSIX 的一份。** 控制通道的 socket（`STATE_DIR/run/NAME`，0600，占名、探测、`SCM_RIGHTS` 交接、对端 pid）从 `host/linux/control.c` 移到 `host/posix/control.c`，Linux 和 macOS 共用；Linux 用 `/proc/self/fd/N/NAME` 绕开 `sun_path` 的长度，macOS 用 `F_GETPATH` 求出目录的路径，太长的名字直接拒绝。没有 `MSG_NOSIGNAL` 的宿主在 socket 上设 `SO_NOSIGPIPE`；对端 pid 在 Linux 是 `SO_PEERCRED`，macOS 是 `LOCAL_PEERPID`。未读完一行的连接（`PosixControlClients`，最多 8 个）也在这里，Linux 的 broker 和 macOS 的 supervisor 用同一份。`vmia ps`、`stop`、`snapshot`、`device` 的客户端（`instance_list`、`instance_request`）是 `host/posix/instance_control.c`，两个宿主共用。
- **与 Linux 同构。** supervisor（`host/darwin/instance.c`）就是 broker：它占名（启动器在 fork 之前 `posix_control_listen`，fork 之后启动器一侧 `posix_control_forget`），自己答 `stop` 和摄像头的 `device`，把只有 guest 进程能做的命令（`snapshot`、`snapshot-exit`）连同连接交给第一个成员的 worker：两者之间是一对 socket，worker 一侧是 `WORKER_CONTROL_FD`（`host/darwin/process.h`）。第一个成员已经结束时答 ESRCH，worker 正在答上一个客户端时答 EAGAIN。
- **worker 一侧在 `darwin_guest.c`。** `darwin_guest_serve_control` 在自己的宿主线程上收交来的连接，跑 `kernel_control_serve_command`；快照经 `core/snapshot`（`kernel_snapshot_take`，`snapshot-exit` 在客户端发布文件之后以 0 结束进程）。引擎只给 `DarwinSnapshotEngine`：线程在 `KernelTask` 之外的状态（TLS、clear_child_tid）、core 看到的地址空间、CPU 模型和指令集。原来的 `checkpoint_channel.h`（AArch64 worker 自己的检查点通道）删除。有名字就意味着可拍快照（`darwin_guest_set_checkpointable`）；不再因此拒绝 `fork`：有另一个进程时 core 拒绝拍（`core/snapshot/snapshot.h`），与 Linux 相同。
- **验证情况。** 本机做到的：检查 A、B、G（两个 worker 和两种 `vmia` 链接），E，L（Linux 的 broker 改用 `PosixControlClients`、`posix_control_accept` 之后，`tests/linux` 的命名实例、`ps`、`stop`、`snapshot`、`exec` 都过）。**只编译过**：macOS 上的一切。

**第 3 步（Windows）已完成，与设计不同或设计没有写到的地方：**

- 产物是 `vmia.exe`、`vmia-arm64.exe`、`vmia-engine-test.exe`。`wmain` 把命令行和 `VMIA_HOME` 转成 UTF-8 后进入 `cli/main.c` 的同一个 `main`；`host/win32/launcher.c` 实现 `core/instance/launch.h`。启动器只读 `VMIA_HOME` 一个变量，worker 的 Windows 环境是空的。内部角色是 `--worker`、`--fork`、`--probe`、`--check-isolation FILE`，不在帮助里。
- **程序永远是 guest 路径。** 旧命令行的"宿主 ELF 加 `--interp`、`--exec`、`--argv0` 逐个批准"没有了：worker 用 `kernel_exec_open` 在 guest 的文件系统里打开程序和解释器，`execve` 同理。要运行宿主上的一个 ELF，把它所在的目录用 `-v` 挂进去。
- **根。** `--root DIR[:ro|immutable]` 是宿主目录；`--root FILE` 是 rootfs 包（`tools/pack_rootfs.py`），改动默认留在内存里，`:ro` 只用包本身，`--upper DIR` 把改动留在宿主目录。镜像名 `scratch` 是空的内存根；其他镜像名报"this vmia carries no images yet"（125），内嵌镜像等第 5 步。目录根上的 `--upper` 在 Windows 上还没有。`-v HOST:GUEST[:ro|immutable]` 至多八个。恢复快照时根用同一个选项给出（`vmia restore --root PACK FILE`）。
- **名字。** `--name NAME` 是记录文件 `STATE_DIR\run\NAME`（内容是启动器的 pid；启动器持有它并且不许别人写，所以它就是占名的锁，关闭即删除）加命名管道 `\\.\pipe\vmia-<状态目录全路径的散列>-NAME`（只有本用户能连）。`ps` 列记录并探测管道。占名不靠"第一个管道实例"标志，wine 不执行它。
- **名字和端点归启动器**（它是实例的 broker），与 Linux 相同，与第 5 节一致（`host/win32/control.{h,c}`）。启动器在实例有进程之前占名；每个客户端一条线程（至多 8 个同时，不说话的客户端只占一个位置），读出命令行。`stop` 由启动器自己执行：先答复，再 `TerminateJobObject` 结束实例的全部进程，`vmia run` 以 137 返回，不管 guest 在做什么。其余命令（快照、设备）要冻结 guest 或用到实例的设备，只有第一个 worker 能做：启动器把这条连接的句柄复制进 worker（`DuplicateHandle`，相当于 Linux 的 `SCM_RIGHTS`），连同命令行经一条 worker 启动时继承的匿名管道交过去，worker 用 `kernel_control_serve_command` 直接答复客户端。worker 的 `ControlHost.stop` 是空的。在 wine 下验证过：把 worker 用 SIGSTOP 冻住、同时挂着一个快照请求，`stop` 仍然结束实例，那个快照请求得到"实例没有答复就走了"。整会话快照（多进程）保留原有实现，经同一条通道；成员抓取失败的原因现在回给请求快照的客户端（原来只打在 guest 的标准错误上，客户端看到的是"cannot capture session guest N"）。
- **`vmia device`**（第 8 节第 2 项就此确定）：`vmia device list` 列宿主的设备（Windows 上是音频端点；Linux 上还没有可列的），`vmia device NAME WORDS...` 把词用空格连成一条命令经控制通道交给实例：`camera-attach|detach`、`audio-attach|detach`、`audio-select output|input ID`。命令的含义归实例里拥有那个设备的层，命令行不认识它们。
- 调试开关：引擎的 `shadow-banks`、`shadow-faults`、`shadow-unchecked`，`host/win32/memory.c` 的 `no-placeholders`，worker 的 `shadow-stats`、`shadow-trace`、`shadow-no-share`。fork 出来的进程经 `ForkProcess` 继承，不重新解析。
- 在 Windows 上报错的：`-d`、`-p`、`--gui`、`--root` 的 `cache=` 模式、不是本机架构的 `--platform`；`rm` 与 Linux 相同，还没有；`shell` 编译了但没有运行过，镜像要手工放（2.1）。`exec` 已实现（5.1 的表）：第一个 worker 预留 pid、像 `start_exec` 那样起新 worker 并在它结束时答复，启动器把客户端的三个标准句柄复制进第一个 worker；wine 下验证过（`tools/wine_smoke.sh` 的 exec-named），真 Windows 上没有运行过，控制台句柄作为标准流复制进 AppContainer 里的 worker 这一点也只在 wine 的管道上走过。这些现在由能力表和 `run_spec_check` 决定（第 4 节），不在启动器里。
- **两个宿主今天仍然不同、而且该不同的**（能力表里写明的）：Linux 没有空根（`scratch`、不带 `--root` 的恢复）、音频和串口，沙箱只有 `none`；Windows 没有 `-p` 和 `cache=`，默认沙箱是 `appcontainer`。**不该不同、还没收的**：`--root FILE` 是 rootfs 包、目录根上的 `--upper` 只有 Linux 有，这两件事要先看宿主上的路径才能判断，仍在各自的宿主里（"根是什么"成为 `RunSpec` 的概念时一起收）；`WindowsWorkerOptions` 仍是 `RunSpec` 之外的一个结构，等 macOS 的启动通道也摆出来时再定它的形状。
- **验证情况。** wine 下运行过：检查 S（`wine_smoke.sh`）、N、M、R，以及手工的 `--name`/`ps`/`snapshot`/`stop`/`restore`/`device list`。**只编译过**：ARM64 的 `vmia-arm64.exe`。**没有运行过**：真 Windows 上的任何东西（AppContainer 路径 wine 不走）、`tests/elf-runtime` 里走 Windows 启动器的脚本（`suite.py`、`baseline_probe.py`、`serial_probe.py`、`usb_camera.py`、`windows_audio_hotplug.py`、`windows_session_checkpoint.py`，需要 Windows 或 CrossOver，只改了命令行并通过 `py_compile`）。

## 8. 没有定的

1. **默认环境的代理。** `VMIA_PROXY` 删除后，双击启动的桌面应用没有地方写 `--egress`（命令行上的 `vmia shell --egress …` 可以；第一次使用时取镜像走宿主自己的网络设置，见第 2.1 节）。需要 `$VMIA_HOME/config` 之类的持久设置，还是由应用的界面在启动时给出？倾向后者，配置文件等到真的需要时再加。
2. **`vmia device`** 的形状在第 3 步定了（见"进度"）：`device list` 和 `device NAME WORDS...`。macOS 的 `serial-list` 在第 4 步成为 `vmia device list`；`instance-camera` 成为 `vmia device NAME camera-attach|detach`，要等 macOS 的实例有名字。
3. **Linux 上的 AArch64 worker** 基线里只有一个用例通过，没有构建脚本。命令行为它留了 `--platform`，本文不涉及它的实现。
