# 交接：没有合进 main 的工作

这里收着所有在远端分支上、还没有进 main 的提交，每组一个文件夹，留给接手的人。[TODO.md](../TODO.md) 第 7 节指向这里。

盘点截至 main 的 `e6890946`（2026-12-08），在完整历史上做（先 `git fetch --unshallow`：浅克隆会把截断点当成根，老分支看起来和 main 没有共同祖先，"未合并"的数目全是假的）。每个远端分支用 `git rev-list --no-merges origin/main..BRANCH` 找出 main 没有的提交，再用 `git cherry` 和正反向的 `git apply --check` 确认内容确实不在 main 里。其余分支（`compat32-wip`、`ext-suites`、`gvisor-fork-feasibility`、`wonderful-gates-ph48lt`、`codex/perf-trace`、`master`、`stress-sweep`、`blissful-planck-mqln7p` 等）已经全部合进 main。

每个文件夹的 `patches/` 是 `git format-patch --binary` 的输出，保留作者、时间和完整的提交说明。放进来之前逐组用 `git am` 打回原来的父提交，得到的树与分支上的提交逐字节相同，所以分支删了也不丢东西。

| 文件夹 | 来源分支 | 提交 | 现状 | 接手要做的 |
| --- | --- | --- | --- | --- |
| [wasm-core-layout/](wasm-core-layout/README.md) | `claude/serene-curie-x324p4` | `3042032e` | 与 main 的分页窗口冲突十几个文件 | 以 main 为准移植"两个窗口"的快速路径，再做 wasm 的快照迁移（本机） |
| [shadow-block-buckets/](shadow-block-buckets/README.md) | `claude/festive-ramanujan-hf2dql` | `41fc3d85`、`fcee31a6` | 冲突：`engine/shadow/x86_64.c`、`tests/linux/run.sh`、`90-known-defects.md` | 在 main 上重做块桶按需翻倍，重测内存和速度（本机） |
| [timers-wip/](timers-wip/README.md) | `claude/timers-wip` | `27a92228` | 已被 main 的 `6b991274` 取代 | 只作参考，核对没有漏掉的部分后可以删 |
| [fexcore-cross-arch/](fexcore-cross-arch/README.md) | `claude/fexcore-cross-arch-research` | `4b570f65`、`26d16725` | 纯文档，能干净打上 | 决定是否收进 main（main 曾有意移出 `reports/`、`research_notes/`） |
| [qqmusic-wine-evidence/](qqmusic-wine-evidence/README.md) | `claude/qqmusic-wine-evidence` | `3cf18e64`、`afa60033` | 两张截图，能干净打上 | 决定是否收进 main，或者只留在这里作证据 |

`festive-ramanujan-hf2dql` 的第一个提交 `12a21557`（perf: count memory once per address space）已经以别的提交号在 main 里（反向 `git apply --check` 成立），不再单独收。

## 怎么用

```sh
git switch -c take-over origin/main
git am --3way runtime/refactor/handoff/<文件夹>/patches/*.patch   # 冲突就按该文件夹 README 解决
```

做完一组就删掉它的文件夹，并从上表和 TODO.md 第 7 节去掉那一行；对应的远端分支也可以删了。
