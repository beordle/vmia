# 显示：每个宿主共用的 Wayland 合成器，和浏览器里的画布

本文是设计加执行记录。代码在 `display/`；guest 测试是 `tests/wasm/shared_memory.c`（共享映射，原生和
wasm 输出一致），画面的检查见第 5 节。GPU 转发（virtio-gpu）是另一份：`41-gpu.md`。

## 1. 分层

guest 说 Wayland，在每个宿主上都一样。合成器的协议部分只写一次（`display/wayland.c`），不碰任何宿主的
头文件；宿主各补两样东西：

| 部分 | 接口 | 谁提供 |
| --- | --- | --- |
| 连接从哪里来，文件怎么收发、怎么映射 | `WaylandIo`（`display/wayland.h`） | 连接的"跑法"（runner） |
| 像素去哪里，输入从哪里来 | `HostDisplayHal` / `HostDisplayCallbacks`（`display/display_hal.h`） | 宿主的显示 |

两个 runner：

- `display/wayland_posix.c`：宿主自己的 AF_UNIX socket、`mmap`、`poll`、一个线程。guest 的 socket 是
  宿主的（macOS 的 GUI，`cli/gui.c`、`cli/instances.c`）。
- `display/wayland_kernel.c`：实例自己的 AF_UNIX（core 的，`core/net/unix_socket.h` 的
  `KernelUnixService`）。合成器是实例的一个服务：不是进程，没有任务，在实例的线程上被 worker 的循环
  调用，从不等待（会等就返回 `-EAGAIN`）。收到的文件装进它自己的描述符表；wl_shm 池是 tmpfs 文件
  （memfd），通过 `KernelFileOps.memory_object` 拿到宿主内存对象来看，读帧前 `host_memory_fetch`
  把 guest 通过自己的映射写的字节拿过来（wasm 上二者不是同一块内存，见 `34-wasm.md` M2 第 3 项）。
  键位表是 `kernel_tmpfs_text_create` 的封存文件，剪贴板的管道是实例的共享管道。

显示的位置是 guest 的约定，放在 core（`core/instance/run_spec.h`）：`--gui` 时 socket 在
`/run/vmia/wayland-0`，`run_spec_environment` 给 guest 设 `XDG_RUNTIME_DIR=/run/vmia` 和
`WAYLAND_DISPLAY=wayland-0`（在 `-e` 之前，用户可以覆盖）。

## 2. 协议核心补的语义

- `xdg_toplevel.set_fullscreen` / `unset_fullscreen`：全屏窗口的 configure 总是屏幕大小，状态带
  `FULLSCREEN`；HAL 可选地听到 `win_set_fullscreen`。嵌套的 weston（`--fullscreen`）要它。
- `wayland_compositor_dispatch` 没有待发的帧回调时返回 -1（原来是 50 ms 的轮询），M:1 的实例因此
  空闲时真的空闲。

## 3. WebAssembly 宿主

- `display/display_wasm.c`：HAL 是 `vmia` 模块的导入（`display_create`、`display_present` 等），
  输入是导出（`vmia_display_motion`、`vmia_display_key` 等），进合成器的事件队列，下一步 dispatch。
  帧不复制：`display_present` 给嵌入方的是模块内存里客户端缓冲区（内存对象的字节）的视图，只在调用期间
  有效。
- `worker/wasm_x86_64.c`：`--gui` 时在第一个进程的身份下建 `/run/vmia` 和监听 socket；
  `instance_step` 每轮调度后 dispatch 合成器，合成器动了就接着跑（回复可能让等它的 guest 线程能跑），
  下一个帧回调的时刻并入返回的截止时间。
- `embed/js/vmia.mjs`：`output.display` 的方法收窗口和帧，`pointer`、`button`、`key` 等送输入
  （文件头的注释是接口）。

## 4. 浏览器里怎么画

页面（`embed/web/`，`?gui[=命令]`）在 Web Worker 里跑 vmia，画布是 `transferControlToOffscreen` 交给
Worker 的 `OffscreenCanvas`，在同一个 Worker 里画：帧从模块内存直接上传，不过主线程。

- `screen.mjs` 是屏幕：按 WebGPU、WebGL2、Canvas2D 的次序取第一个能用的（`?screen=webgl2|2d` 把它排到
  最前，测试用）。三个都是一个窗口一张纹理（2D 是一张 `OffscreenCanvas`），`upload` 吃 stride，
  `draw` 从后往前画。帧是 B、G、R、A：WebGPU 用 `bgra8unorm` 纹理和 `writeTexture`，WebGL2 在着色器里
  `.bgra`、`UNPACK_ROW_LENGTH` 吃 stride，2D 在 JS 里换通道并去预乘。合成器说帧没有 alpha（XRGB）时
  画成不透明，不看那个字节；有 alpha 时预乘混合。
- 选 WebGPU 在前，是因为 GPU 转发（`41-gpu.md`）以后要在同一个设备上画；2D 合成本身它不比 WebGL2 快
  （瓶颈是 guest 的软件渲染）。
- `desktop.mjs` 是窗口管理：它就是 `vmia.mjs` 的 `output.display`。窗口的位置、层次、焦点、弹出窗口
  跟着父窗口、`xdg_toplevel.move` 拖动、最大化和全屏（`configure` 回给 guest）在这里。占了大半个屏幕的
  新窗口页面会替它最大化，但最小和最大尺寸相同的窗口（`xdg_toplevel.set_min_size`、`set_max_size`，
  Wine 对不能改大小的窗口这样发）不会：拉大它，程序仍按原来的尺寸理解指针的坐标。指针按住时
  抓住那个窗口。页面的输入（`pointer`、`button`、`wheel`、`key`）从主线程发来，键按
  `KeyboardEvent.code` 查 `keys.mjs` 换成 evdev 码，修饰键按 xkb 的位（Shift 1、Lock 2、Control 4、
  Mod1 8、Mod4 64）。按住一个键时浏览器和 macOS 会一再报告按下；Wayland 的客户端自己重复
  （`wl_keyboard.repeat_info`），所以合成器记着哪些键按着（`keys_down`），重复的按下不转发，
  `wl_keyboard.enter` 里报告按着的键。键盘离开桌面后松键不会再来，页面这时替它松开
  （`keys_up`）。检查 H 验证这两件事。
- 画用 `setTimeout` 节流到 16 毫秒一次，不用 `requestAnimationFrame`：Chromium 里 Worker 忙着跑 guest
  时，`requestAnimationFrame` 的回调只来了一次，之后再不来。
- 无头 Chromium 的 WebGPU 要 `--enable-unsafe-webgpu --enable-features=Vulkan --use-angle=vulkan
  --use-vulkan=swiftshader --use-webgpu-adapter=swiftshader`：不加时拿得到适配器，但画布不呈现，或者
  设备丢失（"A valid external Instance reference no longer exists"）。检查 H 这样启动它。
- 屏幕会丢：WebGPU 的设备（`device.lost`）和 WebGL2 的上下文（`webglcontextlost`）在 GPU 进程崩溃、
  驱动重置、画布合成不了时都会丢，规范要应用自己处理。我们的一台 CI 机器（AMD EPYC 9754，无头 Chromium
  153 和 160，SwiftShader 参数同上）上，worker 里的设备建得出来，但转交来的 OffscreenCanvas 一配置、
  一呈现，设备就丢了（reason "destroyed"），之前页面从此一片空白。现在：
  - `screen.mjs` 的 WebGPU 和 WebGL2 屏幕有 `lost`（丢了时 resolve 的 promise，带一句原因），2D 屏幕
    没有。随时丢都算，不只在启动时；靠事件，不靠超时。
  - `worker.mjs` 的 `follow` 跟着当前屏幕：丢了就让桌面先不画（`desktop.replaceScreen(null)`），向页面要
    一张新画布（`need-canvas`，页面回 `canvas`）——画布一旦给出某种上下文就不能换，旧画布只能扔——
    在新画布上按偏好列表里排在丢了的那种之后的再 `createScreen`（只往下走：WebGPU 丢了是 WebGL2，WebGL2 丢了是 2D，`?screen=` 排到前面的不会再回来），
    交给桌面，告诉页面现在用哪种画（`drawn-with`，页面据此改 `globalThis.vmiaDrawnWith` 和状态栏），
    再跟着新屏幕。`?gui` 桌面和 `mini_desktop.html` 的浮窗（`overlayScreen`）走同一条路。
  - 页面（`page.mjs`、`index.html`）：`#screen` 成了装画布的 `div`，输入、焦点、指针捕获都挂在它上面，
    换画布不用重挂；`mini_desktop.html` 换画布时把同样的处理函数挂到新画布上。
  - 窗口的最后一帧归桌面（`desktop.mjs`）一家：guest 只在有损伤时才发帧，帧的字节只在 `present` 期间
    有效，所以屏幕可能丢（WebGPU、WebGL2）或者正丢着时，桌面在 `present` 里复制一份（每窗口一块缓冲，
    尺寸不变就复用；代价是每帧多一次 memcpy 和每窗口一份帧大小的内存）；屏幕不会丢（2D）时不留，
    换到 2D 后也扔掉。屏幕只有由它做出来的纹理；新屏幕来了，桌面把每个窗口的这份帧上传一遍再画，
    不等 guest。
  - GPU 转发（`41-gpu.md`）：零拷贝时 `output.gl`、`output.vk` 是 `fromDevice(screen.device)`，和屏幕
    共用设备，设备丢了它们也就死了：GL/Vulkan 客户端在丢了的设备上的调用按 WebGPU 规范应是空操作（`webgpu_gl.mjs`、`webgpu_vk.mjs` 的每条路没查过，比如读回用的 `mapAsync` 会 reject；没跑过有 GPU 客户端时的丢失），
    `presentGpu` 交来的纹理是死设备上的，新屏幕（WebGL2/2D）没有 `presentGpuTexture`、`WebGPUGl` 也
    没有 `readExportedPixels`，于是这些窗口在新屏幕上是空的，不影响其他窗口的绘制和输入。没做：在新
    设备（或 WebGL2）上为 GL/Vulkan 客户端重建上下文，要重放它们的全部对象，不小。`output.gl` 是
    另建的 WebGPU 设备或 WebGL2（不零拷贝）时不受屏幕丢失影响，它读回的帧照常留一份。
  - `tools/build_html.py` 的单文件页面有自己的 worker，不跟屏幕丢失，丢了仍然空白（未做）。
  - 测试钩子：`page.mjs` 的 `globalThis.vmiaLoseScreen()`（只给测试用）让 worker 调当前屏幕的
    `lose()`：WebGPU `device.destroy()`，WebGL2 `WEBGL_lose_context.loseContext()`，和浏览器丢的走
    同一条路。

### 4.1 一个程序自己的页面（`app.mjs`、`app.css`）

上面的页面是给开发者看的：工具条、终端、一小块桌面。站点要是只给一个程序用，在 `site.json` 里写 `app`
（`build_web.sh --app APP.json`），页面就是那个程序的：没有工具条，终端收起来当日志，窗口占满页面，运行前有封面，
运行中有菜单。`?view=desktop` 仍是开发者的样子。

- **关于程序的话都在站点里**：名字、说明、语言、有哪几种开始方式（`starts`：各自的说明、海报和一段查询串）、按键、
  预热（`warm`）。格式写在 `app.mjs` 开头。页面里只有中英文的几句通用的话，没有哪个程序的名字。地址因此很短：
  `?start=ID`；地址里自己写的参数仍然优先（`startOf`）。
- **分工**：`page.mjs` 照旧管会话，只把发生的事告诉 `AppView`（每秒的帧数、结束、失败）；`AppView` 只管自己的界面，
  能动的只有交给它的三样：声音、屏幕（焦点）、日志。
- **放大**（`desktop.mjs` 的 `#layout`，`screen` 消息里的 `zoom`）：最大的窗口等比放大到屏幕放得下为止，居中，四周黑，最多
  4 倍。窗口大小固定、里面有一张占了大半的 GPU 画面（`presentGpu` 的子表面）时，窗口只是它的边框：放大的是那张画面，
  边框不画。页面的输入一直用屏幕坐标，`Desktop` 换成 guest 的；输入法的光标和内嵌网页的位置换回来。guest 不知道自己
  被放大了。不放大时换算是恒等的。
- **guest 的屏幕**（`Desktop.size`，`vmia.screen`）至少 1280×720，页面再小也是。显示器都有这个模式，程序会直接要它：Wine 只列出
  不大于屏幕的模式，页面的桌面只有 648 高时，要 1280×720 全屏的游戏找不到模式，报错退出。能改大小的窗口仍按页面的大小最大化；
  窗口比页面大时（固定大小的、全屏的），不放大的桌面整个等比缩小，让最大的那个窗口看得全、点得到；长大到边外的窗口移回来。
  屏幕大小只在开始时告诉 guest，之后页面变大它不知道。检查 H 的 `tests/web/desktop_unit.mjs`。
