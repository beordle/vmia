# 多线程实现与验收

## Windows x86-64

Windows 首版用无 libc 的静态 ELF 验证每线程上下文。用例通过 `arch_prctl` 和 `CLONE_SETTLS` 设置客机 `FS.base`，在两个宿主线程间交错运行普通计算和 `fs:` 访存。用例同时验证私有 futex 的显式唤醒和子线程退出时的非私有清 TID 唤醒。使用 `--backend windows-runtime --case thread.tls-x86-64 --case thread.clone-tls-x86-64` 选择这两项，构建和运行说明见 [Windows 后端](../../runtime/README.md#windows-x86-64-smoke-backend)。

## 通用设计

首版采用 **一个客机地址空间对应一个宿主沙箱进程，一个客机线程对应一个宿主线程**。宿主负责真实 CPU 调度。运行时保存 Linux 的线程语义。macOS 的宿主后端用 `pthread_create` 建线程，Windows 后端提供同样的创建和退出操作。

## 当前原型

每个客机任务在用户态保存自己的状态，由 Mac 后端直接运行 ARM64。系统调用在改写入口保存客机寄存器，切回宿主栈，交给虚拟内核配置的 syscall 处理。App Sandbox 负责整个工作进程的宿主权限。持有外部文件和网络权限的独立服务是下一阶段的边界。

## 已接入的线程语义

1. 每线程保存 TID、Linux TLS、寄存器、信号 mask 和 `clear_child_tid`。虚拟 `x18` 位于对应客机栈区域的独立内存槽。首版要求由运行时分配线程栈；任意替代栈和栈切换需要进一步处理。
2. Linux `clone` 解析同进程线程的 flags，启动宿主 `pthread`，建立子栈、TLS 和 TID。父线程得到 TID，子线程得到 0。支持线程 `exit`、进程 `exit_group` 和退出时的非私有 futex 通知。 [Linux clone(2)](https://man7.org/linux/man-pages/man2/clone.2.html) · [Linux set_tid_address(2)](https://man7.org/linux/man-pages/man2/set_tid_address.2.html)
3. futex 的比较入队与唤醒共享锁，在正常宿主栈上阻塞。实现了当前地址空间内的 WAIT/WAKE 和相应 BITSET 分支。无争用的原子操作继续原生执行。匿名共享映射支持 fork 后跨进程 WAIT/WAKE。文件共享映射、robust mutex 和 glibc 客机还需要独立验收。
4. 客机线程组持有 TID 表和信号处理方式。每线程独立维护屏蔽和待处理信号。首版支持同组 `tgkill`、普通信号合并、同步等待和普通信号处理器。宿主内部信号仅触发上下文切换，运行时在正常宿主栈上交付客机信号。如果中断落在 `x18` 改写 stub 中，会延后到下一次安全入口。信号返回恢复通用寄存器、NEON、虚拟 `x18` 和原来的 mask。 [Linux tgkill(2)](https://man7.org/linux/man-pages/man2/tgkill.2.html) · [Linux sigtimedwait(2)](https://man7.org/linux/man-pages/man2/sigwaitinfo.2.html)
5. 目前信号帧保存在运行时内部。带 `SA_SIGINFO` 的异步处理器、客机可访问的 `ucontext`、备用信号栈、`SA_RESTART`、实时信号队列和 job control 仍待实现。


## 用例先后

| 顺序 | 断言 | 当前状态 |
|---|---|---|
| 1 | 四个 pthread 的 TLS 互不覆盖，父线程 TLS 和共享数据正确，每个线程都能 join。 | `pthread_tls.c` |
| 2 | 私有 futex 返回准确的 errno，已阻塞的线程能被唤醒，等待和唤醒并发不丢事件。 | `futex_private.c` |
| 3 | `clone` 启动后父、子 TID 写入正确，普通线程退出后清 TID，非私有 futex 等待能结束。子栈、`CLONE_SETTLS` 和原始 syscall 父子返回值另测。 | `clone_tid.c` 覆盖 TID 生命周期 |
| 4 | 四个客机线程经 `sched_yield` 系统调用后分别保有各自的 `x18` 和 TLS。独立单线程用例验证异步宿主信号。 | 两项已通过；并发的定向 Linux 信号待测 |
| 5 | `tgkill` 只影响目标线程。屏蔽信号可同步接收，未屏蔽信号可中断纯计算循环或阻塞的 futex。 | `signal_thread.c` 覆盖三条路径 |
| 6 | 最后一个线程退出时的进程状态，以及 `exit_group` 对所有同组线程的影响。 | 待补独立 fixture |
| 7 | 匿名共享映射在 fork 后可以跨进程唤醒。私有操作、同偏移的其他映射和其他偏移不能唤醒该等待者。覆盖普通映射、`MAP_FIXED` 替换和 8 个并发子进程的唤醒与回收。 | `futex_shared.c` |

第一轮验收以同一架构、同一 libc、同一 ELF 在 Linux 对照机和 Mac 运行时上的结果为准。记录宿主版本、客机架构和 libc 版本。争用测试设置外部超时，失败时保留退出码、stderr 和轮次，便于复现偶发问题。

## 重跑

在 ARM64 Alpine 3.21.3 Linux 下用 `build-base` 和 `linux-headers` 构建。`fixture_dir` 指向存放编译产物的目录，`sources` 指向本目录的 `fixtures`。

```sh
for case in pthread_tls clone_tid futex_private futex_shared signal_thread; do
  cc -O2 -Wall -Wextra -Werror -pthread -fPIE -pie -Wl,-z,max-page-size=65536 \
    "$sources/$case.c" -o "$fixture_dir/$case.elf"
done
```

用正式 macOS ELF worker 跑同一份 musl ELF。四个输入二进制分别是 `pthread_tls.elf`、`clone_tid.elf`、`futex_private.elf` 和 `futex_shared.elf`。构建时生成并校验它们的 AOT 改写表，运行时通过普通的 rootfs 入口执行。把 `--backend` 换成 `linux-native`，可用同一个原版 musl loader 跑对照。

```sh
python3 tests/elf-runtime/suite.py --backend macos-runtime \
  --rootfs "$rootfs" --thread-fixtures "$fixture_dir" \
  --case thread.pthread-tls-join --case thread.clone-set-clear-tid \
  --case thread.futex-value-mismatch --case thread.futex-timeout \
  --case thread.futex-wake-blocked --case thread.futex-wait-wake-race --case thread.futex-shared-fork \
  --repeat 20 --json /tmp/elf-musl-threads.json
```


随后运行 [完整测试](README.md#运行)。macOS 的 15 项用例各跑 10 轮，通过 150/150，其中 futex 竞争用例包含 1,280 轮等待和唤醒。另对三项定向信号用例各跑 50 轮，通过 150/150。ARM64 Linux 使用相同的 ELF 和 musl，六项线程用例全部通过，三项信号用例各跑 5 轮，通过 15/15。
