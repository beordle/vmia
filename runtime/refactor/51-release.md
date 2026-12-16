# 发布与一行安装

读者用一行命令装上 vmia：

```sh
curl -fsSL https://play.wisp.me/install.sh | sh        # Linux、macOS
irm https://play.wisp.me/install.ps1 | iex              # Windows
```

本文说原生发布物从哪来、怎样构建和验证、怎样发布，以及两个安装脚本做什么。所有者的决定：原生发布物走
GitHub Releases 加一行安装脚本（主渠道）；npm 只发 WebAssembly SDK `@vmia/runtime`。用户文档是
`RELEASE_SUPPORT.md`，CI 主机的规矩是 `.github/runner/README.md`。

## 0. 结论

- **一个 Linux runner 构建全部归档。** Linux x86-64、Linux AArch64、Windows x64、Windows ARM64、macOS
  arm64 和 WebAssembly SDK 都在 `[self-hosted, Linux, X64, vmia]` 上由 zig 构建
  （`runtime/tools/release_artifact.sh`）。发布不再等 Mac runner。
- **macOS arm64 在 Linux 上交叉构建，只编译过。** `tools/build_macos_cross.sh`：zig 编译链接，框架用我们
  自己写的 `.tbd` 链接桩，Objective-C 部分（窗口、Metal）不在其中，用 rcodesign 做 ad hoc 签名。
  `tests/release/macos_cross.sh` 现在在 GitHub 托管的 Apple Silicon runner 上跑（第 2.4 节）：main 的每次 push 和
  每次发布。在它第一次通过并记下之前，归档的 Quick Start、安装脚本和 README 仍说它"compiled only"。
- **macOS 归档里的 `vmia` 是一个通用（fat）可执行文件：arm64 和 x86_64 两个 slice。** 同一个脚本
  `build_macos_cross.sh`（默认 `--arch universal`）分别交叉构建、签名两个 slice（zig 0.15.2 现在链接得了
  `arch/x86_64/shadow_entry.S`，以前说不能是旧结论），再用 `tools/macho_fat.py` 拼起来。arm64 slice 把 x86-64
  guest（x86-64 程序，或 x86-64 的快照，浏览器页面的快照就是）交给同一个文件的 x86_64 slice，Rosetta 运行它；
  Intel Mac 原生运行 x86_64 slice（06-hosts.md 第 6.4.7 节）。以前归档里另有一个 `vmia-x86_64`，现在没有了；
  归档名 `vmia-macos-arm64.tar.gz` 不变（安装脚本、镜像、下载索引都按它找），Intel Mac 的 `install.sh` 也装它。
  同样只编译过。单独的 `macos-rosetta-x86_64` 归档仍只能在 Mac 上用 Xcode 构建，
  发布不带它。
- **验证：Linux x86-64 在 Linux runner 上运行，Windows x64 在真 Windows runner 上运行，macOS arm64 在 GitHub
  托管的 Apple Silicon runner（`macos-15`、`macos-26`，虚拟机）上运行。** 其余只查内容和构建元数据
  （`verify_archive.py --inspect-only`）。两个安装脚本在各自的 runner 上对发布目录装一次。
- **发布在 GitHub 托管的 runner 上。** `publish-github` 不检出仓库，不运行仓库的代码，唯一的凭据是
  `contents: write` 的 `GITHUB_TOKEN`。原先单独的 `vmia-publish` 自托管机器不再需要（第 4 节说权衡）。
- **用户装到的东西跟着版本标签走，不跟 main。** 一个 `vX.Y.Z` 标签发 GitHub Release（latest），镜像到
  wisp.me/downloads（开了 `VMIA_WISP_MIRROR` 时），再从同一个标签构建、部署 play.wisp.me 的页面和它给出的
  两个安装脚本（`site.yml`，第 4.3 节）。main 的 push 不部署公开站点。每晚另有一个 prerelease `nightly`
  （第 4.2 节）：main 上 suites 通过了的那个提交，永远不是 latest，默认安装拿不到，`--version nightly` 才装它。
  Release 的说明取自 `CHANGELOG.md` 里这个标签的一节，没有就不发（第 5.1 节）。
- **安装脚本由浏览器页面的站点提供，从 wisp.me 下载镜像取，GitHub Releases 兜底。** `build_web.sh` 把仓库根的 `install.sh`、
  `install.ps1` 复制进页面目录；`embed/web/cloudflare/site.mjs` 和 `serve.mjs` 把 `.sh`、`.ps1` 当
  `text/plain` 给出。它们也作为 Release 的附件上传。

## 1. 归档

| 归档 | 构建 | 内容 | 验证 |
| --- | --- | --- | --- |
| `vmia-linux-x86_64.tar.gz` | `build_linux.sh`（zig，musl，static-pie） | `vmia` | 在 Linux runner 上运行：`--version`、计数器的检查点与恢复、handoff、coding-agent 示例（`verify_archive.py`）；`install.sh` 装一次（`tests/release/installer.sh`） |
| `vmia-linux-aarch64.tar.gz` | `build_linux.sh --arch aarch64` | `vmia` | 只查内容（有 `VMIA_LINUX_ARM64_RUNNER` 时 preflight 另跑 Blender） |
| `vmia-windows-x86_64.zip` | `build_windows.sh`（zig，MinGW） | `vmia.exe` | 在 Windows x64 runner 上运行：`--version`、`--sandbox none` 下的计数器；`install.ps1` 装一次（`tests/release/installer.ps1`） |
| `vmia-windows-aarch64.zip` | `build_windows.sh --arch aarch64` | `vmia-arm64.exe` | 只查内容 |
| `vmia-macos-arm64.tar.gz` | Linux 上 `build_macos_cross.sh`（两个 slice，`macho_fat.py` 拼接）；Mac 上 `build_macos.sh` 和 `build_macos_rosetta.sh`，同样拼接 | 通用的 `vmia`（x86_64、arm64）、`ELFRuntimeWorker.app`（只有 arm64） | 查内容、每个 slice 的 Mach-O 头（CPU、x86_64 slice 的 page zero）和 rcodesign 逐个 slice 读回的签名；`verify-macos` 在 GitHub 托管的 `macos-15`、`macos-26`（Apple Silicon）和 `macos-15-intel`、`macos-26-intel` 上跑 `tests/release/macos_cross.sh`（第 2.4 节）；在它第一次通过并记下之前仍算**只编译过** |
| `vmia-wasm.tar.gz`、`vmia-runtime.tar.gz` | `wasm-sdk.yml` | 两个模块；npm 包 | Node.js 里离线安装并运行（`tests/release/wasm_sdk.sh`） |

每个归档另有 `README.md`（Quick Start）、`BUILD-INFO`、许可与第三方声明，同以前。Quick Start 按构建方式
写：交叉构建的 macOS 归档说它只编译过、没有窗口和 GPU，以及浏览器下载后被隔离时怎么去掉隔离属性。

## 2. 交叉构建的 macOS vmia

### 2.1 编译和链接

