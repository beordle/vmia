# Linux ELF 运行时测试

测试覆盖普通用户权限下的 Linux ELF 加载、Linux ABI、同架构指令改写和宿主进程隔离。用例放在这里，临时编译产物和测试报告放在工作目录里。

## macOS x64 Alpine Wine

使用当前源码构建 macOS 启动器，准备 `elfrun-x64` CrossOver bottle 和带 Wine 的 `alpine-x64` rootfs。测试通过 `vmia run --platform linux/amd64` 启动客体，首次调用用 `ZIG` 指定的编译器构建 x64 worker。

```sh
sh runtime/legacy/macos/build_cli.sh work/vmia
ZIG="$zig" python3 tests/legacy/elf-runtime/macos_x64_wine.py work/vmia ~/.vmia/images/alpine-x64 --check proc
ZIG="$zig" python3 tests/legacy/elf-runtime/macos_x64_wine.py work/vmia ~/.vmia/images/alpine-x64 --check exec
ZIG="$zig" python3 tests/legacy/elf-runtime/macos_x64_wine.py work/vmia ~/.vmia/images/alpine-x64 --check cmd
```

`proc` 检查链接读取、路径规范化、跟随链接的文件类型和 Wine 版本。`exec` 从同一个 rootfs 连续换入动态 ELF，并检查 PID、含空格的参数和环境变量。`cmd` 检查输入程序是 x86-64 PE32+，再要求原版 `cmd.exe /c ver` 成功输出 Windows 版本。当前 Wine preloader 可以换入并加载 ELF 段。内层 Wine 分配 `0x7ffe0000` 时收到 `EEXIST`，因为外层 CrossOver 已映射该地址。

## 两进程四线程会话基线

`process.session-tree` 先 `fork`，再在父子进程各启动一个 pthread。父进程在收到两边的线程就绪确认后输出两个 guest PID 和线程数。用例检查四个线程的 TLS、父子继承的文件偏移、`pread` 对共享偏移的影响、`dup` 的独立 `CLOEXEC` 位、管道消息只读一次、同一内存对象在不同地址的共享写入，以及使用原 child PID 回收退出状态。就绪输出用于测试协调，进程和线程的快照停点由将来的会话恢复入口提供。

```sh
python3 tests/legacy/elf-runtime/suite.py --backend linux-native --case process.session-tree --repeat 5
```

Apple Silicon macOS 可从仓库根目录为 ARM64 shadow worker 构建固定地址 ELF，并通过已有 standalone 启动链运行同一夹具。`$zig` 和 `$mac_elfrun` 指向对应工具。

```sh
fixture_root=$(mktemp -d /private/tmp/vmia-session-baseline.XXXXXX)
printf ABCDE >"$fixture_root/sequence"
"$zig" cc -target aarch64-linux-musl -O2 -Wall -Wextra -Werror -static -no-pie -pthread \
  -Wl,-z,max-page-size=16384 tests/legacy/elf-runtime/fixtures/session_process_tree.c \
  -o "$fixture_root/session-process-tree"
ELFRUN_FIXED_NATIVE=1 "$mac_elfrun" run --rootfs "$fixture_root" \
  /session-process-tree /sequence
```

VMIA Linux standalone 在 ARM64 和 x86-64 的普通执行都通过。将夹具打包为 `/session-process-tree`，在隔离的 VMIA_HOME 下创建 `home/sequence` 并写入 `ABCDE`，然后运行 `vmia shell /session-process-tree /root/sequence`。Windows x86-64 将同一 ELF 和五字节数据分别打包为 `/session-process-tree` 和 `/sequence`，运行 `vmia.exe shell /session-process-tree /sequence`。这样实际测试的是归档文件继承，Windows 验证使用 CrossOver。