- **放大后的像素**（`screen.mjs`）：最近点取样在非整数倍时像素有宽有窄，线性取样发糊。现在用线性采样器，但把取样点
  推到像素中间，只在边界处留一个设备像素的过渡，所以放多大都清楚；一倍时和原来逐像素相同。2D 画布用浏览器自己的缩放。
- **什么时候进去**：封面一直在，直到程序连续两秒达到 `warm.rate` 帧，或者过了 `warm.most` 秒；没写 `warm` 时有第一帧就进。
  从快照恢复时，`warm.most` 从快照全部到了才算起：没到之前画面停着是在等内存（43-lazy-snapshot-cos.md 4.3 节），封面写着下载了
  多少、按现在的速度还要多久，40 秒没有新的块或者浏览器说断网了，就说网络没有响应；400 秒没有，就不再等它（预读也停了）。帧率按两次报告之间的时间算，worker 睡过
  的那一秒不算。人先进去了而画面停着，角上有一行同样的字。
  载入从打开页面就开始，不等人点。剩余时间按上一次用了多久估计，没有上一次就用 `warm.seconds`。人可以在有画面以后直接进入。
- **全屏**里浏览器让出键盘（`navigator.keyboard.lock`，只有 Chromium 系），Esc 和 Ctrl+W 才到得了程序；长按 Esc 退出。
  不在全屏时 Ctrl+W 仍会关标签页，所以离开前会问一次。
- vmia 自己的失败（状态 125）写成“没能启动”，不是“程序已经退出”；两种情况都能直接打开日志。

**检查 H**（慢线路上的封面：`tests/web/cover.mjs`，时钟是测试自己的；`tests/web/page.mjs` 的 `oneProgram`，三种画法）：封面上的字、窗口占满、两个角上的点击是窗口的而黑边上的不是、
菜单和音量、菜单的 Esc 不给程序、程序结束后的话。全屏和 GPU 子表面的放大是用一个 Windows 游戏手工试的（无头 Chromium）。

**没有做的。** 手机上没有触摸操作（封面会说需要键盘和鼠标）；存盘和分享在这个界面里没有入口，“重新开始”就是回到起点；
多个窗口时只按最大的那个放大；`tools/build_html.py` 的单文件页面没有它。没有在真的 GPU 上、Safari 和 Firefox 里跑过游戏。

### 4.2 输入法、剪贴板和锁定的指针（`input.mjs`）

合成器早就有这几个协议，macOS 窗口版也用着输入法；浏览器页面以前一样都没接：所有按键都 `preventDefault`，`clipboard()` 是空的，
没有人发 `relative_pointer`，WebAssembly 的转发表里连输入法的回调都没有。现在每一层只管自己的状态：

- **合成器**（`display/wayland.c`）管 guest 要什么：文字输入开没开、光标在哪、锁不锁指针、剪贴板现在归谁。
- **宿主接口**（`display_hal.h`）只传事实：`win_set_text_input`、`win_set_ime_cursor_rect`、`win_set_pointer_lock`（只有
  `zwp_locked_pointer_v1`，限制范围的 `confine` 不算）、`on_pointer_locked`（宿主真的锁上了、或者没有了；之后合成器才发 `locked`、`unlocked`）。
- **`desktop.mjs`** 是窗口管理，记每个窗口要什么，把有键盘的那个窗口（和它的子窗口）要的合成一条 `seat` 消息，变了才发。
- **`input.mjs`** 管浏览器这边的一切输入，不知道有哪些窗口。浏览器给不给是它问出来的，给了才回报。

**输入法开还是关。** 输入法只在能编辑的元素上工作，所以 `#screen` 里有一个看不见的文字框，放在程序光标的位置（候选窗跟着它）；
焦点在文字框上就是开，在 `#screen` 上就是关，关着时和以前完全一样：每个键都是键，按物理位置。自动时的规则：窗口要文字、不是密码、
**说过光标在哪**、指针没被锁。只看“要文字”不行：Wine 对每个窗口都说要，中文输入法开着就会吃掉游戏的 WASD。规则有一个漏网的：
自己画光标又不告诉任何人的程序。所以菜单里有“输入法：自动／打开／关闭”，站点也可以在 `app.inputMethod` 里替这个程序选好，
普通页面用 `?ime=on|off`。菜单里选完就收起菜单，键盘回到程序。

**一个键变成键还是文字。** 输入法处理的键（`isComposing`、`keyCode` 229）不拦也不转发。文字框里能打出字的键先等浏览器说它打出了什么
（`beforeinput`，最多 60 毫秒）：和 guest 的美式布局一致就发这个键，不一致（别的布局、不经组字直接上屏的输入法）就发文字，从不两样都发。

**粘贴**：Ctrl+V、Ctrl+Shift+V、Shift+Insert（Mac 上是 Command+V）按下时把焦点放进文字框、不拦，浏览器就会发真的 `paste` 事件，不用任何权限；
先发剪贴板，再发那个键，guest 看到键时内容已经在了。**复制**：guest 复制的内容立刻写进浏览器的剪贴板，浏览器不肯（离上次按键超过几秒）就等下一次按键或点击。
Mac 上 Command 加 A、C、V、X、Z 等换成 Ctrl，和 `display_cocoa.m` 一样。

**锁定指针**：程序要了 30 毫秒以后才向浏览器要（Wine 移动一次指针会锁上马上放开）；被拒绝就等下一次点击再要。锁着时只发移动了多少，不发位置。
按 Esc 是浏览器收回，页面收不到这个键，所以补给程序一个 Esc；程序还想要的话，再点一下又锁上。

**检查。** H：`tests/web/input.mjs` 在三种浏览器里单独试 `input.mjs`（真的按键、真的粘贴、Chromium 的组字）；`tests/web/desktop_unit.mjs` 试
`seat`；`tests/web/page.mjs` 的 `desktopInput` 让 `wl_window input` 走完整条路：组字、三千个字一次上屏、从外面贴 30 万字节、贴到外面、锁定。
E：`tests/core/test_wayland.c`、`test_gui.c`、`test_wayland_kernel.c` 试合成器和转发。

**存档**里有文字输入的状态、两个剪贴板归谁、指针约束和光标形状，恢复时重新告诉宿主；锁定要宿主重新给。格式变了：以前存的、带窗口的存档
不再认（返回不支持）。存档可能是别人给的，所以一个对象的数据只能有一份，共享内存池被几个缓冲用着由恢复时自己数，最后一帧的行不能比
它的字节长。

用 Wine 里的一个 Windows 游戏手工试过（无头 Chromium）：它自己画光标、不报位置，所以自动时不开；打开以后，组字的过程显示在它的聊天框里，
中文上屏、发给服务器、Ctrl+V 粘贴都对。

**没有做的。** X11 客户端（`display/x11.c`）没有输入法、没有和页面之间的剪贴板、不能锁指针；浏览器做不到把指针限制在窗口里（`confine`
不生效，程序照常收到位置）；guest 自己的光标图案不显示，只有形状和隐藏；`surrounding_text`；文字和 PNG 以外的剪贴板格式只在 guest 内部通；
手机键盘只有文字、回车和退格；程序菜单里的“粘贴”在 Firefox 和 Safari 里只能看到上一次用按键贴过的内容（Chromium 在用户允许读剪贴板以后能看到最新的）。
锁定时的位移直接用 `movementX`，各浏览器在高分屏上的单位不一样，没有换算。真人的输入法（微软拼音、搜狗、macOS 拼音、fcitx）没有试过，
Safari 本体也没有；无头的 WebKit 不给指针锁，Firefox 和 WebKit 的组字没有工具能模拟。

## 5. 做到哪里了

| 项 | 状态 |
| --- | --- |
| 协议核心与宿主分开，POSIX runner | 在 Linux 上用临时的无头 HAL 和宿主的 `weston-simple-shm` 验证：2 秒 247 帧，画面正确；macOS 只编译过 |
| 实例内的 runner、wasm HAL、`vmia.mjs` 的显示接口 | Node 里 `vmia run --gui ROOT /usr/bin/weston-simple-shm`：0.6 秒出第一帧，画面与原生一致 |
| 嵌套 weston 14 桌面（`--backend=wayland --renderer=pixman --fullscreen`，desktop-shell） | Node 里约 30 秒（解释器）出完整桌面：面板、时钟、壁纸 |
| 页面的 WebGPU/WebGL2/Canvas2D 渲染和输入 | 无头 Chromium（SwiftShader）里检查 H：`tests/web/wl_window.c`（只用线协议的客户端）在三种渲染下都画对、点击改色、键码到达。嵌套 weston 14 桌面在 WebGPU 下约 90 秒出完整桌面，点面板的终端按钮约 2 分钟后开出 weston-terminal 和它的 shell。真 GPU、Safari、Firefox、触屏没试过 |
| 屏幕丢失后换下一种画法 | 检查 H（无头 Chromium，SwiftShader）：`?screen=webgpu` 窗口画出后 `vmiaLoseScreen()`，换成 WebGL2，窗口从桌面留的帧重画、点击改色、键码到达；`?screen=webgl2` 同样换成 2D。浏览器自己丢设备的那台 CI 机器上没在这里重现过；真 GPU、GPU 进程崩溃、Safari、Firefox 没试过；GL/Vulkan 客户端不随屏幕迁移（见第 4 节） |
| 桌面程序的 AOT 映像 | 未做；解释器下起 weston 约 20 秒（Node）到 90 秒（页面），开 weston-terminal 约 2 分钟 |

## 6. Apple Silicon 上的原生显示服务（实验）

`vmia run --gui=host` 让 macOS worker 把图形服务请求转给本机的 WindowServer
和 CARenderServer。普通 `--gui` 仍启动 Wayland。只有 Wayland 路径自动设置
`WAYLAND_DISPLAY` 和 `XDG_RUNTIME_DIR`，显式传入的环境变量保持原值。
不支持原生显示的 worker 在 RunSpec 校验时拒绝 `--gui=host`。

服务名和允许转发的范围由 `host/darwin/guest_primitives.c` 管理。宿主的
`coreservicesd` 无法解释实例的卷标识，因此从实例内查询卷。运行完整 Darwin
系统时，实例的 bootstrap 域仍自行解析服务。Mach 端口名、权限、排队和唤醒由
`personality/darwin/syscall.c` 管理，内核无需识别 SkyLight 消息编号。
任务身份令牌和任务名称端口有独立的类型。向图形服务复制当前任务的身份令牌时，
先核对实例的进程号和进程生命周期标识，发送结束即释放临时宿主引用。
libxpc 用短缓冲区接收 bootstrap 错误时，普通 Mach 队列保留带
`MACH_RCV_LARGE` 的回复，下一次只接收即可取回。

#### 应用注册和子进程通信

单独的可执行文件可以在没有应用序列号的情况下运行。带有
`CFBundlePackageType=APPL` 的应用包需要 LaunchServices 分配 ASN。
在宿主显示模式下，初始进程从 worker 自身的 `TASK_AUDIT_TOKEN` 读取登录会话号。
实例内的用户、组和权限不变。完整系统启动和快照恢复保留各自的会话。

bootstrap 分开解析携带域端口的查询和 libxpc 的系统域、用户域查询。
在宿主显示模式下，launchservicesd 和 WindowManager 的 XPC 握手可以接收新连接的接收权。
用户域查询只允许 worker 当前有效用户的 `com.apple.windowmanager.server`。
缺少这条连接时，应用可能已成功注册，窗口也已加入当前空间，但 SkyLight 报告
`SLSWindowIsOrderedIn=1`、`SLSWindowIsVisible=0`。
带回复权的单向发送使用独立回复端口，异步回复进入实例内的 Mach 队列。
共享内存映射按权限掩码与端口允许的权限取交集，遵守禁止继承的标记。

`bootstrap_check_in` 在当前实例的消息通道中绑定名称，返回新的接收权。
同一实例内的进程可以通过域端口查询并发送消息。重复注册返回
`BOOTSTRAP_SERVICE_ACTIVE`。通道关闭或代际变化后原有绑定失效。
每个实例最多保存 128 个名称。注册和查询分别检查客体的 mach-register 和
mach-lookup 权限，实例内的名称不发布到宿主。

检查 I 在 Shadow 中验证短缓冲区重试、重复注册、子进程发送和接收权销毁。
宿主显示使用系统分配的活动编号。图形服务可接收经检查的 COPY_SEND 端口数组、
共享内存条目和单平面 IOSurface 的私有像素快照。快照不包含宿主全局表面 ID。
转发异步回复时先从接收队列取走消息，再映射附带的数据，避免另一线程重复释放。

