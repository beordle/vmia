# GLES 转发：guest 的 GL 调用序列化后在宿主执行（交接文档）

这份文档是交接用的：前一轮做到哪里、调研发现了什么、为什么换路线，以及接手的人照着做的步骤和验收标准。设备层和
WebGL2/WebGPU 的评估在 `41-gpu.md`，显示在 `40-display.md`。

## 1. 结论

浏览器上 guest 的 GPU 加速改走 **GLES API 转发**：

- guest 里放我们自己写的 `libEGL.so.1` / `libGLESv2.so.2`（"guest 驱动"），把 GLES 3.0 调用编成命令流；
- 命令流经 core 已有的 virtio-gpu 设备（`/dev/dri/renderD128`，新的一个 capset）送到宿主；
- 宿主上一个与宿主无关的解码器（`host/gles/`）把命令落到宿主的 GL 原语上：浏览器里就是已经写好的
  `embed/web/gl.mjs`（WebGL2），以后原生宿主接 ANGLE 或宿主 EGL。

这就是 `ARCHITECTURE.md`"图形分两层"里定下的切法：在图形 API 这一层切开，guest 只序列化调用，对象号由
guest 自己选，创建对象不用往返。上一轮先走 virgl（guest 用发行版的 Mesa），是为了"guest 一个文件都不换"；
下面第 3 节说明这条路在 wasm 宿主上为什么不成立。

应用程序一行不改：换掉的只是驱动库这一层，就像虚拟机里装 guest 驱动。

## 2. 前一轮做到哪里（都已提交）

| 项 | 状态 | 提交 |
| --- | --- | --- |
| 浏览器桌面：guest 的 Wayland 窗口画在 canvas 上（WebGPU → WebGL2 → 2D），窗口管理和输入 | 做了，检查 H 的 desktop 用例在三种渲染器下都过 | `de0b57e` |
| core 的 virtio-gpu 设备（`core/gpu/virtgpu.c`、`core/host_gpu.h`）：渲染节点、`/sys` 拓扑、GEM、`mmap`、PRIME、等待 | 做了，`tests/core/test_virtgpu.c` 用假后端测 | `77105ec` |
| `vmia run --gpu`（`RunSpec.gpu`），页面 `?gpu` | 做了 | `fb61bef` |
| virglrenderer 1.1.0 原样 vendored 进 `vmia.wasm`（`third_party/virglrenderer/`），WASI 的移植层（`vmia/port.h`、`vmia/wasi/`），GL 入口是 wasm 导入（`host/wasm/gl.c`，263 个） | 做了：Chromium 里 virglrenderer 在 WebGL2 上初始化成功，guest 能看到 `/dev/dri/renderD128` | `fb61bef` |
| `embed/web/gl.mjs`：WebGL2 上的 GL 入口，含虚拟上下文（一个 WebGL2 上下文，切换时保存/恢复状态）、名字表、扩展名映射、`glMapBufferRange` 的影子内存 | 做了，**转发路线直接复用** | `fb61bef` |
| wasm 进程的地址空间按需长大（`MmHost.grow`，`host/wasm/memory.h` 的 "Growing"） | 做了：以前每个进程固定 128 MiB，放不下 154 MB 的 libLLVM 就 ENOMEM | `12293c8` |
| guest 的 GLES 程序经 virgl 在浏览器里出图 | **没做成**，原因见第 3 节；按新路线这一项被第 6 节的步骤取代 | |

测试素材：

- `tests/web/gl_triangle.c`（在仓库里，还没有检查用它）：EGL surfaceless、无 config 上下文、GLES 3，在 64×64 的 FBO 上清蓝、画红三角，
  `glReadPixels` 打印 7 个采样点。原生 Linux（Alpine + `mesa-egl mesa-gles mesa-dri-gallium`，llvmpipe）的
  输出就是验收的标准答案：

  ```
  16,16: 255 0 0 255
  24,12: 255 0 0 255
  12,40: 255 0 0 255
  48,48: 0 0 255 255
  60,30: 0 0 255 255
  0,0: 0 0 255 255
  63,63: 0 0 255 255
  ```

