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

页面在 Web Worker 里跑 vmia，画布是 `OffscreenCanvas`，在同一个 Worker 里画：帧从模块内存直接上传。

- 首选 WebGL2：每个窗口一张纹理，`UNPACK_ROW_LENGTH` 吃 stride，`texSubImage2D` 直接从模块内存的视图
  上传，着色器里 `.bgra` 换通道（XRGB 时 alpha 为 1），预乘 alpha 混合。一帧一次上传、一次绘制。
- 没有 WebGL2 时 Canvas2D：每帧在 JS 里换通道到 `ImageData`，慢但哪里都有。
- WebGPU 画 2D 合成没有多的好处（瓶颈是 guest 的软件渲染和上传），它的用处在 GPU 转发（`41-gpu.md`）。

## 5. 做到哪里了

| 项 | 状态 |
| --- | --- |
| 协议核心与宿主分开，POSIX runner | 在 Linux 上用临时的无头 HAL 和宿主的 `weston-simple-shm` 验证：2 秒 247 帧，画面正确；macOS 只编译过 |
| 实例内的 runner、wasm HAL、`vmia.mjs` 的显示接口 | Node 里 `vmia run --gui ROOT /usr/bin/weston-simple-shm`：0.6 秒出第一帧，画面与原生一致 |
| 嵌套 weston 14 桌面（`--backend=wayland --renderer=pixman --fullscreen`，desktop-shell） | Node 里约 30 秒（解释器）出完整桌面：面板、时钟、壁纸 |
| 页面的 WebGL2/Canvas2D 渲染和输入 | 未做 |
| 桌面程序的 AOT 映像 | 未做；解释器下起 weston 约 20 秒 |
