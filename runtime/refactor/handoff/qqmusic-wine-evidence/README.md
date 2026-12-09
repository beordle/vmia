# 交接：QQ 音乐在 Wine 下跑到登录界面的截图

来源分支 `claude/qqmusic-wine-evidence`（2026-12-06），两个提交，各加一张 PNG（`evidence/` 下，共约 220 KB），在 main 上能干净打上。补丁用 `--binary` 生成，图片在补丁里。

## 补丁

1. `0001` `3cf18e64`：32 位的 QQMusic.exe 在 Wine 11.8 里，由 vmia 的 Linux worker 运行，网络走 broker 的拨号；首页，然后点登录入口 45 秒后出现带二维码的登录框（Xvfb，X11）。
2. `0002` `afa60033`：同一次运行换到合成器上：guest 里无头的 sway（wlroots，pixman 渲染），Wine 的 Wayland 驱动，用 wlr 虚拟指针点登录入口；分层窗口被合成（没有黑框），这是没有合成器的 Xvfb 做不到的。

只想看图不想打补丁：`git show afa60033:evidence/qqmusic-wine-wayland-login.png > a.png`（分支还在时），或者在一个临时工作树里 `git am` 这两个补丁。

## 接手要做的

决定这类应用证据放在哪里。main 没有 `evidence/` 目录；如果要收，建议和应用兼容性的记录放在一起（例如 `tests/apps/`），并写明复现步骤，而不只是截图。