- 带 Mesa 的 rootfs（不在仓库里）：`cp -a /tmp/alpine /tmp/gpuroot && vmia run --root /tmp/gpuroot /sbin/apk add --no-cache
  mesa-egl mesa-gles mesa-dri-gallium`（要网络，297 MB）。只有生成标准答案时要它；转发路线的检查不需要 Mesa。

## 3. 调研：为什么不用 guest 里的 Mesa

### 3.1 实测

在 `vmia.wasm` 里跑 `gl_triangle`（guest 是 Alpine 的 Mesa 24.2.8）：

1. 第一次：`Error loading shared library libLLVM.so.19.1: Out of memory`。`--trace=mem` 显示
   `mmap(0, 0x9a3f000, PROT_READ, MAP_PRIVATE, fd, 0) = -ENOMEM`：每个进程固定 128 MiB 的窗口放不下。修好了
   （`12293c8`，地址空间按需长大，这个修复无论走哪条路都需要）。
2. 修好后，在 Node 里不开 `--gpu`：Mesa 选 llvmpipe，**LLVM 在 wasm 里 JIT 出 x86 代码，再由 IR 解释器执行**，
   7 个像素和原生完全一致，但用了将近 15 分钟。只有一处输出不同：原生 `256 bits`，这里 `128 bits`，是 Mesa
   按 vmia 报告的 CPU 特性选的向量宽度，不是错。

### 3.2 依赖链

```
gl_triangle → libEGL.so.1 → libgallium-24.2.8.so → libLLVM.so.19.1 (154 MB)
                                                  → libdrm_amdgpu、libdrm_radeon、libdrm_intel、libxcb-*、libstdc++ …
```

Alpine 把所有 Gallium 驱动（llvmpipe、virgl、radeonsi、iris……）编进一个 `libgallium`，它对 `libLLVM` 是
`DT_NEEDED`。所以即使有 `/dev/dri/renderD128`、Mesa 最后选 virgl、LLVM 一条也不 JIT，动态链接器也要把
154 MB 映射进来、做完几十万个重定位、跑完 LLVM 的全局构造函数，这些都在解释器里执行。在虚拟机里这几乎不花时间，
在 wasm 宿主上就是几分钟。这是发行版打包的事实，不是 vmia 的缺陷，也不该为它在 vmia 里打补丁。

### 3.3 比较过的四条路

| 路线 | guest 里放什么 | 依赖 LLVM | 在浏览器上 |
| --- | --- | --- | --- |
| A. 只编 virgl 的 Mesa（`-Dgallium-drivers=virgl -Dllvm=disabled`） | 自编的 Mesa，`libgallium` 几 MB | 不依赖 | 能用。着色器要转好几道：GLSL → NIR → TGSI →（宿主 virglrenderer）GLSL ES → WebGL → ANGLE。还要在 WebGL2 上模拟桌面 GL 的语义。要为每个发行版、每个 Mesa 版本维护一份构建 |
| **B. GLES API 转发（本文）** | 我们的 `libEGL`/`libGLESv2`，几百 KB | 不依赖，guest 里连 Mesa 都没有 | **最贴合**：GLES 3.0 和 WebGL2 基本一一对应，着色器源码几乎原样交给浏览器；对象名 guest 自己分配，大多数调用不用往返 |
| C. Venus（Vulkan 序列化） | Mesa 的 `libvulkan_virtio.so` | 不依赖 | 宿主要有 Vulkan；WebGPU 不是 Vulkan，不吃 SPIR-V，Venus 落不到 WebGPU 上（`41-gpu.md` 第 5 节）。只对原生宿主有意义 |
| D. 发行版原样的 Mesa | `apk add mesa` | 依赖（只加载） | 能跑但慢到不可用；要靠解释器提速和 AOT，不是这里的事 |

选 B。代价是 guest 只看到 GLES 3.0（加上 WebGL2 有的扩展），只认桌面 GL 的程序（glxgears、老的 GLX 程序）
不在这条路上，见第 7 节。weston、GTK4、Qt、Firefox/Chromium 的 EGL 路径都能用 GLES。

同类先例：Android 模拟器和 crosvm 的 gfxstream（guest 侧是 AOSP 的 goldfish-opengl，协议由 emugen 从
`.in`/`.attrib` 生成）。我们只借它的思路，不搬它的代码：它的宿主端是一大块 C++，要落到桌面 GL，进 wasm
很不划算；我们的协议从 Khronos 的 `gl.xml` 生成，宿主端复用已有的 `gl.mjs`。

