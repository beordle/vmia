# 实例共享的程序映像

代码：`core/mm/image.{h,c}`（表、键、构建、映射、退路，以及统一的装载器 `kernel_image_load`）、`core/fd/sys_file.c` 的 `kernel_file_load`（读文件前记下 stat 和时间）、`core/task/program.{h,c}`（程序和解释器的文件）、`core/instance/object.h` 的 `KERNEL_OBJECT_IMAGE`；宿主：`host/linux/program.c`、`host/win32/image.c` 和 `host/win32/memory.c`（写时复制视图）、`host/darwin/fixed_native.c`。测试：`tests/core/test_image.c`，Windows 在 wine 下的 `runtime/tools/wine_smoke.sh`。

## 1. 问题

装载器把 ELF 的每个 PT_LOAD 段拷进进程自己的匿名内存（主程序和解释器都是，guest 自己 `mmap` 的库不是）。拷贝在每个进程启动时做一遍，而且整个映像都拷：Electron 的主程序有 177 MB 的段，每个 Electron 进程都拷一遍、各留一份。拷贝本身占启动的系统态时间，结果占内存。

Linux 内核没有这个问题：映像是文件的私有映射，没写过的页都是页缓存里同一份。我们不能直接照做，因为 Windows 的视图要求文件偏移和地址都按 64 KiB 对齐，而 ELF 只保证按页对齐（Electron 代码段的文件偏移 `0x20be000`、地址 `0x20bf000`，差 4 KiB）。

## 2. 设计

**每个实例只拷一次。** 第一个装载某个文件的进程把映像按内存里的布局（各段放在相对首页的位置，段之间和段之后为零，即 bss）拷进一个宿主内存对象（`core/host_memory.h`：Linux 的 memfd，macOS 的无名临时文件，Windows 的页文件 section），交给 broker 持有（`Instance.hold_handle`），登记在实例共享内存的映像表里。之后的进程按文件的身份查表，取得句柄（`Instance.fetch_handle`），把整个对象**写时复制**地映射到映像的地址上。没写过的页（代码、只读数据）整个实例只有一份；被写的页（重定位、`.data`）按 Linux 私有文件映射的语义变成进程自己的。

**一个映像一个对象，整体映射。** 对象从映像的第一页开始，整体映射一次，再由装载器按段设权限、拆掉段之间的空隙。所以只要装载基址按宿主的映射粒度对齐（布局规则保证，`core/mm/mm.h`），Windows 的 64 KiB 粒度不成问题；对象和装载偏移无关，同一个对象可以装在任何基址。

**策略全在 core，宿主只给一个原语。** 宿主只需要 `MmHost.map` 能私有映射一个宿主内存对象的句柄（Linux、macOS 的 `mmap(MAP_PRIVATE, fd)` 本来就能，Windows 是写时复制视图，见第 6 节）。做不到的宿主返回错误，core 退回原来的拷贝：结果在每个宿主上都一样，只是拿不到收益。

**装载器只有一份。** `kernel_image_load` 按 Linux 的 ELF 装载器做完整件事：为整个映像占一段地址（固定地址的映像在它自己的地址，否则按布局规则），填充（共享映像或拷贝），拆掉段之间的空隙，按段设权限，全部经过 `MmSpace`。Linux 和 Windows 的装载器都只是调它；不走 `MmSpace` 的装载器（macOS ARM64 的默认模式）用下一层的 `kernel_image_acquire`（拿映像句柄和对象持有）自己映射，用 `kernel_image_copy` 退回拷贝。

**布局和 Linux 内核一致。** 每个段从它首字节所在的文件页的页首开始填，所以页首到段起点之间也是文件内容（第一个段前面就是 ELF 头和程序头）。以前 Linux 和 Windows 的装载器在这里填零，macOS ARM64 的装载器已经是这样。

## 3. 什么时候映像就是文件的内容

这是共享的正确性所在：一个进程拿到的映像必须是它 `execve` 时文件的内容。

