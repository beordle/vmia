# 交接：core 进程定时器的半成品（已被取代）

来源分支 `claude/timers-wip`，一个提交 `27a92228`（2026-12-07 06:43，"work in progress"，打在 `dc6042ed` 之后）。

## 现状

同一天 main 上的 `6b991274`（timers: process timers in core, ITIMER_REAL and the POSIX timers on every host）和随后的 `9694e37d` 完成了同一件事：`core/task/timer.c`、`timer.h`、31-timers.md 都在 main 里，而且比这里的版本更完整（main 的 timer.c 685 行，这里 573 行）。这个补丁不需要再合。

## 接手要做的（本机）

对照一次，确认补丁里没有 main 漏掉的东西，重点看：

- `host/posix/kernel_thread.c` 的宿主内核线程原语，main 是否有等价物；
- `host/win32/signals.c` 和 `host/darwin/darwin_guest.c` 里删掉宿主 `setitimer` 的部分；
- 31-timers.md 两个版本的差别（`git diff 27a92228 origin/main -- runtime/refactor/31-timers.md`）。

没有遗漏就删掉这个文件夹和远端分支 `claude/timers-wip`。
