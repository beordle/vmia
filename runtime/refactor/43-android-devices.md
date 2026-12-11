# Android 设备与用户态验证

devfs 提供 `/dev/ashmem`、`/dev/binder`、`/dev/hwbinder` 和 `/dev/vndbinder`。设备由 VMIA 的 guest 内核实现，宿主无需安装 Android 设备驱动。

ashmem 在 tmpfs 的匿名 inode 上保存区域大小、名称和保护掩码。每次打开新区域，复制描述符或传递 FD 时共享原有的区域。映射保留第一次创建时允许的访问权限，已有的可写映射可以继续写。支持 pin、unpin 和管理员显式清除未 pin 的页。尚未接宿主内存压力回收。

Binder 的三个 context 分开注册 context manager。每个打开文件对应一份事务缓冲区和实例内的 endpoint。工作进程通过实例共享表投递事务和通知，接收方把数据写入自己的缓冲区，guest 以只读映射访问。实现覆盖 64 位协议、同步调用及回复、单向调用、标准 Binder 对象和句柄转换、FD 传递及基础死亡通知。FD 复用 tmpfs 的描述符传递和实例 broker 的句柄保留。事务池目前限制为 64 笔，每笔最多 256 KiB。scatter-gather 的间接缓冲区、FD 数组、SELinux transaction context、内核按需扩展 looper 线程池、binderfs 和活动设备的快照恢复尚未支持。

Linux ARM64 可用 `--debug aarch64-4k` 运行需要 4 KiB 页的 guest。默认仍用 16 KiB，快照恢复时校验与保存时的页大小一致。ELF 装载接受只执行的 PT_LOAD，沿用当前执行引擎对可执行映射的读权限模型。

`tests/android/devices.c` 由 Linux guest 测试编译运行，检查 ashmem 跨映射读写、pin/purge 和 Binder 跨进程往返与 FD 传递。`tests/android/servicemanager.sh` 另外使用 rootfs 中的 Android `servicemanager` 和 `service list` 检查实际 Bionic 客户端与服务端。ReDroid 10 ARM64 的 `system/apex` 已展开，运行前在 `/apex` 下按模块名链接；`com.android.runtime.debug` 应对应 `/apex/com.android.runtime`。

## init 使用的文件系统

`/dev` 的新目录、文件、链接和 socket 由实例共享的 tmpfs 保存，预置设备和 PTY 仍经各自的设备接口打开。`security.selinux` 随 tmpfs inode 保存，由具备 `CAP_SYS_ADMIN` 的 guest 进程写入。FD 上的扩展属性操作直接访问该 inode，硬链接、改名、解除链接和跨进程传递 FD 都不会换掉它。也支持 tmpfs 上的 `user.*` 和 `trusted.*`。标签可随 tmpfs 快照保存。VMIA 目前没有 SELinux 策略引擎。

`mount("tmpfs")` 创建独立的 tmpfs，并在实例的挂载表中发布。支持通过符号链接定位目标，以及 `mode`、`uid`、`gid`、`size`、`nr_blocks` 和 `nr_inodes` 选项。惰性卸载从路径查找中摘除挂载。已打开的 FD 和工作目录继续持有原挂载的 inode。实例内的启动和运行时挂载共享一张表。`/proc/mounts` 和 `/proc/PID/mountinfo` 从该表生成。挂载支持 private、shared 和 unbindable 标记，shared 挂载下新建的子挂载进入自己的 peer group。目前每个 group 只有一个成员。`/proc/PID/ns/mnt` 引用实例的挂载命名空间。bind、remount、多个挂载命名空间以及挂载状态的快照保存仍未实现。

`tests/android/init_fs.c` 检查 `/dev` 的标签、目录挂载、跨进程访问 inode、卸载后的 FD 和工作目录，以及反复挂载卸载。也检查以 `/proc/self/fd/N` 修改 socket inode 的权限，并通过 `mountinfo` 读取传播组。

## 实测进度

ARM64 Linux 和 Apple Silicon macOS 的设备测试已通过。ARM64 Linux 使用 ReDroid 10 的原装 Bionic、`servicemanager` 和 `service list` 成功完成一次跨进程查询。验证镜像的 OCI manifest 是 `sha256:f41e76f39b5e6343a1608a1c76b117e2f3469f60db068bf8db9b5b6c808724cc`。

原始镜像在 ARM64 Linux 的 VMIA 中已完成属性区初始化并创建 `/dev/socket/property_service`。文件系统和 Android 设备的回归测试均在 macOS 的 VMIA shadow worker 上通过。原始镜像在 macOS 的 HV worker 上仍卡在 16 KiB guest 页的 ELF 载入阶段。`/system/bin/bootstrap/linker64` 的可执行段和读写段共享一个 16 KiB 页，当前 loader 拒绝载入。未达到 `sys.boot_completed=1`。