与检查 G 的链接相同：`zig cc -target aarch64-macos.15.0`（`--arch x86_64`：`x86_64-macos.15.0`；最低 macOS 15，以前是 13.0，加
链接后由 `tools/macho_low.py` 把 page zero 缩成一页、加保留段 `__VMIALOW`、去掉 PIE，同 `build_macos_rosetta.sh`，06-hosts.md 6.4.7），`tools/macos-sdk-stubs` 补 zig 没有的几个 SDK
头文件。不同在于它要链接成能运行的程序：

- **框架的链接桩** `tools/macos-sdk-stubs/Frameworks/*.framework/*.tbd`：TAPI 文本文件，由我们写，不取自
  Apple 的 SDK。每个只有框架的 install name（`/System/Library/Frameworks/X.framework/Versions/A/X`）和 VMIA
  实际调用的符号。链接时 `-F` 指向它们；少一个符号就链接失败，所以检查 G 现在也跑
  `build_macos_cross.sh --no-sign`。新用到一个框架函数时把它加进对应 `.tbd`。libSystem 用 zig 自带的。
- **没有 Objective-C。** zig 没有 Foundation、Cocoa、Metal 可编译 `display/display_cocoa.m` 和
  `host/darwin/gpu_metal.m`。`host/darwin/objc_absent.c`（`sources.txt` 的 `[darwin-objc-absent]`）给出它们
  在文件作用域定义的符号：创建窗口得到 NULL，Metal 后端名叫 `none`、建不出上下文。不定义
  `VMIA_HAS_COCOA`，所以 `display/gui_darwin.c` 只有 headless。`host/darwin/launch.c` 的 `unsupported()` 在
  启动任何东西之前拒绝 `--gpu` 和带窗口的 `--gui`（`--gui`、`--gui=framebuffer` 等；`headless`、
  `headless-once`、`host` 照常），说 "not in this build"，状态 125。
- **不构建的**：`build_macos.sh` 另外做的客机插件 `VMIAMetal.bundle`、`VMIAAudio.driver`、
  `VMIACamera.plugin` 和 iOS 模拟器的部件。发布归档本来也只带 `vmia` 和 `ELFRuntimeWorker.app`。

### 2.2 签名：rcodesign

arm64 的 macOS 只运行签过名的代码，vmia 还要 `com.apple.security.hypervisor` 权限，worker 要 App Sandbox
权限和 hardened runtime。Apple 的 `codesign` 只在 macOS 上有，所以 Linux 上用 rcodesign
（apple-codesign，<https://github.com/indygreg/apple-platform-rs>，MPL-2.0，Rust 写的 Mach-O 签名工具）。

- **钉死版本和校验和。** `tools/rcodesign.sh` 下载 0.29.0 的 Linux musl 静态二进制（x86-64、AArch64），
  核对写在脚本里的 SHA-256（与该版本自己的 `SHA256SUMS` 一致，2026-12-14 取得），放进
  `~/.cache/vmia/rcodesign-0.29.0`；`RCODESIGN` 指向一个现成的也行，但版本必须是 0.29.0。
- **它只是构建工具**，不进发布物，不链接进 vmia；许可不影响归档的声明。新依赖的说明即本节。
- **签什么**：与 `build_macos.sh`、`build_macos_rosetta.sh` 相同，每个 slice 拼接前各签一次（签名只覆盖自己那个
  slice，偏移从 slice 开头算，拼接不动它）。arm64 slice ad hoc 签名，带 `host/darwin/hv.plist`；
  x86_64 slice ad hoc 签名，不带权限，不带 hardened runtime（Rosetta 下没有 Hypervisor.framework）；
  `ELFRuntimeWorker.app`（`vmia` 的副本加 `Info.plist`）ad hoc 签名，hardened runtime，带
  `host/darwin/sandbox.plist`。
- **怎样查**：rcodesign 自己的 `verify` 声明还不可信，所以脚本读回签名（`print-signature-info`），确认标志
  （`ADHOC`、`ADHOC | RUNTIME`）和权限键。真正的检查是 Mac 上的 `codesign --verify --strict`：
  `tests/release/macos_cross.sh` 和 Mac runner 上的 `verify_archive.py` 都做。
- **没有公证（notarization）。** ad hoc 签名的程序用 curl 下载（安装脚本就是）不带隔离属性，可以直接运行；
  浏览器下载的归档带隔离属性，Gatekeeper 会拦，Quick Start 说用 `xattr -dr com.apple.quarantine .`。
  要免去这一步需要 Apple Developer ID 证书和公证，这是所有者的决定，没有做。

### 2.3 在 Mac 上第一次运行

`tests/release/macos_cross.sh ARCHIVE [vmia-macos-check.tar.gz]`：不需要检出、Xcode 或 zig，几分钟。每一步打印
PASS、FAIL 或 SKIP，不在第一个失败处停下，最后打印一段要发回来的总结（macOS 版本、Apple Silicon 还是 Intel、Rosetta 是否安装、
各步结果）。Apple Silicon 和 Intel Mac 都能跑（Rosetta 下的 shell 被拒：要原生运行）。

- **归档**：`vmia` 是通用的（`lipo -archs` 是 `x86_64 arm64`，没有 lipo 时用 `file`），worker 只有 arm64，
  没有 `vmia-x86_64`；`codesign --verify --strict` 整个文件、每个 slice（`--arch`）和 worker，arm64 slice 有
  hypervisor 权限、x86_64 slice 没有权限；`arch -x86_64 vmia --version`（和 Apple Silicon 上的
  `arch -arm64 vmia --version`）与 `BUILD-INFO` 相同。
- **哪个 slice 在跑**：带 `--name` 的实例起来后看 `vmia run` 那个进程的 `ps -o flags` 里的 `P_TRANSLATED`
  （0x20000）：Apple Silicon 上 x86-64 实例的进程被翻译（交接后的 x86_64 slice，pid 不变），AArch64 实例的
  不被翻译；Intel Mac 上都不被翻译。

- **AArch64（Apple Silicon）**：`--version` 与 `BUILD-INFO` 相同，Alpine
  3.21.3 AArch64（校验 SHA-256）里运行 busybox，`--gpu` 与 `--gui` 被拒，计数 shell 被 `vmia snapshot --exit`
  后 `vmia restore` 接着数下去。Intel Mac 上改为：AArch64 的 busybox 被拒（非零状态，并说原因）；`--gpu` 与
  `--gui` 用 x86-64 的根查。
- **x86-64，Apple Silicon 上 arm64 slice 交给 Rosetta 下的 x86_64 slice，Intel 上直接运行**：Alpine x86-64 里的 busybox
  （目录根、rootfs pack 根、`--platform linux/amd64`），`uname -m` 是 `x86_64`；`vmia exec` 进一个带 `--name`
  的 x86-64 实例；在这台 Mac 上快照并恢复一个 x86-64 计数 shell；恢复别处做的两个快照并接着数下去。没装
  Rosetta 时，默认 `vmia run` 自动回退到 arm64 原生 `ir-jit` 输出 `x86_64`，显式 `--engine shadow` 则必须以
  125 结束并说怎样装（`softwareupdate --install-rosetta`），其余依赖 Rosetta 的 x86-64 步骤
  SKIP。
