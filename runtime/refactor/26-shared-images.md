# 实例共享的程序映像

代码：`core/mm/image.{h,c}`（表、键、构建、映射、退路）、`core/fd/sys_file.c` 的 `kernel_file_load`（读文件前记下 stat 和时间）、`core/task/program.{h,c}`（程序和解释器的文件）、`core/instance/object.h` 的 `KERNEL_OBJECT_IMAGE`、`host/linux/program.c` 的 `load_elf`。测试：`tests/core/test_image.c`。

## 1. 问题

装载器把 ELF 的每个 PT_LOAD 段拷进进程自己的匿名内存（主程序和解释器都是，guest 自己 `mmap` 的库不是）。拷贝在每个进程启动时做一遍，而且整个映像都拷：Electron 的主程序有 177 MB 的段，每个 Electron 进程都拷一遍、各留一份。拷贝本身占启动的系统态时间，结果占内存。

Linux 内核没有这个问题：映像是文件的私有映射，没写过的页都是页缓存里同一份。我们不能直接照做，因为 Windows 的视图要求文件偏移和地址都按 64 KiB 对齐，而 ELF 只保证按页对齐（Electron 代码段的文件偏移 `0x20be000`、地址 `0x20bf000`，差 4 KiB）。

## 2. 设计

**每个实例只拷一次。** 第一个装载某个文件的进程把映像按内存里的布局（各段放在相对首页的位置，段之间和段之后为零，即 bss）拷进一个宿主内存对象（`core/host_memory.h`：Linux 的 memfd，macOS 的无名临时文件，Windows 的页文件 section），交给 broker 持有（`Instance.hold_handle`），登记在实例共享内存的映像表里。之后的进程按文件的身份查表，取得句柄（`Instance.fetch_handle`），把整个对象**写时复制**地映射到映像的地址上。没写过的页（代码、只读数据）整个实例只有一份；被写的页（重定位、`.data`）按 Linux 私有文件映射的语义变成进程自己的。

**一个映像一个对象，整体映射。** 对象从映像的第一页开始，整体映射一次，再由装载器按段设权限、拆掉段之间的空隙。所以只要装载基址按宿主的映射粒度对齐（布局规则保证，`core/mm/mm.h`），Windows 的 64 KiB 粒度不成问题；对象和装载偏移无关，同一个对象可以装在任何基址。

**策略全在 core，宿主只给一个原语。** 宿主只需要 `MmHost.map` 能私有映射一个宿主内存对象的句柄（Linux、macOS 的 `mmap(MAP_PRIVATE, fd)` 本来就能）。做不到的宿主返回错误，core 退回原来的拷贝：结果在每个宿主上都一样，只是拿不到收益。装载器只是把"逐段 `memcpy`"换成一次 `kernel_image_fill`。

## 3. 什么时候映像就是文件的内容

这是共享的正确性所在：一个进程拿到的映像必须是它 `execve` 时文件的内容。

- **键。** 文件的 dev、ino、size、mtime、ctime，加上布局（页大小、映像跨度）。任何写入都改 ctime，所以文件变了，键就变了，查不到旧映像。
- **时钟太粗时的竞争。** 文件系统的时间戳可能很粗（ext4 是内核的 jiffies 粒度，FAT 更粗）：同一个时间刻度内写两次，ctime 不变。所以只在文件最后一次改动**早于开始读它 3 秒**（`KERNEL_IMAGE_SETTLED_NS`）时才发布映像：此后的任何写入，ctime 都必然大于记录的 ctime，键必然不同。这是 git 处理"racily clean"索引项的办法。刚写出来就运行的文件（编译后立即运行）照旧各拷各的。
- **读的过程中被改。** stat 在读文件之前记下（`KernelFileBytes.status`、`read_ns`），拷完再 stat 一次；不一致就不发布。装载时再 stat 一次，和规划 ELF 时的不一致（规划之后文件被换了）就不共享，照旧拷贝。
- 文件系统自己的身份不可靠时（FUSE 守护进程报假的 ctime）和 Linux 页缓存一样信任它报的属性。