登录图形桌面后，AppKit 应用包测试运行事件循环，验证正窗口号、
Quartz 上屏状态、按钮回调、关窗和进程退出。可在工作树根目录单独运行下面的检查。

```sh
out=$(mktemp -d)
sh runtime/tools/build_macos.sh "$out"
mkdir -p "$out/Smoke.app/Contents/MacOS"
app="$out/Smoke.app/Contents/MacOS/AppKitSmoke"
printf '%s\n' '<plist version="1.0"><dict>' \
    '<key>CFBundleExecutable</key><string>AppKitSmoke</string>' \
    '<key>CFBundleIdentifier</key><string>org.vmia.test.appkit</string>' \
    '<key>CFBundlePackageType</key><string>APPL</string>' \
    '<key>CFBundleVersion</key><string>1</string>' \
    '</dict></plist>' >"$out/Smoke.app/Contents/Info.plist"
xcrun clang -O2 -fobjc-arc -DVMIA_APPKIT_SMOKE_EVENTS=1 -DVMIA_APPKIT_SMOKE_ONSCREEN=1 -DVMIA_APPKIT_SMOKE_FD=1 \
    tests/elf-runtime/fixtures/darwin_appkit_child.m -framework AppKit -framework CoreGraphics -o "$app"
"$out/vmia" run --engine shadow --root /:ro --egress deny --gui=host "$app"
```

`--debug darwin-service-trace` 输出服务、消息编号、传输结果和回复长度。
发送和同步请求的 `wall_ns`、`cpu_ns` 分别给出宿主 Mach 调用的经过时间和调用线程的
CPU 时间，不含回复端口的创建、销毁及日志写入。差值包含等待回复和调度延迟，不能
直接当成服务端处理时间。不开启跟踪时不读取这两个时钟。
`darwin_abi_smoke.sh` 的 `notify` 模式分别在关闭和开启跟踪时检查通知的发送和接收，
并核对发送及同步请求的计时字段。同步请求的 `qos_requested` 和 `qos_forwarded`
分别记录来宾和宿主调用是否设置了 QoS 传播位，测试核对通知请求的两个标志一致。

同步转发普通 Mach 服务请求时，若来宾请求 `MACH_SEND_PROPAGATE_QOS`，宿主调用保留
该位，传播实际宿主调用线程的 QoS。来宾不能从这里指定任意优先级或传递 voucher。
单向发送、内核对象调用、回复端口的生命周期和超时不变。

系统通知中心的 `notify_register_check` 可以返回指向宿主共享内存表的槽位。来宾的
POSIX 共享内存属于实例，无法通过这个槽位读取宿主表。仅对已识别的通知服务、同步
请求 1012、固定格式的成功回复 1112，将表长度和槽位改为 libnotify 的普通令牌表示
（均为 -1）。服务端原有注册和令牌仍然有效，客户端后续用同步请求检查变化。代价是
轮询时增加 IPC。错误回复、其他服务及未知格式原样处理。检查 I 的 `notify` 用例验证
注册、连续检查、发布后读取变化和取消，还核对 Mach 端口投递。没有把宿主表映射给来宾。

`--debug darwin-diag-stderr` 把崩溃和采样报告写到 worker 启动时的标准错误。
在客体第一次执行前保存独立的描述符，客体的 `dup2` 和关闭操作不会改写报告去向。
检查 I 让客体 zsh 的子进程重定向标准错误后向自己发送 SIGABRT，核对父进程看到
状态 134，同时启动端收到信号 6 的报告。
观察到窗口号后仍需检查同一窗口的 `kCGWindowIsOnscreen`。以上自动测试没有覆盖
真实鼠标事件、异步图形协议回放和其他宿主上的合成器。

#### 关闭描述符和退出进程

`kevent` 的读写监听绑定到描述符。即使副本仍然引用同一个打开文件，关闭原描述符或用
`dup2` 替换它时，都要在旧描述符尚可解析时移除底层监听。投递事件时核对队列、槽位、
过滤器和注册代数，丢弃等待期间失效的结果。未匹配的结果曾被作为描述符 0 上的读事件
交给事件循环。数值相同的用户事件、Mach 端口等不随文件关闭而删除。
检查 I 的 `darwin_kevent_close` 在原生 macOS 和 Shadow 中覆盖关闭、复用、失败与
同号的 `dup2`、同编号用户事件和复用为普通文件后的延迟删除。

`kevent` 和 `kevent64` 从 Darwin 入口直接执行。兄弟线程即使只修改其他页的权限，
也可能替换整个客体内存区域表。读取变更列表和超时参数、写回回执及事件时，每次都在
地址空间读锁内校验并复制。获取读锁前先释放 ABI 锁，注册和等待事件时不持有读锁。
等待期间若输出页变为只读，返回时仍应报告 `EFAULT`。检查 E 的 `test_darwin_kevent`
核对这些锁边界和错误返回。检查 I 的 `darwin_kevent_memory` 在同一映射的另一页上
反复执行 `mprotect`，同时在权限不变的页上注册 Mach 端口、读取回执并收取用户事件。

本地 Mach 接收的 ABI 锁保护消息队列，客体内存区域表另由地址空间锁保护。普通消息
在持有 ABI 锁时短暂取得地址空间读锁，覆盖整个输出范围校验以及消息头、正文和尾部的
写回。`MACH_RCV_LARGE` 返回所需长度时也保护消息头。等待消息、映射外部数据和再次
轮询之前不保留这把额外的读锁。检查 E 的 `test_darwin_mach_receive` 验证锁范围、
只读输出失败后重试和成功接收后的空队列。检查 I 的并发用例同时收发本地 Mach 消息。

`getentropy`（500）同样从 Darwin 入口直接执行。先在无锁状态下调用宿主生成随机字节，
再和 `kevent` 共用短时读锁保护的写回路径。检查 E 的 `test_darwin_entropy` 核对锁边界、
8 字节和 256 字节的输出、长度上限以及不可写地址。检查 I 的同一并发用例还在每次循环中
向线程栈写入 8 个随机字节，模拟其他线程同时修改无关页的权限。

`psynch` 的互斥锁和条件变量调用（301 至 305）在进入 ABI 锁前，短暂取得地址空间
读锁校验同步对象的可读写范围。`psynch_cvwait` 如需同时释放互斥锁，在同一读锁内
校验两个地址。队列只使用地址作为键，入队、唤醒和阻塞期间均不持有地址空间读锁。
检查 E 的 `test_darwin_psynch` 覆盖读锁范围、提前通知、超时和不可写或截断的地址。
检查 I 的 `darwin_kevent_memory` 将条件变量与互斥锁放在两页上，在另一线程反复改变
相邻页权限时执行限时等待。

工作队列的 ABI 锁只串行化队列操作。其他线程的 `mprotect` 可以同时修改地址空间，
即使只改变相邻页的权限，也可能重排映射表。因此线程注册、栈范围检查、线程端口
读写、队列配置、事件与回执复制、workloop 状态字读取都在地址空间读锁下完成。
调用宿主创建线程前释放本次取得的读锁，创建失败时重新加锁恢复端口。读锁保护映射
查找和复制期间的地址有效性，不保证不同操作间的用户数据不变。

检查 E 的 `test_darwin_workloop_guard` 在内存访问回调中检查持锁状态，并覆盖线程
创建失败回滚、状态不匹配的 ESTALE 回执和无效地址的 EFAULT 回执。检查 I 的
`darwin_kevent_memory` 在相邻页权限变化时提交 2048 次 workloop 请求。该测试
验证有效地址的正常行为，尚未复现 Renderer 偶发的 EFAULT。

工作队列的 `kevent_id` 返回回执数，返回 1 时不能据此判断是哪种错误。每个线程在
成功写回失败回执后，保存最近一条的过滤器、标志、Darwin errno 及系统调用序号。
崩溃报告按序号将 `KEVENT_ERROR` 列在对应调用下。环形记录覆盖该调用后不再输出。
同一批出现多个错误时只保留最后一个。workloop 状态字读取失败时，在释放地址空间
读锁前记录可读前缀长度与首个不可读字节的映射状态。`WORKLOOP_GUARD` 只随对应的
错误回执输出，区分未映射和缺少读权限，不在崩溃时重新读取状态字。这个诊断不改变
事件投递或错误处理。

检查 I 的 `darwin_workqueue_slots --groups` 在原生 macOS 和 Shadow 上检查
16 个串行队列、32 批工作共 512 次执行和 512 次完成通知。`--receipt-report`
仅在 Shadow 子进程运行，删除不存在的用户事件，确认回执为 `ENOENT` 后主动触发
陷阱，断言诊断包含对应的错误。`--guard-report` 在 Shadow 中传入未映射的状态字
地址，核对 EFAULT 回执与紧随其后的 `readable=0/8 cause=unmapped`。单测另覆盖
跨映射边界的部分可读状态字和后续 ESTALE 回执。尚未复现目录服务的偶发陷阱，未跑完整
检查 I 或其他平台。

独占宿主进程的 worker 退出时，先标记兄弟线程退出，再持有 ABI 锁清理跨进程引用和通知。
线程可能仍在扫描端口表，也可能携带页内指针等待唤醒。端口页和锁由宿主在进程结束时
收回。`exec` 和嵌入模式保留原有重置路径。检查 I 的 `darwin_kevent_exit` 用四个线程
扫描 256 个端口集，主线程同时退出。在原生系统运行一次，Shadow 运行六次，每次限时
30 秒。旧版有时已返回状态 0，但兄弟线程仍报告了崩溃，因此同时检查诊断日志。

工作队列的空闲线程和未设置 `MACH_RCV_INTERRUPT` 的 Mach 接收线程不会把普通信号
作为中断返回给客体。如果每次等待都因同一信号立即返回，多个线程会反复争抢 ABI 锁，
拖慢窗口事件。两处等待都保留待处理信号，继续等消息或截止时间，仍向任务登记阻塞器，
允许退出、冻结和不可屏蔽信号唤醒。设置了 `MACH_RCV_INTERRUPT` 的接收仍可中断。
检查 E 的 `test_darwin_workqueue` 给空闲线程一个共享的待处理 SIGCHLD 和一次性定时器，
验证等待次数和信号保留。`test_waiter` 检查冻结和退出。

#### Mach-O 冷启动期间的信号

Darwin AArch64 Shadow 在安装 Mach-O 映像时选择进程自己的信号帧构造函数。
异步中断和系统调用返回都在安全点处理待决信号。此前异步中断尝试构造 Linux
信号帧，Mach-O 没有 Linux vDSO 的返回地址，构造失败会触发 SIGSEGV。
系统调用返回还可能直接清掉信号，导致应用收不到子进程退出通知。

信号帧放在客体栈或已登记的备用栈上，保留栈顶以下 128 字节。运行时把
`siginfo_t`、`ucontext_t` 和 ARM64 寄存器状态写入客体内存，跳到客体
`sigaction` 提供的 trampoline。`sigreturn` 从客体地址读完上下文，再恢复
通用寄存器、向量寄存器、浮点状态、NZCV 和信号掩码。ELF 保留自己的信号帧。

Darwin 的 `posix_spawn` 直接替换映像，未经过 `kernel_execve`。新映像安装成功后，
在进入客体前调用 `kernel_signal_on_exec` 清除自定义处理函数和备用栈，保留
`SIG_IGN`。否则新进程在 dyld 加载期间可能调用旧映像中尚未映射的处理函数。
检查 I 的 `darwin_signal_wait spawn` 检查这些状态，同时验证父进程不受影响。

检查 I 的 `darwin_signal_wait signals` 覆盖 SIGCHLD、备用栈、屏蔽后再放开的
SIGUSR1 和掩码恢复。原生 macOS 运行一次，Shadow 运行三次。检查未覆盖所有
信号的扩展字段、调试器介入和处理函数运行期间的快照恢复。

#### 临时信号掩码和子进程退出事件

登录 shell 在执行命令替换时可能只在等待期间放开 SIGCHLD。旧实现中，Darwin
调用返回前还没有把寄存器交给公共信号代码，`sigsuspend` 和 `pselect` 提前恢复
了原掩码。相同的待决信号反复让等待返回 `EINTR`，处理函数却没有执行。
Shadow 现在把临时掩码留到返回安全点。进入处理函数时保存原掩码，若另一线程
已取走信号则直接恢复。正常超时仍在调用中恢复。检查 I 的 `darwin_signal_wait`
分别测试两个等待接口，并用 `/bin/zsh -fc` 验证命令替换能取到输出并退出。

