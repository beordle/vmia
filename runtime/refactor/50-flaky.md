# 49. 间歇失败：重跑、登记与报告

状态：已实现（`tests/flaky/`，检查 E 的自检）。CI 的历史计数只在 `main` 的推送上累积，本文写成时还没有在 CI 上跑过一次（见第 6 节）。

## 1. 问题

以前一个间歇失败的样子是：`main` 的 CI 偶尔变红，有人重跑一次变绿，运气好的话在 TODO.md 记一行。三个后果：一是重跑把失败的输出冲掉了，证据只剩记忆；二是没人知道哪些用例是"已知会偶发失败"的，一次真正的回归和一次老毛病看起来一样；三是 CI 变红的含义被稀释，大家习惯性地重跑。

目标是一个统一的机制：失败当场留证、自动区分"每次都失败"和"失败后单独重跑通过"，已知的间歇失败有一张机器可读的登记表，而登记不能成为藏 bug 的地方。

## 2. 参考了什么

- **Chromium**（flakiness dashboard、`--test-launcher-retry-limit`）：失败的用例当场单独重跑，"失败后通过"在结果里标成 flaky 而不是 pass；仪表盘按用例统计历史。取：当场单独重跑、结果里单独一类。不取：仪表盘服务（小项目没有这个基础设施，用 Actions cache 里的一个 JSON 代替）。
- **Rust 的 bors / homu**：`@bors retry` 必须由人发起，并写明原因；伪失败不会被自动当成通过。取：没登记过的 flake 不自动放过。
- **Go 的 `watchflakes`**：每个已知 flake 是一个带匹配模式的 issue，新的失败日志按模式归到已有 issue，归不进去就开新 issue。取：登记项带**失败特征**（正则），只有输出匹配特征的失败才算这一项；不取：自动开 issue（这里登记项链接到 TODO.md 的条目，由人写）。
- **LLVM**（lit 的 `--max-retries-per-test`/`ALLOW_RETRIES`、buildbot 的 flaky 列表）：重试次数按测试声明、有上限。取：有上限的重跑（固定 2 次）。

## 3. 判定

一个用例第一次失败后，在原地单独再跑，最多 `flaky_reruns`（2）次，遇到第一次通过就停：

| 各次结果 | 判定 | 检查 |
| --- | --- | --- |
| 全部失败 | 失败（`fail`） | 失败，和以前一样。即使登记表里有它，也照样失败，并注明"登记为 flaky，但这次每次都失败" |
| 失败后通过，登记表里有匹配项 | 已登记的 flake（`flaky-registered`） | 不失败；在报告里列出，计入"登记项触发次数" |
| 失败后通过，没有匹配项 | 未登记的 flake（`flaky`） | **失败**，但标明 `FAILED (flaky: failed, then passed on attempt N alone; not registered ...)`，失败的输出保留 |

**未登记的 flake 让检查失败，而不是通过加警告。** 理由：

1. 项目的规则是"检查从不静默通过"（AGENTS.md）。一条绿色运行里的警告实际上没人读，等于静默。
2. 一个以前稳定的用例在某个改动上开始偶发失败，最常见的原因正是这个改动引入了竞争。若放过，最需要被看到的回归恰恰会被吞掉。
3. 让它失败、但标注"flaky (passed on rerun)"并附上失败输出，已经避免了"被误认为确定性回归"的问题：看报告的人知道该先看失败输出、而不是直接回退。
4. 失败迫使有人做出判断：要么修掉，要么带证据登记（特征、首次出现、复现命令、TODO 条目）。这正是 bors 要求人写 retry 理由的用意，"不做针对单个程序的绕过"的规则也要求我们不把它悄悄放过。

**登记项的匹配是三重的**：套件和用例（glob）、单元格（cell，glob）、以及**每一次失败的尝试**的输出都有一行匹配特征正则。所以已登记用例以另一种方式失败（新的竞争、新的断言）、或在没登记过的机器上失败，都算未登记的 flake，检查失败。这是登记不能变成藏 bug 的地方的主要保证；另外两个是：报告总是给出登记项触发次数，以及长期不触发的登记项被报告为"可以删除"（第 5 节）。

重跑只解决"区分"问题，不掩盖问题：不提高超时、不在测试里加等待（用户明确拒绝了基于时间的等待），失败的每次尝试的输出都留下。

## 4. 组成