## 4. 设计

### 4.1 分层

```
guest 程序（不改）
  └─ libEGL.so.1 / libGLESv2.so.2     guest 驱动：runtime/guest/gles/（新），只用裸系统调用
       └─ ioctl /dev/dri/renderD128   CONTEXT_INIT(新 capset) / EXECBUFFER / RESOURCE_CREATE_BLOB / WAIT
core/gpu/virtgpu.c（已有，加 context init 和 blob）
  └─ HostGpu.submit(context, 命令, 长度, fence)
host/gles/                            解码器：与宿主无关的 C，由生成器产出
  └─ GL 原语                          wasm：host/wasm/gl.c 的导入 → embed/web/gl.mjs（WebGL2）
                                      以后：原生宿主上的 ANGLE / EGL；WebGPU（第 7 节）
```

传输走 virtio-gpu 设备，而不是另开一个 vmia 私有的设备或系统调用：栅栏、资源、`mmap`、PRIME 都已经在 core 里，
窗口表面要变成 dmabuf 交给合成器（`zwp_linux_dmabuf_v1`）也靠它；语义仍是 Linux 的 DRM 接口，各宿主共用。

### 4.2 core 设备要补的

- `VIRTGPU_GETPARAM`：`CONTEXT_INIT` = 1、`CAPSET_IDS` 的位图带上新 capset、`RESOURCE_BLOB` = 1。
- `VIRTGPU_CONTEXT_INIT`：按参数里的 capset 建上下文；没有它时照旧是 virgl 的上下文（不影响已有路径）。
- `VIRTGPU_RESOURCE_CREATE_BLOB`：guest 内存的 blob（`BLOB_MEM_GUEST`），用作回复缓冲和大块数据。后备内存仍是
  `host_memory_create` 的对象，`mmap` 走第 4 节已有的假偏移。
- capset 编号：Linux 的 `include/uapi/linux/virtio_gpu.h` 里 1–6 已用（virgl、virgl2、gfxstream-vulkan、
  venus、cross-domain、drm），crosvm/rutabaga 又用了几个。**接手时先查上游头文件和 rutabaga 的当前值**，选一个
  明显不冲突的私有编号，在 `core/host_gpu.h` 里写清楚来源。（本文写作时没有核实 rutabaga 的具体编号。）
- `HostGpu` 原语表本身够用：`context_create` 多一个 capset 参数即可。

### 4.3 协议

一个 EXECBUFFER 是一串命令：`uint32 opcode | uint32 字节数 | 参数…`，4 字节对齐，小端（guest 和 wasm 都是）。

性能靠这几条规则：

1. **大部分调用不往返。** 返回 `void` 的调用（`glUniform*`、`glDraw*`、`glBind*`、`glTexParameter*`…）只写进
   guest 的命令缓冲。命令缓冲在下面这些时候整批交出去：满了、遇到要返回值的调用、`glFlush`、`eglSwapBuffers`、
   `eglMakeCurrent`。
2. **对象名 guest 自己分配。** `glGen*`、`glCreateShader`、`glCreateProgram`、`glFenceSync` 当场返回 guest
   选的号；宿主解码器维护"guest 号 → 宿主对象"的表（`gl.mjs` 的名字表已经是这个结构）。
3. **要返回值的调用往返一次。** `glGet*`、`glGetError`、`glReadPixels`、`glCheckFramebufferStatus`、
   `glGetShaderiv`/`InfoLog`、`glClientWaitSync`、读映射的 `glMapBufferRange`：回复写进上下文的回复 blob，guest
   等这批命令的 fence（`VIRTGPU_WAIT`），再从 blob 读。
4. **不变的值缓存在 guest。** 建上下文时一次取回：`GL_VERSION`/`RENDERER`/`EXTENSIONS`、各种 `MAX_*`、支持的
   格式。之后的 `glGetString`、这些 `glGetIntegerv` 不往返。
5. **guest 内存里的顶点数组。** GLES 3.0 的默认 VAO 允许 `glVertexAttribPointer` 指向客户内存：画之前 guest
   把用到的范围拷进流里（`glDrawElements` 先在 guest 扫一遍索引求范围）。