Claude 主进程和 Helper 还会用普通 kqueue 监听 `EVFILT_PROC / NOTE_EXIT`。
此前注册仅检查 PID，事件不会送达。现在普通队列和工作队列使用相同的进程表
监听及状态编码，按进程身份保存退出事件。事件不消费 `waitpid` 的退出状态。
进程事件通知唤醒等待中的纯虚拟队列，混合描述符队列沿用已有的限时轮询。
删除监听、关闭队列、替换映像和送出一次性事件都会释放相应监听。
检查 I 的 `darwin_kevent_proc` 覆盖重复注册、删除、关闭、先收事件或先回收
子进程两种顺序、`NOTE_EXITSTATUS` 和一次性送达。

另一个线程可以先用 `poll` 或 `select` 等待 kqueue 描述符可读，再由主线程
调用 `kevent` 取出事件。描述符过滤器由 epoll 报告，`EVFILT_PROC` 和
`EVFILT_USER` 的就绪状态保存在 Darwin ABI 中。POSIX 的 `poll_with`
把两处的读就绪位合并，同一项只计一次。休眠之前在 ABI 锁内复查并登记
同一个 blocker，醒来后在锁内摘除。查询不消费事件，也不回收子进程。
`darwin_kevent_proc` 还覆盖两次查询后取走事件、禁用和重新启用用户事件、
与普通管道同时可读。这里没有扩展 `poll` 对 Mach 端口和定时器过滤器的支持。

#### 登录 shell 子进程的共享缓存

独占宿主进程的 Darwin Shadow worker 在直接映射 dyld 缓存时，首次完成重定位后、
客体开始写入前，为可读且带重定位的段保留一份只读写时复制映像。它随宿主
`fork` 继承，受地址空间写锁保护，每个进程族最多保留一份，映射预算 512 MiB。
只对系统保护开启且每个文件都通过受保护文件检查的缓存启用。文件的执行来源
仍按原规则逐次验证。窗口布局和进程内运行模式不使用此优化。

指针签名取决于实际地址。子进程的映射基址、文件设备和 inode、每段布局必须一致。
匿名配置块的来源指针不作为文件偏移参与比较，每次从当前客体复制。拿不到相同
基址、布局有变化或复制失败时，按原流程从文件映射并重定位。预留地址只用
`mmap` 提示，不覆盖已有映射。

检查 I 的 `darwin_shell_env.py` 分别运行原生 macOS 和 Shadow 的交互式登录 zsh。
临时 `.zprofile` 用命令替换生成带空格的值，测试确认 `/usr/bin/env -0` 返回一条
完整的预期记录，并保留值中的换行。命令末尾加上 `|| exit $?`，让 zsh 派生
子进程并等待它，避免最后一条命令直接替换 zsh。还比较含 3 项和 200 项的目录展开结果，覆盖小目录回复和大目录回退。
测试不打印环境内容。独立测试的 30 秒限时用于检测挂起，
Claude 自身首次提取的 5 秒期限由下面的集成检查验证。

#### 复现 Electron 离线出窗

在 Apple Silicon 的登录桌面中构建上面的 `$out/vmia`，将 `app` 指向本机已装好或
只读挂载的 Claude.app。下面的命令用空白可写层启动，保留客体沙箱和断网配置。

```sh
app=/Applications/Claude.app
run=$(mktemp -d)
mkdir "$run/upper"
VMIA_HOME="$run" "$out/vmia" run --root /:ro --upper "$run/upper" --gui=host --egress deny \
    -v /System/Volumes/Preboot:/System/Volumes/Preboot:ro \
    --debug darwin-diag-stderr "$app/Contents/MacOS/Claude" --disable-gpu >"$run/log" 2>&1 &
echo "$run"
```

Claude Desktop 19.9903.1 约在启动一分钟后写出首帧时序。此时保留窗口并执行

```sh
python3 tests/elf-runtime/claude_desktop_frame.py "$run"
```

这是自备应用的手动集成检查。脚本读取新实例的诊断日志和应用日志，要求主窗口可见、
出现断网记录，且 `painted_ms` 和 `presented_ms` 都有数值并且顺序正确。任一进程
出现 VMIA 崩溃报告也会失败。检查不保存屏幕内容，仍需单独核对系统窗口列表和
600×600 的离线重试页。已观察到默认 JIT 配合 `--disable-gpu` 出窗。
可追加 `--js-flags=--jitless` 做对照。两种配置均有过白屏或提前退出，尚未验证
长期稳定性、联网登录或硬件加速。启用默认 GPU 时曾在 EGL 初始化失败后显示空白窗口。

排查时分别核对应用的 `Shell environment extraction timed out`、zsh 是否退出、
父进程能否收到退出事件并完成 `wait4`。修复等待掩码后，已观察到 zsh 退出，
没有再看到它在信号等待中持续占用 CPU。补上普通队列的退出事件后，跟踪也
确认了事件返回和随后的 `wait4`。部分启动仍会在 Helper 完成前超时，应用回退到
`process.env`。首帧检查默认只验收显示。要同时捕获环境提取超时或失败，可执行

```sh
python3 tests/elf-runtime/claude_desktop_frame.py "$run" --reject-shell-fallback
```

此选项要求有 CCD 初始化记录和明确的 `Resolved N login-shell env vars` 成功记录，
其中 N 必须大于零。若同一轮出现 `env -0 failed`，CCD 会按换行拆分，含换行
的值无法保真，即使报告了变量数也判失败。只有初始化、没有提取结果也会失败。观察期间出现过超时或
提取失败，即使随后重试成功也算失败。可同时使用 `--reload`。

连续冷启动时每轮都用新目录。一次传入多个目录可以逐轮查看首帧和环境提取，
任意一轮失败时整组返回非零。重复目录、混合多轮 CCD 初始化记录或只在本次
初始化之前出现的成功记录都不能通过严格检查。

```sh
python3 tests/elf-runtime/claude_desktop_frame.py --reject-shell-fallback "$run1" "$run2" "$run3"
```

启动日志出现 `VMIA DARWIN CRASH` 时，验收脚本从首份崩溃报告提取出错线程的
`RING[-1]`，在进程名可识别时注明 Helper 或 Renderer。系统调用直接返回负值时
显示返回值。成功交付的错误回执则显示紧随该调用的 `KEVENT_ERROR` 及可用的
`WORKLOOP_GUARD`。复制阶段失败时显示 `KEVENT_FAULT`。早先的调用和
`INSPECT` 中其他线程的记录不会归到末次调用。末次调用仅供定位，不证明因果关系。
缺少这些字段的崩溃仍判失败。