- **别处做的快照**（`vmia-macos-check.tar.gz`）：`tests/release/macos_fixtures.sh` 在 Linux 上做，release 工作流
  也做一份，作为工作流工件 `macos-check`。里面有 Alpine x86-64 minirootfs、它的 rootfs pack（同
  `build_web.sh` 的 `rootfs.pack`）、`page.snap`（浏览器页面的代码路径：`vmia.wasm` 在 Node 里由
  `embed/js/node.mjs --snapshot-out` 保存，没有 Node 时退回 Linux vmia `--cpu x86-64-v2`）、`linux.snap`（Linux
  vmia，默认 CPU 基线，目录根），和 `MANIFEST`（怎样做的、各快照的 CPU 基线、SHA-256）。两个快照先在 Linux 上
  用 Linux vmia 恢复并接着数下去，才写进归档。`linux.snap` 的基线是 `x86-64-v3-crypto`：Rosetta 不提供其中的
  特性时恢复会报 "the guest cannot run on this CPU"，脚本单独说出这一种失败。

### 2.4 在 GitHub 托管的 macOS runner 上（Apple Silicon 和 Intel）

仓库公开以后，GitHub 托管的 macOS runner 对它免费，所以 2.3 节的脚本不再靠所有者手动在 Mac 上跑：

- **每次 push 到 main**（`runtime.yml` 调 `suites.yml`，`macos_cross: true`；`regression.yml` 也可选它）：
  `macos-cross-stage` 在项目自己的 Linux runner（`[self-hosted, Linux, X64, vmia]`）上用
  `release_artifact.sh macos-arm64 dev` 构建归档、用 `macos_fixtures.sh` 做快照，作为工件 `macos-cross` 上传；
  `macos-cross` 是一个矩阵，在 `macos-15`、`macos-26`（arm64；`macos-14` 已退役，`macos-latest` 现在是
  `macos-26`）和 `macos-15-intel`、`macos-26-intel`（x86-64；GitHub 文档 2026-12-14 列出的 Intel 标签就是这两个，
  `macos-13` 已不在其中）上各下载它们，跑 `macos_cross.sh`，把总结写进作业摘要。macOS 15 和 26 都跑，因为两者的
  Rosetta 不同（26 能执行 XGETBV 和 XSAVE，15 不能；06-hosts.md 第 6.4.7 节）。Intel Mac 的结果只有这两个
  runner 给出。
- **每次发布**（`release.yml` 的 `verify-macos`）：对 `build` 上传的那个归档（`release-native`）和
  `stage-macos-check` 的 `macos-check` 跑同一个脚本，另查总结里的 `BUILD-INFO` 就是这次的版本和提交；
  `bundle` 等它通过才打包，所以发布不再有手动的 Mac 步骤。
- **托管作业**：没有 secret，令牌只有 `contents: read`，只检出 `macos_cross.sh` 一个文件，运行的是自托管作业
  构建的字节。arm64 的 runner 上先装 Rosetta（`softwareupdate --install-rosetta --agree-to-license`，已有就跳过），
  让 x86-64 的步骤也跑；有一步 SKIP 也算失败，免得在缺了什么时悄悄通过。
- **Xcode 编译**：`ci.yml` 的 `macos-xcode` 在 `macos-15` 上用 Xcode 的 clang（`-Werror`）跑 `build_macos.sh` 和
  `build_macos_rosetta.sh`，只编译不运行，抓 zig 交叉构建看不到的、只有 Xcode 的编译器和 SDK 才报的错。它在
  GitHub 托管的 runner 上，所以 pull request（包括 fork 的）也跑；它不碰自托管 runner。
- **谁能触发**：构建作业在自托管 runner 上，条件与其他自托管作业相同（维护者在 main 上的 push、main 上的手动
  运行、新建的版本标签，`release.yml` 另有 main 上的定时 nightly；守卫 `guard.sh` 也只放这些）。托管作业依赖它，所以也只在这些事件上跑；pull request
  （包括 fork 来的）既不会到自托管 runner，也不会得到这个作业。
- **它不是什么**：GitHub 的 runner 是一台虚拟机，镜像是 GitHub 配好的，不是用户自己的 Mac：浏览器下载的隔离
  属性和 Gatekeeper、别的 macOS 版本、没装 Rosetta 的机器，它都不检查（装了 Rosetta 以后，没装时的提示
  也就不在这里验证）。

## 3. 安装脚本

`install.sh`（POSIX sh）与 `install.ps1`（Windows PowerShell 5.1 和 PowerShell 7）做同样的事：

1. 认出机器：`uname -s`/`uname -m`（macOS 不论 Apple Silicon 还是 Intel 都装 `macos-arm64`，里面的 vmia 是通用的；
   下一步提示里的 guest 架构按机器选，Rosetta 里的 shell 由 `sysctl.proc_translated` 认出是 Apple Silicon），
   `PROCESSOR_ARCHITEW6432`/`PROCESSOR_ARCHITECTURE`。`--target`/`-Target` 可以指定。
2. 选版本：`--version TAG`（或 `nightly`，第 4.2 节），否则读 `https://github.com/REPO/releases/latest` 的重定向
   （`.../releases/tag/TAG`；curl 的 `%{redirect_url}`，wget 的 `Location` 头，PowerShell 的
   `HttpWebRequest` 不跟随重定向）。不用 GitHub API：未认证时每个地址每小时 60 次，共用出口的用户会撞上；
   也不解析 JSON。`/releases/latest` 跳过 prerelease，所以 `publish-github` 把每个 Release 发成 latest
   （`--latest`，标题写 Alpha），不再是 prerelease。
3. 下载 `SHA256SUMS.txt` 和归档，只走 https（curl `--proto =https`，wget `--https-only`）：先从 wisp.me 的
   下载镜像（`https://wisp.me/downloads/TAG/`，`publish-wisp` 在 GitHub Release 之后填它），取不到再从
   GitHub Release。两个文件取自同一处。归档必须与清单里唯一的那一行相符，否则什么也不装，退出 1；不相符
   不会去试下一处。镜像没有这个版本，或只有一部分（上传中断：`publish.sh` 先传归档、最后传
   `SHA256SUMS.txt`，所以有清单就有全部归档；清单在而归档不在也照样跳过），就从 GitHub 取，同样按那里的
   `SHA256SUMS.txt` 校验（`tests/release/installer.sh` 用假的 curl 查：镜像只有清单时从 GitHub 装上）。
   `nightly` 不走镜像：镜像的对象写一次就不再变（`--if-none-match`、`immutable`），而 nightly 每晚都变，
   所以只从 `https://github.com/REPO/releases/download/nightly/` 取。
