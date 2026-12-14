# VMIA 首次开源发布：发布前审计（轨道 B）

审计对象：私有仓库 `main` 的提交 `8d6a1e42`（2026-12-13）。方法：对 `git ls-files` 的全部 6137 个文件做正则扫描与人工抽查，
在导出树上实际运行 `check_layout.sh`、`build_linux.sh` 和检查 B、G。本文与导出工具
（`runtime/tools/release/public.manifest`、`runtime/tools/release/export_public.sh`）都不进入公开树。

发布方式按计划是：从本仓库**机械导出**一棵不带 git 历史的干净源码树，放进一个新的公开仓库。私有仓库的历史里有
提交作者的个人邮箱（166 个提交全部来自同一个人的个人邮箱账号）和本文列出的全部痕迹，所以“把私有仓库改成公开”
不可取；导出方案本身是对的。

> **后来（2026-12-14）：** 实际做法与上面的计划不同：私有仓库 `beordle/vmia` 本身连同历史改成了公开，没有另建
> 导出的仓库。所以导出工具不再决定什么是公开的；本文和导出工具都留在仓库里，作为审计记录。清单第 2 节（CI）
> 已清空：工作流和 runner 的规矩就是这个公开仓库自己的，`strip: private-ci` 和守卫数值的 `deny-text` 也随之去掉
> （`runtime/tools/release/export_public.sh` 开头说它现在还做什么）。下文保持审计时的原样。

## 0. 摘要：发布阻断项（按优先级）

1. **Mach-O guest 无法靠“排除文件”从导出中去掉，需要先改代码。** 它不是一个独立目录：`[core]` 段（每个宿主都链接，
   包括 Linux worker）编译 `abi/darwin/sandbox.c`，`core/task/task.h` 通过 `core/task/darwin_syscall.h` 把
   `DarwinAbiState` 嵌进每个 `KernelProcess`，`core/task/program.h` 包含 `abi/darwin/macho.h`，
   `core/instance/process_table.{c,h}` 有约 500 处 Darwin 字段（沙箱、coalition、entitlement、launchd init），
   快照格式也带着它们。把 Mach-O guest 的文件排除后，Linux 构建在第一批文件就失败（第 4.4 节）；macOS 宿主的
   `darwin-vmia` 目标去掉 `abi-darwin` 等三段后多出 43 个未定义符号（第 4.5 节）。需要的代码改动见第 4.6 节。
   在改完之前，导出默认**保留**这些代码，Mach-O guest 会随首发公开——这与“首发不公开 Darwin guest”的决定冲突，
   必须在发布前决定：改代码，或推迟发布，或接受公开。
2. **公开仓库没有 CI。** 现有 6 个 workflow 全部跑在共享的自托管 runner 上，并用私有仓库的数字 ID、维护者账号
   ID 和 `repository.private == true` 守门（`.github/runner/guard.sh`、`guard.ps1`、每个 workflow 的 `if:`）。
   公开仓库不能把自托管 runner 暴露给 PR，导出已把它们全部排除；发布前要写一套跑在 GitHub 托管 runner 上的
   workflow（至少 `check_build.sh --all-quick` 的 Linux 部分），并改掉引用它们的文档（第 3.3 节）。
   **进展：** `.github/workflows/ci.yml` 已加：在 GitHub 托管的 `ubuntu-24.04` 上跑 `check_build.sh --all-quick`（Alpine minirootfs 由 `vmia import` 解开）；私有仓库里它不运行（`!github.event.repository.private`），导出清单只排除私有 workflow，保留它。尚未在托管 runner 上跑过。
3. **导出树里仍有内部痕迹，需在源头改掉。** 导出的 `deny-text` 扫描命中：`runtime/tools/check_build.sh` 的
   `CHECK_BASE` 默认值是私有分支 `origin/claude/wonderful-gates-ph48lt`（这个会直接影响外部贡献者运行默认检查），
   `runtime/refactor/19-layout.md`、`42-gles.md` 里的私有分支名；另有若干分支名、不存在的私有文档
   （`PERFORMANCE_HANDOFF.md`、`handoff/wasm-core-layout/README.md`）和指向私有仓库 `beordle/vmia` 的链接（第 3 节）。
4. **对外叙事与文档不一致。** `README.md` 把“cross-host migration”列为 Experimental，而首发叙事正是迁移；
   `runtime/README.md` 第 37–111 行是 Mach-O guest（`elfrun boot-darwin`，旧名 `elfrun`）；`SKILL.md`、`AGENTS.md`
   宣传的功能远超首发范围（第 5 节）。
5. **第三方许可小缺口。** 主要声明完整；需补：Vulkan 头文件的转录、macOS SDK 声明桩、AGENTS.md 中
   “third_party 原样 vendored”与 SoftFloat 有本地修改的矛盾、LTP（GPL）随公开树分发的决定（第 8 节）。

未发现密钥、令牌、私钥或签名材料（第 2 节）。导出（默认清单）在导出树中**通过** `check_layout.sh`，
**构建成功** `build_linux.sh`，产物能运行客机程序；检查 B、G 在导出树和原树中以同样的原因失败（缺 macOS SDK 头，
与导出无关）（第 9 节）。

## 1. 范围与方法

- 扫描对象：`git ls-files`（6137 个文件），其中 `tests/external/`（3793 个，上游测试套件）和
  `runtime/third_party/`（553 个，上游库）只做许可核对和密钥正则扫描。
- 未做：git 历史扫描（导出不带历史，故不影响公开树，但私有仓库历史中的内容不在本审计范围内）；macOS、Windows 原生
  运行（本容器只能交叉编译）；检查 E、L 等完整测试集在导出树上的运行（只跑了 A、B、G 和 Linux 构建）。

