# 交接：x86-64 影子引擎的块桶随块数翻倍

来源分支 `claude/festive-ramanujan-hf2dql`（2026-12-07），两个提交，打在当时的 main `12a21557` 之后。分支上的第一个提交 `12a21557` 已经在 main 里，不在这里。

## 补丁

1. `0001` `41fc3d85` engine/shadow: grow the x86-64 block buckets with the blocks。块桶原来固定 2^18 项（2 MiB），斐波那契散列把几千个块也撒满每一页，python3 进程因此写满整张表。改成从 2^12 开始，块数超过桶数时原地翻倍，上限仍是 2^18；散列多取一位把第 i 桶拆成 2i 和 2i+1，所以翻倍不要新数组，也不要纪元回收旧表。无锁查找照常进行：链表按新到旧排，拆开后顺序不变，每条链都会结束；查找可能落空而走加锁的路，和刚发布的块一样。翻译代码依赖的查找表大小不变。新测试 `tests/linux/jit.c grow`。
   当时的测量（4 vCPU Xeon，docker，Linux worker，无翻译缓存，与前一个构建交替跑）：4 个 `python3 -S` 实例每进程 PSS 18.2 → 16.3 MiB；速度 0.94–1.01 倍，在噪声里。检查 A B C D E G W X R 通过；macOS 和 Windows 只编译过。
2. `0002` `fcee31a6` refactor: known defect, the translation cache only grows and loads whole。90-known-defects.md 加一行：程序的持久翻译缓存是历次运行的并集，从不修剪，新实例整份读进共享库；python3 的缓存 7.06 MB，空跑只翻 4.59 MB。

## 为什么没合

main 之后又改了 `runtime/engine/shadow/x86_64.c`（单 worker、共享翻译等）和 `tests/linux/run.sh`，`git am --3way` 在这两个文件和 90-known-defects.md 上冲突。

## 接手要做的（本机）

1. 在 main 上按补丁 1 的提交说明重做块桶翻倍，不要逐行硬套：先看 main 上块桶、查找表、共享翻译（share.h）现在的结构。
2. 把 `jit.c grow` 加进 `tests/linux/run.sh` 当前的写法。
3. 按 tests/perf/README.md 重测 PSS 和速度，报告与原生的比值和机器；数字写进提交说明。
4. 补丁 2 只是一行文档，核对 90-known-defects.md 里还没有这条后手动加上。