4. 装：`install.sh` 解到 `PREFIX/lib/vmia`（默认 `~/.local`），`PREFIX/bin/vmia` 是指向它的链接；
   `install.ps1` 解到 `%LOCALAPPDATA%\Programs\vmia`（`-InstallDir`），ARM64 的 `vmia-arm64.exe` 改名为
   `vmia.exe`，加进用户的 PATH（`-NoPath` 不加）。都不用 root 或管理员。先放到旁边再改名，替换旧的安装。
5. 本机目标时运行一次 `vmia --version`，然后打印下一步命令，用完整路径（`~/.local/bin` 常常不在 PATH
   上）：Linux x86-64 和 Windows x64 是 `vmia restore ~/Downloads/session.vmia-snap`（浏览器页面
   Download file 存下的，`$HOME\Downloads` 在 Windows 上）和 Alpine 的 shell；`PREFIX/bin` 不在 PATH 上时，
   按 `$SHELL` 说把哪一行加进哪个文件（`~/.zshrc`、`~/.bashrc`、`~/.profile`，fish 是 `fish_add_path`），
   不替用户改。macOS 的归档只编译过，而且只跑 AArch64 程序，恢复不了页面的 x86-64 快照：脚本这样说。

- **截断的下载什么也不做。** `install.sh` 整个是函数 `main`，最后一行才调用；`install.ps1` 整个是
  `& { param(...) ... } @args`：`irm | iex` 在调用者的会话里运行，参数、变量、`StrictMode` 和
  `ErrorActionPreference` 都留在块里，不漏到用户的会话。
- **仓库名在每个脚本里只有一处。** 仓库是公开的 `beordle/vmia`（https://github.com/beordle/vmia）：两个脚本
  开头各有一行（`REPO=beordle/vmia`、`$Repo = 'beordle/vmia'`），`--repo`/`-Repo` 可覆盖，只收
  `OWNER/REPO`（字母、数字、`.`、`_`、`-`），别的在下载之前就被拒绝。以前名字没定时的占位（`OWNER/NAME`，
  用到 GitHub 就退出 1）和它的测试已去掉。仓库改名时改这两行，以及 `runtime/embed/package.json` 的
  `repository.url`（`npm-publish.yml` 检查它）、`runtime/tools/release_artifact.sh` 的 `source_docs`、
  `tests/release/verify_archive.py`、`RELEASE_SUPPORT.md` 里 npm 的可信发布者、`.github/CODEOWNERS`。
- **不发任何统计。** 除下载本身不访问别处；没给版本时向 github.com 问一次重定向。
- **可测试。** `--from DIR`（或一个 https 地址）从本地目录取归档和清单，`--dry-run`/`-DryRun` 下载并校验
  后只说会装到哪里。`tests/release/installer.sh` 和 `installer.ps1` 用它们：装、再装、篡改的归档和清单里
  没有的归档被拒绝且不留文件。检查 L 用 L 自己的 vmia 做一个发布目录跑 `installer.sh`；release 工作流在
  Linux runner 和 Windows runner 上对真正的归档各跑一次。

### 3.1 `--restore URL`

浏览器页面的保存会给出 `https://play.wisp.me/s/ID`，并显示一行命令：
`curl -fsSL https://play.wisp.me/install.sh | sh -s -- --restore URL`，Windows 上
`& ([scriptblock]::Create((irm https://play.wisp.me/install.ps1))) -Restore URL`。

- **只收 https**；字符限于 URL 的安全子集（没有引号、`;`、`$`、空白）。
- **先问再下载。** 恢复出的程序以用户自己的权限运行，没有沙箱。所以脚本先写出 URL 的主机和警告 "this runs a
  program from a snapshot with your account's permissions; only restore snapshots you made or trust"，然后在
  终端上问 y/N：`curl | sh` 时 shell 的标准输入是管道，问题和回答走 `/dev/tty`；Windows 上是交互的控制台
  （`Read-Host`）。`--yes`/`-Yes` 不问；没有终端又没有 `--yes` 时拒绝，什么也不下载。这是 `vmia restore`
  自己的规则（31-cli.md 第 5.3 节）在脚本里的一份，问过以后以 `vmia restore --yes URL` 运行。
- PATH 上或安装位置已有 vmia 时直接用：给了 `--version` 时它必须是那个版本，没给时任何版本都行，但要认得
  `restore --yes`；否则先按第 3 节安装。
- 运行前打印要运行的命令，然后在前台运行：恢复的程序从 `/dev/tty` 读；Windows 上直接调用 `vmia.exe`（不经
  管道），控制台就是它的，用 `return` 而不是 `exit`，不关掉调用者的 PowerShell。`--dry-run` 只打印。
- 测试：`tests/release/installer.sh` 查 http 被拒、无终端（`setsid`）无 `--yes` 被拒且没有安装、`--yes`
  的 dry run 用已装的 vmia；`installer.ps1` 查同样三条（没有运行过）。本机还在伪终端里手工答过 n 和 y。

## 4. 发布工作流与 runner 的权衡

`release.yml` 有三个渠道：`v*` 标签（发布）、每晚的定时（nightly，也可以在 main 上手动运行并勾 `nightly`）、
main 上的手动 dry run（停在工作流工件）：

```
plan (ubuntu-latest, actions: read)：渠道、说明（CHANGELOG.md）、nightly 时 main 的 suites 是否通过
check-hosts ─┬─ preflight (release-preflight.yml, full；nightly 不跑)
             ├─ build-wasm (wasm-sdk.yml)
             ├─ build ─┬─ verify-linux
             │         ├─ verify-windows
             │         └─ verify-macos (macos-15/26, -intel, contents: read) ← 也要 stage-macos-check
             └─ stage-macos-check
bundle (Linux, 生成 SHA256SUMS.txt) ← preflight（nightly 时允许跳过）、build-wasm 和三个 verify
标签：  publish-github (ubuntu-latest, contents: write, --latest)
          ├─ publish-wisp (ubuntu-latest, R2 密钥, VMIA_WISP_MIRROR=true 时)
          └─ site (site.yml：Linux runner 构建页面 → ubuntu-latest 部署 play.wisp.me)
nightly：publish-nightly (ubuntu-latest, contents: write, --prerelease --latest=false)
```

- **跳过会往下传。** nightly 没有 preflight，`bundle` 靠 `!cancelled()` 越过这个跳过；它之后的发布作业若条件里
  没有状态函数，GitHub 隐含的 `success()` 看的是它之前的所有作业，于是也被跳过，日志里一个字都没有。nightly
  因此在 2026-12-16 之前一次也没发出去过（构建和验证全过，`publish-nightly` 却 skipped）。现在每个发布作业都写明
  `!cancelled()` 和它要的结果；`check_workflows.sh`（检查 A）对“跟在越过跳过的作业之后、自己却没有状态函数”的
  作业报错。