## 2. 密钥与凭据

**结论：未发现。**

扫描的模式（扩展正则，对全部受跟踪文本文件）：

| 类别 | 模式 |
| --- | --- |
| 云厂商密钥 | `AKIA…`/`ASIA…`（AWS）、`AIza…`（Google）、`ya29.`（Google OAuth） |
| 代码托管令牌 | `ghp_`/`gho_`/`ghs_`/`ghu_`、`github_pat_`、`glpat-` |
| 其他令牌 | `xox[baprs]-`（Slack）、`sk-`/`sk-ant-`（OpenAI/Anthropic 形状）、`npm_`、`hf_`、SendGrid `SG.`、JWT `eyJ….eyJ…` |
| 私钥 | `-----BEGIN … PRIVATE KEY-----` |
| URL 内嵌凭据 | `https?://USER:PASS@` |
| 赋值式口令 | `(api_key\|secret_key\|access_token\|auth_token\|client_secret\|password\|passwd\|bearer)\s*[:=]\s*"…8+字符"` |
| 文件名 | `*.pem *.key *.p12 *.pfx *.jks *.keystore *.mobileprovision *.provisionprofile *.cer *.crt *.der *.env .netrc .npmrc .pypirc *.gpg *.asc *.kdbx id_rsa id_ed25519 credentials* secret*` |
| Apple 签名材料 | `Developer ID`、`Apple Development/Distribution`、`TeamIdentifier`、`DEVELOPMENT_TEAM`、`notarytool`、`keychain-profile`、`codesign -s <身份>` |

命中且判定为无害的：

| 路径 | 内容 | 判定 |
| --- | --- | --- |
| `runtime/third_party/mbedtls/library/pk_internal.h` | PEM 头字符串常量 | 上游代码，不是密钥 |
| `tests/core/test_egress.c`、`tests/net/run.sh` | `http://user:secret@127.0.0.1:3128` 等 | 测试用的假凭据，只连本机 |
| `runtime/core/net/egress.{c,h}`、`runtime/refactor/10-network.md` | `http://[USER[:PASSWORD]@]HOST:PORT` | 语法说明 |
| `.github/workflows/release.yml` | `${{ secrets.WISP_R2_ACCESS_KEY_ID }}` 等 | 只有密钥名，没有值；文件已被导出排除 |
| `runtime/embed/web/cloudflare/**/wrangler.jsonc` | Worker 名、R2 桶名 `vmia-web`/`vmia-downloads`、域名 `wisp.me` | 无账号 ID、无令牌；见 3.4 |
| `runtime/host/darwin/sandbox.plist`、`hv.plist`、`Info.plist` | entitlement 列表 | 不是签名身份；签名在构建时用 ad-hoc（`codesign --sign -`） |
| `runtime/refactor/15-credentials.md` | 文件名含 credentials | Linux uid/gid 凭据模型的设计文档 |

`.gitignore` 已忽略 `*.snap`（快照可能含进程内存和凭据），这是对的；建议公开仓库保留这条。

## 3. 内部与个人痕迹

不在本文复述任何秘密值；下面的“内容”只到足以定位的程度。

### 3.1 个人路径、个人身份

| 路径 | 内容 | 建议 |
| --- | --- | --- |
| `runtime/DARWIN_HANDOFF.md:778` | 维护者本机的 `/Users/<个人用户名>/.codex/…` 截图路径 | 导出已排除整个文件 |
| git 历史 | 全部提交的作者是个人姓名和个人 Gmail | 导出不带历史；若希望公开仓库首个提交署名为项目而非个人，在新仓库首个提交时自行设置 |
| `.github/CODEOWNERS`、`runtime/embed/package.json`（`repository.url`）、`runtime/tools/release_artifact.sh:71`（`source_docs`）、`runtime/refactor/34-wasm.md:639` | 私有仓库 `beordle/vmia` | **发布前修改**：改成公开仓库的地址（若公开仓库仍叫 `beordle/vmia` 则只需确认）。CODEOWNERS 若沿用个人账号可保留 |

其他 `/Users/…`、`/home/…` 命中均为测试数据（`/Users/test`、`/Users/vmia`、`/home/u`、`/home/alice`）或客机内的
固定账号，保留。

### 3.2 第三方公司与其内部名称

| 路径 | 内容 | 建议 |
| --- | --- | --- |
| `runtime/DARWIN_HANDOFF.md:51` | 宿主上第三方公司的内部终端安全守护进程的 launchd 标签（`com.<公司>.iOA*`），说明它来自维护者所在单位的工作电脑 | 导出已排除；`deny-text` 防止它从别处回流 |
| `runtime/refactor/90-known-defects.md:530` 起 | “QQ 音乐”在 Wine 下的缺陷记录，分支名 `claude/qqmusic-wine-evidence` | 应用名本身可公开（公开软件），**删掉分支名**；可考虑改写为“某 32 位 Chromium 内核 Windows 应用” |
| `runtime/core/snapshot/http_source.h:6`、`runtime/refactor/11-snapshot.md:68` | “Tencent COS / 腾讯云 COS” 作为对象存储例子 | 保留（公开产品） |
| `runtime/refactor/46-workspace-cloudfs.md:140` | “阿里云邮件验证码”、Better Auth、D1 | 属于云服务产品规划（见 5.2） |
| `runtime/refactor/40-vdebug.md:94–127`、`runtime/tools/vtrace_darwin/test_vtrace_darwin.sh` | 在本机用原生追踪器跑 Codex CLI / Codex App Server / `ChatGPT.app` | 属于 Mach-O 追踪工具（见第 4 节）；保留的话措辞无问题，但它说明测试环境装了哪些商业应用，建议随 Mach-O 一起移出 |
| `tests/elf-runtime/claude_startup.py`、`tests/elf-runtime/claude_desktop_frame.py`、`runtime/README.md:195` | 用 Claude Code / Claude 桌面版作为基准负载 | 公开产品名，可保留；`claude_desktop_frame.py` 运行 Mach-O 桌面应用，归第 4 节 |
| `SKILL.md:50`、`runtime/embed/web/workspace_store.mjs`、`runtime/refactor/34-wasm.md` 等 | 微信内置浏览器兼容性 | 保留 |