Darwin 辅助进程可以通过自己的任务端口设置和读取 `TASK_CATEGORY_POLICY`。
VMIA 在客体任务中保存前台、后台或默认应用角色。查询默认值返回
`TASK_UNSPECIFIED`，不改变当前角色。返回数组以 16 个整数为上限，默认值标记和
Mach 消息尾部紧跟实际返回的数组。无效设置保留旧值，fork 子进程从未指定角色开始。
检查 I 的 `darwin_task_policy` 用同一个 SDK 程序在原生 macOS 和 Shadow 中验证角色切换、
短请求、扩展数组、QoS 独立性及 fork 隔离。另按
[XNU 的抑制策略布局](https://github.com/apple-oss-distributions/xnu/blob/main/osfmk/mach/task_policy_private.h)
处理 `TASK_SUPPRESSION_POLICY` 的 16 个整数，校验两项 QoS 等级，保存可读回的
布尔开关及等级。这里只实现客体可见的状态，不改变宿主调度，不实际挂起进程。
共享进程表版本升至 28。快照不保存新增的策略状态或端口授权。
`--reject-policy-errors` 同时检查 worker 输出和应用主日志，后者也可能转发辅助进程的报错。

系统证书预热期间，Electron 会把子进程的输出管道交给流接口。对管道调用
`setsockopt` 时，共用的文件描述符层返回 Linux ENOTSOCK（88）。Darwin ABI 应当
将它转换为 ENOTSOCK（38）。原先未匹配的错误会落到 EIO（5），此时两条管道
分别报告 `open EIO`，证书辅助进程退出，主线程接管读取。检查 I 的
`darwin_kevent_close` 同时验证管道上的 ENOTSOCK 和关闭后的 EBADF。

主线程接管后也会记录预热完成。若要验证辅助进程，等待预热和首帧时间线都写入
日志后执行下列命令。此项要求恰好一次启动、随后完成预热，且没有记录启动期间的
`open EIO`、辅助进程退出或主线程回退。离线测试不验证远端证书链。

```sh
python3 tests/elf-runtime/claude_desktop_frame.py --reject-shell-fallback --require-ca-worker "$run"
```

定位时分别核对主进程启动 Helper、Helper 启动 shell、回收 shell 和主进程处理
结果的时间。曾观察到 shell 在约 3.6 秒内完成，主线程却在同步扫描输入法目录，
约 10 秒后才处理子进程事件。还有一类超时发生在 Helper 尚未启动 shell 时。
双层目录查询和打开的处理见《18-path-resolution》4a。验证冷启动时每轮都换
空白可写层，记录宿主负载，分别检查首次提取和首帧。

2026-12-13 在 10 核 Apple Silicon 主机上，优化期间一次使用默认 zsh 的离线启动
记录了 `Resolved 4 login-shell env vars`，首帧呈现时间为 10858 ms。
加入小目录回复后，宿主一分钟负载约 200 至 212 的三轮串行冷启动都有首帧，
三轮首次提取都超时。另一次跟踪中，从 Helper 创建返回到它启动
`disclaimer` 返回已用约 6.75 秒，此时 zsh 还未开始运行。
这些结果不能证明冷启动已稳定满足应用期限。

后续用同一份只读磁盘映像对照。Helper 可执行文件的一次 `fstatfs` 从 77 次代理
请求降至 9 次。在下层只读打开和流式请求合并之后的一次跟踪中，Helper 创建返回
到启动 `disclaimer` 返回用时 4.49 秒，再到启动 zsh 返回用时 0.36 秒。zsh 最后
执行了 `env`，退出后 13 毫秒 Helper 就完成了 `wait4`。从 Helper 创建返回到
回收子进程共用 6.60 秒，这轮 CCD 仍报超时。计时取各调用返回时的单调时钟，
不能从精度只有秒的 CCD 日志推断应用内部定时器的起点。

在 `access` 复用属性、下层目录能一次走到父目录之后，按上面的命令串行跑了
三轮。每轮新建可写层，使用默认 zsh，未暂停同机的其他测试。三轮首帧呈现
分别为 10620、20086、13629 毫秒。第一、三轮 CCD 各确认 4 个变量，第二轮
报超时，因此严格验收为 2/3。宿主负载和同期测试数量变化很大，这组结果
不能单独用来估算文件系统优化对启动成功率的影响。

2026-12-13 用 `build_macos.sh` 构建 `4153699a5`，在同一台 10 核 M1 Max
上以默认 zsh 串行启动，未暂停其他测试。下表的负载为启动前的一分钟平均值。
三轮均通过 `--reject-shell-fallback`，未见工作进程崩溃报告。

| 轮次 | 宿主负载 | CCD 首次提取变量数 | 首帧绘制（毫秒） | 首帧呈现（毫秒） |
| --- | --- | --- | --- | --- |
| 1 | 278.21 | 4 | 14966 | 15149 |
| 2 | 217.49 | 4 | 7016 | 7133 |
| 3 | 171.51 | 4 | 12491 | 12558 |

随后再换三次空白可写层，在负载 140 至 143 时每轮首次提取均得到 4 个变量。
这三次在收到提取结果后即结束，未验收首帧。另一次在相同源码上临时记录系统
调用耗时，Helper 创建返回到启动 `disclaimer` 返回用时 4.53 秒，应用报超时。
这些数据不能保证在持续争用 CPU 时每次都能满足 5 秒期限。未调整应用计时器。

在 `7dd38fc13` 优化末项链接查询和只读打开后，又按同样条件测试三次。
启动前的一分钟负载分别为 243.82、240.48、235.17。三轮均有离线首帧，
呈现时间为 13255、15261、12573 毫秒，未见工作进程崩溃报告。三轮首次提取
全部超时，严格验收 0/3。检查 I 中独立的 Shadow 登录 zsh 用时 2.08 秒。

另一次临时跟踪中，从 Helper 创建返回到启动 `disclaimer` 返回用了 4971 毫秒，
到 zsh 开始执行为 5038 毫秒。Helper 在 5158 毫秒时退出，zsh 随后还在运行
`path_helper` 和 `locale`，未见 `env` 启动。这条时间线只对应带跟踪的单次启动，
不能直接归因于某一个文件操作。

合并跨挂载 stat 和嵌套卷祖先查询后，在 10 核 M1 Max、macOS 26.0.1 上与
`a3ee954fc` 交替启动六组。统计提取环境的 Helper 主线程从自身创建返回到
启动 `disclaimer` 返回的区间，子进程随后以相同来宾进程号执行 zsh。
每轮 `ROOTFS_OVERLAY_STAT` 从 414 次降至 290 次，stat64 和 fstatfs64 分别
少 69 和 55 次。全部文件代理请求累计耗时的中位数从 90.34 降到 79.81 毫秒，
区间总耗时的中位数为 767.88 和 768.94 毫秒。十二轮都通过 CCD 首次提取检查，
未在这些跟踪轮次等待首帧。另一次未插桩验收呈现首帧用时 5981 毫秒，提取
4 个变量。单次首帧记录不能说明启动提速。查询边界见
[路径解析](18-path-resolution.md) 的双层目录查询部分。

随后将根下单项属性查询和按路径查询卷信息一起优化，在同机与上段版本另做
六组交替启动。相同区间内，`getattrlist`、`lstat64`、`statfs64` 合计每轮从 282 次
文件代理往返降至 161 次。`ROOTFS_LOOKUP` 的中位数从 567 降至 432，
`ROOTFS_OVERLAY_STAT` 则从 290 增至 320，因为之前分发到各层的查询现在
由代理合并处理。全部文件代理调用累计往返中位数从 76.28 降至 73.08 毫秒，
区间总耗时中位数从 680.40 变为 693.77 毫秒，六组中三组更快。十二轮均通过
首次提取检查。另一次未插桩离线验收提取到 4 个变量，首帧呈现用时 5617 毫秒。
两批数据的宿主负载不同，不跨批次比较启动耗时。

#### 验证离线页按钮

把重试页切到前台，点击一次 Reload。查看 `$run/upper/root/Library/Logs/Claude/main.log`
中最新的 `retrying in Ns`，在等待时间足够时，隔 3 秒再点击一次，至少比计划重试早
2 秒。等到第二次请求返回、首帧时序写入后执行

```sh
python3 tests/elf-runtime/claude_desktop_frame.py "$run" --reload
```

此项额外检查计划重试前是否发起了新请求并再次返回断网错误。日志精度为秒，检查排除
连续一秒内的重复请求和临近自动重试的请求。日志本身不能识别输入来源，测试时仅操作
Reload。断网运行会再次显示原来的错误页。检查只覆盖观察时段，不能排除后续卡住。

### 图形消息记录

在 `--gui=host` 下加 `--debug darwin-mig-record`，从标准错误中筛选以
`vmia-mig ` 开头的行，去掉前缀后每行是一个 JSON 对象。字段 `service`
区分 WindowServer 和 CARenderServer，`pid` 和 `endpoint` 标识当前 worker
及目标端口。请求和回复的编号为 `id` 和 `reply_id`，`kr` 为 Mach 传输结果。
`request`、`reply` 是传输层的十六进制内联消息，单向发送或接收失败时回复为空。
记录可能包含应用数据，只在调试时显式开启。端口名与地址只在本次运行中有效，
不读取带外内存、共享表面内容或异步回调。当前记录可用于按编号统计调用和比较布局，
还不能独立重放完整图形会话。

### 写时复制根目录

早期以 `--root /:ro --upper DIR` 启动时，CarbonCore 登记卷时会中止。
把宿主已有的 Preboot 卷以相同路径单独只读挂载
（`-v /System/Volumes/Preboot:/System/Volumes/Preboot:ro`）后能越过该调用。
这是诊断对照，运行时没有自动添加宿主目录。现在 Darwin 使用合并目录的底层
设备号和 inode，检查 I 不加额外挂载即可取得根目录的文件标识。macOS 25A362
上单独调用 CoreServices 验证了根卷和 Preboot 各自的卷引用。此测试未覆盖
完整图形会话的应用注册和桌面显示。

## 7. iOS Simulator 的帧缓冲显示（Apple Silicon）

`boot-ios --gui` 通过 `run --gui=framebuffer` 启动独立的 Cocoa 查看器。实例管理命令走
`$VMIA_HOME/run/NAME` 的流式套接字，显示和输入走 supervisor 的私有数据报套接字。
启动器等待 supervisor 就绪后将私有路径传给查看器，实例结束时回收它。这个模式不启动
Wayland，也不为具名实例启用快照通道。Shadow 的快照内存布局会使 dyld_sim 在读取共享缓存时崩溃。

`xpcproxy_sim` 会把模拟器根路径加在服务程序路径前面。启动器将 RuntimeRoot 只读挂载到
`/vmia-ios`，将配套程序目录只读挂载到 `/vmia-ios/VMIA`，让服务配置里的
`/VMIA/VMIASurfaceRemote` 能在客体中解析。生成的服务配置由 `/vmia-jobs` 提供，
原版服务仍从 `/vmia-ios/System/Library/LaunchDaemons` 加载。未构建配套服务时保留
`IOSURFACE_REMOTE_EMULATED=1`。

iOS 26.1 的 IOSurface 客户端在握手时转移一个带 `MPO_ENFORCE_REPLY_PORT_SEMANTICS`
的普通接收权。这个标志约束回复端口，随接收权保留。是否允许转移仍由端口类型、
`MPO_IMMOVABLE_RECEIVE` 等条件决定。框架用 Simulator 到宿主的 XPC 消息格式，
服务在激活监听器前选择同一格式。创建属性通过 IOKit 的二进制对象流传输。
服务返回共享内存和描述尺寸、步幅等信息的 `SurfaceState`。

检查 I 的 `tests/elf-runtime/ios_framebuffer.py` 在有图形会话的 Apple Silicon Mac 上
分别测试显示和输入。先用模拟 IOSurface 验证具名实例的交换链和 Cocoa 查看器。再在
iOS 26 上仅让 launchd_sim 加载服务和写入程序，写入程序创建一幅 320×640 测试图，
再启动独立进程按 ID 查找共享的 IOSurface。读者逐像素核对后，写入程序才提交给查看器。
所有用例都使用只读根目录、可写的临时测试目录和禁止外连的网络配置。显示测试覆盖首帧呈现，
完整 SpringBoard 桌面仍需单独验收。

### 7.1 系统显示服务启动

启动器在实例数据目录下创建 `var/run/memory_warning_simulation`，供 libdispatch 打开
`SIMULATOR_MEMORY_WARNINGS` 指定的事件文件。已有文件保留内容。子进程的 `HOME`
和 `CFFIXED_USER_HOME` 指向同一实例的 `var/mobile`，预建 `Library/Caches`。
SpringBoard 可以创建 MappedImageCache 的持久缓存，RuntimeRoot 保持只读。

Darwin 工作队列在交付读写事件时清除本次就绪标记。重新启用后再次查询描述符，
避免套接字已经读空仍反复触发回调。进程退出重置 ABI 状态时，已经脱离空闲队列的
线程只销毁自己的等待对象。Objective-C 运行时清理方法缓存时会请求 `task_threads`。
当前任务的 MIG 3402 调用返回存活线程的发送权数组，调用者逐一释放发送权并回收映射。
这项支持不包含读取其他线程的寄存器状态。

检查 I 的 `darwin_dispatch_read` 用两次独立的数据报检查读空后的静默和再次就绪，
`darwin_task_threads` 在主线程和子线程同时存活时检查两次枚举。这两个测试都在
macOS 原生环境和 Shadow 下运行。系统验收还要分别检查 CAWindowServer 创建交换链、
BackBoardServices 返回有效主屏尺寸以及查看器收到系统首帧。

### 7.2 QuartzCore 读取显示模式和提交画面

iOS 26.1 的 SimDisplay 在创建交换链以后才申请三块 IOSurface。它使用当前模式中
偏移 20 的像素格式。任意一次申请失败都会释放已分配的表面，并把显示尺寸设为零。
此时仍可通过 ID 找到显示器，单看交换链的创建日志无法判断主屏能否使用。
35 字节的模式以偏移 12 保存首选界面缩放倍数，偏移 20 保存 BGRA，偏移 24 保存
颜色空间编号 1，偏移 28 保存以 0.01 Hz 为单位的刷新率。像素格式和颜色空间与
交换链查询共用常量。

`SFBSwapchainSwapSetCallback` 的参数依次为交换链、调用者的上下文指针、
可选的派发队列和完成块。SimDisplay 会传入一个由它自行管理的 C++ 对象。
提交时保留完成块、队列和交换链，异步通知时原样传回上下文。时间使用开始交换时的
主机时钟值和本地提交结束时的时钟值，尚未与宿主屏幕的实际垂直同步时间对齐。

检查 I 的显示程序按偏移读取模式，用读到的像素格式创建测试表面，并检查回调执行的
队列、上下文、交换链和时间顺序。系统启动还要核对 BackBoardServices 返回的宽高、
缩放倍数和旋转角度，并检查实际画面是否包含桌面内容。

本地和远程用例分别复用同一条交换链和同一块 320×640 的 IOSurface，连续提交五帧。
每次等待查看器原子写出 PNG，移走该文件后才改写表面。宿主核对五次提交的表面 ID
和返回值，并从 1280×720 截图中读取返回按钮、图标、列表、搜索栏对应位置的 7×7 像素。
每个位置依次使用不同的颜色，能发现旧帧、局部未更新和红蓝通道颠倒。
这里使用合成色块，设置页的真实图标和两次返回仍需按下文操作验收。

可向 `ios_framebuffer.py` 传入 `--cache DIR` 选择与已安装运行时匹配的缓存。
在 23B86 的精简服务热启动中，已分别观察到带占位图标的桌面和 SpringBoard 的翻页日志。

### 7.3 共享表面映射和线程列表

Mach 和 IOSurface 通过宿主的 `map_shared_object` 导入共享对象，绕过普通
`mmap` 的系统调用分派。导入时需要持有同一把地址空间写锁，否则并发的
`mmap` 或 `munmap` 也会替换区域表。Mach ABI 锁无法串行化这些 BSD 调用。
`task_threads` 为端口数组分配内存时会释放 ABI 锁，恢复后在地址空间读锁下
检查和写入端口数组与回复。出错时先释放读锁，再撤销映射。

创建内存条目时，从查找源区域到替换共享后备对象都持有地址空间写锁。
临时别名要在解锁后撤销，因为撤销会重新进入系统调用分派。设置不继承标记时，
`madvise` 返回后要重新取得写锁才能记录 Mach 权限。保护页和私有代码重映射
也在写锁下更新区域表。共享重映射需要先分配目标地址，分配期间会放锁，因此
提交前要在写锁下重新核对源范围、权限、对象和偏移。

检查 I 的 `darwin_shared_entry` 一边反复建立和撤销私有映射，一边创建内存条目、
以 `VM_INHERIT_NONE` 和 `VM_INHERIT_SHARE` 导入、重映射共享页、核对写入、
枚举线程并释放返回的引用。在 Apple Silicon 上验证了原生 macOS 和两种 Shadow
布局。测试没有覆盖其他线程主动替换同一目标地址的情况，也不检查桌面合成。

创建实时内存条目时，从查找原映射到替换区域表都持有地址空间写锁，在释放写锁后
再通过系统调用撤销临时别名。记录不可继承属性、保护页及重映射也要串行更新区域表。
共享重映射为目标分配空间时会放锁，恢复后重新核对源对象、权限、偏移和有效范围。
`darwin_shared_entry` 交替使用共享与不继承映射，并在并发映射期间反复将私有页
转换为实时共享条目。该压力测试覆盖了这些操作，未稳定复现 Electron 的内存分配故障。

### 7.4 跨进程的任务端口名

同一接收进程可以通过多条路径获得目标任务的发送权。BackBoard 会把 HID
连接登记在任务端口名下，再按触摸流携带的端口名找连接。若每次都分配新名字，
即使两个端口的 PID 相同，命中测试通过后也会找不到客户端。

Mach 描述符导入、身份令牌转换和 `task_name_for_pid` 在已知目标进程身份时
复用同一个存活的任务名，每次增加一份发送引用。身份为零、身份不同或端口类型
不同的条目不合并。复制到客体失败时只撤回新引用。通道仍按现有协议携带 PID，
没有解决消息在途时目标退出并复用 PID 的情形。

检查 I 的 `darwin_task_name` 在 Shadow 中从子进程接收两份任务发送权，按 PID
再取一次，核对三者端口名一致。故意传入无效输出地址后检查引用数仍为三，
再逐份释放。单独按 PID 查询只产生任务名称，不能设置策略。若直接子进程主动发送
自身任务端口，通道用独立的描述符类型标记这次传递。接收时核对发送方的审计 PID
和映像版本，消息成功交付后才在接收方的同一端口名记录版本。该名称的所有现有
引用共享此状态，全部释放后按 PID 重新取得的名称没有策略权限。转发普通名称不传递
该标记。

父进程仅能通过上述端口读写子进程的角色和抑制策略。访问共享进程表时在同一把锁下
核对存活状态、父子关系、进程身份和映像版本。子进程 exec 后旧授权失效。检查 E 的
`test_darwin_task_policy` 覆盖兄弟进程、错误身份、exec 和退出。检查 I 另在 Shadow
验证由子进程读回父进程的设置，并在原生 macOS 和 Shadow 对照普通名称的拒绝结果。

### 7.5 模拟器主屏触控

`VMIASimHID` 用 `DARWIN_HID_CONNECT_MANAGER` 打开指针和键盘。类型 0 打开的是
事件队列，无法用 `GetReport` 读取当前报告。插件把指针的 IOKit 注册表 ID 用作
虚拟触摸屏的服务 ID，向 Simulator 的 HID 事件系统登记内建触摸屏（用法页 13、
用法 4）。每个采样点由一组手部和单指事件表示，两者共享时间戳和显示集成标志。
插件从这项服务派发事件，使 BackBoard 能把发送方关联到内建显示器。

显示和触控都在初始化时查询扫描输出尺寸，按相同的整数比例计算居中矩形。
按下时落在黑边上的整段手势不派发。在屏内按下后移出屏幕时，坐标停在边界，
松开仍送达。当前只支持单指，轮询间隔约 16 毫秒。尚未覆盖运行中旋转、
屏幕模式变化。

旧插件每次仅通过 GetReport 读取当前指针状态。在两次轮询之间按下并抬起时，
客体可能完全看不到这次点击。实例控制循环现按顺序发布最近 64 份报告，
同时保留普通 GetReport 的当前值语义。模拟器插件通过 VMIA 专用的
`DARWIN_HID_COPY_POINTER_REPORTS` 读取各自游标之后的报告，每批最多 32 份。
读取后复核发布序号，若生产者可能覆盖了读取中的记录，就在下次轮询重试。
首次读取或落后至少 64 份时只同步最新状态，避免重放过期手势。事件使用派发时刻，
没有还原原始输入时间。

检查 I 在 iOS 26 上使用真实 IOKit 创建服务和事件，由测试进程接收服务登记和
派发回调。测试向自己查看器的控制套接字依次发送黑边点击和屏内点击，核对触摸屏
用法、事件树、按下和抬起以及归一化坐标。实际系统验收另查 BackBoard 的
主屏触摸屏登记、SpringBoard 的窗口派发和双向页码变化，画面更新需独立核对。

### 7.6 一条 Mach 消息携带多个共享对象

iOS 26.1 的 SpringBoard 会把多个端口和带外数据一起提交给 BackBoard。
在一次启动中，332 字节的合成消息含 24 个描述符。旧的 16 项限制在解析
消息体时就返回 `MACH_SEND_INVALID_DATA`，后续状态栏仍可单独更新。

每个通道槽拥有固定长度的对象引用数组。描述符检查、转移时的临时数组和
排队期间持有的引用都使用 `KERNEL_CHANNEL_OBJECTS`。POSIX 宿主把容量设为
64，其他宿主默认仍为 16。按 4096 个槽和每个对象 ID 8 字节计算，POSIX
实例的槽表增加 1.5 MiB。消息字节上限不变，超出描述符容量的消息仍被拒绝。
通道快照按字段写入，本次没有改动快照格式，也没有增加在途对象的快照恢复支持。

检查 I 的 `darwin_shared_entry` 在单条消息中转移 24 个不同内存条目的发送权，
发送前已撤销原始映射，接收后逐一映射并核对内容与顺序。原生 macOS 和两种
Shadow 布局运行同一用例。这个用例没有运行 SpringBoard，也不检查图标绘制。

### 7.7 扩容时在固定地址建立别名

SwiftUI 的 AttributeGraph 扩容会先用 `mmap` 分配四倍大小的新区域，再用
`vm_remap` 把新区域的前段映射到旧页。请求的 `copy` 为假，标志为
`VM_FLAGS_FIXED | VM_FLAGS_OVERWRITE`，继承方式为 `VM_INHERIT_NONE`。
原地址继续可写，简单复制字节会使两个地址的写入互不可见。

在地址空间写锁下逐段验证源范围。允许读写匿名页和上一次扩容留下的不继承别名
相邻。目标须为单段私有读写匿名内存。源和目标各自须能用一段宿主地址表示，
且不能重叠。预先建立新区域表，宿主重映射成功后再发布，仅将覆盖的前段标为
`GUEST_DONTFORK`。这条路径对可写匿名内存不处理文件、已有命名对象、跨宿主窗口的区域或
其他继承模式；对单段只读可执行代码页（`GUEST_READ | GUEST_EXEC`，不含写位）也允许以
`copy=0`、`VM_INHERIT_SHARE` 或 `VM_INHERIT_NONE` 建立只读执行别名（用于 libffi
`ffi_closure_alloc` / `objc-js` 双页跳板），保留 `r-x / r-x` 保护属性且不授写权。
没有验证快照恢复能保留别名。

检查 I 的 `darwin_fixed_remap.c` 连续从一页扩到四页和十六页，验证双向写入、
子进程保留原映射和末页但没有新别名前缀、解除旧映射后新地址仍然可读，以及
源区间中间有空洞时拒绝覆盖并保留目标字节。原生 macOS、Shadow 默认布局和
`window=chunked:8` 配合 `window-fork=host` 使用相同用例。

### 7.8 主屏和设置的交互验收

检查 I 的 `ios_framebuffer.py` 编译 `ios_swipe.c`，向测试子进程的查看器发送
黑边点击、屏内点击、左滑和右滑。`ios_hid.m` 检查两次滑动的每个位置和松开坐标。

完整桌面另在安装了 iOS 26.1 的 Apple Silicon Mac 上验收。使用独立测试实例、
只读 RuntimeRoot 和可写测试数据，`vmia run` 加 `--debug gui-dump-png=FILE`（交给查看器），保留
SpringBoard 与 backboardd 日志。下列坐标对应 1280×720 查看器居中显示
1179×2556 竖屏和默认英文图标布局。若布局不同，先在截图里确认点击位置。
`control` 指向此实例 `vmia display` 进程的控制套接字，`vm` 为构建出的 vmia 路径。

```sh
work=$(mktemp -d)
xcrun clang -O2 -Wall -Wextra -Werror -I runtime tests/elf-runtime/fixtures/ios_swipe.c \
    runtime/host/darwin/instance_control.c runtime/host/posix/ipc.c -o "$work/swipe"
```

各步等画面稳定后另存一张 PNG 再继续。启动图、全黑和仅有状态栏都判为失败。

| 步骤 | 操作 | 通过条件 |
| --- | --- | --- |
| 首屏 | 等待 BackBoard 将屏幕交给 SpringBoard | 状态栏下有可读的应用名、图标和页码点 |
| 左滑 | `"$work/swipe" "$control" left` | 日志页码变为 1，画面出现 Fitness、Contacts 等第二页应用 |
| 右滑 | `"$work/swipe" "$control" right` | 日志页码回到 0，画面恢复首页应用 |
| 打开设置 | `"$vm" trace-darwin hid "$control" click 755 362` | Preferences 进入前台，画面可读到 Settings 和 General |
| 打开通用 | `"$vm" trace-darwin hid "$control" click 626 233` | 显示 General 列表，Preferences 未因扩容而退出 |
| 返回 | 点击通用页面左上角的返回区域，本布局为 `506 40` | 回到 Settings 列表，进程没有重启 |
| 重复导航 | 在同一进程内再执行一轮打开通用和返回 | 两次都能回到 Settings，不能只凭首次成功判定 |

在精简服务的 iOS 26.1 热启动实例上，两次进入通用都能显示 About 和
Screen Capture。首次返回成功，第二次点击和从左边缘右滑后仍显示通用。
这项重复导航验收尚未通过。同时观察到图标服务在 CoreUI 中退出，设置列表
显示灰色占位，二者与返回失败的因果关系未确定。
图标绘制另有[独立的 CoreUI 与 Metal 回归用例](41-gpu.md#72-ios-simulator-的-coreui-绘制)。

单独记录图标占位、组件等待、首次加载时间和后台进程退出。页码日志或进程启动
记录不能替代截图，状态栏时钟变化也不能证明桌面刷新。

检查 I 在滑动之后再连续发送三组点击，每组快速执行两轮通用和返回，跨过环形缓冲区边界。HID 客户端逐次检查归一化坐标和
独立的按下、抬起事件。页面验收另需在同一个 Preferences 进程中按顺序保存五张稳定截图。
使用上述默认英文布局、浅色模式和原始尺寸，先确认前两张分别是设置首页和通用列表。

```sh
python3 tests/elf-runtime/ios_navigation.py settings.png general.png back.png general2.png back2.png --require-icons
```

脚本用 macOS 自带的 sips 解码。先根据标题和列表文字的分布辨认页面，再比较标题和
文字列。图标、返回按钮、状态栏和底部搜索栏不参与页面差异计算。后三张图必须与
各自参照图同页，文字区域差异不得超过两页差异的四分之一。这样异步加载图标不会
被误判为页面切换，交换首页和通用的参照图也会失败。

脚本另查两页各八个图标中心的明暗变化，报告缺少细节的行名。加上 `--require-icons`
要求三张首页的八个位置都有细节。加上 `--require-back-button` 要求两张通用页面的
左上角按钮区域都有细节。所有步骤检查完再报告失败，按钮缺失不会掩盖第二次返回失败。
这些检查能识别灰色占位，不能证明每个图标内容正确，也不检查按钮是否接受了点击。
检查 I 中的 `test_ios_navigation.py` 用内存中的模拟像素检查判定逻辑，不代替实际桌面验收。
虚拟设备自动发现见[模拟器 Metal 驱动](41-gpu.md#77-模拟器自动发现虚拟-metal-设备)。

第二轮还要记录底部搜索栏的变化。旧版同一会话的截图中，第二次进入通用时，
底部仍能看见首页的放大镜、Search 文字和麦克风。尝试返回和边缘滑动后，
变化仅在 x=515–762、y=669–683 的 328 个像素，截图与第一次进入通用时完全一致。
这些截图无法确定是哪一个手势让搜索栏消失，也不能判断事件由哪个视图接收。

`ios_navigation.py` 分别检测这三个区域，在通用页面上报告残留的搜索栏。
如果操作后只有搜索栏消失，页面仍显示通用，返回检查仍然失败。下一次现场验收时
应在第二次点击返回后单独保存稳定帧，先做页面判定，再尝试边缘滑动并另存结果。

点击返回后仍是通用时，先保存 `back2.png`。再执行独立的边缘手势，等画面稳定后
另存为 `edge.png`。首页的 `right` 翻页从 x=537 起步，离默认屏幕的左边缘 63 像素。
`edge` 从 x=477 起步，离左边缘 3 像素，在 y=360 水平滑到 x=733。

```sh
"$work/swipe" "$control" edge
# Save the new settled frame as edge.png before running the comparison.
python3 tests/elf-runtime/ios_navigation.py settings.png general.png back.png general2.png back2.png --after-swipe edge.png --require-icons --require-back-button
```

脚本单独报告滑动结果。即使滑动恢复首页，第二次点击失败仍使检查失败。若点击后
没有独立截图，无法区分两个动作，不应把边缘滑动后的截图当作点击结果。

只检查触控时运行下列命令。它不启动 launchd、SpringBoard 或设置，也不验证应用响应。

```sh
python3 tests/elf-runtime/ios_framebuffer.py "$vm" --hid-only
```

检查 I 在两种布局中核对客体收到的按下、滑动和抬起。`--hid-only` 使用设置页对应的
1179×2556 屏幕，显示区域从 x=474 开始，宽 332。常规帧缓冲测试的 320×640 屏幕从
x=460 开始，宽 360。两种布局都检查完整的左边缘滑动序列和六组进入通用、返回的点击。

### 7.9 查看器点击和按键的发送结果

`trace-darwin hid CONTROL click X Y` 按顺序发送移动、按下和抬起。控制套接字使用
非阻塞数据报。原命令丢弃三个发送结果，队列拒绝整次点击时也以成功退出。现在只有
当前报告遇到 EAGAIN 或 ENOBUFS 时才重试，最多再试五次，间隔 5 毫秒。已发送的
按下事件不会重放。失败会给出坐标、阶段和系统错误，命令返回 1。

检查 I 用独立本地套接字运行 `test_darwin_hid_click.py`，核对连续两次进入通用和
返回的 12 个报告及坐标，并让一个小于报告长度的接收队列拒绝点击。该检查只证明
控制套接字接收了数据。仍要用 HID 客户端确认事件分发，并按 7.8 检查界面变化。

`trace-darwin hid CONTROL type` 先检查整段文本能否映射为键盘报告，`key` 则检查
键名或非零的单字节用法码。无法映射时返回 2，不发送报告。按下和松开分别使用与
点击相同的有限重试，失败时返回 1 并停止后续输入。错误信息只标记按下或松开，
不回显输入。若松开报告一直被拒收，来宾仍可能认为键被按住。命令不会重放已发送的按下。

检查 I 还覆盖大小写和数字、回车、无效输入、队列部分接收和完整拒收。
套接字成功接收不保证窗口焦点或输入法正确，也不证明登录成功。

### 7.10 已注册应用的精简布局

在 23B86 精简应用及扩展目录中，复用[两份已保存的数据库](41-gpu.md#713-先检查-launch-services-注册再检查图标)
启动 SpringBoard。桌面的设置齿轮可见，位置是查看器坐标 `523 52`。先从桌面截图
确认位置。设置列表没有相机一行，通用和返回的点击坐标与第 7.8 节相同。

`ios_navigation.py` 同时识别两种英文浅色布局。精简布局以屏幕使用时间、密码和行间
留白的位置确定首页采样点，取通用至密码的八行。通用页的关于与截屏之间出现了
Health Data、In-App Web Browsing、Photo Library，按这些文字的位置识别页面。
判断页面时不依赖图标或返回箭头的存在。

同一设置进程连接了图标服务。在首页和通用页的稳定截图中，八个抽样位置都只有灰色
占位，通用页左上角也没有可辨认的返回箭头。该次观察在首次返回前触发宿主内存保护，
仅用于确认页面布局和图标状态。

### 7.11 分开记录直接返回和经关于本机恢复

沿用第 7.10 节的 23B86 精简布局和同一设置进程，连续三次从首页进入通用。
首页八行的图标在[服务写入位图](41-gpu.md#715-从图标服务的索引核对列表位图)前后均为灰块，
各自中央 18×18 的像素没有变化。滚动后回到顶部仍然如此。同一进程的搜索建议
可以显示辅助功能图标。通用页第一次八行均为占位，第二、三次八行均可见图案。

三次刚进入通用时，左上角均无可辨认的箭头。点击后仍停留在通用，第二次也如此。
该轮没有搜索栏覆盖通用。第一次改点附近位置和从左缘滑动也未回到首页。
每次再点关于本机（查看器坐标 624,318），点击左上角返回到通用时都能看到箭头，
再点同一区域即可回到首页。第二次点击返回前后，通用页的八个图标一直有细节，
所以图标恢复不能作为返回按钮可用的判据。

每次直接返回后先保存原始帧。另存关于本机、从关于本机返回的通用和最终首页三帧，
用可重复的 `--after-about` 独立核对。以下以 zsh 回放前两轮，`p` 为文件名前缀。

```sh
p=work/ios-evidence/registration/nav20/nav20
python3 tests/elf-runtime/ios_navigation.py \
  "$p"-{settings,general,back,general2,back2}.png --require-icons --require-back-button \
  --after-about 1 "$p"-{about,fromabout,toroot}.png \
  --after-about 2 "$p"-{about2,fromabout2,toroot2}.png
```

本次回放应报告两次经关于本机成功恢复，同时因首页图标、通用页箭头及直接返回
检查失败而退出非零。截图只保留在本地，仓库里的合成帧单元测试无需安装模拟器。

对第 7.11 节三轮原始帧再按像素检查。取查看器中从 (474,0) 开始的 332×720
屏幕区域，任一颜色通道差值超过 8 才计为变化。每次直接返回前后变化均为 0。
将刚进入通用与从关于本机回到通用的画面对比，每轮都有 1255 个变化像素，
全部位于 x=488…524、y=17…59 的左上角按钮区域。第二轮失败和恢复后的点击
都能在 backboardd 找到接触和抬起记录。该日志不能确认设置内部的控件命中结果。

### 7.12 分开核对事件送达、控制器退出和最终画面

在 23B86 精简布局复测两轮。使用已有的 `darwin-diag-stderr` 调试选项，运行
测试的宿主进程保留 `ELFRUN_OSLOG_STDERR=Preferences`。这个已有的诊断开关按
可执行文件路径的子串筛选。测试启动脚本最后组装环境时如果覆盖成 `1`，就可能
收不到设置应用的事件日志。不要只凭 SpringBoard 的系统手势窗口判断应用是否收到事件。

`ios_navigation.py` 可重复指定 `--dispatch LOG START END`。用同一天的一份
Preferences 日志，为每次点击单独指定起始时间和排除在外的结束时间，避免把随后
进入关于本机的退出事件归给返回按钮。下例的 `p` 为截图前缀，`log` 为诊断日志。

```sh
python3 -B tests/elf-runtime/ios_navigation.py \
  "$p"-{settings,general,back,general2,back2}.png --require-icons --require-back-button \
  --after-about 1 "$p"-{about,fromabout,toroot}.png \
  --dispatch "$log" 14:38:36 14:38:45 --dispatch "$log" 14:38:59 14:39:05 \
  --dispatch "$log" 14:39:15 14:39:24 --dispatch "$log" 14:39:38 14:39:43
```

脚本从通用页的 `viewDidAppear:` 确定应用进程和窗口，要求区间内恰有两条类型为 0
的事件发往该窗口。它记录 `viewWillDisappear:` 和 `viewDidDisappear:`，截图判定
仍独立执行。事件日志只能说明 UIKit 向窗口分发了事件，不能证明具体控件被命中。

实测同一进程和同一窗口，四次都点查看器坐标 (506,40)。两次直接点击时箭头不可见，
均收到两条窗口事件，未观察到控制器退出回调，截图文件内容不变。第二次进入通用时
八个图案都已经通过[缓存比对](41-gpu.md#718-将可见图标与服务端位图逐行比对)。进入关于本机再回到通用后，箭头两次
都出现。第一次再点返回时两个退出回调齐全，最终为首页。第二次再点返回时只看到
退出开始，此后宿主内存快速下降，监控停止了桌面，未取得稳定的最终截图。

首页的通用与辅助功能缓存写入后，设置后台线程有 `layer data size zero` 记录。
随后首页列表因应用启动完成请求了新的数据快照。第一次回到首页时两个条目再次
预取，八个图标仍缺少细节。第二次进入通用时日志记录了新的
`PSGGeneralController` 实例。条目预取和图像读取应分别验证，当前没有记录到
首页各行的图像对象是否被替换。

### 7.13 对照通用页导航项与按钮区域

`--dispatch` 也读取点击前的 `View Controller Bridge` 记录。按 Preferences 进程，
从复制工具栏的日志取通用控制器的源导航项，再用创建代理的记录确定会话和目标项。
只跟踪这个目标上标题为 General 的完整描述。新控制器初始化、代理拆除时清空状态。
缺少关联记录时仍可判读窗口事件，不报告导航项标记。

23B86 的同一轮桌面记录中，两次推入通用时控制器、源导航项、代理会话都不同。
宿主控制器和目标导航项的地址相同，仅凭地址不能确定对象是否一直存活。
两次都在代理创建后的更新中不再列出 `leftItemsSupplementBackButton`。随后推入
关于本机的过程中，同一通用代理目标的描述又列出了该标记，早于从关于本机返回的点击。

| 通用页的状态 | 代理创建后到点击前的标记记录 | 箭头 | 点击后的退出回调 |
| --- | --- | --- | --- |
| 第一次推入 | 未列出 | 无 | 未观察到 |
| 第一次从关于本机回来 | 未列出 → 列出 | 有 | 已完成 |
| 第二次推入 | 未列出 | 无 | 未观察到 |
| 第二次从关于本机回来 | 未列出 → 列出 | 有 | 仅开始 |

两轮直接点击前后手机画面逐字节相同。与从关于本机回来的画面比较，两轮各有
1255 个像素的最大通道差超过 8，全部落在查看器 x=488–524、y=17–59 的按钮区域。
第一轮通用图标全灰，第二轮八个均与服务缓存匹配，两轮的按钮差异一致。

该标记描述左侧项目如何与返回按钮共存，不能用它判定按钮是否创建或可点击。
关于本机自身的导航项描述也曾未列出标记，截图仍有箭头。后续需对照导航栏的
实际按钮视图、命中对象和返回动作。不能直接修改此属性作为运行时修复。

### 7.14 区分触摸、页面被遮盖和退出导航栈

`--dispatch` 在同一点击区间内可选读取 backboardd 的 TouchEvents。只在一次
按下、一次进入区域和同一触点松开依次出现且进程相同时输出时长与区域。区域是
系统的命中区域，不能由此断定按中了某个 UIKit 控件。通用页的
`viewDidDisappear:` 也可能由推入下一级触发。回放额外记录其 navigationController
是否为空，以及设置列表是否准备从 general 清除选中项。仍需首页截图确认返回成功。

在 23B86 的旧桌面记录中，四次返回点击都进入同一个覆盖 393×852 点的系统区域。
第一次直接点击持续 87.733 毫秒，第二次直接点击持续 62.654 毫秒，均未见退出回调。
第一次绕行后成功的点击持续 62.995 毫秒，通用页消失时导航控制器为空，随后列表
准备清除选中项。第二次绕行后点击持续 93.292 毫秒，只记录到开始退出。
第二次进入关于本机时通用页也消失了，但仍挂在导航控制器上。第一次进入关于本机
期间一条窗口事件被其他进程日志截断，回放拒绝将此次退出归因于点击。
这些时间取自系统触摸日志，不能用来测量真实触屏延迟。

### 7.15 返回箭头形状和恢复后的图标

旧检查只在左上角找有明暗差的区域。实测向上滚动通用页后，「关于本机」的
图标透过导航栏显示，触发了误判。现在按固定 1280×720 英文浅色布局，
检查左上角两条在左侧相交的细线。每半边八行至少六行要匹配，允许两像素偏移。
该检查判断箭头是否可见，命中和返回结果仍由事件日志与稳定帧分别确认。

两套旧记录共回放 30 张截图。10 张关于本机或从关于本机回到通用的截图保留了
箭头，另 20 张没有箭头，包含此前误判的滚动截图。滚动使居中的 General 标题
出现，未使返回箭头恢复。

`--require-icons` 也检查通过关于本机或边缘滑动恢复后的首页。三轮桌面记录中
取前两轮回放，直接返回均失败。绕行两次都回到首页，两次均有八个低细节图标。
脚本同时报告返回与图标检查结果，绕行不能抵消直接返回失败。

### 7.16 通用页显示后多久才收到点击

`--dispatch` 取同一天最近一次通用页 `viewDidAppear:` 到窗口首次收到该次
点击事件的时间差。若有多次进入，以最近一次显示为准。窗口和进程必须匹配，
两条窗口事件时间倒序时拒绝计算。这是应用日志间隔，不代表动画已结束。

在第 7.14 节的桌面回放中，两次直接点击的间隔分别为 6.795 秒和 8.073 秒，
均未见通用页退出。第一次从关于本机回到通用后，间隔 5.032 秒便成功退出。
第二次绕行的间隔为 5.356 秒，记录中只有开始退出。仅用点击过早难以解释
这个差异。仍需比较首次显示与从下一级返回时导航栏控件的创建和命中情况。

### 7.17 两次窗口分发和系统手势状态变化

`--dispatch` 在已确认通用页面进程和窗口的前提下，配对 UIKit 的事件评估
和窗口分发。两次都必须先有 `shouldSend=1`、`ignoreInteractionEvents=0`、
`systemGestureStateChange=0` 的类型 0、底层类型 11 记录。两次分发之后
可以另有一次不发送的系统手势状态变化。时间倒序、记录不足、混入其他评估
时省略这一判断，原有退出回调和稳定截图的验证仍独立执行。

第 7.16 节四个返回区间都符合这个顺序。第二次直接点击的窗口事件在
14:39:15.732 和 14:39:15.787，14:39:15.797 的 `shouldSend=0` 对应后续的
手势状态变化。第一次绕行成功时也出现同样的变化，并且手势门超时发生在
通用页已开始退出之后。这些日志无法证明触点命中了按钮。两轮从首页推入
时箭头均缺失，同一通用控制器从关于本机重新出现后箭头均恢复。应在同一
控制器的这两个时刻比较导航栏左侧的控件层级、命中视图和返回动作。

### 7.18 在同一帧区分已显示的图标和滚动后出现的灰块

23B86 精简安装的旧记录中，第三次打开通用并向上滚动约 263 个查看器像素。
按文字列对齐，Health Data 到 Dictionary 七行仍可见，Fonts 也有图案。
同一帧下方 Keyboard、Language & Region 和 VPN & Device Management 都显示
灰块。前八行中央 18×18 像素去除极值后，每行至少一个通道跨度达到 114，
后三行各通道跨度均为 2。滚动开始后约 0.93 到 1.26 秒，图标服务新增三个
索引摘要，约第 5 秒截图。没有这三条记录对应的位图证据，不能按写入顺序
指定行名，也不能由此推断设置进程各行收到了什么图像。

`ios_navigation.py --scrolled-general` 接收此布局下的附加截图。先检查居中
标题、十一行标签和分组空白，排除半透明导航栏遮住的 About，再按行检查图标。
配合 `--require-icons` 时任一灰块均失败。该截图不能替代未滚动的通用页
或返回后的截图。该次记录中第二次打开通用的八个图标已有细节，直接返回
仍未离开通用。第三次滚动后回到顶部，直接返回也未离开通用。两次均可
通过关于本机恢复箭头并返回首页。首页仍有八个灰块。

### 7.19 通用导航项在关于本机出现前的两次更新

在第 7.13 节的记录里，两次进入关于本机时，通用页的同一代理目标先后写出
两条描述。去掉第二条的 `leftItemsSupplementBackButton` 后，标题、样式和
四个外观对象地址等剩余文字逐字相同。第一次两条记录相隔 2.410 毫秒，
第二次相隔 1.867 毫秒。后一条分别早于关于本机的 `viewIsAppearing:`
13.076 和 9.566 毫秒，均在通用页开始消失之后。检查箭头恢复时要覆盖
推入关于本机的阶段。仍然缺少真实按钮的创建、隐藏和命中信息。

`--dispatch` 只比较该进程当前通用代理的相邻目标描述，要求记录时间递增，
并看到末尾的 compactScrollEdgeAppearance 地址。截断的描述、新的代理、
外观对象变化和时间倒序均不能据此报告仅标记变化。间隔来自日志时间戳，
不代表这段时间内屏幕已重绘。

### 7.20 在首次导航前检查设置首页刷新

`ios_navigation.py` 的可选参数 `--initial-settings` 传入第一次能辨认出首页的截图。
第一个位置参数仍是点击通用前的稳定首页。两张图必须属于同一布局且标题和文字列
相符。按行报告哪些图标从低细节变为有图案、哪些一直只有灰块、哪些丢失了细节。
丢失细节会使此对照失败。`--require-icons` 仍要求稳定首页和每次返回后都有图案。
第一张截图已经显示图标也能通过，不要求人为制造占位图。

```sh
python3 -B tests/elf-runtime/ios_navigation.py settings.png general.png back.png general2.png back2.png \
    --initial-settings cold.png --require-icons --require-back-button
```

两张首页图要由同一次启动的采集器在首次点击前依次保存。单靠图像不能证明进程
身份或采集顺序。旧记录 nav49 中间隔 20 秒的两张首页截图有相同的文字列，
8 个图标均未从灰块变为有图案。第二次进入通用时，通用页的 8 个图标有图案，
返回箭头仍未出现。不能用重新打开的通用页替代首页刷新或第二次返回的判断。

### 7.21 区分通用导航代理创建前后的目标项

第 7.19 节仅检查代理建立后的更新。现在 `--dispatch` 也保留本次通用控制器
初始化之后、创建代理之前的最后一条 General 描述。只有它与代理目标地址
相同，且创建后的第一条对应描述也列出完整的四个外观地址时，才比较标记和
地址。两条描述的时间须分列在创建时间两侧。不能将上一次推入页面的同地址
对象作为初始值。

旧桌面记录 nav49 两次从首页进入通用，代理会话和源项不同，目标地址相同。
两次创建前的目标描述均列出 `leftItemsSupplementBackButton`，创建后均未列出。
两条描述相隔 118.323 和 83.066 毫秒。standard、scrollEdge、compact 三个
外观地址改变，compactScrollEdge 地址保留。两次直接返回前都没有后续的
标记恢复记录。进入关于本机时才有第 7.19 节的反向变化。这里只能对比对象
地址和描述，不能证明控件已隐藏、外观内容变化或触摸命中。

### 7.22 同一次启动中验证首页刷新和两次直接返回

2026-12-13 的桌面记录 nav107 使用 iOS 26.1（23B86）精简应用集、shadow
引擎和 framebuffer 显示，关闭宿主 GPU 直通。实测版本为 `12aebb23`，
随后从 `ad5e800b` 在空目录重新编译，两次构建目录的文件内容一致。

从首次拍到设置首页起，每 5 秒采样一次。首次、5 秒和 10 秒的截图中，受测的
8 行都是灰块。15 秒时全部显示图案，20 秒时截图与 15 秒时完全一致。
这期间没有点击、滚动或离开首页。通用和辅助功能的缓存位图合计 60,552 字节，
与独立 Swift 客户端此前取得的两张位图逐字节一致。

随后在同一 Preferences 进程、同一窗口内连续两次进入通用。两次都有返回箭头，
各点一次即回到首页。两个点击时间窗内均记录到通用控制器退出、脱离导航控制器，
首页选中项从 general 变为 nil。两次返回后的截图完全一致，8 行图标均保留。
复核时将第 7.20 节的截图检查与两次点击各自的日志时间窗合并，时间取自采集记录。

```sh
python3 -B tests/elf-runtime/ios_navigation.py settings.png general.png back.png general2.png back2.png \
    --initial-settings cold.png --require-icons --require-back-button \
    --dispatch desktop.log 19:37:34 19:37:42 --dispatch desktop.log 19:37:52 19:38:00
```

两轮都出现了第 7.21 节所述的标记消失和四个外观地址中三个改变的现象。
因此仅凭这些变化无法判断返回箭头是否显示。日志中另有两次
`IOSurfaceClientSetSurfaceNotify failed e00002c7`，本轮仍能刷新并返回。
这次只验证了一次冷启动，完整应用集和多次冷启动的稳定性仍待验证。


## 8. 实例的屏幕：fbdev 与触摸屏在宿主的显示上

不用 Wayland 的客体（ReDroid 的 SurfaceFlinger 画进 `/dev/fb0`）的画面和触摸，语义见 `43-android-devices.md`
的"屏幕与触摸屏"。这里只说显示这边。

- `--gui=screen=WxH` 给实例一块屏幕（`run_gui_parse`，`core/instance/run_spec.h`：逗号分隔，一个词是显示
  `headless`，`screen=WxH`，`wayland=on|off`；没有 Wayland 的客体用 `wayland=off`，不建 `/run/vmia/wayland-0`，
  也不设 `WAYLAND_DISPLAY`）。宿主能不能给屏幕由 `RunHost.gui_screen` 说：Linux、WebAssembly（x86-64、AArch64）、
  Windows（x64、ARM64）、macOS（两个 worker）都给。
- 分层。`display/gui.c`（`DisplayGui`）是 `--gui` 在任何宿主上给实例的东西，只写一次：按设置建 Wayland 合成器
  （`/run/vmia` 和 socket）和实例的屏幕（`kernel_screen_create`，在客体运行之前），两者都画到宿主的
  `HostDisplayHal`；宿主的输入按窗口分路：屏幕窗口（`DISPLAY_SCREEN_WINDOW`）的给屏幕，别的给合成器；
  `display_gui_dispatch` 是合成器的一轮加屏幕的刷新。宿主的 runner 只挑 HAL、跑循环：`gui_linux.c`（X11、无头）、
  `gui_win32.c`（Win32、无头，窗口在 runner 自己的线程上建，消息队列属于它）、`gui_darwin.c`（Cocoa、无头、iOS 的
  外来 HAL）、WebAssembly 的 worker（`wasm_x86_64.c`、`wasm_aarch64.c` 的 `start_display`，每步 `display_gui_dispatch`）。
  原来四份各自建 `/run/vmia` 和合成器的代码合成了这一份。
- `display/screen.c`：在宿主的显示上开一个固定大小的窗口，每 16 ms 看一次像素，变了才换成 HAL 的 B,G,R,X 交给
  `win_present_argb`。手指：宿主触摸屏的每根手指（`HostDisplayCallbacks.on_touch`，`DISPLAY_TOUCH_DOWN/MOTION/UP/
  CANCEL`，按宿主给的 id）是一根手指，指针的左键按下是另一根（按着移动是滑动，松开或离开窗口是抬起）；每根手指
  从按下到抬起留在它按下时的槽里（`kernel_touch_report` 的 `points[i]` 就是槽 i）。
- 手指落在别的窗口（Wayland 客户端的）上：合成器没有 wl_touch，`gui.c` 把第一根手指（没有别的手指按着时按下的
  那根）当指针（移动、左键），其余的不给。
- 宿主：
  - Linux 的 X11 显示（`display_x11.c`；libX11 在 worker 进沙箱之前载入，`linux_gui_prepare`）和无头显示
    （`display_headless.c`：`--debug gui-dump-png=FILE` 把每帧写成 PNG，`--debug gui-tap=X,Y` 在第一帧后点一下，
    都在沙箱之前打开文件）。
  - 浏览器页面：`?gui=COMMAND&gui-settings=SETTINGS` 是 `vmia run --gui=SETTINGS ... COMMAND`，例如
    `gui-settings=screen=480x800,wayland=off`。屏幕窗口和别的窗口一样由 `desktop.mjs` 摆放（第一个在 48,48）、
    由 `screen.mjs` 画。输入用 Pointer Events：`pointerType` 是 `touch` 的每个 `pointerId` 是一根手指（`touch`
    消息，`#screen` 设 `touch-action: none`，浏览器不拿去滚动缩放），鼠标和笔是指针。`desktop.mjs` 把手指交给它
    按下时所在的窗口（`vmia.touch` → `vmia_display_touch` → `on_touch`）；第一根手指像指针按下一样把窗口提到最前，
    客户端要求拖动窗口（`xdg_toplevel.move`）时由它拖。
  - Windows（`display_win32.c`）：鼠标的 `WM_MOUSEMOVE`、按键消息（按下时先报位置，`SetCapture` 让窗口外松开也
    收到）；触摸屏的手指是 Windows 8 的 `WM_POINTERDOWN/UPDATE/UP`（`GetPointerType` 是 `PT_TOUCH` 的，id 是
    指针 id，`POINTER_MESSAGE_FLAG_CANCELED` 是 CANCEL），自己处理了 `DefWindowProc` 就不再把它变成鼠标消息；
    `GetPointerType` 等按名字取，没有时只有鼠标。
  - macOS（`display_cocoa.m`）：没有改；屏幕窗口是 HAL 的一个普通窗口，鼠标是指针。Mac 没有触摸屏
    （触控板的 NSTouch 是间接的，不当手指）。
- 验证：
  - Linux：检查 L 的 `shadow-android-screen`、`shadow-android-screen-frame`（无头）；手动在 Xvfb 上用 XTest 点
    ReDroid 的图标打开应用。
  - 浏览器页面：检查 H 的 `instanceScreen`（`tests/web/page.mjs`，无头 Chromium）：`tests/android/screen.c` 画的
    红蓝出现在页面上，鼠标点一下是触摸屏上的一次点击（"screen ok"）；用 DevTools 协议的
    `Input.dispatchTouchEvent` 按下两根手指、先抬第一根再抬第二根，客体看到两个槽、第二根留在原槽（"fingers ok"）。
    Firefox、WebKit 只跑鼠标那半（发触摸靠 Chromium 的协议）；真触摸屏、Safari 没试过。
  - Windows：只在 wine 下跑过（检查 S，`tools/wine_smoke.sh`，有 Xvfb 时）：engine-test 版的 worker 在 wine 画进
    自己的 Xvfb 的 Win32 窗口里显示 `screen.c` 的红蓝（64x48，位置和大小都对），`tests/windows/xscreen.py` 找到红色、
    用 XTest 点一下，客体收到点击（"screen ok"）。这一条走的是鼠标；`WM_POINTER` 的触摸 wine 不产生，只编译过；真
    Windows 上没跑过。原来 `--gui` 在实例打开之前启动（`host/win32/guest.c`），合成器那时不碰实例，屏幕要碰：
    现在在进程加入实例之后（`start_guest`、`restore_guest` 的 `start_display`）。
  - macOS：只编译过（检查 B、G）；没在 Mac 上跑过。
- 没做的：窗口不能缩放，HiDPI 没处理（屏幕窗口按 1 倍呈现）；没有按键（返回、音量）；Windows 的触摸、真 Windows、
  Mac 上的屏幕没有跑过；页面上的屏幕窗口和别的窗口一样摆在 48,48，不按页面大小缩放（大屏幕在小页面上看不全）。