- **runner 守卫。** `guard.sh` 和 `guard.ps1` 允许 `release` 工作流在新建的版本标签、main 的手动运行和 main
  上的定时运行（`schedule`，nightly）上使用项目 runner，`guard.sh` 另允许 main 上手动运行的 `site`；被调用的
  `release-preflight.yml`、`wasm-sdk.yml`、`site.yml` 以调用者的工作流身份运行（标签上的 `site.yml` 是
  `release.yml@refs/tags/vX.Y.Z`，单独的 `site` 在标签上被拒）。定时运行的事件里可能没有 `repository`，这时
  守卫用 runner 的 `GITHUB_REPOSITORY_ID`；别的事件仍必须带。`tests/release/runner_policy.py`（检查 A）用
  合成的事件查这些。改了守卫，runner 上装的那份要由管理员重新装（`.github/runner/README.md`）。
  `publish-github`、`publish-nightly`、`publish-wisp` 和 `site.yml` 的 `deploy` 在 GitHub 托管的 runner 上，
  守卫管不到它们，也不需要管：每个都是一台只为它开的虚拟机，`publish-github`、`publish-nightly` 不检出、
  不运行仓库里的代码，只下载 bundle 工件、`sha256sum --check`、`gh release create`。
- **Windows runner 成了发布的必要条件**：`check-hosts` 在 `VMIA_WINDOWS_RUNNER` 不为 true 时失败，与以前
  对 Mac runner 的要求同类。macOS 的 preflight 只在 `VMIA_MACOS_RUNNER=true` 时跑（以前 `full` 时强制）。
- **权衡。** 以前写权限令牌在一台单独的、只带 `vmia-publish` 标签的自托管干净虚拟机上，好处是令牌不碰
  共享主机、也不消耗 GitHub 托管的分钟数；代价是要有人供应、维护、销毁这台机器，没有它就发不了版。现在
  发布作业在 GitHub 托管的一次性虚拟机上：同样不碰共享主机（令牌只在那台用完即毁的机器上），不需要额外
  机器；代价是信任 GitHub 托管镜像里的 `gh` 和
  `sha256sum`。验证过的字节由 artifact 传过去，发布前再按 `SHA256SUMS.txt` 校验一次。npm 发布本来就这样做
  （`npm-publish.yml`，OIDC 也只能在托管 runner 上）。wisp.me 镜像以前仍在 `vmia-publish` 上（第 4.1 节），
  现在也搬到托管 runner，`vmia-publish` 这个标签不再有任何作业用。
- **仓库已公开**（`beordle/vmia`，2026-12）：自托管作业的条件和守卫不再要求仓库是私有的，仍只收维护者在
  main 上的 push、main 上的手动运行和新建的版本标签；fork 来的 pull request 到不了项目的 runner
  （`.github/runner/README.md` "In a public repository"）。所有人的 pull request 由 GitHub 托管 runner 上的
  `ci.yml` 检查，公开仓库的托管分钟不收费。本节的结构不变。

### 4.1 wisp.me 下载镜像

查过（2026-12-14）：上传镜像的只有 `release.yml` 的 `publish-wisp`，它调
`runtime/embed/web/cloudflare/downloads/publish.sh`：用 R2 的 S3 接口（`aws s3api put-object
--if-none-match '*'`，桶 `vmia-downloads`）逐个上传归档，每个从 `https://wisp.me/downloads/TAG/FILE` 读回
逐字节比较，最后才传 `SHA256SUMS.txt`；`deploy.sh`、`sync_r2.py` 只管页面的桶 `vmia-web`，不碰镜像。它只在
仓库变量 `VMIA_RELEASE_RUNNER` 和 `VMIA_WISP_MIRROR` 都为 true 时运行，而且要一台带 `vmia-publish` 标签的
自托管机器，而第 0 节已说那台机器不再需要。那天镜像上有 `v0.1.0-alpha.2` 到 `alpha.4`，GitHub 上这个仓库
没有任何 Release、也没有 `v*` 标签（只有 `npm/v*`）。两边对不上：这时不加 `--version` 的安装读
`/releases/latest` 找不到版本而失败，`--version v0.1.0-alpha.4` 从镜像装上。镜像上那几个版本是怎样传上去的，
这里查不到（仓库的 Actions 变量和运行记录在本机不可读）。

现在：`publish-wisp` 在 GitHub 托管的 `ubuntu-latest` 上运行（自带 AWS CLI 2，作业先打印它的版本；
`--if-none-match` 要 2.22 以后），只检出 `publish.sh`，R2 密钥只给这个作业；条件只剩 `VMIA_WISP_MIRROR ==
'true'` 和版本标签。密钥和变量的名字不变：变量 `R2_ACCOUNT_ID`，secret `R2_ACCESS_KEY_ID`、
`R2_SECRET_ACCESS_KEY`（`RELEASE_SUPPORT.md`）。镜像只收版本标签（`publish.sh` 拒绝不以 `v` 和数字
开头的），nightly 不上镜像。

镜像可靠不可靠，安装脚本都对：镜像没有、只有一部分、或不可达，都从 GitHub Release 取，按那里的清单校验
（第 3 节）。镜像和 GitHub 的清单出自同一个 bundle；脚本只核对取自同一处的清单，所以镜像本身被换掉时
校验挡不住，这一点和以前一样（信任落在 wisp.me 和 github.com 上）。

### 4.2 nightly prerelease

`release.yml` 的 `schedule`（每天 02:41 UTC），或 main 上手动运行并勾上 `nightly`：

- **只发 suites 通过了的提交。** `plan` 用只读令牌（`actions: read`）查 `runtime.yml` 在这个提交
  （`GITHUB_SHA`，定时运行时是 main 的最新提交）上、由 push 到 main 或在 main 上手动运行的那次是否
  `success`。还在跑、失败、没跑过，都不发，作业摘要里说原因，运行本身是绿的。合并队列上的运行（只跑
  Linux 和 Windows）不算。`nightly` 标签已经在这个提交上时，定时运行也不发（手动运行照发）。
- **和发布同样构建、同样验证**：版本标签是 `nightly`（`vmia --version` 是 `vmia nightly (COMMIT)`，Quick
  Start 的链接指向提交），`build`、三个 `verify`、`build-wasm` 照跑；`preflight` 不跑：同一个提交 push 到
  main 时 `release-preflight.yml` 已跑过（非 full），`bundle` 只在这一种情况下接受它被跳过。
- **发布**（`publish-nightly`，托管 runner，`contents: write`）：再校验一次 `SHA256SUMS.txt` 和归档里的
  `BUILD-INFO`，删掉旧的 `nightly` Release（不删标签），用 API 把标签 `nightly` 移到这个提交（没有就建），
  再 `gh release create nightly --prerelease --latest=false`，附件同正式发布。说明是这个提交的
  `CHANGELOG.md` 的 `[Unreleased]` 一节，前面一句说它是哪个提交、怎样装。删和建之间几秒内
  `--version nightly` 取不到，脚本说取不到并退出 1。
- **默认安装拿不到它。** GitHub 的 `/releases/latest` 是"最新的、不是 prerelease 也不是 draft 的 Release"
  （GitHub REST 文档 "Get the latest release"），nightly 是 prerelease 且 `--latest=false`，所以不加
  `--version` 的安装只会拿到正式版本。`install.sh --version nightly`、`install.ps1 -Version nightly` 只从
  GitHub 取（第 3 节）；`tests/release/installer.sh` 查它不问镜像、不问 `/releases/latest`。