6. **大块数据。** 小于阈值的（比如 64 KiB）内联在流里；大的放进 blob，命令只带 blob 号和偏移，省一次拷贝。
   `glMapBufferRange` 在 guest 有影子内存：写映射在 unmap 时上传，读映射先往返取回。
7. **着色器源码原样传。** 宿主只做 WebGL 必需的改写：`#version 300 es`、去掉 WebGL 不认的扩展声明。按内容摘要
   缓存编译结果（`ARCHITECTURE.md` 的要求）。
8. **错误。** `glGetError` 是往返调用，返回宿主累积的错误；guest 自己能判出来的参数错误（负的 count 之类）
   当场记下，不发。

guest 报给程序的版本是 **OpenGL ES 3.0**，扩展只报宿主真有的（建上下文时问来）。GLES 3.1/3.2 的
compute、SSBO、几何着色器 WebGL2 没有，不能谎报。

### 4.4 生成器

Khronos 的 `gl.xml` 里有每个函数的签名和部分 `len` 属性。它没有放进仓库：`third_party/virglrenderer/UPSTREAM.txt`
记了来源 URL 和 sha256，生成时下载、校验（生成的结果提交，构建和检查不联网）。生成器（放在 `runtime/tools/` 或 `host/gles/`，Python，和 `gen_gl.py` 同一风格）从它生成：

- guest 的编码器：每个入口一个函数，按规则 1/3 分成"写进缓冲"和"往返"；
- 宿主的解码器：opcode 的分发表，每个 opcode 解出参数调宿主的 GL 原语；
- opcode 表：两边共用的一个头文件，加一个协议版本号。

`gl.xml` 说不清的东西写在一份手写的注解里（相当于 gfxstream 的 `.attrib`）：像素数据的大小（由格式、类型、
宽高和 `GL_UNPACK_*` 状态算）、`glGet*` 每个 `pname` 返回几个值、哪些调用必须往返、哪些参数是 guest 的名字
要映射。只生成 GLES 3.0 的入口加 WebGL2 有的扩展。

> 2026-12-14：这一节还没做成，现状、量过的数字和细化后的设计见第 8 节。

### 4.5 guest 驱动

- **目录**：`runtime/guest/gles/`（新的一层：给 guest 架构编译的代码）。`tools/layout_rules.txt` 加一条：它
  只能包含自己和生成的协议头，不能包含 `core/`、`host/`。`sources.txt` 加 target（x86-64 和 aarch64 各一个
  `.so`）。
- **不依赖 libc**：只用裸系统调用（`open`、`ioctl`、`mmap`、`munmap`、`close`），自带一个简单的分配器。这样
  同一个 `.so` 在 musl 和 glibc 的发行版上都能用。要核实的一点：每线程的"当前上下文"要 TLS，`__thread`
  靠动态链接器的 `__tls_get_addr`（glibc 在 `ld-linux` 里，musl 在 `libc.so` 里），不 `DT_NEEDED` libc 时能否
  解析，接手时先写个最小 `.so` 在两种 guest 上验证；不行就退回"按 libc 各编一份"。
- **EGL**：第一步只做 EGL 1.5 的 `EGL_MESA_platform_surfaceless` + pbuffer + `EGL_KHR_no_config_context`
  （够跑 `gl_triangle`）；第二步做 `EGL_KHR_platform_wayland`（见 4.6）。`eglGetProcAddress` 返回本库的入口。
- **装进 guest**：Alpine 没有 libglvnd，放 `/usr/lib/libEGL.so.1`、`/usr/lib/libGLESv2.so.2`（检查和
  `build_web.sh` 构建时放进 rootfs，不提交可执行文件）。用 libglvnd 的发行版（Debian、Ubuntu、Fedora）放
  `libEGL_vmia.so.0` 和 `/usr/share/glvnd/egl_vendor.d/` 下的 JSON，不覆盖发行版的文件。以后做成一个包，像
  虚拟机的 guest additions。

### 4.6 窗口（第二步）

- guest 用 Alpine 的 `libwayland-egl`（`wl_egl_window` 的 ABI，`wayland-egl-backend.h` 第 3 版结构）。
- 窗口表面在宿主是一个 GPU 资源（帧缓冲）。`eglSwapBuffers`：把它作为 virtio-gpu 资源经 PRIME 导出成
  dmabuf，用 `zwp_linux_dmabuf_v1` 交给 `display/wayland.c`（合成器要先实现这个协议：`41-gpu.md` 第 6 节的
  未做项）。