### 3.3 私有 CI、内部主机、内部分支

| 路径 | 内容 | 建议 |
| --- | --- | --- |
| `.github/runner/{README.md,guard.sh,guard.ps1,service.conf}` | 私有仓库数字 ID、维护者账号 ID、“与其他项目共用机器”的 runner 加固方案 | **导出排除**（已做） |
| `.github/workflows/*.yml`（6 个）、`.github/actionlint.yaml`、`.github/actions/setup-moon-zig/` | 全部 `runs-on: [self-hosted, …, vmia]`，`if:` 里写死账号 ID；`vmia-crossover`、`vmia-publish` runner 标签 | **导出排除**（已做）；**发布前补**公开 CI |
| `tests/release/runner_policy.py` | 校验上面的 runner 策略 | 导出排除（已做） |
| `README.md`、`RELEASE_SUPPORT.md`、`CONTRIBUTING.md` | 链接到被排除的 `.github/workflows/*.yml`、`.github/runner/README.md`（导出树里成为断链，见 9.3） | **发布前修改** |
| `runtime/tools/check_build.sh:141,385,388` | `CHECK_BASE` 默认 `origin/claude/wonderful-gates-ph48lt` | **发布前修改**为 `origin/main` |
| `runtime/refactor/19-layout.md:209,350,422`、`22-single-process.md:411,418`、`34-wasm.md:597`、`42-gles.md:21`、`90-known-defects.md:111,271,533`、`perf-locks.md:90` | 私有分支名（`claude/*`）与 `origin/main` 上的比较 | **发布前修改**：删掉分支名，保留结论 |
| `runtime/refactor/*.md`、`runtime/refactor/perf-*.md` 等 | 大量短提交哈希（如 `perf-jsc.md` 19 处） | 公开树里这些哈希无从查证。可保留作历史记录，或统一改写为“某次提交”；不阻断 |
| `runtime/refactor/{00,01,02,04,05,29,90}*.md` | 引用不存在的 `PERFORMANCE_HANDOFF.md`（14 处）；`43-lazy-snapshot-cos.md` 引用不存在的 `handoff/wasm-core-layout/README.md`；`03-files.md`、`06-hosts.md` 引用被排除的 `DARWIN_HANDOFF.md` | **发布前修改**：删掉或改指公开文档 |

私有 IP：只有 slirp 风格的客机网络地址（`10.0.2.x`）、RFC1918 网段常量（策略代码）和测试里的示例地址，没有真实
内网主机。内部主机名：`*.local`、`*.lan`、`db.internal` 全部是测试数据。机器名：未发现个人机器名；文档里的
“10 核 M1 Max”“4 核 Xeon 容器”等只描述硬件，保留。

### 3.4 部署相关

`runtime/embed/web/cloudflare/`、`runtime/embed/wisp/cloudflare/`、`RELEASE_SUPPORT.md` 的 “Optional wisp.me
downloads” 写明了项目自己的域名 `wisp.me`、R2 桶名和部署步骤，没有账号 ID 和令牌（`WISP_R2_ACCOUNT_ID` 是 Actions
变量名）。若 `wisp.me` 是项目公开域名则**保留**；若不打算公开这套下载站，把
`runtime/embed/web/cloudflare/downloads/` 和 RELEASE_SUPPORT.md 对应一节**移出**。需要维护者决定。

## 4. 范围：Mach-O guest 与 macOS 宿主的分离

首发叙事是“暂停一个运行中的 Linux 程序，搬到另一个操作系统上继续跑，没有虚拟机，不要 root”。
`host/darwin/` 是 macOS 宿主（跑 Linux 客机，属于首发）**同时**也是 Mach-O guest（把原版 macOS / iOS 模拟器
用户态当客机跑：launchd、WindowServer、loginwindow、SpringBoard / 设置界面）的宿主层。两者在同一批文件里。

### 4.1 只属于 Mach-O guest 的文件（共 166 个，约 5.6 万行：22 个已默认排除，其余是清单的 `pending:` 行）