- **键。** 文件的 dev、ino、size、mtime、ctime，加上布局（页大小、映像跨度）。任何写入都改 ctime，所以文件变了，键就变了，查不到旧映像。
- **时钟太粗时的竞争。** 不读文件内容算摘要（Electron 177 MB，每次 exec 都读一遍和拷贝差不多贵），只看时间戳变没变。但时间戳有刻度：同一个刻度内写两次，ctime 不变。所以只在文件最后一次改动**早于开始读它超过一个刻度**时才发布映像：此后的任何写入，ctime 都必然大于记录的 ctime，键必然不同（git 处理"racily clean"索引项的办法）。读的时刻在 stat 之前取（`kernel_file_load`），所以 stat 之后的写入也必然在这个时刻之后。
- **刻度由文件系统报告**（`KernelFileOps.time_granularity`，纳秒）：

| 文件 | 刻度 | 依据 |
| --- | --- | --- |
| 我们的 tmpfs | 1 ns | 时间取自 guest 时钟（`kernel_clock_realtime_ns`），精确到纳秒 |
| 镜像文件系统（imagefs） | 0 | 文件从不改变，总是可以发布 |
| Linux 宿主：ext2/3/4、xfs、btrfs、f2fs、tmpfs、zfs、ntfs3 | 内核粗时钟的刻度（`clock_getres(CLOCK_REALTIME_COARSE)`，常见 1–4 ms） | 这些文件系统用内核的粗时钟打时间戳 |
| Linux 宿主：exfat / vfat / hfsplus、iso9660 | 10 ms / 2 s / 1 s | 格式本身的精度 |
| macOS 宿主：apfs / exfat / hfs / msdos | 1 µs / 10 ms / 1 s / 2 s | 同上 |
| Windows 宿主：NTFS、ReFS / exFAT / FAT | 系统时间的步长（`GetSystemTimeAdjustment`，常见 15.6 ms） / 10 ms / 2 s | NTFS 用系统时间打时间戳 |
| 其他（NFS、SMB、FUSE、9p 等） | 未知，按 3 秒（`KERNEL_IMAGE_UNKNOWN_GRANULARITY_NS`） | 比最粗的 FAT 2 秒再多一点；设长了只是没缓存 |

  刚写出来、一个刻度内就运行的文件（编译后立即运行）照旧各拷各的。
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

| 平台 | 状态 | 验证 |
| --- | --- | --- |
| Linux x86-64 | `load_elf` 调 `kernel_image_load`；memfd 私有映射 | 本机全部测试 |
| Windows x64 | `map_elf` 调 `kernel_image_load`（固定地址的 ET_EXEC 仍走 `place_fixed` 的拷贝）；ld.so 整体映射的共享库（`map_library`）同样共享；写时复制视图 | wine：冒烟测试与改动前一致，另有专门的 fork、切分、exec 检查 |
| Windows ARM64 | 同一个装载器；这个 worker 没有实例，照旧拷贝 | 只编译 |
| macOS ARM64 | `fixed_native.c` 的位置无关映像用 `kernel_image_acquire`，`mmap(MAP_PRIVATE \| MAP_FIXED)` 映射；固定地址的照旧拷贝 | zig 交叉编译加桩头文件做类型检查，未运行 |
| macOS x86-64 | 不考虑 | — |

**Windows 的写时复制视图**（`host/win32/memory.c`，`WindowsAllocation.copy`）：

- 映射：内存对象的 section 句柄的视图，可写的页用 `PAGE_WRITECOPY`（`view_protection`），没有 placeholder 的宿主用 `FILE_MAP_COPY`。它和共享视图一样占满它碰到的 64 KiB 粒度。
- fork：Windows 的 fork 按 section 重新映射共享视图，那样会丢掉已写的页。所以写时复制视图不进继承清单（`windows_allocations_list`），它的区域是私有区域，子进程按内容拿到父进程的页（`host/win32/fork.c`），结果正确，只是子进程那份不共享。
- 部分 `munmap`：切开视图要重新映射剩下的几段。重新映射前先存下可能写过的页（保护不是 `PAGE_WRITECOPY` 的，`may_be_written`），映射后写回。只读的页分不清是否写过（比如 RELRO），一律写回：正确，那几段不再共享。
- 堆：映像最后一个粒度归视图所有，堆从下一个粒度开始（Linux 的堆起点本来就不紧贴映像）。
- 第一个程序：worker 先加入实例再装载（`start_guest`），所以第一个程序也共享。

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