- 浏览器里这个资源本来就在 GPU 上：桌面渲染器直接画它（`OffscreenCanvas.transferToImageBitmap` 或同一 WebGL
  上下文里的纹理），不经 CPU 回读。

### 4.7 宿主侧

- `host/gles/`：解码器、guest 名字表、回复 blob 的写入；只调用一张 GL 函数表，不知道宿主是谁。
- wasm：GL 函数表就是 `host/wasm/gl.c` 的导入，落到 `gl.mjs`。`gl.mjs` 的虚拟上下文、名字表、扩展映射原样
  复用；它现在给 virglrenderer 报 "OpenGL ES 3.0"，转发路线也一样。
- 一批命令在一次 `submit` 里解完，JS 调用是同步的，`retired()` 立刻等于最新 fence。
- 原生宿主以后接 ANGLE（macOS：Metal；Windows：D3D11）或宿主 EGL，同一个解码器。

### 4.8 virgl 那条路的去留

已经 vendored 的 virglrenderer 先留着：原生宿主上，用发行版 Mesa、需要桌面 GL 4.x 的 guest 还用得上它。浏览器
默认走转发。`vmia.wasm` 的体积（virglrenderer 加了约 1 MB）以后可以按 capset 拆成可选的部分；在转发出图之前
不动它。

## 5. 不做什么、什么没核实

- 不做桌面 OpenGL（GLX、`libGL.so.1` 的兼容配置）。
- 不在 guest 驱动里模拟 WebGL2 没有的 GLES 3.1+ 能力。
- 多进程宿主（Linux、macOS、Windows 的 worker）上设备归谁：`41-gpu.md` 第 6 节的未做项，转发路线同样要解决。
- 本文所有浏览器结论只在本容器的无头 Chromium（SwiftShader）上看过；Safari、Firefox、真机 GPU 没试。
- capset 编号、无 libc 的 TLS：见 4.2、4.5，接手时先核实。

## 6. 路线（按顺序，每步都有检查）

| 步 | 内容 | 验收 |
| --- | --- | --- |
| 0 | 本文定稿；`41-gpu.md` 的状态改过来 | 本次提交 |
| 1 | 生成器和协议头：从 `gl.xml` + 注解生成 opcode 表、编码器、解码器，只覆盖 `gl_triangle` 用到的约 40 个入口，结构上能扩到全部 GLES 3.0 | 生成结果可重现（`UPSTREAM.txt` 式的命令写进文档）；`-Wall -Wextra -Werror` |
| 2 | `host/gles/` 解码器 + 一个 core 单元测试：用记录调用的假 GL 表喂命令流，对比调用序列、名字映射、回复 blob | `tests/core/run.sh`（ASan 下也过） |
| 3 | core 设备：`CONTEXT_INIT`、`RESOURCE_CREATE_BLOB`、新 capset；`HostGpu.context_create` 带 capset | `tests/core/test_virtgpu.c` 加用例；virgl 的已有用例不变 |
| 4 | guest 驱动：`runtime/guest/gles/`，EGL surfaceless + GLES 3.0 的那 40 个入口；先验证无 libc 的 TLS | 两种 guest（musl 的 Alpine、glibc 的）都能 `dlopen` 并解析出入口 |
| 5 | wasm 接线：`--gpu` 时 `host/gles` 接 `gl.mjs`；`tests/web/run.sh` 把 guest 驱动和 `gl_triangle` 放进 rootfs | **检查 H 新用例**：Chromium 里 `gl_triangle` 的 7 个像素等于第 2 节的标准答案，渲染器字符串里有 `vmia`、WebGL；不需要 Mesa、不联网 |
| 6 | 补全 GLES 3.0 的入口和第 4.3 节的全部规则（顶点数组、映射、大块数据、着色器缓存）；用 Khronos 的 GLES 3.0 一致性测试的一个子集，或 `es2gears`/`glmark2-es2` 这类程序 | 选定的子集在检查里跑；性能按帧时间和往返次数记进本文 |
| 7 | 合成器实现 `zwp_linux_dmabuf_v1`；EGL 的 Wayland 平台；窗口表面上屏不回读 | 检查 H 的桌面用例加一个 GLES 窗口（`weston-simple-egl`），截图取色 |
| 8 | 原生宿主的 GL 原语（ANGLE/EGL）和设备归属 | 各自的检查字母；macOS、Windows 写明"只编译" |