| 区域 | 文件 | 行数 | 谁引用 |
| --- | --- | --- | --- |
| Darwin ABI | `runtime/abi/darwin/*`（14） | 4 635 | `sources.txt` `[abi]`/`[core]`（`sandbox.c`）、`[abi-darwin]`、`[darwin-codesign]`；`core/` 多处 include |
| Darwin 系统调用 | `runtime/core/task/darwin_{syscall,workqueue,surface,devices,program}.*`（9） | 19 566 | `[abi-darwin]`；`core/task/task.h` 包含 `darwin_syscall.h` |
| 客机内驱动 | `runtime/guest/darwin/`（VMIAMetal、VMIAAudio、VMIACamera、VMIASimFramebuffer、VMIASimHID、VMIASurfaceRemote，11） | 7 139 | `sources.txt` `[guest-*]`、`[ios-surface-remote]`；`tools/build_macos.sh` 第 51–107 行；`environment_known.txt` |
| 宿主侧 | `runtime/host/darwin/{boot_ios,shared_cache,guest_services,vp_store,gpu_server,gpu_proxy,gpu_ipc,gpu_metal,darwin_trace,darwin_display}.*`（17） | 6 294 | `[macos-instance]`、`[darwin-aarch64]`、`[darwin-guest]`、`[darwin-guest-services]`、`[darwin-metal]`；`launch.c` 的 `boot-darwin`/`boot-ios`/`exec-darwin`/`inspect-darwin`/`display`/`trace-darwin` 子命令 |
| 原生追踪器 | `runtime/tools/vtrace_darwin/`（11） | 3 594 | `check_build.sh` 检查 I；`check_layout.sh` 有特例 `--exclude-dir=vtrace_darwin` |
| 单元测试 | `tests/core/test_darwin_*.c`（11） | 1 649 | `tests/core/run.sh` 自动收集 `test_*.c` |
| 客机测试 | `tests/elf-runtime/{darwin_*,test_darwin_*,ios_*,test_ios_*,claude_desktop_frame.py}`、`fixtures/{darwin_*,ios_*,raw_darwin_aarch64.S}`（85） | 12 243 | `sources.txt` `[test-darwin-*]`（13 个目标）、`check_build.sh` 检查 I 与场景表、`tests/elf-runtime/suite.py:1388`、`tests/net/accounting.py` |
| 性能 | `tests/perf/{darwin_*,test_darwin_*}`（8） | 636 | `check_build.sh` 检查 I |
| 文档 | `runtime/DARWIN_HANDOFF.md`；`runtime/README.md` 第 37–111 行；`runtime/refactor/40-display.md`（26 处）、`41-gpu.md`（13）、`15-credentials.md`（9）、`40-vdebug.md`（8）、`07-instance.md`（7）等章节；`tests/elf-runtime/README.md` 的 Darwin 部分 | — | 文档，删改即可 |
| 检查 | `runtime/tools/check_build.sh` 的 `check_I`（第 958–1503 行，约 550 行）与场景表第 170–230 行；`check_darwin_gpu_proxy` | — | 自身 |
| moon | **无**专属任务。`build-darwin-*`、`live-darwin-*` 全是 macOS 宿主跑 Linux 客机（属于首发），但它们经 `build_macos.sh` 链接了 Mach-O 段 | — | — |

其中 22 个文件（未被任何脚本、清单或检查引用的孤儿夹具和脚本）已在默认导出中排除，见清单第 3 节。

### 4.2 混合文件：两边都用，需要拆

| 文件 | Mach-O 相关 | 说明 |
| --- | --- | --- |
| `host/darwin/fixed_native.c`（195 KB） | 20 个 Mach-O 符号（见 4.5） | macOS AArch64 worker 的引擎宿主，Linux 客机同样走它 |
| `host/darwin/darwin_guest.c` | 16 个 | 每个 Darwin worker 的内核层 |
| `host/darwin/launch.c` | 子命令分派 | `vmia` 命令本身 |
| `host/darwin/{rootfs.c,instance.c,instance_shared.c,instance_jobs.c,aarch64_guest.c}`、`worker/darwin_aarch64.c`、`worker/ios_aarch64.c`、`host/darwin/gles_eagl.c` | 1–3 个 | 信号号转换、代码签名校验、日历事件等 |
| `host/darwin/guest_primitives.c` | 未能确认 | 没有 macOS SDK 时编译不了（缺 `IOKit/IOKitLib.h`），本审计未能分析它的符号（未验证） |
| `core/instance/process_table.{c,h}`（~510 处）、`core/snapshot/snapshot.c`（99）、`snapshot_process_table.c`（58）、`core/fd/sys_file.c`（53）、`core/instance/instance.h`（47）、`core/net/socket.c`（32）、`core/fs/tmpfs.c`（29）、`core/task/program.h`、`core/task/task.h`、`core/syscall.c`、`core/sys_misc.c`、`core/fs/procfs.c` 等约 40 个 core 文件 | Darwin 字段与钩子 | 每个宿主都编译 |

### 4.3 sources.txt：谁链接谁

| 目标 | 含 Mach-O 段 | 结论 |
| --- | --- | --- |
| `linux-x86_64-worker`、`linux-aarch64-worker`、`win32-*-worker`、`wasm32-*`、`esp32-*`、`linux-host-tests`、`win32-host-tests` | 只有 `[core]`/`[abi]` 里的 `abi/darwin/sandbox.c` 和 core 对 Darwin 头文件的包含 | 文件一排除即编译失败（4.4） |
| `darwin-vmia`、`darwin-x86_64-vmia` | `abi-darwin`、`darwin-codesign`、`darwin-guest-services`，外加 `darwin-guest`、`darwin-aarch64`、`macos-instance` 里的 Mach-O 文件 | 去掉 Mach-O 段后链接不全（4.5） |
| `ios-aarch64-worker` | 同上（iOS 宿主跑 Linux AArch64 客机，`live-cross-migrate-aarch64` 依赖它） | 同上；未单独实验（未验证） |
| `test-darwin-*`（13 个）、`darwin-metal`、`guest-metal`、`guest-audio`、`guest-camera`、`guest-sim-framebuffer`、`guest-sim-hid`、`ios-surface-remote` | 全部是 Mach-O | 可整段删除 |
| `darwin-x86_64-compat`（Unicorn WoW64） | 否 | Rosetta worker 的 32 位实验，不属于 Mach-O guest；见 5.1 |
| `macos-display` | 否 | — |

### 4.4 实验一：带 `--with-pending` 导出（所有 Mach-O 文件都排除）

