# 53 合并队列，以及个人账号下的替代：PR 门禁

main 只经 pull request 变化，合入前在项目 runner 上跑全套。本文是设计、规则集的设定和没做的事。

## 1. 为什么

以前的规矩是"本地跑绿 A、C、E、G、L 才推 main"。开发容器只有 4 核，又同时跑着多个会话，一组检查
半小时以上，还常被负载挤出超时；改动只能一批一批串行合。项目自己的 runner（AMD EPYC、Windows 真机）
强得多。把"合入前跑全套"挪到 runner 上，并保证红的进不了 main。

## 2. 合并队列不可用，现在用 PR 门禁

GitHub 的合并队列只给组织拥有的公开仓库（或 Enterprise Cloud 的私有仓库）；`beordle/vmia` 在个人
账号下，规则集里没有这一项。所以现在是 PR 门禁：

1. 改动在本仓库的一个分支上做；本地至少跑 A 和改到的字母。
2. 推分支，开进 main 的 pull request，打开 auto-merge（REST：`PUT .../pulls/N/ccr/auto_merge`）。
3. `runtime.yml` 在 pull request 与 main 的合并提交（`refs/pull/N/merge`）上跑 `suites`：Linux 全套、
   Go、Windows 真机、跨主机迁移；`merge queue` 等它结束，全绿才绿。`ci.yml` 的 `linux` 在 GitHub
   托管 runner 上跑 `--all-quick`。
4. 两个必需的检查都绿，auto-merge 把它合进 main。
5. main 上的 push 再跑一次全套，加上 macOS（`macos-cross`）、平台探针和能力表：这些是 main 的记录，
   macOS 在第一次全绿之前不挡合入。

和合并队列的差别：检查跑在 pull request 开出时的 main 上。两个 pull request 各自绿、合在一起才坏的
情况，PR 门禁拦不住，由 main 的 push 运行发现。规则集不要求"分支必须是最新的 main"：那会让每次合入
后其余 pull request 全部重跑，runner 是共用的。

仓库转到一个组织下以后（名字定了再做），在规则集里加 "Require merge queue"：`merge_group` 的触发、
`merge queue` 检查和守门脚本都已就绪，不用再改。

## 3. 规则集（main）

- 必须经 pull request，0 个批准（维护者自己就是作者）；只允许 merge 方式；
- 必需的检查：`merge queue`、`linux`，来源 GitHub Actions；
- 不允许强推、删除；绕过名单为空。紧急时由仓库管理员在网页上暂时停用规则集。

## 4. runner 的安全

守门脚本（`.github/runner/guard.sh`、`guard.ps1`）对 `runtime.yml` 另外放行两种事件，都要求本仓库、
维护者本人（`GITHUB_ACTOR_ID` 2276098、`GITHUB_TRIGGERING_ACTOR` beordle）：

- `pull_request`：ref 是 `refs/pull/N/merge`，pull request 的 head 仓库就是本仓库（id 1494010421），
  base 是 main。本仓库的分支只有维护者能推，fork 的 pull request 一律拒绝；外人的改动由维护者读过后
  搬到本仓库的分支再开 pull request。
- `merge_group`：ref 是 `gh-readonly-queue/main/pr-N-<40 位 sha>`（有队列以后）。

`tests/release/runner_policy.py` 覆盖这些情况。

## 5. 没做的、没验证的

- 第一次 PR 门禁运行之前，`pull_request` 事件里 `GITHUB_TRIGGERING_ACTOR` 是推分支的维护者，按文档推断；
  若不是，`suites` 被跳过，`merge queue` 失败，不会合入（失败是安全的一侧）。
- pull request 上跑一遍全套，进 main 后又跑一遍：runner 上重复一次。之后 main 的 push 可以只跑 macOS、
  探针和能力表。
- macOS 的 job 不在合入前；它们第一次全绿后再加进去。