## 7. 以后

- **WebGPU**：转发协议不变，换一个宿主后端：GLES → WebGPU 的翻译（ANGLE 的 WebGPU 后端正在上游开发，或者我们
  自己的 GLSL → WGSL）。这样 WebGL2 和 WebGPU 用同一个 guest 驱动。之前口头说过"WebGPU 走 Venus"，不对：
  Venus 是 Vulkan 序列化，WebGPU 吃不了，Venus 只对原生宿主有意义。
- **桌面 GL**：在 guest 驱动里加一层 GL → GLES 的翻译（gl4es 的思路），或者在原生宿主上用 virgl/Venus + Zink。
- **Vulkan**：Venus，原生宿主（Linux 的 Vulkan、macOS 的 MoltenVK）。

## 8. 生成器：评估（2026-12-14）

只读代码、量 `gl.xml` 得出的结论，**没有运行**：下面列的缺陷都是读代码推出来的，修之前要先写出能复现的用例。

### 8.1 现状

4.4 节写的生成器还没有做。`tools/gen_gles.py` 只是把一份手写的 opcode 列表（73 项）写成 `host/gles/gles_proto.h`。
现在加一个 GL 入口，要手工改七个地方，彼此没有任何东西保证一致：

| # | 位置 | 内容 |
| --- | --- | --- |
| 1 | `tools/gen_gles.py` 的 `OPCODES` | opcode 编号，载荷布局只写在注释里 |
| 2 | `guest/gles/gles2.c` 的 `glXxx` | guest 编码：偏移和长度都是手写的数字 |
| 3 | `guest/gles/gles2.c` 的 `vmia_gles_lookup_proc` | `eglGetProcAddress` 查的表 |
| 4 | `host/gles/host_gles.c` 的 `exec_one` | 解码器，71 个 `case` |
| 5 | `host/gles/host_gles.h` 的 `HostGlesApi` | 宿主原语表，74 个手写字段，签名是改写过的 |
| 6 | `host/gles/gles_loader.c` 的 `cb_*` | 原生宿主（CGL、EGL、WGL）把第 5 项转接到真 GL |
| 7 | `host/wasm/gl.c` 的 `gles_*` | wasm 宿主把第 5 项转接到 `gl.mjs` |

guest 导出了 69 个 GL 入口；GLES 3.0 一共 246 个命令（8.2 节）。

### 8.2 `gl.xml` 能给多少

用的是 `third_party/virglrenderer/UPSTREAM.txt` 记下的那份 `gl.xml`（sha256 `b9ca2cfa…`，下载后核对一致）。
统计范围是 `<feature api="gles2">` 里版本号不超过 3.0 的全部 `<require>`：

| 项 | 数量 | 生成时怎么处理 |
| --- | --- | --- |
| GLES 2.0 + 3.0 命令 | 246 | |
| 没有指针参数的命令 | 126 | 全部机械生成 |
| 指针参数 | 142 | 输入指针（带 `const`）和输出指针（51 个命令有输出指针）分开处理 |
| `len` 是常数（`1`、`4`…） | 31 | 机械生成 |
| `len` 是参数或参数表达式（`n`、`count*4`…） | 64 | 机械生成 |
| `len` 是 `COMPSIZE(...)` | 42（41 个命令） | 由注解里的共享函数算，见 8.5 |
| 指针没有 `len` | 5 | `glGetAttribLocation`、`glGetUniformLocation` 的 `name`（以 NUL 结尾的字符串）；`glVertexAttribPointer`、`glVertexAttribIPointer` 的 `pointer`（偏移或客户指针）。都写进注解 |
| 带 `class=` 的参数（对象种类） | 90 | 解码时按种类查名字表；11 种：buffer、framebuffer、program、query、renderbuffer、sampler、shader、sync、texture、transform feedback、vertex array |
| 有返回值的命令 | 26 | 往返（规则 3），能缓存的按规则 4 缓存 |