- `tests/flaky/known.txt`：登记表。每项一段：

  ```
  flaky  SUITE:CASE  -- 一行说明什么失败
      cells      CELL ...        在哪里见过（glob；shell 测试框架的 cell 是宿主，如 linux-x86_64，
                                 tests/core 在 ASan/TSan 下是 linux-x86_64-asan / -tsan；外部套件用它们自己的 cell id）
      first      DATE [COMMIT]   首次见到
      signature  ERE             每次失败的尝试的输出里都要有一行匹配
      reproduce  COMMAND         复现过（或可以试着复现）的命令
      todo       FILE TEXT       查原因的地方：FILE 里含有 TEXT（通常是 TODO.md 的条目）
  ```

  格式沿用 `tests/external` 期望文件的"状态 用例 -- 原因"首行，字段写在缩进行里。`flaky.py lint` 检查字段齐全、正则能编译且 grep -E 与 Python 读法一致、`todo` 指向的文件含有那段文字。根本原因的调查仍写在 TODO.md（或 90-known-defects.md），登记表只链接过去，不重复。

  注意 `tests/external/*/expectations/*.txt` 里的 `flaky` 状态是另一回事：那是"结果不确定"（例如 futex_wait07 十次里只过一两次），两种结果都不算错，它不经过重跑。本文的登记表管的是"偶尔失败、单独重跑能过"的用例。

- `tests/flaky/flaky.sh`：给 shell 测试框架 source 的函数。`flaky_retry CASE 'LOGS' COMMAND...` 在第一次失败后调用：把失败那次的文件合成 `CASE.attemptN.log` 保存，重跑，判定，打印判定行，并在 `flaky-records.tsv` 里记一行（套件、用例、cell、判定、各次结果、登记项、失败日志、复现命令）；`flaky_done` 记下这个套件在这个 cell 上跑过（历史计数用）。查登记表用 awk 和 shell 的 `case`，不依赖 Python。
- 接入的测试框架：
  - `tests/linux/run.sh`（检查 L、K）：`expect` 的状态不对、`expect_line`/`expect_same` 的输出不对，都重跑该用例（后两者重跑最后一个 `expect` 的命令再检查同一项；对别的用例的输出检查不重跑，直接失败）。用例挂起被看门狗结束时，stderr 末尾加一行 `harness: hung after N s; last line: ...`，挂起也能写特征。`LINUX_TEST_ONLY="NAME ..."` 只跑指定用例，复现命令用它。compat_fuzz 的用例也是 `expect`，一并覆盖。
  - `tests/core/run.sh`（检查 E 和 moon 的 `unit-core-*`）、`tests/arch/run.sh`（检查 X；guest 用例的 id 是 `NAME(CPU)`）。
  - `tests/elf-runtime/suite.py` 自己的用例（检查 U 的 Go 负载 `app.go-preempt`、`app.go-stress`，以及 macOS、Windows 作业用它跑的用例）：`execute` 的用例循环经过 `rerun_failures`，一个 `FAIL` 的用例当场单独再跑，各次的记录合成一条（`attempts` 字段保留每次的 `detail`）；未登记的 flake 记为 `FAIL`，`detail` 以 `flaky (passed on rerun)` 开头。套件 id 是 `elf-runtime`，cell 是 `BACKEND-ARCH`（如 `linux-native-x86_64`）。有 `--json` 时，失败尝试的 `detail` 存为 `JSON名.flaky/CASE.attemptN.log`，记录写在同一目录的 `flaky-records.tsv`。`--no-rerun` 关掉重跑（复现命令用它，配 `--repeat 20`）。`execute_desktop`（`desktop-runtime` 的图形会话用例）没有接入。
  - 外部套件（`tests/external/matrix.py`，检查 U）：一个 `regression` 判定的用例单独重跑，通过则判 `flaky-registered` 或 `flaky-unregistered`（后者是错误），各次日志存为 `NAME.attemptN.txt`，记录写在结果目录的 `flaky-records.tsv`。