- `check_layout.sh`：失败。`sources.txt` 列出的 39 个文件不存在（`abi/darwin/*.c`、`core/task/darwin_*.c`、
  `guest/darwin/*`、`host/darwin/{boot_ios,shared_cache,guest_services,vp_store,gpu_*,darwin_trace,darwin_display}.c`、
  13 个 `test-darwin-*` 夹具）；`environment_known.txt` 有 12 行变成“陈旧行”（被排除文件读的
  `ELFRUN_OSLOG_STDERR`、`ELFRUN_LAUNCHD_PLIST`、`SIMULATOR_*`、`VMIA_GPU_TRACE` 等）。混合文件
  `fixed_native.c` 不在排除之列（它也服务 Linux 客机），它读的 7 个 Darwin 变量要等第 4.6 节拆分后才会消失。
- `build_linux.sh`：失败。106 个编译单元报 `core/task/task.h:15: 'core/task/darwin_syscall.h' file not found`，
  7 个报 `core/task/program.h:16: 'abi/darwin/macho.h' file not found`。也就是说，**Linux worker 现在就依赖
  Mach-O guest 的头文件**。

### 4.5 实验二：保留全部文件，只把 `abi-darwin`、`darwin-codesign`、`darwin-guest-services` 三段从 `darwin-vmia` 目标去掉

用 zig 0.15.2 按检查 G 的方式为 aarch64-macos 逐个编译、再链接，与不去段时的未定义符号做差（框架符号两边一样，
差集只含 VMIA 自己的符号）。新增 43 个未定义符号，引用方如下：

| 引用方 | 新增未定义符号 |
| --- | --- |
| `host/darwin/fixed_native.c` | `kernel_darwin_syscall`、`kernel_darwin_fork`、`kernel_darwin_reset`、`kernel_darwin_abi_lock/unlock`、`kernel_darwin_poll_mach`、`kernel_darwin_ingest_mach`、`kernel_darwin_signal_mask`、`kernel_darwin_wait_status`、`kernel_darwin_recover_pc`、`kernel_darwin_memory_pressure`、`kernel_darwin_set_platform_code`、`kernel_darwin_kevent_proc_ready/reset`、`kernel_darwin_workqueue_proc_ready/reset`、`darwin_abi_errno`、`darwin_darwin_to_linux_sig`、`darwin_macho_stack`、`kernel_gpu_trace_format` |
| `host/darwin/darwin_guest.c` | `kernel_darwin_abi_init`、`kernel_darwin_reset`、`kernel_darwin_snapshot_save/restore`、`kernel_darwin_spawn_apply`、`kernel_darwin_worker_exit`、`kernel_darwin_set_platform_code`、`kernel_program_prepare_darwin`、`kernel_program_verify_darwin_signer`、`kernel_program_verify_darwin_storage`、`kernel_program_matches_darwin_code`、`darwin_macho_sandbox_collection`、`darwin_cache_rebase_v5_page(s)`、`darwin_darwin_to_linux_sig`、`darwin_linux_to_darwin_sig` |
| `host/darwin/gpu_server.c`、`gpu_proxy.c` | `kernel_gpu_context_init/destroy`、`kernel_gpu_dispatch`、`kernel_gpu_lookup`（`core/gpu/gpu.c` 在 `[abi-darwin]` 段里） |
| `host/darwin/shared_cache.c` | `darwin_cache_rebase_v5`、`darwin_cache_text_mapping` |
| `host/darwin/rootfs.c` | `darwin_codesign_verify`、`darwin_macho_library_text` |
| `host/darwin/{instance.c,instance_shared.c}` | `darwin_darwin_to_linux_sig` |
| `host/darwin/instance_jobs.c` | `kernel_darwin_calendar_changed` |
| `worker/darwin_aarch64.c` | `kernel_darwin_initial_session` |

这只覆盖 aarch64 的 `darwin-vmia`；x86-64（Rosetta）和 iOS 目标没有单独做，`guest_primitives.c`、`darwin_trace.c`
因缺 SDK 头没能编译（未验证）。

### 4.6 让导出能丢掉 Mach-O guest 所需的代码改动

按“不改语义、只拆边界”的顺序，全部在私有仓库里做，做完后把清单里对应的 `pending:` 改成普通行：

1. **把 Darwin 状态从 core 的公共结构里拿出去。** `KernelProcess.darwin`/`darwin_audit`/`darwin_task_qos`、
   `KernelTask.darwin`（`core/task/task.h`）、`KernelProgram` 的 `darwin_*` 字段（`core/task/program.h`）、
   `KernelPidRecord`/`KernelPidTable` 的 `darwin_*` 字段与 `KernelDarwin*` 类型（`core/instance/process_table.h`）
   改为一个不透明的“客机 ABI 扩展”指针或附加表，由 Darwin ABI 自己分配与销毁。这会改变共享进程表和快照的布局，
   **快照格式需要升版本**（`core/snapshot/snapshot_process_table.c`、`snapshot.c` 里的 Darwin 分支随之移走），
   并在 `tests/snapshot-compat` 里确认旧格式被拒绝。
2. **把 core 里的 Darwin 策略调用换成钩子。** `core/syscall.c`（`kernel_ptable_darwin_sandbox_fork`、
   `kernel_ptable_darwin_proc_access`）、`core/sys_misc.c`、`core/fd/sys_file.c`、`core/net/socket.c`、
   `core/fs/procfs.c`、`core/fs/tmpfs.c` 对 `abi/darwin/sandbox.h` 的直接调用改为经 `abi/guest_abi.h` 的 ABI 表
   （没有 Darwin ABI 时为空操作）。然后把 `abi/darwin/sandbox.c` 从 `[abi]` 移到 `[abi-darwin]`。