结论：大约 220 个命令可以只靠 `gl.xml` 加少量共享规则生成；整个函数要手写的大约 15 个（8.5 节）。

### 8.3 为什么用 `gl.xml`，不用 libclang

Lorelei（`rover2024/lorelei`）的 TLC 用 Clang LibTooling 读库的头文件，生成 guest 和宿主两侧的 thunk。对一个没有
机器可读注册表的任意库，这是对的做法。但用在 GL 上，头文件里只有 C 类型；`gl.xml` 在类型之外还有 `len`（缓冲多长）、
`class`（参数是哪种对象的名字）和 `group`（枚举分组），这些恰好是序列化需要的信息。libclang 是一个新依赖（AGENTS.md
要求先写设计说明），却给不出比 `gl.xml` 更多的信息。所以继续走 `gen_gl.py` 那条路：Python 标准库的 XML 解析，
`gl.xml` 按 sha256 固定，生成的结果提交进仓库，构建和检查都不联网。

从 Lorelei 借鉴的是结构，不是工具：

- **分 pass 生成，每层有固定的插入槽位。** 一个命令先由"类型"pass 铺好骨架，再由名字映射、长度、往返几个 pass 往
  固定位置添代码；手写的覆盖只替换某一个 pass 的产物，不用把整个函数抄一遍。
- **形状处理不了就明说。** Lorelei 的 `CallbackSubstituter` 把处理不了的参数形状标成 `Unsupported`。我们的生成器
  遇到没有 `len`、也没有注解的指针，**直接失败**，不能猜一个长度往下生成。

gfxstream 的 emugen 和 ANGLE 的捕获/回放生成器思路相同，但都和各自项目的运行时绑在一起，只作参考，不引入。

### 8.4 生成什么

一份输入（`gl.xml` + 注解）生成 8.1 表里除 EGL 以外的全部七处：

1. **协议头。** opcode 编号不能随 `gl.xml` 的排序变化：编号记在一个只许追加的文件里（`host/gles/gles_opcodes.txt`，
   一行是"名字 编号"）。生成器发现新命令就分配下一个编号；发现文件里的命令被删了，就报错。另外按全部签名和注解算一个
   协议摘要，建上下文时由 guest 交给宿主；两边不一致时上下文直接作废（等于 `lost`），不会去解码一段布局不同的命令流。
2. **guest 编码器。** 每个命令一个函数。参数分下面几类：
   - 标量：照写；返回 `void` 的命令只写进命令缓冲，不往返（规则 1）。
   - 输入指针：按 `len` 算长度后内联；超过阈值的放进 blob（规则 6）。
   - 输出指针、有返回值：往返一次，结果从回复 blob 里读。期望的长度由 guest 自己算，不看宿主回了多少。
   - 带 `class` 的参数：编码时照写 guest 的号。`glGen*`、`glCreate*` 由 `class` 加参数方向认出来，号由 guest 分配（规则 2）。
3. **`eglGetProcAddress` 的表**：和编码器出自同一份列表，不会再漏项。
4. **解码器**：每个 opcode 一个 `case`。凡是带长度的参数，解码器都用**同一个**长度函数重新算一遍，和命令流里带的长度
   比较，不一致就返回 `-EINVAL`。guest 给的长度只用来做这个比较，宿主从不按它来读写内存。8.6 节列的越界都属于
   "按 guest 给的长度读写"这一类。
5. **宿主分发表**：一张按 GL 原名、原签名排列的函数指针表（`GlesDispatch`），取代 `HostGlesApi` 里手写的 74 个字段。
   原生宿主用一个循环按名字 `get_proc` 填满它，`gles_loader.c` 的 `cb_*` 转接就不需要了。wasm 宿主的 GL 导入本来就由
   `gen_gl.py` 生成，`gl.mjs` 也已经按 GL 原名提供函数，所以 `host/wasm/gl.c` 的 `gles_*` 转接也一并删掉。
   名字映射放在解码器里做（按 `class`），不放进分发表。`context_create`、`make_current`、`export_renderbuffer`、
   `async_pending` 这些不是 GL 命令的原语，留在一个小的、手写的后端结构里。
6. **编解码测试**：生成器同时生成一个往返测试：每个命令用一组确定的参数编码，送进记录调用的假分发表，再逐个比对
   参数和名字映射。它放进 `tests/core/test_host_gles.c`，在 ASan 下跑（`check-quick`）。