- `tests/flaky/state.py PID...`：用例超时、被杀之前，它的进程在做什么。回答两件被杀的用例答不了的事：卡住还是慢（隔 1 s 两次看每个线程的 CPU 时间，连同机器负载和 CPU 压力），各线程停在哪里（系统调用；futex 字的现值和它等的值；宿主栈，由栈上紧跟在 call 指令之后的地址扫描出来，按 ELF 符号表命名，所以会混进已经返回的帧）。只读 /proc，runner 上不需要调试器；读栈之前先把进程全部 SIGSTOP，所以 futex 字和等它的线程是同一时刻的，之后由调用者杀掉。翻译出来的代码没有名字，只有地址。两处调用：`tests/elf-runtime/backends.py` 的 `execute`（外部套件和 `suite.py` 的用例），报告接在保留的日志末尾 `--- at the timeout` 之后；`tests/linux/run.sh` 的看门狗，报告接在 stderr 后面、`harness: hung after` 之前。CI 已经上传这些日志。
- `tests/flaky/flaky.py report ROOT`：收集 ROOT 下所有 `flaky-records.tsv`，列出失败、未登记的 flake（附失败输出末尾和一段可以填进登记表的草稿）、触发了的登记项，每项带复现命令。`--summary` 追加 Markdown（CI 的 `GITHUB_STEP_SUMMARY`），`--evidence` 复制失败尝试的日志（CI 上传为 artifact），`--history` 维护历史。`check_build.sh` 在所有检查之后打印同样的文字报告。

## 5. 历史与"可以删除"

`--history FILE` 是一个 JSON：每个登记项（以"用例模式 + 特征"为键，不以行号）记录它的套件在匹配的 cell 上又跑了多少次而它没触发（`since`）、总共触发几次、最后一次触发的日期和提交。`since` 达到 `--quiet-runs`（默认 30）时，报告把它列为"可以删除"。删除仍由人做：要么原因已经修掉（那一提交同时删登记项和 TODO 条目），要么它本来就不是间歇失败。

CI 上这个文件放在 Actions cache 里（`suites.yml` 的 linux 作业），只在 `main` 的推送上保存，PR 的门禁运行只读不写，免得一个还没合并的改动影响计数。

## 6. 没做的、没验证的

- macOS 作业的 shell 测试框架、Windows 原生作业（`tests/windows/native_smoke.py`）、wine 下的 S/N/M、`suite.py` 的 `desktop-runtime` 用例、`tests/migrate` 都还没接入重跑；`suite.py` 自己的用例接入了，但在 macOS、Windows 上没有运行过，`platform-baseline.yml` 也还不收集它们的记录；其中 `tests/migrate/run.sh` 的 `windows-snapshot-publication`（90-known-defects.md）因此还不在登记表里。
- `vmia:ci-linux` 里由 moon 直接跑的 `unit-core-*` 不经过 `check_build.sh`，所以它们的记录只出现在 CI 的报告步骤里（该步骤扫描整个 `.moon/cache/out`），本地要自己运行 `flaky.py report`。
- 历史只有在 `main` 上跑过若干次以后才有意义；写这一节时还没在 CI 上运行过。
- 一个读取别的用例写下的文件的 `tests/linux` 用例，单独重跑时可能因为环境不同而结果不同。判定只会更严格（重跑失败就是失败），不会更宽松；但复现命令要把两个用例都写进 `LINUX_TEST_ONLY`。
- `state.py` 只在 Linux 上读；整批超时的外部套件用例（64 个一批）的状态不保留，只有随后单独重跑时超时的才有。在 CI 的机器上还没有遇到过超时。

## 7. 自检

`tests/flaky/selftest.sh`（检查 E）：`fixture.sh` 是一个用 `flaky.sh` 的小测试框架，用例按名字在第几次尝试失败；自带一张登记表。它证明：第一次失败、第二次通过的未登记用例让检查失败并标为 flaky；登记过且特征匹配的通过；特征不匹配、cell 不匹配、或第二次失败的输出不匹配特征的都算未登记；每次都失败的即使登记过也失败；失败尝试的日志都保留。Python 一侧（外部套件用的 `flaky.lookup`）对每个用例的判断与 shell 一侧一致；`report` 三类都列出、给出复现命令和登记草稿、把失败日志复制出去，并在两次运行没触发后把一个登记项报告为可以删除。`suite.py` 的 `rerun_failures` 对几个替身用例（第一次失败后通过、登记过的、每次都失败的）给出同样的判定和记录。`state.py`：一个编译出来的小程序（`hang.c`）一次全部睡在 futex 上、一次第一个线程空转，报告分别说"卡住"和"慢或空转"，并给出 futex 的值和所在函数。自检的记录在结束时改名为 `fixture-records.tsv`，不会混进检查自己的报告。
