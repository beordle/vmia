# Android 设备与用户态验证

devfs 提供 `/dev/ashmem`、`/dev/binder`、`/dev/hwbinder` 和 `/dev/vndbinder`。设备由 VMIA 的 guest 内核实现，宿主无需安装 Android 设备驱动。

ashmem 在 tmpfs 的匿名 inode 上保存区域大小、名称和保护掩码。每次打开新区域，复制描述符或传递 FD 时共享原有的区域。映射保留第一次创建时允许的访问权限，已有的可写映射可以继续写。支持 pin、unpin 和管理员显式清除未 pin 的页。尚未接宿主内存压力回收。

Binder 的三个 context 分开注册 context manager。每个打开文件对应一份事务缓冲区和实例内的 endpoint。工作进程通过实例共享表投递事务和通知，接收方把数据写入自己的缓冲区，guest 以只读映射访问。实现覆盖 64 位协议、同步调用及回复、单向调用、标准 Binder 对象和句柄转换、FD 传递及基础死亡通知。FD 复用 tmpfs 的描述符传递和实例 broker 的句柄保留。事务池目前限制为 64 笔，每笔最多 256 KiB。scatter-gather 的间接缓冲区、FD 数组、SELinux transaction context、内核按需扩展 looper 线程池、binderfs 和活动设备的快照恢复尚未支持。

Linux ARM64 可用 `--debug aarch64-4k` 运行需要 4 KiB 页的 guest。默认仍用 16 KiB，快照恢复时校验与保存时的页大小一致。ELF 装载接受只执行的 PT_LOAD，沿用当前执行引擎对可执行映射的读权限模型。

`tests/android/devices.c` 由 Linux guest 测试编译运行，检查 ashmem 跨映射读写、pin/purge 和 Binder 跨进程往返与 FD 传递。`tests/android/servicemanager.sh` 另外使用 rootfs 中的 Android `servicemanager` 和 `service list` 检查实际 Bionic 客户端与服务端。ReDroid 10 ARM64 的 `system/apex` 已展开，运行前在 `/apex` 下按模块名链接；`com.android.runtime.debug` 应对应 `/apex/com.android.runtime`。

## 实测进度

ARM64 Linux 和 Apple Silicon macOS 的设备测试已通过。ARM64 Linux 使用 ReDroid 10 的原装 Bionic、`servicemanager` 和 `service list` 成功完成一次跨进程查询。验证镜像的 OCI manifest 是 `sha256:f41e76f39b5e6343a1608a1c76b117e2f3469f60db068bf8db9b5b6c808724cc`。

完整镜像进入了 `/init` 的第二阶段。Android 属性区初始化需要对属性文件执行 `fsetxattr("security.selinux")`，当前 POSIX 目录后端返回 `EOPNOTSUPP`。第一阶段日志还显示了运行时挂载 `tmpfs`、`proc`、`sysfs` 和 `devpts` 的失败。当前尚未达到 `sys.boot_completed=1`。