### 8.5 手写的部分

注解文件（`host/gles/gles_annotations.py`，生成器读它）里写下面这些：

- **pname 表**：`glGet*`、`glGetTexParameter*`、`glGetProgramiv`、`glGetActiveUniformsiv`……每个 pname 返回几个值，
  取自 GLES 3.0 规范的状态表。同一张表生成 guest 的期望长度，也生成宿主的校验。
- **像素数据的大小**：由 format、type、宽、高、深，再加 `GL_UNPACK_*`、`GL_PACK_*` 状态算出来（guest 跟踪
  `glPixelStorei`）。这个函数是一份 C 代码，guest 和宿主编译同一份。
- **"偏移还是指针"的参数**：`glVertexAttribPointer`、`glVertexAttribIPointer`、`glDrawElements*`、
  `glTex*Image*`、`glReadPixels`。guest 跟踪当前绑定（`ARRAY_BUFFER`、`ELEMENT_ARRAY_BUFFER`、`PIXEL_*_BUFFER`）：
  绑了缓冲时参数是偏移，照写；没绑时参数是客户内存，按规则 5 把用到的范围内联。不管哪种情况，guest 的指针值都不会
  被宿主当成指针用。
- **整个函数手写**：`glShaderSource`（把字符串数组拼起来）、`glGetUniformIndices` 和 `glTransformFeedbackVaryings`
  （字符串数组）、`glMapBufferRange`/`glFlushMappedBufferRange`/`glUnmapBuffer`（guest 的影子内存）、
  `glFenceSync`/`glClientWaitSync`/`glWaitSync`/`glDeleteSync`/`glIsSync`/`glGetSynciv`（`GLsync` 换成 guest 号）、
  `glGetString`/`glGetStringi`（规则 4 的缓存）、`glGetError`（合并 guest 侧判出的错误，规则 8），大约 15 个。
- **EGL**（`guest/gles/egl.c`）不生成。

### 8.6 读代码发现的缺陷（都还没跑过）

每一条都属于两类之一：同一件事在几处手写、彼此对不上；或者宿主信任了 guest 给的长度或指针。生成器和 8.4 第 4 条的
校验能整类消除它们。登记在 `90-known-defects.md` 的"GLES 转发"一节。

### 8.7 步骤（替换，不并存）

| 步 | 内容 | 验收 |
| --- | --- | --- |
| G1 | 生成器骨架、`gles_opcodes.txt`、协议摘要；对现有 69 个入口生成编码器、解码器、`eglGetProcAddress` 表，**删掉**手写的那几份 | 现有 `test_host_gles.c` 通过；生成的往返测试通过；重新生成的结果和提交的一致（check A） |
| G2 | 共享的长度函数和 pname 表；8.6 的缺陷每条先写一个失败的用例（core 单元测试，加一个和原生 Mesa 结果对比的 guest 程序），再修 | 新用例在 ASan 下通过 |
| G3 | `GlesDispatch` 取代 `HostGlesApi`、`gles_loader.c` 的 `cb_*` 和 `host/wasm/gl.c` 的 `gles_*` | 检查 H 的 `gl_triangle` 像素不变；macOS、Windows 写明"只编译" |
| G4 | 扩到 GLES 3.0 全部 246 个命令，加 8.5 的手写部分 | 第 6 节第 6 步选定的一致性测试子集 |

规模估计（还没写，只是估算）：生成器 1000 行上下的 Python，注解 300–500 行，手写的 C 600 行上下；删掉的手写代码
大约 2000 行（`gles2.c` 的编码部分、`exec_one`、`gles_loader.c` 的转接、`host/wasm/gl.c` 的转接）。

### 8.8 没核实的

- 8.2 的数字是用 `gl.xml` 的 `feature`/`require` 算的。GLES 没有 `remove`，所以没有减去任何命令；没有和 Khronos
  的 GLES 3.0 头文件逐个对过。
- 8.6 的越界是读代码推出来的：原生宿主上没有跑过，wasm 上 WebGL 会先报参数错误，可能根本到不了越界那一步。
- 协议摘要放在哪个命令里交换（`SET_REPLY_BLOB` 还是 `VIRTGPU_CONTEXT_INIT` 的参数），G1 时决定。