- **谁触发**：定时运行的 `github.actor`、`triggering_actor` 是最后改了这个 cron 的人；工作流和守卫都要求是
  维护者，所以 cron 那一行由维护者的提交改。仓库规则若保护所有标签，要让 GitHub Actions 能更新 `nightly`
  （或只保护 `v*`），否则 `publish-nightly` 移不动标签而失败。

### 4.3 页面与安装脚本跟着标签部署

play.wisp.me 的页面和它给出的 `install.sh`、`install.ps1`（`build_web.sh` 从仓库根复制）以前由运营者从某个
检出手动部署（39-terminals.md 第 6.3 节），所以站点上的安装脚本可能比 Release 新或旧。现在由
`.github/workflows/site.yml` 部署，只从版本标签：

- `release.yml` 的 `site` 作业在 `publish-github` 之后调用它（`with: tag`，`secrets: inherit`）；main 上的
  手动运行（`workflow_dispatch`，输入 `tag`）把一个已发布的标签再部署一次（重新部署，或退回旧版本；不是
  GitHub latest 时给一条警告）。main 的 push、nightly、dry run 都不部署。
- `build`（项目的 Linux runner，没有凭据）：查标签的形式，检出这个标签，确认它在 main 的历史上，取
  Alpine 3.21.3（核对 SHA-256），`EXTRA_CFLAGS` 给 `vmia.wasm` 打上标签和提交（同 `release_artifact.sh`），
  `build_web.sh --wisp wss://proxy.wisp.me/ --wisp-ticket /ticket --repo https://github.com/beordle/vmia`，
  确认目录里的两个安装脚本就是标签里的，上传工件 `site-TAG`（以点开头的 `.build` 不上传）。
- `deploy`（`ubuntu-latest`，环境 `play.wisp.me`，同一时间只有一个）：确认这个标签有已发布的、不是 draft
  也不是 prerelease 的 Release；没有凭据时说缺什么并失败；只检出标签的 `runtime/embed/web/cloudflare` 和
  `runtime/embed/wisp`，`deploy.sh WEB play.wisp.me snap.wisp.me`；最后从 `https://play.wisp.me/` 读回两个
  安装脚本，与构建的逐字节比较（等新 Worker 生效，最多约两分钟）。
- 凭据：新的 Actions secret `CLOUDFLARE_API_TOKEN`（Cloudflare API token：Workers 脚本、R2、wisp.me
  的 Workers 路由和自定义域名，即 wrangler 部署 `wrangler.jsonc` 要的权限），放在仓库或环境 `play.wisp.me`
  里；账户 ID 用已有的变量 `R2_ACCOUNT_ID`（镜像和页面在同一个 Cloudflare 账户上）。以前没有任何工作流
  用 Cloudflare 的 API token，这个名字是新的，要所有者建。
- Wisp 中继（`runtime/embed/wisp/cloudflare/deploy.sh`）和下载镜像的 Worker
  （`downloads/wrangler.jsonc`）不在其中，仍由所有者手动部署：它们不随版本变。

#### wisp.me 首页（`website/`）

2026-12-15 以前，wisp.me 的根 `/` 由下载镜像的 Worker（`vmia-downloads`）接管：它把请求转给 zone 的源站，
源站上是一个与本仓库无关的旧演示（"Windows XP + Alpine Linux"，不在仓库里），Worker 只用 `HTMLRewriter`
往它的工具栏里插一个 Downloads 按钮。现在根是项目的首页：顶层目录 `website/`（不在 `runtime/` 下：它不含
运行时代码，`check_layout.sh` 不看它），英文 `/`、中文 `/zh/`，纯 HTML、CSS 和一个小脚本，不引用任何外部
资源（`website/README.md`）。

- **构建**：`website/build.py OUT --version TAG --summary FILE` 复制 `website/src/` 并填字段：徽章是 GitHub 上
  最新的已发布版本（没有时写 "alpha"，链到 CHANGELOG.md）；性能一节的数字全部取自 perf-data 分支的
  `summary.json`（Linux x86-64 的 CPU 用例的中位数范围、fork+exec、页的首次访问、WebAssembly 的 CPU 用例），
  取不到时用仓库里的副本 `website/perf.json`（2026-12-14 那一轮，每台机器 1 轮）。
- **服务**：Worker `vmia-home`（`website/worker.mjs`、`website/wrangler.jsonc`），文件是它的静态资源
  （`ASSETS`，`html_handling: auto-trailing-slash`），Worker 先运行，给每个响应加内容安全策略
  （`default-src 'none'`，只许本站的脚本、样式和图片）、`X-Frame-Options: DENY` 和 `no-cache`。它是 wisp.me 的
  自定义域（custom domain），答 wisp.me 的每个路径（没有的页是它的 404）；`wisp.me/downloads`、
  `wisp.me/downloads/*` 是镜像 Worker 的路由，路由先于自定义域匹配，所以仍归镜像。镜像的
  `wrangler.jsonc` 去掉了 `wisp.me/` 这条路由和转发源站的代码。自定义域原属旧的演示 Worker
  `vmia-xp-desktop`（已下线）；第一次部署时把它改指 `vmia-home`（Workers 自定义域的 API，DNS 记录不变）。
- **部署**：`.github/workflows/website.yml`，只在 GitHub 托管的 `ubuntu-latest` 上，同一时间一个
  （`concurrency: wisp-home`，不取消进行中的）：main 上改了 `website/**` 的每次 push（改字不等发版）；
  `release.yml` 的 `website` 作业在 `publish-github` 之后调用它（徽章跟上新版本）；main 上的手动运行；每晚的性能矩阵（`perf.yml`）在 main 上成功跑完之后（`workflow_run`，数字跟上 perf-data 分支，不用提交）。
  三种都检出 main 的 `website/`（稀疏检出，不持久化凭据），读最新版本和 `summary.json`，构建，
  `npx wrangler@4 deploy`，再从 `https://wisp.me/` 和 `/zh/` 读回，与构建的逐字节（SHA-256）比较，最多约
  两分钟。凭据：secret `CLOUDFLARE_API_TOKEN`（仓库或环境 `wisp.me`）；账户 ID 取 `R2_ACCOUNT_ID`
  （变量或 secret 均可），都没有时由 wrangler 按 token 所属的唯一账户自行确定（2026-12-15 首次部署时
  仓库只有 token，没有这个变量，部署在凭据检查一步就停了）。token 要有 wisp.me zone 的 Workers 路由权限和 Workers 脚本（含静态资源）的权限。