3. **新建 `[darwin-macho]` 一类的段**，收纳 `abi/darwin/*`、`core/task/darwin_*`、`core/gpu/gpu.c`、
   `host/darwin/{boot_ios,shared_cache,guest_services,vp_store,gpu_server,gpu_proxy,darwin_trace,darwin_display}.c`，
   以及从 `fixed_native.c`、`darwin_guest.c` 中拆出来的 Mach-O 部分（Mach 消息轮询、Darwin 系统调用入口、
   Mach-O 栈与签名校验、dyld 共享缓存）；`rootfs.c` 的代码签名校验、`instance*.c` 的信号号转换、
   `instance_jobs.c` 的日历事件、`worker/darwin_aarch64.c` 的 `kernel_darwin_initial_session` 改为经该段注册的
   回调。`darwin-vmia`/`darwin-x86_64-vmia`/`ios-aarch64-worker` 去掉这个段后要能链接（检查 G）。
4. **`host/darwin/launch.c`**：`boot-darwin`、`boot-ios`、`exec-darwin`、`inspect-darwin`、`display`、
   `trace-darwin` 子命令由该段注册，而不是写死在分派里。
5. **构建与检查脚本**：`tools/build_macos.sh`、`build_macos_rosetta.sh` 去掉 `darwin-metal` 对象与第 51–107 行的
   客机 bundle；`check_build.sh` 的检查 I（第 958–1503 行）与场景表中的 Darwin 行、`check_darwin_gpu_proxy`
   移出或做成“没有该段就说明跳过”；`tests/elf-runtime/suite.py:1388` 的 `raw_darwin_aarch64.S` 用例；
   `tests/net/accounting.py` 对 `darwin_net_accounting.c` 的引用；`tools/layout_rules.txt` 第 19、22、24、27、48、
   80 行对 `abi/darwin`、`guest/darwin` 的允许项；`tools/environment_known.txt` 的 Darwin 行；`check_layout.sh` 的
   `--exclude-dir=vtrace_darwin` 特例。
6. **文档**：`runtime/README.md` 第 37–111 行；`runtime/refactor/` 各篇中的 Darwin guest 章节（40-display、41-gpu、
   15-credentials、40-vdebug、07-instance 等）移到私有仓库的单独文档；`AGENTS.md`、`SKILL.md` 中的相关描述。

在第 1–3 步完成之前，任何“只排除文件”的导出都会让 Linux 构建失败；这不是导出脚本能解决的。

## 5. 其他不属于首发叙事的内容（不阻断，建议标为实验性）

### 5.1 建议保留但在 README 中标明“实验性”

| 内容 | 路径 | 说明 |
| --- | --- | --- |
| iOS 宿主（跑 Linux AArch64 客机） | `runtime/worker/ios_aarch64.*`、`runtime/embed/ios/`、`tests/ios/`、`tools/build_ios.sh`、moon `build-ios-*`、`live-ios-sim` | 属于“搬到另一个操作系统”，跨机迁移检查 `live-cross-migrate-aarch64` 依赖它；真机未运行 |
| ESP32-S3 | `runtime/embed/esp32/`、`host/esp32`、`[esp32-*]` 段 | README 已标实验性 |
| Android 用户态（Binder 等） | `tests/android/`（26）、`refactor/43-android-devices.md` | Linux ABI 范围内，但不是首发叙事 |
| GPU / Vulkan / GLES 转发、音频、Wayland 桌面 | `host/gles`、`host/vulkan`、`guest/gles`、`guest/vulkan`、`display/`、`refactor/40-display.md`、`41-gpu.md`、`42-gles.md` | 功能面大，未在原生 Windows 验证 |
| Wine / binfmt_misc 运行 Windows 程序 | `core/fs/binfmt_misc.*`、`refactor/90-known-defects.md`（QQ 音乐一节） | — |
| Rosetta worker 的 32 位 Unicorn 兼容 | `host/darwin/compat_x86.c`、`unicorn-2.1.4-shared-x86.patch`、`LICENSES/Unicorn-2.1.4.txt` | GPLv2 后端，发布脚本已拒绝把它静态链接进发布物；保留源码补丁需要在 README 里说明许可边界 |
| 外部一致性测试套件 | `tests/external/`（3793 个文件，占全树 62%） | 见 8.3 |

### 5.2 建议移出或推迟

| 内容 | 路径 | 建议 |
| --- | --- | --- |
| 云端工作区 / R2 CAS / D1 / 登录的产品规划 | `runtime/refactor/46-workspace-cloudfs.md`；实现的一部分在 `core/fs/cloudfs.*`、`runtime/embed/web/workspace_store.mjs` | 设计文档读起来是一个托管服务的商业规划（租户、登录、邮件验证码供应商），与首发无关。**移到私有仓库**（文档），代码保留需与维护者确认 |
| 下载站部署 | `runtime/embed/web/cloudflare/downloads/`、`RELEASE_SUPPORT.md` “Optional wisp.me downloads” | 见 3.4 |

### 5.3 对外文档需要改写（**发布前修改**）

- `README.md:255`：“Experimental work includes … cross-host migration” 与首发叙事相反；要么提升迁移的支持等级并写清
  已验证的宿主组合（Linux↔Windows(wine)↔macOS Rosetta↔wasm，见 `tests/matrix/CAPABILITY_MATRIX.md`），要么改叙事。
- `runtime/README.md` 第 37–111 行（Mach-O guest，命令名仍是旧名 `elfrun`）。
- `SKILL.md`：给代理用的技能说明，列出的能力（GPU 热插拔迁移、WebRTC post-copy、R2 CloudFs、ESP32）远超首发；
  建议精简到首发范围，或移出公开树。
- `AGENTS.md`：“What runs where”表把 iOS 写成 “compiles … has not been run”，而 `tests/matrix/CAPABILITY_MATRIX.md`
  写 iOS Simulator 已实机验证，两处需统一。

## 6. 草稿、交接、会话笔记

