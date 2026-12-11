# Android 设备与用户态验证

devfs 提供 `/dev/ashmem`、`/dev/binder`、`/dev/hwbinder` 和 `/dev/vndbinder`。设备由 VMIA 的 guest 内核实现，宿主无需安装 Android 设备驱动。

ashmem 在 tmpfs 的匿名 inode 上保存区域大小、名称和保护掩码。每次打开新区域，复制描述符或传递 FD 时共享原有的区域。映射保留第一次创建时允许的访问权限，已有的可写映射可以继续写。支持 pin、unpin 和管理员显式清除未 pin 的页。尚未接宿主内存压力回收。

Binder 的三个 context 分开注册 context manager。每个打开文件对应一份事务缓冲区和实例内的 endpoint。工作进程通过实例共享表投递事务和通知，接收方把数据写入自己的缓冲区，guest 以只读映射访问。实现覆盖 64 位协议、同步调用及回复、单向调用、标准 Binder 对象和句柄转换、FD 传递及基础死亡通知。FD 复用 tmpfs 的描述符传递和实例 broker 的句柄保留，也可转交实例内的 Unix socket 端点。事务池目前限制为 64 笔，每笔最多 256 KiB。scatter-gather 支持间接缓冲区及父缓冲区指针修正。FD 数组、SELinux transaction context、内核按需扩展 looper 线程池、binderfs 和活动设备的快照恢复尚未支持。

Linux ARM64 用 `--debug aarch64-4k` 运行需要 4 KiB 页的 guest。Apple Silicon macOS 用 `--engine hv --debug aarch64-4k`。guest 的 Stage 1 采用 4 KiB 页，Hypervisor.framework 的 Stage 2 映射仍采用 16 KiB 宿主页。Stage 1 页表分别控制每个 4 KiB 页的读写与执行权限，文件共享映射保留同一个后备对象。进程可以在 64 KiB 到 4 GiB 之间显式映射，普通分配用 8 GiB 高地址窗口。exec 时高地址窗口按实例的 `vm.mmap_rnd_bits` 设置重新选址，fork 保留父进程地址。目前 macOS 的 4 KiB HV 模式没有快照支持。ELF 装载接受只执行的 PT_LOAD。

Hypervisor.framework 固定宿主文件页时要求宿主映射可写。immutable 文件的内容在实例的生命周期内固定，因此只读共享映射可以在宿主用私有视图，guest 仍保留它的共享映射标志及文件身份。可写共享映射继续直接使用后备文件。

`tests/android/devices.c` 由 Linux guest 测试编译运行，检查 ashmem 跨映射读写、pin/purge 和 Binder 跨进程往返与 FD 传递。`tests/android/servicemanager.sh` 另外使用 rootfs 中的 Android `servicemanager` 和 `service list` 检查实际 Bionic 客户端与服务端。ReDroid 10 ARM64 的 `system/apex` 已展开，运行前在 `/apex` 下按模块名链接；`com.android.runtime.debug` 应对应 `/apex/com.android.runtime`。

## init 使用的文件系统

`/dev` 的新目录、文件、链接和 socket 由实例共享的 tmpfs 保存，预置设备和 PTY 仍经各自的设备接口打开。`security.selinux` 随 tmpfs inode 保存，由具备 `CAP_SYS_ADMIN` 的 guest 进程写入。FD 上的扩展属性操作直接访问该 inode，硬链接、改名、解除链接和跨进程传递 FD 都不会换掉它。也支持 tmpfs 上的 `user.*` 和 `trusted.*`。标签可随 tmpfs 快照保存。VMIA 目前没有 SELinux 策略引擎。

`mount("tmpfs")` 创建独立的 tmpfs，支持通过符号链接定位目标，以及 `mode`、`uid`、`gid`、`size`、`nr_blocks` 和 `nr_inodes` 选项。惰性卸载会从路径查找中摘除挂载树。已打开的 FD 和工作目录继续持有原挂载的 inode。

`unshare(CLONE_NEWNS)` 为调用线程复制文件系统上下文和挂载表。fork 继承调用线程的挂载视图，线程的 cwd、umask 和根目录遵循 CLONE_FS 的共享关系。shared peer group 在实例范围内发布 mount 和 umount，slave 接收上游事件。当前最多容纳 16 个挂载命名空间。命名空间 inode 可通过 `/proc/PID/ns/mnt` 查看，尚不支持 `setns` 或 `clone(CLONE_NEWNS)`。

bind 支持 immutable 启动挂载和实例共享 tmpfs 里的目录。tmpfs bind 持有原 inode，允许两个挂载点访问同一份数据。文件 bind、带子挂载的递归 bind、挂载堆叠和挂载命名空间快照尚未实现。

`tests/android/init_fs.c` 检查 `/dev` 的标签、目录挂载、跨进程访问 inode、卸载后的 FD 和工作目录，以及反复挂载卸载。也检查以 `/proc/self/fd/N` 修改 socket inode 的权限，并通过 `mountinfo` 读取传播组。`tests/android/hv_pages.c` 同时核对 `/proc/self/stat` 发布的初始栈地址在 `/proc/self/maps` 的栈区间内。Bionic 用这两个文件确定主线程的栈边界。

## 实测进度

ARM64 Linux 和 Apple Silicon macOS 的设备测试已通过。ARM64 Linux 使用 ReDroid 10 的原装 Bionic、`servicemanager` 和 `service list` 成功完成一次跨进程查询。验证镜像的 OCI manifest 是 `sha256:f41e76f39b5e6343a1608a1c76b117e2f3469f60db068bf8db9b5b6c808724cc`。

原始镜像在 ARM64 Linux 的 VMIA 中已完成属性区初始化并创建 `/dev/socket/property_service`。macOS 原生 HV 用 4 KiB guest 页，通过了单页权限、固定地址替换、共享映射、多个并行子进程及 exec 地址随机化测试。Apple Silicon 上原镜像使用 `-v "$root/system:/system:immutable"` 启动时，guest init 以 PID 1 运行并启动属性服务、APEX 及 Android 服务。原镜像的 32 位 `app_process32` 在 AArch64 worker 上报 `ENOEXEC`。仍未达到 `sys.boot_completed=1`。
