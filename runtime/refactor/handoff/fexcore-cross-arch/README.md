# 交接：FEXCore 作为跨架构后端的调研

来源分支 `claude/fexcore-cross-arch-research`（2026-12-06），两个提交，打在 `4b570f65` 的父提交之后。纯文档，不改运行时代码，在 main 上能干净打上。

## 补丁

1. `0001` `4b570f65` reports: FEXCore as the cross-arch backend and a dual-layer rootfs。对照 FEX `f3a045a9` 检查 FEXCore 的嵌入 API，逐条验证在影子引擎的分工下、ARM 宿主跑 x86-64 guest 的前提条件，提出 core 里按 ELF 选引擎、按进程的架构视图做双层 rootfs，并按宿主估工作量。文件：`reports/FEXCore 跨架构后端与多架构 rootfs.md`。
2. `0002` `26d16725` research_notes: raw notes behind the FEXCore cross-arch report。报告背后的原始笔记：嵌入 API 和状态布局、Windows ARM64EC/WOW64 前端、TSO 模式、交叉编译步骤和体积、vmia 引擎与进程 ABI 的调查、外部来源及核实程度。

## 接手要做的

main 曾有意把研究报告移出（`e9154b76` Take the gVisor fork study back out of main，根目录的 `reports/`、`research_notes/` 已不在 main）。所以要先决定：

- 收进 main：放到 `runtime/refactor/` 下作为设计篇（编号接着现有的），而不是恢复根目录的 `reports/`；与 23-roadmap.md 里跨架构的条目互相链接。
- 不收：留在这里作参考，删掉远端分支。