| 路径 | 性质 | 建议 |
| --- | --- | --- |
| `runtime/DARWIN_HANDOFF.md`（852 行） | 实验分支交接记录：个人路径、内部分支、未发布提交哈希、第三方公司内部守护进程 | **导出排除**（已做） |
| `runtime/refactor/TODO.md`、`90-known-defects.md`、`stability.md`、`perf-*.md` | 带日期和提交号的工作记录，但内容是产品层面的已知问题与测量 | 保留；清理分支名（3.3） |
| `runtime/refactor/19-layout.md` 第 7 节起 | 一次重构的执行日志（“基于 `fc2b6fe`（`origin/claude/…`）”） | 保留结论，删执行日志或分支名 |
| `runtime/refactor/43-lazy-snapshot-cos.md` | 引用不存在的 `handoff/` 目录 | 修链接 |
| `SKILL.md` | 代理技能卡 | 见 5.3 |
| `runtime/refactor/launch/`、`runtime/tools/release/` | 本审计与导出工具 | 不进公开树（已排除） |

没有发现 `notes.txt`、`scratch*`、`*.orig`、`*.rej`、`*.bak` 一类文件。

## 7. 二进制与大文件

- **可执行文件**：没有。受跟踪文件中没有 ELF / Mach-O / PE（`check_layout.sh` 规则 5 也检查这一点，导出树上通过）；
  唯一有执行位却不以 `#!` 开头的是上游的 `runtime/third_party/virglrenderer/src/gallium/auxiliary/util/u_format_parse.py`，无害。
- **压缩包、wasm、快照、库文件**：没有（`*.tar *.gz *.zst *.xz *.zip *.so *.dylib *.dll *.exe *.a *.o *.wasm *.snap *.pack *.dmg *.metallib` 均无）。
- **大于 1 MiB 的文件**：只有 `docs/blender/stack.gif`（1.55 MiB）。其余图片：`docs/blender/preview.png`（277 KiB）及
  4 张 PNG。建议保留（README 用它展示跨宿主渲染），或改为发布附件以压小仓库。
- 最大的文本文件：`runtime/core/task/darwin_syscall.c`（795 KiB，Mach-O guest）、上游库文件、
  `tests/external/gvisor/expectations/*.txt`（约 440 KiB）、`tests/perf/results/f457797-linux-x86_64.json`（337 KiB）。

## 8. 第三方许可

### 8.1 `runtime/third_party/`（进入发布物）

| 组件 | UPSTREAM.txt | THIRD_PARTY_NOTICES.md | release_notices.txt | 许可文件存在 |
| --- | --- | --- | --- | --- |
| Mbed TLS 3.6.8 | Apache-2.0（双许可中选） | 有 | 有 | 是 |
| zstd 1.5.7（解码器） | BSD-3-Clause（双许可中选） | 有 | 有 | 是 |
| SoftFloat 3e | BSD-3-Clause，**有本地修改**（UPSTREAM.txt 第 14 行起） | 有，并写明有本地修改 | 有 | 是 |
| virglrenderer 1.1.0 | MIT 等 | 有，并有逐文件声明 `LICENSES/virglrenderer.txt` | 有 | 是 |
| xterm.js（`@xterm/xterm` 6.0.0、`addon-fit` 0.11.0） | MIT | 有 | 有 | 是 |

五个组件与两份清单一致，许可文件都在。缺口：

1. **AGENTS.md 与实际不符**：AGENTS.md 说 `third_party/` 是“upstream code vendored unchanged … be edited: [may not]”，
   而 SoftFloat 有本地修改（THIRD_PARTY_NOTICES.md 写明了）。BSD 许可允许修改，问题只在项目自己的规则表述；
   **修 AGENTS.md** 或把修改移出 `third_party/`。
2. **Vulkan 声明转录**：`runtime/guest/vulkan/vk_icd.c` 写明“Minimal Vulkan 1.1 ABI types & constants (Khronos
   vulkan_core.h)”，`host/vulkan/host_vk_native.c` 也有 36 处 `VK_STRUCTURE_TYPE`。`vulkan_core.h` 是
   Apache-2.0 OR MIT。接口常量的转录风险低，但 THIRD_PARTY_NOTICES.md 对 OpenGL 的 `gl.xml` 写了声明、对 Vulkan
   没有；**建议补一行**。
3. **macOS SDK 声明桩** `runtime/tools/macos-sdk-stubs/`：按 SDK 原型手写的声明，只用于类型检查，不进发布物。
   风险低；建议在 README.md 里说明来源，THIRD_PARTY_NOTICES.md 可不列。后来加的 `Frameworks/*.tbd` 链接桩
   （交叉构建的 macOS 发布物用它们链接，`refactor/51-release.md`）同样是自己写的：只有框架的 install name
   和 VMIA 调用的符号名，不进发布物。签名工具 rcodesign（MPL-2.0）只在构建时运行，不进发布物。
4. **zig 运行时**：`LICENSES/zig.txt` 覆盖 musl、MinGW-w64、wasi-libc，已在 release_notices.txt。无缺口。
5. **JavaScript**：除 xterm 外没有第三方 JS；`runtime/embed/package.json` 没有依赖。无缺口。

### 8.2 只在源码中、不进发布物

| 内容 | 许可 | 清单中 | 备注 |
| --- | --- | --- | --- |
| `runtime/host/darwin/unicorn-2.1.4-shared-x86.patch` | GPLv2（Unicorn） | THIRD_PARTY_NOTICES.md 第 3 节、`LICENSES/Unicorn-2.1.4.txt` | 完整 |
| `tests/elf-runtime/jsc-seal-pages.patch` | BSD-2（WebKit） | 第 3 节、`LICENSES/JavaScriptCore.txt` | 完整 |

### 8.3 `tests/external/`（上游测试套件）