- **所有者要先做一次的事**（仓库这边做不了，未运行过）：
  1. 从含这次改动的 main 手动部署一次镜像的 Worker（`cd runtime/embed/web/cloudflare/downloads && npx
     wrangler@4 deploy`），让它放开 `wisp.me/` 这条路由；否则 `vmia-home` 的部署会因为路由已属于另一个
     Worker 而失败。
  2. 决定旧的 XP 演示去哪里。部署之后它在 `/` 上看不到了（它的其他路径仍会到源站）。要保留它，就把它放到
     别的主机名（例如一个子域）上；仓库里没有它，这里不替它决定，也不删它。
  3. 确认 `CLOUDFLARE_API_TOKEN` 的权限够上面的部署；需要时建 GitHub 环境 `wisp.me`（第一次运行会
     自动建一个没有保护规则的）。
  4. 在 main 上手动运行一次 `website.yml`（或等下一次改 `website/` 的合并），看读回一步通过。
- **检查**：A 的 `tests/website/test_home.py`（构建、两种语言的结构和链接、安装命令与 README 一致、路由与
  镜像的不重叠），H 先跑 `tests/website/home.mjs`（Chromium，390 和 1280 像素，两种语言，没有控制台错误，
  不向别的源请求任何东西）。
- **三块对比**（2026-12-15）：
  - **结构图**（`#inside`）：手写的内联 SVG，两种语言各一份；标签取自 AGENTS.md 的目录表和
    54-native-wasm-guest.md（快速通道只在 `vmia.wasm` 里、只在 Node 里跑过、快照还不能在原生宿主恢复）。
  - **迁移矩阵和迁移图**（`#migrate`）：`build.py` 从 `tests/migrate/MATRIX.json` 生成表（按 guest 架构分三张：
    x86-64、AArch64、wasm32；快照保留 guest 的架构，跨组的格子不存在）和 SVG 图（CI：绿色实线；手动：灰色实线；
    已知问题：琥珀色虚线；未做：不画）。`MATRIX.json` 属于测试，不属于网站：每个不是"未做"的格子列出证据
    （文件、要包含的原文、工作流里的作业），check A 的 `tests/migrate/test_migration_matrix.py` 核对文件存在、
    原文还在、作业存在且原文在那个作业的块里，"CI"格子必须点名一个工作流或 `check_build.sh`。所以测试改名、
    移走或删掉时 A 失败，页面不会比测试说得多。`website.yml` 因此也检出 `tests/migrate/`，`MATRIX.json` 改了也部署。
    "已知问题"的两个格子（macOS 上自己拍、自己恢复）指向 90-known-defects.md 里 GitHub 托管 macOS runner 上
    `vmia snapshot` 偶尔冻结超时的记录。
  - **五种方式的性能**（`#speed`）：同一份源码的原生构建、vmia 跑未改的 Linux 程序、vmia 的 wasm32 通道
    （浏览器）、普通 WebAssembly（WASI，Wasmtime）、vmia 在浏览器里模拟 x86-64，按相对原生的耗时画对数横条。
    数字只来自 `summary.json` 的 `five_ways`：`{"workload", "machine", "date", "ways": {"native",
    "vmia-elf", "vmia-wasm32", "wasmtime", "vmia-x86-wasm"}}`，每个值是比值或 null；没有这个对象时用仓库里的
    `website/five-ways.json`（除原生的 1.0 外全是 null），null 画成"测量中"。产生这些数的是另一个分支
    （`claude/bench-five-ways`）的工作，进夜间矩阵之前页面上没有任何一个数。
  - **用它的代价**（`#compare`）：vmia 与 Docker Desktop、WSL 2、VirtualBox、v86、WebVM（CheerpX）、
    Emscripten/WASI、CRIU 比较六件事，每个不显而易见的格子有脚注，链接到该项目自己的文档（2026-12-15 读过）；
    文档说不清的写"部分"或"文档未说明"，vmia 自己的代价（不是安全边界、macOS 早期、进程创建慢、浏览器网络
    经中继）写在同一张表里。外链只许出现在这些脚注里，域名在 `test_home.py` 和 `home.mjs` 的 `SOURCES`。
  - **以后 CI 能自动填的格子**：现在格子的状态是人按 CI 记录写进 `MATRIX.json` 的，测试只保证证据存在，
    不保证最近一次通过。能自动化的是 CI 上已经在跑的那些：`across.py` 的六个方向（`windows-stage`、`windows`、
    `migrate-return` 各打一行结果）、`macos_cross.sh` 的三步（`linux.snap`、`page.snap` 的恢复和 Mac 上自己拍
    自己恢复，作业摘要里已有 PASS/FAIL）、`ci.yml` `arm64` 的 `tests/linux/aarch64.sh`、检查 V 的
    `native_wasm_guest.mjs` 和 `run_aarch64.sh`。做法：每个作业把 `{from, to, result, run_id}` 写成工件，
    main 和 nightly 上的一个作业把它们合进 perf-data 那样的数据分支，`build.py` 像读 `summary.json` 一样读它，
    给格子加上"最近一次：通过/失败，日期，运行"；失败的格子不自动降级，而是让 A 之外的一个检查报出来，由人改
    `MATRIX.json`。不能自动的：手动的格子（`tests/matrix/cross_os_migrate.sh`、`wasm_cross_migrate.mjs`，
    要 Mac 加 QEMU；`suites.yml` 的 `macos` 作业要 `vars.VMIA_MACOS_RUNNER`，现在跳过）。
  - **没做的方向**（矩阵里的"未做"）：Windows ↔ macOS；macOS Intel → 其他宿主；Linux AArch64、macOS
    arm64 ↔ WebAssembly 上的 AArch64；iOS（只在模拟器里跑过，没有快照测试）；wasm32 通道 → 原生宿主（要原生
    `vmia` 里有 WebAssembly 运行时，54-native-wasm-guest.md 第 4 节），以及它在浏览器里的恢复。
- **没运行过**：`website.yml` 没有在 GitHub Actions 上运行过，只过了 YAML 解析和 actionlint 1.7.12（带
  shellcheck）；`wrangler deploy` 对 `website/wrangler.jsonc` 没有运行过（静态资源加 `run_worker_first` 加
  zone 路由这种组合、`auto-trailing-slash` 对 `/zh` 的重定向，都只照文档写，测试里是一个仿照的
  `ASSETS`）；页面只在 headless Chromium 里看过，没有在真手机、Safari 或 Firefox 上看过。

## 5. npm 与版本

- 版本标签 `vX.Y.Z` 或 `vX.Y.Z-PRE`（Alpha 期间的 Release 发成 latest，不标 prerelease，见第 3 节）。`BUILD-INFO` 和 `vmia --version` 是
  `vmia TAG (COMMIT)`。
- `@vmia/runtime` 的版本是同一个号去掉 `v`。npm 发布由 `npm/vX.Y.Z-alpha.N` 标签触发（守卫只允许这种形式），
  `npm-publish.yml` 要求同一提交上已有原生的 `vX.Y.Z-alpha.N` 标签：npm 上的 SDK 总是某个 GitHub Release
  的 WebAssembly 构建。发到 `alpha` dist-tag，经 OIDC 可信发布，要求 npm 11.5.1 以上。
- 所有者要在 npmjs.com 上做的事列在 `RELEASE_SUPPORT.md`。

### 5.1 CHANGELOG.md 与怎样发一个版本

