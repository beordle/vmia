# 53 合并队列

main 只经 GitHub 的合并队列（merge queue）变化。本文是它的设计、规则集的设定和它没做的事。

## 1. 为什么

以前的规矩是"本地跑绿 A、C、E、G、L 才推 main"。开发容器只有 4 核，又同时跑着多个会话，一组检查
半小时以上，还常被负载挤出超时；改动只能一批一批串行合。项目自己的 runner（AMD EPYC、Windows 真机）
强得多。合并队列把"合入前跑全套"挪到 runner 上，并保证红的进不了 main：比"本地只跑 A 就推"一样快，
比它安全。

## 2. 流程

1. 改动在自己的分支上做；本地至少跑 A 和改到的字母。
2. 推分支，开一个进 main 的 pull request，打开 auto-merge（REST：`PUT .../pulls/N/ccr/auto_merge`）。
3. `runtime.yml` 的 `merge queue` 在 pull request 上立刻通过（不跑它的代码），`ci.yml` 的 `linux` 在
   GitHub 托管 runner 上跑 `--all-quick`。两者都绿，pull request 进队列。
4. 队列造候选提交（`refs/heads/gh-readonly-queue/main/pr-N-SHA`），触发 `merge_group`：
   - `runtime.yml` 的 `suites`：Linux 全套、Go、Windows 真机、跨主机迁移，在项目 runner 上；
   - `merge queue` 等 `suites` 结束，全绿才绿；
   - `ci.yml` 的 `linux` 在托管 runner 上再跑一遍。
5. 必需的检查都绿，main 快进到候选提交；有红，pull request 出队，main 不动。
6. main 上的 push 再跑一次全套，加上 macOS（`macos-cross`）、平台探针和能力表：这些是 main 的记录，
   macOS 在第一次全绿之前不挡合入。

## 3. 规则集（main）

- 必须经 pull request，0 个批准（维护者自己就是作者）；
- 必须经合并队列，合并方式 merge；
- 必需的检查：`merge queue`、`linux`（GitHub Actions 应用）；
- 不允许强推、删除；无人可以绕过。紧急时由仓库管理员在网页上改规则集。

## 4. runner 的安全

`merge_group` 跑的是 pull request 的代码。守门脚本（`.github/runner/guard.sh`、`guard.ps1`）只放行：
本仓库、维护者本人（`GITHUB_ACTOR_ID` 2276098、`GITHUB_TRIGGERING_ACTOR` beordle）触发、事件是
`merge_group`、ref 是 `gh-readonly-queue/main/pr-N-<40 位 sha>`、工作流是 `runtime.yml`。
也就是：外人的 pull request 只有维护者看过并亲手放进队列，才会在 runner 上跑。`pull_request`
事件一律拒绝。`tests/release/runner_policy.py` 覆盖这些情况。

## 5. 没做的、没验证的

- 第一次 `merge_group` 运行之前，`GITHUB_TRIGGERING_ACTOR` 在队列事件里是不是维护者，只是按文档推断；
  若不是，`suites` 被跳过，`merge queue` 失败，没有东西会合入（失败是安全的一侧）。
- 候选提交在队列里跑一遍全套，进 main 后又跑一遍：runner 上重复一次。等队列稳定后，main 的 push
  可以只跑 macOS、探针和能力表。
- macOS 的 job 不在队列里；它们第一次全绿后再加进去。