原生 ARM64 Linux 和 macOS ARM64 shadow 固定地址 ELF 路径也通过。macOS 独立静态 PIE 路径仍在 `fork` 返回 `EBUSY`。跨 worker 的会话恢复验收见[架构整改文档](../../../runtime/legacy/ARCHITECTURE_REMEDIATION.md#9-验收与发布门槛)。

### macOS 本地会话快照

用上面固定地址 ARM64 ELF 的构建命令生成同一个 `session_process_tree.c` 夹具，然后运行：

```sh
python3 tests/legacy/elf-runtime/macos_session_checkpoint.py "$mac_elfrun" "$fixture_root/session-process-tree"
```

测试用 `elfrun checkpoint --session --rootfs ROOT SNAPSHOT -- ELF ...` 启动，通过宿主 `SIGUSR2` 请求保存，再用 `elfrun restore --session --rootfs ROOT SNAPSHOT -- ELF` 启动新 worker。它核对旧 worker 全退出、快照里的管道读和两条 futex 等待，以及恢复后的冷页原子操作、`MAP_FIXED`、进程与线程身份和共享文件偏移。

用同样的 ARM64 静态 ELF 构建命令编译 `fixtures/checkpoint_ppoll.c`。下面的用例覆盖带超时的 `ppoll` 恢复后收到输入、停机期间超时，以及发布失败后原 worker 继续等待。

```sh
python3 tests/legacy/elf-runtime/macos_checkpoint_ppoll.py "$mac_elfrun" "$fixture_root/checkpoint-ppoll"
```

SQLite 的热运行基准在同一份 macOS 快照上交替使用通用 pager 和 `--eager`。用 ARM64 Linux 编译器把 `fixtures/checkpoint_sqlite_hot.c` 与 SQLite 的 `sqlite3.c` 链接成固定地址静态 ELF，使用 16 KiB 对齐并包含 `runtime/legacy/macos` 头文件。计时前做全表扫描和同样的点查热身；输出带有计时区间内的 VMIA 快照缺页、新开放页和宿主 VM 计数。

```sh
python3 tests/legacy/elf-runtime/macos_checkpoint_sqlite_hot.py "$mac_elfrun" "$sqlite_hot_elf" --json /tmp/vmia-macos-sqlite-hot.json
```

### Linux 本地会话快照

同一夹具也可以在 Linux 运行时跑磁盘快照。测试先从 `/proc` 确认子进程主线程阻塞在管道读、两个后台线程阻塞在 futex，再向 `vmia checkpoint --session` 的宿主监督进程发送 `SIGUSR2`。保存命令成功返回后，测试确认旧 worker 和线程均已退出，并检查新 worker 仍在等待。随后释放父进程，通过另一处共享内存映射唤醒 futex，并验证错误的位掩码无法唤醒、正确的位掩码只唤醒一次。恢复后原 guest PID、TID、父进程身份和 TLS 继续有效，测试还核对共享文件偏移、FD 标志、共享内存以及快照前排队的管道消息只被读一次。

```sh
# glibc on the Linux test host
python3 tests/legacy/elf-runtime/linux_session_checkpoint.py "$LINUX_TEMPLATE"

# musl fixture for the same Linux architecture
"$zig" cc -target "$arch-linux-musl" -O2 -Wall -Wextra -Werror -fPIE -pie -pthread \
  tests/legacy/elf-runtime/fixtures/session_process_tree.c -o "$fixture"
python3 tests/legacy/elf-runtime/linux_session_checkpoint.py "$LINUX_TEMPLATE" --fixture "$fixture"
```

`arch` 要与运行模板的 Linux 宿主一致。两种 libc 使用同一份夹具和断言，包括进程式 `clone` 的子进程 TID 写入、父进程私有地址保持原值，以及空指针时仍能创建子进程。也可以设置 `CC`，用宿主上的 musl 编译器构建夹具。

按需和全量恢复都覆盖上述断言。测试还让 futex 的原始截止时间在旧 worker 退出后到期，并验证新 worker 继续处理超时结果。测试用占用目标路径和不支持的 FD 验证保存失败后原会话能回到原等待并继续，再破坏第二个 worker 的记录和私有页偏移，验证恢复失败发生在统一放行之前。当前支持内部管道的单缓冲区 `read` 和 futex 的 `WAIT`、`WAIT_BITSET`、`WAKE`、`WAKE_BITSET`。其他阻塞调用需要在冻结期限内返回。

`vmia restore --session --pager=portable SNAPSHOT` 用现有文件快照验证 `runtime/core/mm` 的页状态和 worker 异常续跑。夹具从 `/proc` 核对两个私有页在恢复放行后仍不可访问，再让同一进程的两个线程并发更新冷页，并用 `MAP_FIXED` 替换另一页。该模式将 SIGSEGV 留给 worker，安装自定义 SIGSEGV 处理器的应用可以使用默认的本地恢复入口。

性能测试在同一夹具的父子进程分别初始化一个大堆。恢复命令一启动就从 stdin 发请求，父子进程各读取少量分散的堆页，回包包含输入字节和两份堆内容的校验和。冷缓存每轮先用 `posix_fadvise` 驱逐快照缓存，并用 `mincore` 确认起始驻留页为零。收到回包后，分别采集快照文件缓存页和两份堆的页表驻留量。文件缓存页包含 Linux 预读。热缓存用例开始时整个快照都在 Linux 文件缓存中。

```sh
python3 tests/legacy/elf-runtime/linux_session_checkpoint.py "$LINUX_TEMPLATE" --benchmark \
  --heap-mib 256 --hot-pages 32 --trials 5 --cache both --json /tmp/vmia-session-pages.json
```

x86-64 可用 QEMU 全系统虚拟机运行同一套断言。启用 MPX 的 CPU（如 QEMU 的 `-cpu max`）也应通过。保存时会省略处于初始值的 MPX 寄存器。若有格式无法保存的寄存器状态，保存会报错并让原会话继续。

在内核启用 MPX 的 x86-64 环境中，给上面的 glibc 和 musl 命令都加上 `--mpx`。用例用 `XRSTOR` 设置四个边界寄存器和两个控制、状态寄存器，恢复后用 `XSAVE` 逐字节核对。新版快照按组件编号和字节长度存放 XSAVE 状态，恢复时根据目标 CPU 的布局写入信号帧。旧版快照会收到明确的版本错误。

跨 CPU 或内核的验证可以给每种 libc 指定单独的 `--state-dir "$state"` 和预编译的 `--fixture`。重启同一个虚拟磁盘后，运行 `python3 tests/legacy/elf-runtime/linux_session_checkpoint.py "$state/vmia" --state-dir "$state" --mpx-unavailable cpu`。QEMU 可以用 `-cpu max,mpx=off` 验证 CPU 缺少支持，保留 `-cpu max` 并向 Linux 传入 `noxsave` 可以用 `--mpx-unavailable kernel` 验证内核禁用 XSAVE。保持 bundle 的文件身份和状态目录路径一致。

在相应能力已启用的 x86-64 Linux 上，用下列命令逐字节验证 AVX-512 的三个 XSAVE 组件和 AMX 的 tile 配置、数据。AMX 用例会通过 Linux 请求 tile 数据权限。

```sh
python3 tests/legacy/elf-runtime/linux_checkpoint.py "$LINUX_TEMPLATE" --xsave avx512
python3 tests/legacy/elf-runtime/linux_checkpoint.py "$LINUX_TEMPLATE" --xsave amx
```

### 本地 S3 会话快照

给同一 Linux 宿主上的 MinIO 等 S3 兼容服务准备测试 bucket，并设置 `VMIA_S3_ENDPOINT` 和 AWS 凭据。编译模板时启用 `VMIA_S3=1`。测试显式传入 `--pager=userfaultfd`，需要一个能处理内核缺页的 userfaultfd。测试通过 `curl` 将本次生成的对象写到独立 key，运行后清理该对象。

```sh
python3 tests/legacy/elf-runtime/linux_session_s3.py "$LINUX_TEMPLATE" vmia-checkpoints \
  --heap-mib 512 --hot-pages 32 --trials 7 --json /tmp/vmia-session-s3.json
```

脚本先回归管道消息和 futex 的唤醒、绝对超时，再交替比较本地按需恢复和 S3 Range 恢复。两种模式都从恢复命令启动计时，到已核对的输入回包为止。本地每轮验证快照文件缓存起始为零，S3 每轮使用全新客户端，服务端缓存按正常运行保留。S3 记录成功 Range 的响应体字节，区分缺页和元数据、共享对象。最后替换快照对象，确认下一次缺页无法继续读取已变更的对象。

S3 恢复按 worker 的连续记录读取元数据，单次最多 2 MiB。相邻页连续缺页时，按快照偏移读取最多 128 KiB 的连续块。每个 worker 最多四个 Range 在途，预读给新的缺页保留一个槽。页装入 guest 后释放缓存内容，保留该偏移的去重状态。未装入的缓存和在途预读按 2 MiB 控制，预算满后仍可用单页处理新缺页。SQLite 的 JSON 记录首回包时已提交的 Range、已收到的响应体字节、并发峰值和 worker 的峰值 RSS。

同一测试环境可以用真实 SQLite CLI 对比本地按需和 S3 恢复。`--session-s3-bucket` 走会话级保存恢复，同一份快照包含一个单进程、单线程的 SQLite CLI 和已建好的内存库。用例沿用 25 万行、每行 768 字节的 BLOB，分别测主键查询和聚合全表扫描。每轮从启动新 worker 计时到核对首条 SQL 结果行，再另做一次写入和读回。读回后通过测试函数结束 worker，避免销毁内存库时的缺页给下一轮预热。Range 次数和字节只统计首条结果前成功收到的 HTTP 206 响应体，包含元数据。HEAD 和 HTTP 报文头单独排除在数据量之外。

```sh
python3 tests/legacy/elf-runtime/linux_checkpoint_sqlite.py "$LINUX_TEMPLATE" "$SQLITE_AMALGAMATION" \
  --session-s3-bucket vmia-checkpoints --query both --trials 7 --json /tmp/vmia-sqlite-session-s3.json
```

## 文件删除和重命名回归

用同一份 C 断言检查尾斜杠、`..` 路径分段、`RENAME_NOREPLACE` 和 `O_PATH | O_NOFOLLOW` 符号链接描述符。测试覆盖包内、持久层、`/tmp` 和 `/dev/shm`，并验证链接删除及复用路径后，描述符仍引用原来的链接。内存文件系统的用例还检查普通打开、写入和截断，以及元数据查询、创建目录、删除和重命名如何处理目录链接和最终路径段。重命名用例覆盖跨挂载点以及类型冲突，并验证操作失败时两侧条目及链接目标都保留。将 `arch` 设为 `aarch64` 或 `x86_64`，并使用对应架构的 Alpine tar 和 VMIA 模板。

```sh
"$zig" cc -target "$arch-linux-musl" -O2 -fPIE -pie tests/legacy/elf-runtime/fixtures/vfs_mutations.c -o "$elf"
python3 tests/legacy/elf-runtime/vfs_mutations.py check "$elf" --native
python3 tests/legacy/elf-runtime/vfs_mutations.py fixture "$alpine_tar" "$elf" "$fixture_tar"
vmia compile --template "$template" --rootfs "$fixture_tar" -o "$executable"
python3 tests/legacy/elf-runtime/vfs_mutations.py check "$executable"
```

在同架构 Linux 上运行 `--native` 对照。通过 CrossOver 运行 Windows 可执行文件时，用 `--crossover-wine "$wine" --crossover-bottle "$bottle"`。

`check --links` 单独运行同一组链接创建断言，覆盖两个挂载点、符号链接原始目标、`AT_SYMLINK_FOLLOW`、目录描述符、inode 和链接计数。在 macOS 上，把夹具放进测试 Alpine 目录后运行 `vfs_mutations.py check "$macos_vmia" --macos-rootfs "$rootfs" --links`。

完整套件在 `/tmp`、`/dev/shm` 和持久目录检查 `RENAME_EXCHANGE`，覆盖符号链接、非空目录、打开的描述符、目录枚举和失败时的条目保留。Windows VMIA 管理的持久层将两项绑定写入同一份命名表，再原子发布命名表。VMIA 的路径查找和枚举使用这份表，宿主工具看到的是底层文件名。

Windows 并发回归让两个独立进程共用同一个 `VMIA_HOME`，先交换有共同名字的两对条目，再并发交换父目录及其子项。父子用例用两轮受控顺序覆盖两种结果，并在后续并发轮次中交替按路径和相对已打开的 dirfd 交换子项。两个 worker 都核对交换前打开的 dirfd 和交换后的目录 inode，重启后再次检查目录项和内容。

两种重叠场景都有中断回归。测试模板在命名表发布前后终止第一个写者，已运行的第二个进程继续交换。父子用例要求存活进程用预先打开的 dirfd 直接交换子项。发布前退出时，父目录保留原名。发布后退出时，父目录保留交换后的名字。两种情况下，子项交换都必须落在原来打开的目录，重启后再次核对父子目录项和文件内容。

```sh
sh runtime/legacy/windows/build_x86_64_shadow.sh "$build" --zig "$zig" --desktop-template --engine-test
vmia compile --template "$build/vmia-template.exe" --rootfs "$fixture_tar" -o "$build/vfs.exe"
vmia compile --template "$build/vmia-template-engine-test.exe" --rootfs "$fixture_tar" -o "$build/vfs-engine-test.exe"
python3 tests/legacy/elf-runtime/vfs_mutations.py windows-exchange "$build/vfs.exe" --engine-test "$build/vfs-engine-test.exe"
```

这里的 `$fixture_tar` 使用上面同一个 x86-64 夹具。在 CrossOver 下运行时，附加同样的 `--crossover-wine` 和 `--crossover-bottle` 参数。

## 从 gVisor 和 LiteBox 借什么

- **gVisor 的 Linux ABI 对照。** 同一个用例先在同架构的原生 Linux 上运行，再在各宿主的运行时上执行。比较退出码、输出字节、返回值和 `errno`，也检查失败调用有没有改变状态。页大小和内核版本跟测试结果一起记录。优先借鉴 `mmap`、`execve`、信号和 `futex` 的用例语义，再选取项目当前能跑的小用例。 [gVisor syscall suite](https://github.com/google/gvisor/blob/5b3efba64e90f2845228f40020347220c527f9e8/test/syscalls/README.md) · [gVisor mmap 用例](https://github.com/google/gvisor/blob/5b3efba64e90f2845228f40020347220c527f9e8/test/syscalls/linux/mmap.cc)
- **LiteBox 的小 ELF 和真实 rootfs。** 用小程序精确覆盖 loader、动态链接、线程和 `execve`。另外跑 rootfs 里的现成二进制，抓住实际 libc 和工具链才有的行为。改写器可以用反汇编或结构断言检查跳转和重定位，但最终仍要执行，用测试值和输出判正确。 [LiteBox Linux runner 用例](https://github.com/microsoft/litebox/tree/c6be2d66b53ea89e12b596cff4f09a1cdd5633bd/litebox_runner_linux_userland/tests) · [LiteBox 改写器测试](https://github.com/microsoft/litebox/blob/c6be2d66b53ea89e12b596cff4f09a1cdd5633bd/litebox_syscall_rewriter/tests/snapshot_tests.rs)

宿主隔离用单独的正反对照。正常进程必须能打开测试刚建的文件，受限进程执行同一个未改写的宿主调用必须得到明确的拒绝。崩溃、找不到文件或 Linux 兼容层自己返回错误都不能让这个用例通过。

## 运行 gVisor 上游测试

`gvisor.common` 直接编译清单指定的上游测试文件，链接 GoogleTest、GoogleMock 和 musl，生成 ARM64 与 x86-64 Linux 静态 PIE。适配头提供这批用例用到的 syscall 返回值和 `errno` 匹配器。测试入口检查清单里的每个名称都通过，并把上游提交和 ELF 摘要写入报告。目前覆盖未知 syscall、`brk` 失败语义、`clock_getres`、`getrandom`、`sched_yield` 和 `sigaction` 参数检查。 [用例清单](gvisor/common.json) · [上游测试源码](https://github.com/google/gvisor/tree/5b3efba64e90f2845228f40020347220c527f9e8/test/syscalls/linux)

```sh
python3 tests/legacy/elf-runtime/gvisor/build.py work/gvisor-common \
  --gvisor-dir "$gvisor" --googletest-dir "$googletest" --zig "$zig"

python3 tests/legacy/elf-runtime/suite.py --backend macos-runtime --case gvisor.common \
  --gvisor-elf work/gvisor-common/gvisor-common-aarch64.elf

python3 runtime/legacy/windows/build.py work/gvisor-common/windows --zig "$zig" --engine-test \
  --test-elf work/gvisor-common/gvisor-common-x86_64.elf
python3 tests/legacy/elf-runtime/suite.py --backend windows-runtime --case gvisor.common \
  --windows-dir work/gvisor-common/windows --gvisor-elf work/gvisor-common/gvisor-common-x86_64.elf \
  --crossover-wine "$wine" --crossover-bottle "$bottle"
```

Windows 构建命令需要 Zig、`llvm-objdump` 和 `ld.lld`。在同架构 Linux 上用 `--backend linux-native --case gvisor.common --gvisor-elf …` 执行同一个 ELF。`loader.vdso`、`fd.epoll-eventfd-*`、线程和生成代码的用例同时覆盖现有后端里的路径。

## 官方安装脚本端到端回归

`net.udp-arm64` 在 IPv4 和 IPv6 回环上检查连接和无连接 UDP、来源地址、截断、窥视、零长度报文和非阻塞返回。 `app.claude-install-arm64` 另走真实公网。它让客机解析下载域名，用带 CA 校验的原版 Alpine curl 获取官方脚本，再让原版 Bash 执行安装。在宿主侧核对已安装 ELF 的大小和 SHA-256，最后重启实例并通过客机启动器运行 `--version`。测试使用临时的可写 `$HOME`。

准备 Alpine 3.21.3 ARM64 rootfs，加入 Bash、curl、CA 证书，以及与 `libssl3` 和 `libcrypto3` 同版本的 `openssl-dbg`。可安装 zstd 以覆盖官方脚本的压缩下载分支。这些工具仍在客机中执行。

```sh
python3 tests/legacy/elf-runtime/suite.py --backend macos-runtime --rootfs "$rootfs" \
  --unicorn "$unicorn" --case net.udp-arm64 --case app.claude-install-arm64 \
  --json install-results.json
```

安装用例默认从 macOS 的 `/etc/resolv.conf` 配置客机解析器，也接受 `--dns-config`。版本随着官方发布通道变化，报告记录实际版本、脚本哈希和已安装 ELF 的哈希。

## 固定地址 ARM64 ELF 的加载时 AOT

`rewrite.fixed-aot-arm64` 在签名 macOS worker 中对照纯 Unicorn 和加载时 AOT。两个 `ET_EXEC` 用不同的指针寄存器、计数寄存器和分支写法验证批量清零，同时检查越权访存和只反复清零同一块时的回退。报告分别记录 AOT 编译时间和两条执行路径的热循环时间。`app.claude-version-arm64` 用原版 Linux ELF 记录实际命中次数。

回归还验证跨 70 多条指令的多基本块区域、用高位客机寄存器做标量读写和指针递增、离线包在新进程与实例中的命中，以及客机字节或生成代码不一致时重新编译。调度用例在 `clone` 前后走同一个忙等块，兄弟线程执行超过一个调度时间片的 AOT 循环后，须从正确地址恢复并唤醒主线程。`pack=hit` 应同时报告 `scanned_words=0`。

整数 SIMD 用例在标量计数每次减二的循环中跨越九个向量寄存器，验证双 lane 结果及 NZCV，覆盖首次编译与离线包命中。指针循环用例使用运行时步长和非对齐的结束位置，验证末次写入及只读页上的回退。

嵌套循环用例使用寄存器索引的向量读写。页内版本须一次完成整个区域，跨页版本从原访存 PC 继续，写只读页须收到客机故障。兄弟线程的用例还验证嵌套区域耗尽时间片后能准确恢复。

位集合遍历用例验证逐位清除、`RBIT` 与 `CLZ`、带扩展的索引运算以及写回，整个循环由离线包一次执行。

```sh
python3 tests/legacy/elf-runtime/suite.py --backend macos-runtime --unicorn "$unicorn" \
  --case rewrite.fixed-aot-arm64 --case loader.fixed-arm64 --repeat 3 --json fixed-aot.json
```

ARM64 Linux 可用 `--backend linux-native --case rewrite.fixed-aot-arm64` 验证原生结果。

## Claude Code 交互启动基准

`claude_startup.py` 为每次启动创建同等大小的空项目、独立配置和同尺寸 PTY。计时从启动进程开始，分别记首个输出、提示符和界面回显未提交的测试文字。测试凭据只指向回环端点。对照两份同版本的原版二进制，并用启用了 Alpine rootfs profile 的 macOS worker。

```sh
python3 tests/legacy/elf-runtime/claude_startup.py --mode native --mode dbt --mode pack \
  --native "$claude_darwin" --guest "$claude_linux" --rootfs "$rootfs" \
  --launcher "$build/elfrun" --pack "$claude_pack" --json startup.json
```

生成离线包的命令见[运行时文档](../../../runtime/legacy/README.md#offline-packages-and-rocksdb)。可以用 `--mode aot` 比较启动时扫描并编译的路径。

加上 `--cpu-time` 可以在首次输入回显后记录 Claude 主进程或客机主 worker 的累计 CPU 时间。子进程单独消耗的 CPU 时间不计入该字段。

## 固定地址 ELF 与原版 Claude Code

`loader.native-rebase-arm64` 对照同一份静态 `ET_EXEC` 的两种链接产物。保留静态重定位时直接修补代码和数据指针所在的槽位。裁掉重定位时，验证构造表修补、旧地址间接跳转、索引加载和单寄存器及成对访存的写回。测试还覆盖成对写入跨进只读页时的 Linux 退出状态、独立入口和实例入口。

`loader.fixed-arm64` 检查 `ET_EXEC` 的绝对指针、`AT_ENTRY`、低地址 syscall 缓冲区以及 `mprotect` 后的写入故障。macOS 用例同时验证宿主 SVC 指令被拦截，并检查 worker 的 App Sandbox 签名。 `app.claude-version-arm64` 校验官方 Linux ARM64 musl ELF 的 SHA-256，运行 `--version`，要求 stdout 精确匹配版本、stderr 为空且退出状态为 0。 [固定 ELF 源码](fixtures/fixed_exec_aarch64.S)

在 Apple Silicon 上解包 ARM64 Unicorn 2.1.4 wheel，使用其中的头文件和静态库。 `$claude` 指向官方 Claude Code 2.1.334 的 Linux ARM64 musl 可执行文件。

```sh
python3 -m pip download --no-deps --only-binary=:all: 'unicorn==2.1.4' -d "$deps"
python3 -m zipfile -e "$deps"/unicorn-2.1.4-*-macosx_11_0_arm64.whl "$deps"
python3 tests/legacy/elf-runtime/suite.py --backend macos-runtime --rootfs "$rootfs" \
  --unicorn "$deps/unicorn" --claude-elf "$claude" \
  --case loader.fixed-arm64 --case app.claude-version-arm64
```

原生 ARM64 Linux 用 `--backend linux-native --linux-chroot` 运行同样的版本用例。两个后端可用 `--fixed-elf` 指定同一份固定地址测试 ELF，报告记录每个 ELF 的摘要。

## 可写挂载与安装回归

`vfs.install` 用同一个 ARM64 musl PIE 跑安装进程和观察进程。用例验证目录改名后旧 FD 和 cwd 仍可用、`/proc/self/fd/N` 返回客机路径、旧打开文件在原子替换后保持可读，以及新实例重新执行持久化安装。每个实例的 `/tmp` 单独验证。 [测试 ELF 源码](fixtures/vfs_install.c)

在 Alpine 3.21.3 ARM64 中安装 `gcc` 和 `musl-dev`，然后编译测试 ELF。

```sh
gcc -std=c11 -O2 -Wall -Wextra -Werror -fPIE -pie -ffixed-x18 \
  -Wl,-z,max-page-size=16384 tests/legacy/elf-runtime/fixtures/vfs_install.c -o vfs_install.elf
```

在 macOS 上用匹配的 Alpine rootfs 运行。

```sh
python3 tests/legacy/elf-runtime/suite.py --backend macos-runtime --rootfs "$rootfs" \
  --vfs-elf vfs_install.elf --case vfs.install
```

## 已接入测试入口的用例

| ID | 通过条件 | 运行环境 |
| --- | --- | --- |
| `loader.static-entry`、`loader.static-pie` | 无解释器的静态 ELF 直接进入 `_start`。检查初始栈、`AT_ENTRY`、`AT_PAGESZ`、BSS、`EFAULT` 和 `ENOSYS`。参数 `ok` 时检查输出和退出码 23，错误参数返回 71 | ARM64 Linux 原生对照。PIE 同时接入新版 macOS worker |
| `loader.vdso` | 从 `AT_SYSINFO_EHDR` 定位 ELF，按 Linux 符号版本解析 vDSO，校验时钟、分辨率、非法 clock ID，以及与原始 syscall 的时间范围一致性。x86-64 额外检查 `__vdso_time` | macOS ARM64 worker、Windows x86-64 worker（含 CrossOver）和 Linux 原生对照 |
| `net.tcp-http` | 在 IPv4 和 IPv6 回环上交换 HTTP，检查阻塞与非阻塞连接、拒绝连接、`SO_ERROR` 读取后清除、FD 标志、`epoll` 和双向半关闭 | macOS、CrossOver Windows 执行引擎和 Linux 原生对照 |
| `node.http-aarch64`、`node.http-x86-64` | 原版 Alpine Node 监听回环地址的临时端口，使用自身 HTTP 客户端校验状态码、头和正文 `42`，再关闭服务器并以状态 0 退出 | ARM64 macOS 与 Linux，x86-64 CrossOver Windows 执行引擎 |
| `python.eval`、`python.script`、`python.stdlib` | 原版 Alpine CPython 求值、按文件路径执行、从 stdin 执行并检查标准库、原生扩展和线程 | macOS、CrossOver Windows 执行引擎和 Linux 对照 |
| `cli.rg` | 两线程递归搜索、glob、行号、PCRE2 与文件映射、无匹配退出码 | macOS、CrossOver Windows 执行引擎和 Linux 对照 |
| `cli.vim`、`cli.tmux-version` | Vim 在 Ex 模式下读取文件、替换缓冲区内容并打印。tmux 打印版本并正常退出 | 同上 |
| `cli.tmux-session` | 创建后台会话、分屏、列出两个窗格、截取各自的输出并关闭服务端 | macOS 实例和 Linux 原生对照 |
| `instance.unix` | 实例隔离、Unix peer 凭据、文件描述符传递、PTY 和 `ppoll`、会话与前台组、退出后的资源寿命 | macOS 实例和 Linux 原生对照 |
| `vfs.install` | musl ELF 用目录 FD 创建和发布可执行文件。并发 worker 保留旧文件引用并执行新版本，重启后可从同一个 home 再执行。覆盖长路径、只读挂载和跨挂载 `EXDEV` | macOS 实例，Alpine ARM64 Linux 原生对照 |
| `loader.static-pie-x86-64` | 检查初始栈、数据和 BSS、页大小、指令内立即数、Linux errno 与 x86-64 syscall 寄存器。覆盖 FD 复制、关闭和 close-on-exec 标记，以及空字符串和 UTF-8 参数 | Windows worker 与 x86-64 原生 Linux 对照 |
| `process.exec-x86-64` | 新 ELF 收到 argv 和 envp，PID 不变，保留普通 FD 并关闭 `FD_CLOEXEC`。缺路径、坏参数指针、无效 ELF 时，原映像和 FD 继续可用 | Windows worker 与 x86-64 原生 Linux 对照 |
| `process.fork-x86-64` | 子进程解引用 fork 前保存在栈上的绝对指针，改写私有页和共享页。父进程等待子进程后检查私有页、共享页和连续的文件读取偏移 | x86-64 Linux 对照，Windows `fork` 待接 |
| `memory.red-zone-x86-64` | 在 `RSP-128` 到 `RSP-8` 的 16 个槽写入哨兵，分别在 `getpid` 和 `fs:` 读取后检查每个槽。失败会报告陷出类型和最早损坏的偏移 | x86-64 Linux 对照和 Windows worker |
| `rewrite.generated-code-x86-64` | 匿名页从 RW 切为 RX，执行得到 41。改写并重新发布得到 42。相邻页撤销权限后丢弃，恢复读写时读到零，并保留原有的执行页 | x86-64 Linux 和 Windows worker |
| `fd.epoll-eventfd-x86-64` | 跨线程唤醒、超时、管道可读和关闭、FD 复用，以及 eventfd 的计数和阻塞语义 | x86-64 Linux 和 Windows worker |
| `node.version-x86-64`、`node.eval-x86-64`、`node.v8-jit-x86-64` | 原版 Alpine Node 版本号、默认模式求值退出、TurboFan 优化日志、Wasm 返回 42，以及 JIT 和 jitless 热循环计时 | 带 `--nodejs` 配置和 x86-64 rootfs 的 Windows worker |
| `rewrite.jit-alias-macos` | 从 RW 地址改写，从逻辑 RX 地址执行，结果从 41 变成 42。同一个宿主页里的相邻 4 KiB 槽继续命中缓存 | macOS ARM64 签名 worker，16 KiB 宿主页 |
| `rewrite.jit-cross-thread-macos` | 两个 pthread 交替发布，执行线程验证 200 个版本。每次写入触发一次保护故障，相邻槽保持一次发布 | macOS ARM64 签名 worker，16 KiB 宿主页 |
| `rewrite.elf-jit-alias-aarch64` | AArch64 Linux ELF 用 `memfd_create`、`dup` 和 `mmap` 建立 RW/RX 别名。检查 1、2 和跨 4 KiB 边界的 8 字节存储、代码更新及 RX 写保护 | macOS worker，ARM64 Linux 对照 |
| `rewrite.elf-jit-inflight-aarch64` | ELF 的 `clone` 子线程卡在版本 41，父线程先发布并执行 42，子线程随后仍返回 41。继续交替发布 600 个版本并检查槽回收 | macOS worker |
| `rewrite.elf-jit-hot-aarch64` | 同一个 ELF 分别走分派桩和强制取指故障，各计时 65,536 次调用。检查改写前后值、精确的取指陷出数和热循环耗时 | macOS worker |
| `thread.tls-x86-64` | 通过 `ARCH_SET_FS` 切换 TLS 块，检查 `ARCH_GET_FS`、正负偏移和 `fs:` 读写 | Windows worker 和 Linux x86-64 对照 |
| `thread.clone-tls-x86-64` | 两个线程分别保存 TLS，检查 `CLONE_SETTLS` 和父子 TID 写入。私有 futex 只接受对应模式的唤醒，线程退出清 TID 后唤醒非私有等待 | Windows worker 和 Linux x86-64 对照 |
| `core.fd-table` | 验证同一打开文件描述的多个 FD、独立的 `CLOEXEC`、保留引用时复用 FD 编号，以及最后一份引用释放后关闭资源 | macOS 和 Linux |
| `loader.musl` | 原版 Alpine PIE BusyBox 经过 musl 启动，`uname -m` 输出客机架构 | Linux 对照、macOS App Sandbox、Windows worker |
| `loader.interpreter-handle-x86-64` | 缺解释器句柄、客机路径不匹配、错误的已知 ELF 当作解释器，均在执行客机代码前拒绝 | Windows worker |
| `io.wc` | 从标准输入读取两行，输出字节精确为 `2\n` | 同上 |
| `io.sha256` | 对 `abc` 的摘要与独立实现一致 | 同上 |
| `io.sha256-large` | 对固定的 16 MiB 输入，退出码为零且摘要逐字节匹配。覆盖进程静默算错的回归 | 同上 |
| `rewrite.x18-interrupt` | 测试确认宿主信号发生在 ELF 循环里。当前 Mac 的物理 `x18` 读回 `0`，改写后读回 `12345` | macOS ARM64 原型，独立寄存器实验 |
| `isolation.raw-open` | 对同一个新建文件，正常进程能用原始 Darwin 调用打开，worker 内的同一调用返回 `EPERM` 或 `EACCES` | macOS PoC 和新版 App Sandbox worker |
| `isolation.inherited-fd` | 正常进程能用原始 Darwin 调用读测试传入的 FD 9，worker 内同一 FD 返回 `EBADF` | 新版 macOS worker |
| `isolation.windows-appcontainer` | 同一个 Win32 文件打开调用在普通进程成功，在 AppContainer worker 返回拒绝。直接启动 worker 时检查 AppContainer 令牌 | Windows worker |
| `rootfs.release`、`rootfs.shell`、`rootfs.pipe` | 使用原版 Alpine BusyBox 读取发行号、从 shell 的 stdin 运行脚本和外部命令，验证管道的输出 | 新版 macOS worker 和 Linux chroot 对照 |
| `rootfs.fd-exec` | shell 打开 FD 3，两次启动原版 `cat` 并从同一个 FD 重定向。第一个子进程读到发行号，第二个读到 EOF | 同上 |
| `rootfs.directory`、`rootfs.exit-status` | 在子目录读取相对路径，两次列根目录结果一致，子进程和嵌套 shell 的退出码正确 | 同上 |
| `rootfs.broker-boundary`、`rootfs.missing-interpreter` | 根内绝对软链能解析，越界软链和 `..` 读不到宿主标记，写入失败且原文件未变，缺失 `PT_INTERP` 时启动失败 | 新版 macOS worker |
| `loader.dlopen`、`memory.shared-alias` | 晚加载的 `.so` 返回 `41`、`42`，共享映射互相可见、私有写入彼此隔离 | Linux 原生对照 |
| `memory.subpage-protection` | 同一条写指令能写普通页和 16 KiB 范围内可写的 4 KiB 子页，写相邻只读子页时得到 `SIGSEGV`、`SEGV_ACCERR` 和准确的 `si_addr` | Linux 原生对照，要求 4 KiB 客机页 |
| `memory.revoke-across-threads`、`memory.remap-across-threads` | 写线程继续执行客机代码，另一线程撤销写权限或在原地址换一份映射。写线程随后观测到新权限或新内存内容 | Linux 原生对照 |
| `thread.pthread-tls-join` | 四个 pthread 各自保持 TLS 和虚拟 `x18`，共享计数正确，四个线程均可 `join` | Linux 对照和 macOS App Sandbox |
| `thread.clone-set-clear-tid` | 观测父子双方的 TID 写入，以非私有 `FUTEX_WAIT` 等待子线程退出并清零 | 同上 |
| `thread.futex-value-mismatch`、`thread.futex-timeout` | 值不匹配时得到 `EAGAIN`，无唤醒的等待得到 `ETIMEDOUT` | 同上 |
| `thread.futex-wake-blocked`、`thread.futex-wait-wake-race` | 观测到一次 `WAKE` 返回 1，再以 128 轮竞争检查等待和唤醒是否丢事件 | 同上 |
| `signal.targeted-pending` | 只在目标 TID 排队。同一普通信号合并，`sigtimedwait` 返回正确的发送者信息。不存在的 TID 或错误线程组返回 `ESRCH` | 同上 |
| `signal.targeted-handler` | 目标线程停留在纯计算循环时进入处理器，返回后恢复被打断的 `x18` | 同上 |
| `signal.futex-eintr` | 普通定向处理器中断私有 futex 等待，并向客机返回 `EINTR` | 同上 |

### 运行

Windows 入口需要预先构建。原生 Linux 可通过 `--static-x86-elf` 传入同一个 ELF，测试结果记录 SHA-256。

```powershell
python runtime/legacy/windows/build.py work/windows-runtime
python tests/legacy/elf-runtime/suite.py --backend windows-runtime --windows-dir work/windows-runtime
```

在 macOS 上给测试入口传入 `--crossover-wine` 和 `--crossover-bottle`，即可运行同一批 Windows 执行引擎用例。构建时加 `--engine-test`，bottle 保留映射到宿主根目录的 `Z:` 盘。AppContainer 隔离用例由普通 launcher 在 Windows 上执行。

`--case loader.vdso` 可以单独跑 vDSO。`--vdso-elf` 可将同一个预编译的 ELF 用于 macOS worker 和 Linux 对照，报告会记录其 SHA-256。

`--case fd.proc-reopen` 检查 `/proc/self/fd/N` 重开的权限、独立偏移、共享映射和跨进程 `SCM_RIGHTS`。Windows 默认套件用 `vmia-fd-test.exe` 走独立 VMIA 的桌面启动路径，这个构建的 rootfs 内置同一份测试 ELF。原生 Linux 可以直接编译同一份源码，也可以在 x86-64 上用 `--proc-fd-reopen-elf work/windows-runtime/proc_fd_reopen_x86_64.elf` 运行 Windows 构建生成的同一个 ELF，再比对报告里的 SHA-256。

用 `--case net.tcp-http` 跑原始 socket ABI。Mac 和 Linux 可以用 `--tcp-elf` 复用同一个预编译 ELF。加上各架构的 `node.http-*` 用例可跑原版 Node，需要装有 Node 的对应 Alpine rootfs，Windows 构建需要 `--nodejs`。测试会为 macOS worker 签入网络权限，并给 Windows launcher 传入 `--network`。

新版框架的测试入口会在 `/private/tmp` 构建并签名 worker。Mac 需要 Xcode Command Line Tools 和提供 `rust-lld` 的 Rust 工具链来编译测试 ELF。用 `--static-elf` 在 Linux 和 Mac 传入同一个 PIE，结果记录 ELF 的 SHA-256。

```sh
python3 tests/legacy/elf-runtime/suite.py --backend macos-runtime --control-dir work
```

加入 `--rootfs` 会构建 Alpine 3.21.3 AArch64 的改写配置，再用原版 BusyBox 和 musl 跑 shell、管道和根目录用例。原生 Linux 可以在有 `chroot` 权限的测试环境里加 `--linux-chroot`，使用同一份解包目录对照。

```sh
python3 tests/legacy/elf-runtime/suite.py --backend macos-runtime --control-dir work \
  --rootfs work/mac-linux-smoke/arm64-rootfs
python3 tests/legacy/elf-runtime/suite.py --backend linux-native --linux-chroot \
  --rootfs /path/to/alpine-rootfs --thread-fixtures /path/to/matching-musl-fixtures
```

Python 3.9 或更新。旧版 `macos-poc` 适配器使用归档原型构建的可执行文件、配套的 `interrupt.elf` 和签名配置。测试适配器读取 BusyBox 的 `PT_INTERP` 来准备输入，PoC 通过继承的 FD 接收两个 ELF。改写表绑定到 Alpine 3.21.3 ARM64 样本，入口校验两个 ELF 的 SHA-256。 [原型源码](../../experiments/macos-native-poc/)

从本工作区根目录运行：

```sh
python3 tests/legacy/elf-runtime/suite.py \
  --backend macos-poc \
  --rootfs work/mac-linux-smoke/arm64-rootfs \
  --poc-dir experiments/macos-native-poc \
  --control-dir work \
  --thread-fixtures work/elf-runtime-fixture-build \
  --repeat 5 --json work/elf-runtime-test-results.json
```

线程 ELF 需要与原型的改写表来自同一次构建。见 [多线程实现与验收](THREADING.md) 的构建命令。

在 Linux 上用原生 C 编译器构建并跑独立夹具。加入同架构 Alpine rootfs 后，还会跑 BusyBox 对照。

```sh
python3 suite.py --backend linux-native --repeat 3
python3 suite.py --backend linux-native --rootfs /path/to/alpine-rootfs
```

Linux 对照以 rootfs 中指定的 `ld.so` 直接启动 BusyBox。当前对照用例只使用标准输入和输出。扩展到路径、`execve` 和多进程语义时，Linux 对照应在和客机一致的文件布局里运行。

用 `--list` 查看后端覆盖。用 `--case CASE_ID` 选单项，可以重复指定。每次运行的退出状态分别为 `0`（全部通过）、`1`（用例失败）、`2`（配置或前置条件错误）。JSON 保留每轮用例结果、宿主系统、页大小和客机架构。

macOS 26.0.1 ARM64 的 15 项用例各跑 10 轮，共通过 150/150。三项定向信号用例额外各跑 50 轮，同样通过 150/150。ARM64 Linux 使用相同的 ELF 和 musl 跑过线程和信号对照。`dlopen` 和共享文件映射仍只接入 Linux 对照。定向信号的覆盖和限制见 [多线程实现与验收](THREADING.md)。

## 先补用例，再扩实现

| 顺序 | 用例 | 要断言的行为 | 当前进度 |
| --- | --- | --- | --- |
| 1 | `loader.static-entry`、`loader.static-pie` | 无 `PT_INTERP` 的 ELF 从自己的入口启动。输入 `ok` 时输出 `static entry ok` 并返回 `23`。错误参数、非零 `BSS` 和写失败使用不同退出码 | 静态 PIE 已接入新版 macOS worker。固定地址变体目前由 ARM64 Linux 提供对照 |
| 2 | `loader.musl`、`rootfs.missing-interpreter` | 从客机 rootfs 解析 BusyBox 的 `PT_INTERP`。解释器齐全时进入 musl，缺失时报告装载失败 | 已接 Alpine 的原版解释器，通用动态映像待接入 |
| 3 | `loader.dlopen` | 启动后首次装载独立 `.so`，`dlsym` 找到函数，调用两次读写 `.data` 得到 `41` 和 `42`。另做带 `x18` 的 ARM64 变体，确认晚加载也走改写 | 已接 Linux 对照，待接 ELF runner |
| 4 | `memory.shared-alias` | 同一文件两个 `MAP_SHARED` 映射互相可见，`MAP_PRIVATE` 私写后独立，关闭 FD 后映射仍可用 | 已接 Linux 对照，待接 ELF runner |
| 5 | `memory.pages-and-permissions` | 先测同一指令访问不同子页和跨线程映射变更。随后补跨页访问、`MAP_FIXED_NOREPLACE` 的 `EEXIST` 和失败后内容不变 | 前三项已接 Linux 对照，待接 ELF runner |
| 6 | `process.fork-x86-64`、`process.exec-x86-64` | 父子返回值、私有页和共享页、共享文件偏移、退出码和 `FD_CLOEXEC` 规则 | x86-64 已有独立用例，Windows 接入静态 ELF 的 `execve` |
| 7 | `rewrite.generated-code-x86-64` | 运行时生成的代码在可执行前走对应处理路径。验证生成、改写和重复发布 | Linux 对照通过，Windows 能定位到首次发布失败 |

多线程实现顺序和后续 `clone`、TID、信号用例见 [多线程实现与验收](THREADING.md)。

### epoll 和 eventfd 跨平台对照

`fd.epoll-eventfd-aarch64` 是无 libc 的 Linux ELF。它检查另一客机线程能推进阻塞的 `epoll_pwait`、`eventfd` 读取和管道读取，也覆盖空队列超时、管道 HUP、计数器饱和和信号量读。它关闭已注册的 FD，保留一个 `dup` 引用，在相同 FD 号上注册新计数器，再验证最后一个旧引用关闭后没有旧事件。用 `--fd-events-elf` 在两个后端传入同一文件，JSON 记录 ELF 的 SHA-256。

### 运行时实例

`instance.unix` 使用一个无 libc 的 Linux ELF。测试检查同名 Unix socket 的实例隔离、peer UID/GID、跨 worker 的 `SCM_RIGHTS` 文件偏移和 `FD_CLOEXEC`、PTY slave 描述符传递、终端模式、`readv` 以及 `ppoll` 超时与唤醒。进程部分覆盖继承控制终端、新会话、切换前台组、跨会话拒绝、主端关闭后解绑和实例退出时清理后代。ARM64 用例还通过 `SA_SIGINFO` 校验自发信号的发送者、阻塞后解封、`rt_sigreturn` 恢复寄存器和信号掩码，以及 `wait4` 的信号退出状态。Linux 对照使用 `chroot`、原生 PTY 和相同的 ELF。

```sh
python3 tests/legacy/elf-runtime/suite.py --backend macos-runtime --case instance.unix
sudo python3 tests/legacy/elf-runtime/suite.py --backend linux-native --case instance.unix
```

用 `--instance-elf` 在两个 ARM64 后端传入同一个编译产物，JSON 报告记录其 SHA-256。

```sh
python3 tests/legacy/elf-runtime/suite.py --backend macos-runtime \
  --case fd.epoll-eventfd-aarch64 --fd-events-elf "$elf" --repeat 30 --json /tmp/elf-fd-macos.json
python3 tests/legacy/elf-runtime/suite.py --backend linux-native \
  --case fd.epoll-eventfd-aarch64 --fd-events-elf "$elf" --repeat 30 --json /tmp/elf-fd-linux.json
```

省略 `--fd-events-elf` 时，测试会从共享源码构建 ELF。当前用例在签名的 macOS worker 和原生 ARM64 Linux 各通过 30 轮。 [夹具源码](fixtures/fd_events.c)

### macOS syscall 入口桩和原版 Node/V8

`syscall.veneer-aarch64` 用同一个真实 Linux ELF 跑两种 `getpid` 调用点，各执行 50,000 次。入口桩热循环只有 4 次用于校验和退出的信号分派，信号路径共 50,004 次。Apple Silicon macOS 26.0.1 上 10 轮中位耗时约为 2.7 ns 和 8.2 µs 每次。计时包含循环和校验指令，测量范围是这个 ELF 的 syscall 调用点。回归断言分派次数、寄存器与条件标志、不同 syscall 号的回退、fork 后的 PID，以及独立的随机数和时钟检查。

```sh
python3 tests/legacy/elf-runtime/suite.py --backend macos-runtime \
  --case syscall.veneer-aarch64 --repeat 10 --json /tmp/elf-syscall.json
```

Node 用例需要原版 Alpine 3.21.3 AArch64 rootfs，再装入 `nodejs-22.23.5-r0` 及依赖。macOS 构建还需要与 rootfs 内 `libcrypto.so.3` 匹配的 `openssl-dbg`，本轮在 rootfs 副本中使用 Alpine 签名的 OpenSSL 3.3.7-r2 软件包。两端使用相同的 `/usr/bin/node`，报告记录其 SHA-256。

```sh
python3 tests/legacy/elf-runtime/suite.py --backend macos-runtime --rootfs "$rootfs" \
  --case node.version-aarch64 --case node.eval-aarch64 \
  --case node.v8-jitless-aarch64 --case node.v8-jit-aarch64 --json /tmp/elf-node-macos.json
sudo python3 tests/legacy/elf-runtime/suite.py --backend linux-native --linux-chroot --rootfs "$rootfs" \
  --case node.version-aarch64 --case node.eval-aarch64 \
  --case node.v8-jitless-aarch64 --case node.v8-jit-aarch64 --repeat 3 --json /tmp/elf-node-linux.json
```

`node.version-aarch64` 检查 Node 版本。两个求值用例分别检查默认模式和 `--jitless` 的 `40+2` 输出与退出码。JIT 用例要求 TurboFan 完成优化编译、JavaScript 三个校验值一致、编译后的 Wasm 函数返回 `42`，并记录 `--jitless` 对照的耗时。四项用例通过显式的 `--case` 启用。

### Alpine Python3

在对应架构的 Alpine 3.21.3 rootfs 安装原版 `python3`。macOS 还需要与 `libcrypto3`、`libssl3` 同构建版本的 `openssl-dbg`。回归使用 Alpine CPython 3.12，报告记录实际运行的 ELF SHA-256。

```sh
python3 tests/legacy/elf-runtime/suite.py --backend macos-runtime --rootfs "$arm64_rootfs" \
  --case python.eval --case python.script --case python.stdlib
python3 runtime/legacy/windows/build.py "$windows_dir" --alpine-rootfs "$x86_rootfs" --python3 --engine-test
python3 tests/legacy/elf-runtime/suite.py --backend windows-runtime --windows-dir "$windows_dir" \
  --rootfs "$x86_rootfs" --crossover-wine "$wine" --crossover-bottle "$bottle" \
  --case python.eval --case python.script --case python.stdlib
sudo python3 tests/legacy/elf-runtime/suite.py --backend linux-native --linux-chroot --rootfs "$rootfs" \
  --case python.eval --case python.script --case python.stdlib
```

`python.script` 用文件路径启动标准库自带的 JSON 工具。`python.stdlib` 通过 stdin 运行跨平台回归脚本，验证目录枚举、文件读取、随机数、哈希、SSL、内存 SQLite 和线程，并在线程内首次导入 C 扩展。

### Alpine CLI 工具

在对应架构的 Alpine 3.21.3 rootfs 安装 `ripgrep`、`vim` 和 `tmux`。Windows 先用 `--cli-tools` 构建，CrossOver 还需要 `--engine-test`。

```sh
python3 tests/legacy/elf-runtime/suite.py --backend macos-runtime --rootfs "$arm64_rootfs" \
  --case cli.rg --case cli.vim --case cli.tmux-version
python3 runtime/legacy/windows/build.py "$windows_dir" --alpine-rootfs "$x86_rootfs" --cli-tools --engine-test
python3 tests/legacy/elf-runtime/suite.py --backend windows-runtime --windows-dir "$windows_dir" \
  --rootfs "$x86_rootfs" --crossover-wine "$wine" --crossover-bottle "$bottle" \
  --case cli.rg --case cli.vim --case cli.tmux-version
```

Linux 对照使用 `--backend linux-native --linux-chroot --rootfs "$rootfs"`。加上 `--case cli.tmux-session` 会启动真实 tmux 服务端，Linux 环境需可用的 `/dev/ptmx` 和 `/dev/pts`。可以在安装了相同软件包和 Python 的 Alpine 容器中用 `--rootfs /` 直接运行。macOS 用例为整组 tmux 命令共用一个实例。用例在 `kill-server` 后再次查询会话，确认服务端已退出。

### 优先验证会改变架构的行为

| 优先级 | 最小复现 | 失败后调整哪里 |
| --- | --- | --- |
| P0 宿主进程边界 | 在原生 Windows 跑 `isolation.windows-appcontainer`，与 macOS 的宿主文件拒绝和未授权描述符测试对照 | 优先修正 worker 启动、继承句柄和 broker 能力模型。客机隔离依靠宿主进程边界 |
| P0 寄存器和异常 | 先在原生 Windows 跑 red zone 探针。再覆盖持有 XMM/YMM 数据的客机遇到异步信号，以及 `sigaltstack` 上的跨页故障、`si_addr` 和恢复执行 | 同步陷出损坏上下文时，把 syscall 和 TLS 热路径移到 AOT 入口桩，由运行时先切栈。异步事件和客机故障要求能恢复精确客机 PC 与寄存器的后端 |
| P0 地址空间 | 复用子页权限和跨线程撤销用例，补一条跨 4 KiB 页的非对齐访存，以及同一后备页的两个地址上的共享 futex | 让地址空间记录客机页权限和后备对象。宿主页粒度或别名语义不匹配时，这部分改走软件 MMU |
| P0 多线程 `fork` | 复用 x86-64 `fork` 的绝对指针、共享页和 FD 偏移断言，再加另一个存活线程，验证子 worker 只继承调用线程 | 子 worker 从客机地址空间和进程状态创建。固定地址难以恢复时，由软件 MMU 保持客机虚址 |
| P0 跨架构内存序 | 用同一份 x86-64 ELF 在原生 x86-64 和 ARM64 翻译后端跑消息发布、fence 和带 `lock` 的原子读改写用例。断言客机模型禁止的结果始终不出现 | 让翻译后端负责客机内存序和原子性。可以依据宿主能力选择屏障或相应的硬件模式 |
| P1 动态链接 | 先启动带独立 `DT_NEEDED` 的程序，再从已经运行的四个线程中 `dlopen` 一个带 TLS 的 DSO | 将可执行页的装载、改写和 TLS 模块注册作为同一条路径，也给 glibc 的 IFUNC 和 CPU 特性协商留出测试入口 |
| P1 JIT | 跑 `rewrite.generated-code-x86-64` 的两次发布。下一例覆盖已经生成的代码跨越需要适配的 TLS 指令 | 让 `mprotect` 触发代码发布和缓存失效，必要时由按需翻译后端执行。客机写入与可执行映射由统一的内存策略协调 |
| P1 图形 | 先让 SDL/EGL 小程序创建窗口、呈现一帧、处理尺寸变化和退出事件。记录画面校验和以及每帧的跨边界次数 | 用客机图形协议和宿主图形后端连接，单独验证缓冲区所有权、同步和复制开销 |

当前 red zone 探针在 Linux 对照和 CrossOver 通过。原生 Windows 与异步恢复是下一阶段的判定条件。JIT 探针在 Linux 对照通过，CrossOver 在第一次 `mprotect(RX)` 返回错误。

### macOS JIT 双映射和跨线程失效

```sh
python3 tests/legacy/elf-runtime/suite.py --backend macos-runtime \
  --case rewrite.jit-alias-macos --case rewrite.jit-cross-thread-macos --repeat 20
```

这两个用例通过 `ELFRUN_BUILD_JIT_PROBE=1` 启用 `--jit-probe` 入口，保留最初的宿主机制对照。这个入口直接运行 [原型夹具](fixtures/jit_alias_macos.c)，在两个宿主 pthread 上测试已知的 AArch64 指令和显式提交的 32 位写入。

两个逻辑地址映射同一个匿名后备对象。RX 地址在宿主上是只读数据，翻译出的指令从独立的 `MAP_JIT` 区执行。首次发布后，worker 对整个 16 KiB 写别名加保护。受控写入触发宿主保护故障，worker 按后备对象中的 4 KiB 偏移推进对应版本，再暂时恢复写权限完成写入。执行入口只重发版本落后的槽，并同步指令缓存。原型用一把锁串行化改写、发布和短函数执行，便于验证版本和在途代码的生命周期。

### 真实 Linux ELF 的 JIT 失效和执行租约

`rewrite.elf-jit-shadow-aarch64` 覆盖原版 Node 用到的匿名页 `mprotect(RWX)` 路径。ELF 验证了逻辑 PC、`BL` 的返回地址、字面量加载、跨页跳转，以及撤销权限后拒绝执行。它还让一个线程在旧代码里等待，另一个线程改写旧线程尚未执行的指令。macOS 断言后续调用使用新影子，在途调用仍返回旧值。另两个分支验证 `MAP_FIXED` 把已执行过的匿名页替换为保护页，以及该页重新填入代码后的跨页执行。原生 ARM64 Linux 运行同一 ELF 对照这些行为。

同一用例还对照匿名 `RX` 和 `RWX` 调用。确定性随机序列在两个页上的 512 个入口之间切换，覆盖 ELF 调用和生成代码的尾调用。测试核对 131,072 次调用的返回值和寄存器状态，交替用 `mprotect` 和 `MAP_FIXED` 重新发布。对抗分支覆盖查表碰撞、不可写栈、正在执行时重写、`munmap` 和 `MADV_DONTNEED`。报告分别记录慢路径准入次数和墙钟时间。

`fixtures/bun_jsc_jit.js` 为 Bun 的独立对照。它验证带不同对象形状的优化编译、32 位结果和 Wasm 加法。可用 Linux ARM64 的 Bun 对同一份脚本运行默认模式及 `BUN_JSC_useJIT=false`，对照各自输出的 checksum。

原版 Bun 1.3.10 ARM64 musl ELF 通过固定地址后端在 macOS worker 中执行。musl 在客机内完成共享库映射和动态链接，Bun 从 broker 读取 `/dev/urandom`，并通过 `timerfd` 集成到 epoll。回归校验发行版 ELF 的 SHA-256，检查 `--version`、三组 JS 校验值、DFG 编译和 Wasm 返回值。每轮记录进程启动到退出的墙钟时间。带运行时扩展的 Unicorn 同时报告 RWX 写入检查数，以及这些写入实际撤销的翻译块数，每次运行都要求两项为正。

在 Alpine ARM64 rootfs 中准备原版 `/usr/bin/bun`、musl、`libstdc++.so.6` 和 `libgcc_s.so.1`。按运行时 README 中的 Unicorn 2.1.4 构建步骤应用扩展，使用下列命令执行 macOS worker 回归和原生 ARM64 Linux 对照。

```sh
python3 tests/legacy/elf-runtime/bun_jsc.py --rootfs "$bun_rootfs" \
  --unicorn "$unicorn" --repeat 2 --json "$mac_report"
python3 tests/legacy/elf-runtime/bun_jsc.py --bun "$bun" --repeat 2 --json "$linux_report"
```

在本机的 Apple Silicon macOS worker 和 ARM64 Linux 对照中，三组种子各运行两轮，结果全部通过。macOS 每次记录 10,795 至 11,601 次 RWX 写入检查和 40 至 42 个实际失效的翻译块。整条命令的中位耗时分别为 8.25 秒和 42.1 毫秒，包含进程启动、DFG 编译、JS 执行和 Wasm。样本有调度波动。

两条命令都支持 `--phases`。这个模式从宿主启动命令计时到收到首条 JS 输出，再从客机内部计时 DFG 预热、混合对象形状的校验和 Wasm。稳态部分使用相同的整数运算和固定对象形状，先训练两轮，然后测三轮，每轮 262,144 次调用。基准保留函数调用，验证每轮的结果，并要求被测循环在计时前已完成 DFG 编译、计时结束后 DFG 计数一致。

同一 Bun ELF 在两端各完成六次分段测试。macOS worker 从启动到首条 JS 输出的中位数为 925 毫秒，ARM64 Linux 为 22.9 毫秒。DFG 预热中位数分别为 1.02 秒和 12.2 毫秒，稳态中位数为每次迭代 957 纳秒和 14.3 纳秒。计时样本和原始写入、失效计数保存在报告中。

`loader.fixed-arm64` 用同一个固定地址 ELF 覆盖写入快路径的权限和缓存边界。它复用同一条写指令，检查跨页写入、页改为只读后的同页和跨页故障、RW 页提升为 RWX 后首次执行和改写，以及通过 `MAP_FIXED` 替换代码后继续写入普通数据。带运行时扩展的 worker 还要报告这次改写实际撤销了翻译块。

同一个 ELF 的 `thread-budget` 用例让两个线程靠原子读写握手。父线程在跨过数个调度片后校验含前向分支的循环计数，两个线程也分别校验自己的 `x18`。支持折叠统计的 worker 必须实际折叠前向分支。`protection` 先执行含前向分支的写入，再撤销数据页的写权限，检查客机故障恢复到目标块中那条写指令的真实地址。

同一个 ELF 还预热一条跨页直接分支，并单独修改目标页。目标页改为 RW 时，重走该分支应触发取指故障。改写后恢复 RX 时，同一条分支必须执行新代码。

寄存器对用例覆盖同页的 8 字节对齐访问、前后索引写回、非对齐访问、目的寄存器与地址重叠及零寄存器写入。跨页用例先以原权限访问成功，再让第二个地址触发读或写故障。macOS worker 必须报告该地址和对应的 `LDP/STP` 指令 PC。RWX 用例在同一条 `STP` 上改写两段已经执行过的代码，并验证两个入口都返回新值。

跳转回归复用同一条 `BR` 在两个可执行页之间来回跳转，再改写其中一个页内的前向分支目标。它检查 RWX 改写后执行新代码，`MAP_FIXED` 替换成 RW 后触发取指故障，以及同一地址重新发布后执行新映射里的代码。

`hot-trace` 先让一个 `B.cond` 学习常走的一边，再反转后校验退化和重训。它还在 RWX 页改写热路径指令与分支自身，检查失效后按新指令执行。`alternating` 交替执行两条边，要求训练在有限样本内结束且没有发布特化区域。 [轨迹模型](../../../runtime/legacy/TRACE_COMPILATION.md)

在同一台 Mac 上，用链接同一份 Unicorn 的两个 worker 对照普通私有数据页是否启用直接写入。单页 `STR` 循环的线程 CPU 时间中位数从每轮 40.3 ns 降到 5.63 ns。原版 Bun 的三个种子中有两个热循环更快，线程 CPU 时间中位数从每轮 1,226 ns 降到 633 ns。并发宿主负载下的启动到退出墙钟结果波动较大。

固定地址后端的计数来自 Unicorn 翻译缓存。原生 `MAP_JIT` 路径仍在验证固定地址重定位，Bun 的 JSC 初始化会比较保存在数据段的绝对地址和运行时计算出的地址。

macOS worker 默认对私有匿名 RWX 源页启用写监控。客机保留逻辑写权限，准入代码缓存时宿主页设为只读。写入权限故障先撤销快入口，再开放源页，最后重试原来的机器指令。下一次调用在源页重新只读后取快照并发布新版本。检测覆盖原生标量、SIMD 和原子写指令，覆盖生成代码自身的写入，也覆盖省略 cache flush 的改写。

实际宿主访问客机内存时暂停布防并撤销受监控入口。阻塞 I/O 使用宿主缓冲区，释放进程锁时暂停这段宿主访问，重新取锁后在写回客机前恢复。futex 等待只读取客机字，返回后的信号投递仍进入宿主访问保护范围。这样后台等待线程允许其他线程继续使用写监控。`ELFRUN_CODE_WRITE_WATCH=0` 可运行逐次检查源字节的性能对照。

`rewrite.elf-jit-batch-aarch64` 的 `adversarial` 分支覆盖字节、半字、64 位、独占原子写、跨宿主页的 STP 和 SIMD 写、pipe/read 写入代码页、生成代码改写代码页、同一宿主页上两个写入者竞争。macOS 另测无权限切换、无 cache flush 的改写，以及已监控页撤销逻辑写权限后返回 `SIGSEGV`。正常调用与修改后调用都检查返回值。

2026-12-02 的 16 KiB macOS worker 中，同一 ELF 持续保持 RWX，16 轮改写、131,072 次热调用产生 36 次慢路径和 31 次写入故障，关闭监控后为 131,106 次慢路径。802 个版本的扩容分支产生 804 次慢路径和 799 次写入故障。发布的旧影子保留至 exec，页监控按宿主页粒度撤销入口，旧版本回收仍待实现。

原版 Alpine ARM64 Node.js 22.23.5 在同一 worker 中完成两轮 `40+2` 求值和 TurboFan、Wasm、jitless 对照。ELF SHA-256 为 `27fb13fc61aba64ea73df9f34afbcf0b3a0682ddef3a8dc0aaaf1e596afad454`。两轮 JIT 都记录 3 个受监控页、2 次写入故障、5 处入口链接、2 次 TurboFan 完成，Wasm 返回 42。`node.v8-jit-aarch64` 现在断言原版 Node 实际触发了写监控，同时保存运行时计数。复跑命令如下。

```sh
python3 tests/legacy/elf-runtime/suite.py --backend macos-runtime --rootfs "$node_rootfs" \
  --case node.eval-aarch64 --case node.v8-jit-aarch64 --repeat 2 --json "$report"
```

`rewrite.elf-jit-batch-aarch64` 模拟 JSC 的页写入者计数。主线程打开两页，另一个线程打开第二页。主线程结束后第一页可重新封成 RX，第二页保持 RWX，直到最后一个写入者退出。同一个 ELF 主动交错这 16 次写入，并通过同一处调用点执行 131,072 次。另一个分支直接写已封页的代码，要求返回 Linux `SIGSEGV`。

macOS 同时构建带 144 MiB BSS 的版本，验证 ELF 文本到执行影子超过 ARM64 直接分支范围时，靠近 ELF 的入口仍能让热调用走快路径。

单进程容量回归还编译 `-DBATCH_EPOCHS=400 -DBATCH_CALLS=64`，验证 802 个版本和 25,600 次热调用。worker 预留 1 GiB 虚拟地址，每 64 个版本按需追加一块描述符和执行页。每块持有附近的入口桩，支持跨越 ARM64 直接分支范围。已发布版本保留到 exec，供在途线程继续执行。当前实现仍有虚拟预留上限，长期运行所需的旧版本回收还需实现。

```sh
python3 tests/legacy/elf-runtime/suite.py --backend macos-runtime \
  --case rewrite.elf-jit-batch-aarch64 --repeat 2
```

真实 JSC shell 可以用同一份 JS 负载对照页权限。对 Bun WebKit 提交 `260715a0e77977c474982a6ab55253d77a6bd466` 应用 [实验补丁](jsc-seal-pages.patch)，用 `PORT=JSCOnly`、`ENABLE_STATIC_JSC=ON`、`USE_BUN_JSC_ADDITIONS=ON` 和 C++ 编译定义 `ENABLE_MPROTECT_RX_TO_RWX=1`、`ENABLE_AOT=0` 构建 `jsc` 目标。`ELFRUN_JSC_SEAL_PAGES=1` 启用 `ExecutableAllocator` 的批量写入协议。脚本在串行和并发 JIT 编译设置下各比较三组种子、优化编译结果和 Wasm，并用 `strace` 核实 RWX 与 RX 的切换。常规 Bun 和实验 JSC shell 共享 `fixtures/jsc_jit_workload.mjs`。

```sh
python3 tests/legacy/elf-runtime/jsc_publish.py --jsc "$jsc" --json "$report"
```

构建使用 Clang、CMake、Ninja、Python、Ruby、Perl、Node、ICU 和 libunwind 开发包。应用补丁后可按以下配置构建同一个实验 shell。

```sh
cmake -S "$webkit" -B "$build" -G Ninja -DPORT=JSCOnly \
  -DENABLE_STATIC_JSC=ON -DUSE_BUN_JSC_ADDITIONS=ON \
  -DCMAKE_C_COMPILER=clang -DCMAKE_CXX_COMPILER=clang++ \
  -DCMAKE_BUILD_TYPE=Release -DCMAKE_CXX_FLAGS_RELEASE='-O1 -DNDEBUG' \
  '-DCMAKE_CXX_FLAGS=-DENABLE_MPROTECT_RX_TO_RWX=1 -DENABLE_AOT=0'
ninja -C "$build" -j 8 jsc
python3 tests/legacy/elf-runtime/jsc_publish.py --jsc "$build/bin/jsc" --repeat 3 --json "$report"
```

2026-12-02 的 ARM64 原生 Linux 对照通过 36 次计时运行和 4 次跟踪运行。宿主页为 4 KiB，所有种子的 checksum 一致，DFG 编译次数为 1，Wasm 返回 42。以下中位数包含进程启动和整份负载。

| 编译设置 | 持续 RWX | 批量封页 RX | RX 开页 / 封页次数 |
| --- | --- | --- | --- |
| 串行 | 25.186 ms | 25.953 ms | 468 / 468 |
| 并发 | 20.456 ms | 23.637 ms | 428 / 428 |

持续 RWX 的额外开页、封页次数均为 0。初次对照的并发耗时中位数为 RWX 20.147 ms、RX 19.688 ms，短负载存在测量波动。这里验证了真实 JSC 的页写入协议和正确性，macOS worker 内的真实 JSC 性能仍需单独测量。

实验补丁修复了三处启动问题。环境变量改用 `ELFRUN_JSC_SEAL_PAGES`，避开 JSC 自身的配置变量解析。持续 RWX 模式的初始代码池同时开启写权限。ARM64 `LinkBuffer` 的普通堆临时缓冲区跳过封页，实际 JIT 写入范围要求完整落在代码池内。报告保存 shell 和 JS 摘要、每次输出和耗时、权限切换计数及原始 `strace` 目录。

```sh
python3 tests/legacy/elf-runtime/suite.py --backend macos-runtime \
  --case rewrite.elf-jit-shadow-aarch64 --repeat 30
python3 tests/legacy/elf-runtime/suite.py --backend linux-native \
  --case rewrite.elf-jit-shadow-aarch64 --repeat 30
```

```sh
python3 tests/legacy/elf-runtime/suite.py --backend macos-runtime \
  --case rewrite.elf-jit-alias-aarch64 --case rewrite.elf-jit-inflight-aarch64 \
  --case rewrite.elf-jit-hot-aarch64 --repeat 10 --json work/macos-elf-jit-fast-results.json
```

[ELF 夹具](fixtures/jit_alias_aarch64.S) 走常规的 `elfrun run`。Linux `memfd_create` 在沙箱内获得一个立即解除目录链接的临时文件。两个 guest `MAP_SHARED` 地址用设备号和 inode 匹配后备对象。两个宿主映射都是只读且不可执行，worker 另持有一个 RW 数据映射和同一 `MAP_JIT` arena 里的独立执行槽。

Darwin 报告写故障后，worker 从保存的 PC 取 `STR` 或 `STUR` 指令，用操作数宽度、基址和立即数还原写入的完整区间。对于跨边界的 8 字节写入，一个故障会让两个 4 KiB 槽同时失效。重放经内部 RW 映射完成，客机可写别名所在的 16 KiB 宿主页继续受保护。测试检查页失效和重新发布日志，也检查 RX 写入、未知存储形式和不受支持的生成代码都会以客机 `SIGSEGV` 退出。

第一次 `memfd_create` 成功后，worker 趁唯一的客机线程还在 syscall 分派中，把可达的静态 `BLR x0` 到 `BLR x29` 改写成分派桩调用。命中时，分派桩在短临界区内取得版本引用，执行 `isb` 后直接调用 `MAP_JIT` 槽，返回时原子释放引用。首次执行和失效后的空入口走原 RX 地址的取指故障。常规间接调用退回原目标，保留输入寄存器和标志。原生 `BR` 和超出直接分支距离的调用通过取指故障路径执行。 [Arm 跨线程指令同步](https://developer.arm.com/community/arm-community-blogs/b/architectures-and-processors-blog/posts/caches-self-modifying-code-working-with-threads)

写入使旧版本脱离入口表，新调用可立刻发布到另一槽。最后一个执行者返回后才回收旧槽。线程用例先预热旧入口，再让子线程从快路径进入。断言包含实际返回值、在途时不同的槽、退役槽复用，以及 602 次发布只有 602 次取指陷出。ARM64 Linux 对照运行双映射和权限用例。

热循环在各代首次执行之后开始计时。快路径整个进程只有 2 次取指陷出，显式使用 `BR` 的对照包含 65,538 次。两组循环从客机硬件计时器读取经过时间，按每调用纳秒写进 JSON。陷出次数是回归判定条件，耗时作为微基准记录。

此入口覆盖一个 16 KiB 共享后备对象、4 KiB 缓存粒度、标量立即数存储和两个受验证的 AArch64 叶函数形式。线程入口覆盖共享地址空间的 `clone` 子集。全局客机页大小和 `AT_PAGESZ` 沿用 16 KiB 宿主设置。

### 同一个 ELF 验收不同访存后端

1. 原生 Linux 记录 4 KiB 页的结果，优先用同一个 ELF 在其他后端复跑。
2. 硬件映射和软件 MMU 共用客机映射的权限、后备对象和生命周期。切换执行后端时继续使用同一个客机 PC、寄存器和地址空间。
3. 纯软件模式和混合模式都要通过语义用例。混合模式再通过后端诊断确认普通页走直接映射，混合权限的子页走软件检查。相同的输出只验证语义，路径选择由后端诊断验证。
4. 变更权限或重映射时，运行时要让其他线程放弃旧的翻译和后备地址。跨线程用例让写线程在变更期间持续执行客机指令，变更完成后立即通过原来的指令地址再次访问。

在 ARM64 Linux 的 4 KiB 页环境里，从本目录构建可在不同后端复用的静态 ELF：

```sh
cc -O2 -Wall -Wextra -Werror -static -pthread \
  fixtures/memory_permissions.c -o "$build_dir/memory_permissions"
"$build_dir/memory_permissions" subpage
"$build_dir/memory_permissions" revoke
"$build_dir/memory_permissions" remap
```

同一个静态 ELF 已在 ARM64 原生 Linux 和 Unkernel 的 Node/Wasm 后端通过这三个入口。macOS 原型的混合访存路径待实现。

在 Linux 上可单独编译下一阶段的两个 fixture，先记录对照结果。下面的相对路径从本目录出发，`build_dir` 指向独立工作目录：

```sh
cc -O2 -fPIC -shared fixtures/dlopen_library.c -o "$build_dir/libfixture.so"
cc -O2 fixtures/dlopen_main.c -ldl -o "$build_dir/dlopen_main"
cc -O2 fixtures/mmap_alias.c -o "$build_dir/mmap_alias"
"$build_dir/dlopen_main" "$build_dir/libfixture.so"
(cd "$build_dir" && ./mmap_alias)
```

两行期望输出分别为 `dlopen: 41 42` 和 `mmap: shared=42 private=99`。应同时断言退出码为零。

在 ARM64 Linux 上可单跑静态入口对照，或编译同一个静态 ELF 交给其他后端：

```sh
python3 suite.py --backend linux-native --case loader.static-entry
cc -O2 -nostdlib -static -no-pie -Wl,-z,max-page-size=16384 \
  fixtures/static_entry_aarch64.S -o "$build_dir/static_entry"
"$build_dir/static_entry" ok
```

这个用例故意以 `23` 表示成功，参数错误时返回 `71`。入口测试需要检查两个退出码。

### 平台验收

- **Linux 原生**提供相同 ISA 下的语义对照。原生结果和运行时结果使用同一份 fixture 源码，尽量使用同一份产物和 rootfs。
- **macOS ARM64**在普通签名的 App Sandbox 进程里运行，环境保持生产配置，无 `Hypervisor.framework`。单独测试寄存器、16 KiB 宿主页和 raw syscall 隔离。
- **Windows x86-64**采用相同 Linux 语义用例，换成 x86-64 产物。Windows 后端接入后，在关闭硬件虚拟化的机器上验证 AppContainer 拒绝未经授权的宿主访问。
- **性能**独立采样并保存原始数据。启动和 `dlopen` 耗时、计算、访存、系统调用、密集 `x18` 的改写开销分开测。先校验结果，然后比较多轮中位数。功能套件不按性能波动判失败。