gVisor（Apache-2.0）、LTP（GPL-2.0-or-later / GPL-2.0-only / LGPL-2.1+）、Abseil（Apache-2.0）、GoogleTest
（BSD-3-Clause）、Google Benchmark（Apache-2.0）：每个都有 `UPSTREAM.txt`、上游许可文件，THIRD_PARTY_NOTICES.md 第 2 节都列出。
无缺口。需要维护者**决定**的一点：LTP 的 GPL 源码随 MIT 仓库一起公开是允许的（独立作品，许可已声明），但它占全树文件数的
43%；也可以改成测试时按 `UPSTREAM.txt` 的 pin 下载（`tests/external/import.py` 已有导入逻辑）。

## 9. 导出工具与验证结果

### 9.1 工具

- `runtime/tools/release/public.manifest`：排除清单。普通行在每次导出中排除；`pending:` 行只在 `--with-pending`
  时排除（第 4 节的 Mach-O guest，现在排除会破坏构建）；`deny-text:` 行是导出后对文本的禁止模式扫描
  （跳过 `third_party/` 和 `external/`）。每个模式必须至少匹配一个受跟踪文件，否则导出失败——过时的行不会悄悄失效。
  `strip: NAME` 行把保留下来的文本文件里 `<!-- strip:NAME` 开头的行到 `<!-- /strip:NAME -->` 之间（含两行）去掉：
  `private-ci`（AGENTS.md、CONTRIBUTING.md、RELEASE_SUPPORT.md 讲私有 runner 和工作流的段落），`darwin-guest`
  （`runtime/README.md` 的 Mach-O guest 一节；它发不发布还没定，删掉这一行就发布这一节）。名字不标记任何块、
  块没有闭合，导出都失败。
- `--strict` 还检查导出树里 Markdown 文件的相对链接（`](PATH)`、`href=`、`src=`）：指向树里没有的路径就失败。
  2026-12-14 起导出树里没有这样的链接（AGENTS、CONTRIBUTING、RELEASE_SUPPORT、guide 指向私有工作流的链接改为
  上面的块或不带链接的文字；`03-files.md` 指向 `DARWIN_HANDOFF.md`、`47-hostfs-handoff.md` 指向本分支没有的两个
  脚本的链接改为文字）。
- `runtime/tools/release/export_public.sh`（POSIX sh，dash 下语法检查通过）：
  `sh runtime/tools/release/export_public.sh [--ref REF] [--with-pending] [--strict] [--list] OUT_DIR`。
  导出的是**提交**（`git ls-tree` + `git archive`），不是工作区，所以同一 REF 和清单总得到同一棵树（两次导出 `diff -r`
  完全相同）；不带 `.git`；导出后核对“写出的文件 == 保留清单”；排除清单写到 `OUT_DIR.excluded.txt`（树外）。
  依赖：git、tar、awk、find、grep（`grep -r --exclude-dir` 是 GNU/BSD 扩展）、`mktemp -d`。
- 两个新文件落在 `check_build.sh` 场景表之外，按表的规则改动它们会触发开发级检查；没有为它们加场景行
  （本次任务不修改现有文件）。

### 9.2 默认导出（不带 `--with-pending`）

在 `8d6a1e42` 之上加本次提交后导出：6103 个文件，排除 37 个（含本文与导出工具自身）。

| 检查 | 结果 |
| --- | --- |
| `sh runtime/tools/check_layout.sh`（导出树，无 `.git`） | **通过** |
| `ZIG=…/zig sh runtime/tools/build_linux.sh /tmp/vmia-pub-build` | **构建成功**（约 75 秒，4 核），`vmia run --root / /bin/echo hello` 输出 `hello` |
| `check_build.sh --only A` | 通过 |
| `check_build.sh --only B,G`（zig，无 `MACOS_SDK`） | **失败**，原因与导出无关：在未改动的工作树上以完全相同的原因失败——macOS 声明桩缺 `CoreGraphics/CoreGraphics.h`（`host/darwin/darwin_trace.c`）和 `IOKit/IOKitLib.h`（`host/darwin/guest_primitives.c`），检查 B 还把 `display/display_win32.c`、`gui_win32.c` 当 macOS 源编译（缺 `windows.h`）。这是现有检查的缺陷，**发布前应修**（公开贡献者没有 SDK 时 B、G 会一直红） |
| `deny-text` 扫描 | 命中 3 个文件：`runtime/refactor/19-layout.md`、`42-gles.md`、`runtime/tools/check_build.sh`（私有分支名，见 3.3）；`--strict` 下导出因此失败 |
| 文档断链（导出树内相对链接） | `README.md`、`RELEASE_SUPPORT.md`、`CONTRIBUTING.md` 指向被排除的 `.github/workflows/*`、`.github/runner/README.md`；`03-files.md` 指向 `DARWIN_HANDOFF.md`；`43-lazy-snapshot-cos.md` 指向不存在的 `handoff/`（原树中就断） |

未在导出树上运行：检查 E、L、V、H、K、S/N/M、U（未验证）。

### 9.3 带 `--with-pending` 的导出

183 个文件被排除。`check_layout.sh` 失败、`build_linux.sh` 失败，原因见 4.4。这是预期的：它证明 Mach-O guest 需要
先按 4.6 改代码。

### 9.4 发布当天的建议流程

1. 在私有仓库完成第 0 节阻断项 1–4 的修改并合入 `main`。
2. 把清单中已能排除的 `pending:` 行改为普通行；`sh runtime/tools/release/export_public.sh --strict OUT` 必须退出 0。
3. 在 `OUT` 中跑 `check_build.sh --all-quick`（至少 A、E、L、X、V），在 Mac 上跑 `moon run vmia:live-macos`。
4. `cd OUT && git init && git add -A && git commit`，作者设为项目身份；推到新的公开仓库。