## 4. 所有权和生命周期

- **谁持有映像。** 映射映像的区域在 `GuestRegion.object` 记下映像对象（`KERNEL_OBJECT_IMAGE`，键是表的槽号和槽的代数）。这是私有映射第一次用 `object`：它只说明"这块内存的页从哪个映像开始"，页本身仍是进程私有的。futex 只对共享映射按对象配对（`core/event/futex.c` 先看 `GUEST_SHARED`），所以不受影响。`fork`、`munmap`、进程结束都按共享映射的规则持有和放下它（`kernel_objects_fork`、`kernel_objects_unlisted`、`kernel_objects_process_gone`），不需要新的钩子。
- **缓存。** 没有进程映射的映像留在表里，下一个同样的程序直接映射，不再拷贝。表满（64 个槽），或者空闲映像总共超过 256 MiB（`KERNEL_IMAGE_IDLE_BYTES`）时，按最久未用淘汰空闲的。新的持有只在表的锁下产生（`fork` 例外，但父进程正持有着），所以"空闲"在锁下是稳定的。
- **内存安全不依赖表。** 已建立的映射自己引用宿主对象；淘汰只是让 broker 放下它的那份。
- **并发构建。** 两个进程同时装载同一个文件时各自构建，先发布的进表，后到的用自己那份（不共享），然后放下 broker 的持有。没有"构建中"状态，所以构建中途死掉的进程不会卡住别人。

## 5. 快照

快照的通用性不受影响：

- 映像区域是私有映射，快照**照旧按内容保存**（`REGION_MEMORY`），恢复成匿名内存。快照格式不变，仍然自包含，不含宿主句柄、路径或映像表的任何东西，Linux 和 Windows 之间照常互相恢复。
- 保存时 `tmpfs_of_object` 只认 tmpfs 对象，外部共享映射只看 `GUEST_SHARED`，所以私有映射上的映像对象不会被当成共享映射。
- 代价：从快照恢复的进程不共享映像，直到它下次 `execve`。以后如果需要，可以加一种 REGION 记录：以平台无关的身份（guest 路径和映像内容的 SHA-256）标识映像，只存和映像不同的页，恢复时按摘要找回映像对象。现在不做。

## 6. 各平台

| 平台 | 状态 |
| --- | --- |
| Linux x86-64 | 已接入：`load_elf` 用 `kernel_image_fill`，memfd 私有映射 |
| Windows x64 | core 已就绪；待做两件宿主的事：装载器（`host/win32/image.c` 的 `map_elf`，今天绕开 `MmSpace` 直接 `VirtualAlloc`）改用 `kernel_image_fill`；`host/win32/memory.c` 的 `host_map` 支持私有映射 section 句柄（`FILE_MAP_COPY` 视图，部分 `munmap` 时保留已写的页）。在此之前照旧拷贝 |
| macOS x86-64 | worker 没有实例，照旧拷贝 |
| macOS、Windows 的 aarch64 | 各自的装载器（`host/darwin/fixed_native.c` 等），照旧拷贝 |

## 7. 测量

Linux x86-64，这台容器，各两轮：

| 场景 | 之前 | 之后 |
| --- | --- | --- |
| Electron（9 个进程）总 PSS，不含 keeper | 1184 MB | 623 MB（原生 320 MB） |
| Electron 启动加 2000 次 IPC：系统态 CPU | 1.15–1.23 s | 0.85–0.99 s |
| `node -e 0` 连续 10 次：墙钟 | 1.45–1.50 s | 0.98–1.02 s |
| `node -e 0` 连续 10 次：系统态 CPU | 0.65–0.66 s | 0.26–0.27 s |
| 小程序（`env true`）连续 300 次：墙钟 | 10.0–10.2 s | 9.8–9.9 s |

小程序几乎不变：映像本来就小，省下的拷贝和多出的一次 broker 往返相当。