仓库根的 `CHANGELOG.md` 照 Keep a Changelog 写，只写用户看得到的变化。`[Unreleased]` 一节随改动更新；
`runtime/tools/changelog.py VERSION` 打印一个版本的一节（`v0.1.0-alpha.5` 找 `## [0.1.0-alpha.5]`，带 `v`
的标题也认；`Unreleased` 找 `## [Unreleased]`），没有这一节或它是空的就退出 1。`release.yml` 的 `plan` 对
标签运行它，失败则整个发布不开始；nightly 用 `[Unreleased]`，空的时说 "Nothing listed under Unreleased."。
`tests/release/test_changelog.py`（检查 A）用合成的文件查它，并查仓库的文件有 `[Unreleased]`。

发一个版本（维护者 beordle，在 main 的 suites 绿了以后，Alpha 期间不定期）：

1. 照 `RELEASE_SUPPORT.md` "Before tagging a release" 查 runner 和 preflight；可以先在 main 上手动跑一次
   `release.yml`（dry run，`tag` 填要发的版本）。
2. 经合并队列合进一个提交：把 `## [Unreleased]` 改成 `## [X.Y.Z-PRE] - YYYY-MM-DD`，上面再放一个空的
   `## [Unreleased]`，文件末尾的链接相应加一行。
3. 在 main 上这个提交打标签并推送：`git tag vX.Y.Z-PRE <commit> && git push origin vX.Y.Z-PRE`。
4. `release.yml` 跑完：Release（latest）、镜像（开了时）、play.wisp.me。某一步失败时：`publish-github`
   之前失败，修了以后用新的标签；`publish-wisp` 可以单独重跑（已传的对象核对相同即过）；`site` 可以重跑，
   或在 main 上手动运行 `site.yml` 并填这个标签。

## 6. 运行过什么，没运行过什么

本机（Linux x86-64 容器，2026-12-14）运行过：

- `release_artifact.sh linux-x86_64` 和 `macos-arm64`（交叉构建并用 rcodesign 签名）；
  `verify_archive.py linux-x86_64` 全部通过，`macos-arm64 --inspect-only` 通过；rcodesign 读回的签名带
  正确的标志和权限。
- `install.sh` 对本地发布目录：dry run、安装、再装、篡改的归档被拒、没有清单行被拒
  （`tests/release/installer.sh`）；截断的脚本什么也不做；没给 `--repo` 时问的是 `beordle/vmia` 的
  重定向；不是 `OWNER/REPO` 的 `--repo` 被拒且不访问网络；不在 PATH 上时
  下一步用完整路径；没给版本时经重定向取版本、镜像没有时从 GitHub 取（PATH 上的假 curl 代替网络）。
  `--version v0.1.0-alpha.4 --dry-run` 对真的 wisp.me 镜像跑过（2026-12-14）；github.com 在这里不可达，
  重定向只对假 curl 跑过。
- `macos_cross.sh` 的快照步骤用 Linux worker 跑过（计数在快照处停在 19，恢复后从 20 数到 60）。
- 检查 G 链接交叉构建的两个 slice 并拼成通用 vmia；`release_artifact.sh macos-arm64` 的归档里只有一个
  `vmia`，`llvm-lipo-18 -info` 说 `x86_64 arm64`、`-verify_arch x86_64 arm64` 通过，`ELFRuntimeWorker` 只有
  arm64；`verify_archive.py --inspect-only` 查了每个 slice 的 CPU、x86_64 slice 的 `__PAGEZERO`（0x1000）和
  rcodesign 逐个 slice 读回的签名标志与权限（2026-12-14）。
- `macos_fixtures.sh` 做出快照，Linux vmia 恢复它们；`macos_cross.sh` 的流程用 Linux vmia 顶替 Mac 的两个 vmia
  跑过（只证明脚本逻辑，x86-64 的各步通过）。

**没运行过**：

- 交叉构建的通用 macOS vmia 一次也没在 Mac 上运行过（CI 的 `macos-15`、`macos-26`、`macos-15-intel`、`macos-26-intel` 作业
  还没有记录到结果）：arm64 slice 以 x86_64 slice 启动自己（`posix_spawn` + `setbinpref`）、Rosetta 下的运行和快照恢复、
  Intel Mac 上的原生运行、没装 Rosetta 时的提示，都未验证（06-hosts.md 第 6.4.7 节）；macOS 能否接受拼接后
  各 slice 的签名也未验证；Mach-O 能否被 dyld 加载、ad hoc 签名和权限能否被内核
  接受、worker 能否在 App Sandbox 里起来，都未验证。
- `install.ps1` 和 `tests/release/installer.ps1` 只写了，没有在 PowerShell 里运行过（这里没有
  PowerShell）；第一次运行是 release 工作流的 `verify-windows`。`& { param(...) } @args` 靠 `@args`
  把具名参数（`-From`、`-Yes`）传进块里，这一点也要在那里第一次被看到。
- `release.yml` 的新结构、`npm-publish.yml` 的版本检查没有在 GitHub Actions 上运行过。
- 渠道（第 4.1–4.3 节，2026-12-14）也只写了：`release.yml` 的 `plan`、`publish-nightly`、托管 runner 上的
  `publish-wisp`、`site.yml` 都没有在 GitHub Actions 上运行过，只过了 YAML 解析和 actionlint 1.7.12。没有验证
  的：定时运行的事件里有没有 `repository`、它的 `actor` 是不是维护者（守卫两种都接）；`runtime.yml` 运行的
  查询（`head_sha`、`branch=main`）在真实的数据上是否给出预期；`GITHUB_TOKEN` 能否移动 `nightly` 标签（取决于
  仓库规则）；`ubuntu-latest` 上 AWS CLI 的版本；新 token 的权限是否够 `deploy.sh`；读回安装脚本时 Worker
  多久生效。`changelog.py`、守卫（`runner_policy.py`）和 `install.sh` 的 nightly、镜像不全时的退路
  （`installer.sh`，对一个桩的发布目录）在本机跑过；`install.ps1` 的 `-Version nightly` 没有在 PowerShell 里
  运行过。
- `macos-cross`、`verify-macos`（第 2.4 节）只写了：工作流过了 `check_workflows.sh` 的解析，两个构建命令
  （`release_artifact.sh macos-arm64`、`macos_fixtures.sh`）在本机跑过，托管的 macOS 作业要在 GitHub 上第一次
  运行才算数。
- Windows 上的下一步提示（`vmia import` 后 `vmia shell`）在真 Windows 上没有运行过（31-cli.md 2.1）。
- `install.sh` 在 macOS 上（BSD 的 `mktemp`、`shasum`）没有运行过。

**没做的**：单独的 macOS x86-64 归档（x86-64 的 vmia 在 arm64 归档里）；Developer ID 签名和公证；Linux AArch64、Windows ARM64 的运行验证；
Homebrew、winget、scoop 等包管理器；安装脚本自身的签名（它们经 HTTPS 从 play.wisp.me 取得，信任落在那个
站点上）。
