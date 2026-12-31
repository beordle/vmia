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
| virglrenderer（现在是 1.3.0）原样 vendored 进 `vmia.wasm`（`third_party/virglrenderer/`），WASI 的移植层（`vmia/port.h`、`vmia/wasi/`），GL 入口是 wasm 导入（`host/wasm/gl.c`，263 个） | 做了：Chromium 里 virglrenderer 在 WebGL2 上初始化成功，guest 能看到 `/dev/dri/renderD128` | `fb61bef` |
| `embed/web/gl.mjs`：WebGL2 上的 GL 入口，含虚拟上下文（一个 WebGL2 上下文，切换时保存/恢复状态）、名字表、扩展名映射、`glMapBufferRange` 的影子内存 | 做了，**转发路线直接复用** | `fb61bef` |
| wasm 进程的地址空间按需长大（`MmHost.grow`，`host/wasm/memory.h` 的 "Growing"） | 做了：以前每个进程固定 128 MiB，放不下 154 MB 的 libLLVM 就 ENOMEM | `12293c8` |
| guest 的 GLES 程序经 virgl 在浏览器里出图 | 当时**没做成**，原因见第 3 节。后来做成了（`41-gpu.md` 第 6 节）：`gl_triangle` 经 Alpine 的 Mesa 26.3.2 在页面里 7 个像素都对，连装载共 3.7 秒（解释器执行，在本容器的 Chromium 里） | |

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
- 一批命令在一次 `submit` 里解完，读回的结果已经在回复 blob 里，所以它自己的 fence 立刻完成；后面还有 virglrenderer
  时，`retired()` 不越过它没画完的 fence（`core/host_gpu.h` 的 `HostGpuFences`，[41-gpu.md](41-gpu.md) 第 3.2 节）。
- 原生宿主以后接 ANGLE（macOS：Metal；Windows：D3D11）或宿主 EGL，同一个解码器。

### 4.8 virgl 那条路的去留

两条路都留着：需要桌面 GL 的 guest（Wine 的 Direct3D）在浏览器里走 virgl 和发行版的 Mesa，GLES 程序走转发。选哪条
由 guest 装载的 `libEGL`/`libGL` 决定，设备是同一个。`vmia.wasm` 的体积（virglrenderer 加了约 1 MB）以后可以按 capset 拆成可选的部分；在转发出图之前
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
- **桌面 GL**：在 guest 驱动里加一层 GL → GLES 的翻译（gl4es 的思路），或者在原生宿主上用 virgl/Venus + Zink。第 8 节是 Wine 的 Direct3D 实际要多大一个子集。
- **Vulkan**：Venus，原生宿主（Linux 的 Vulkan、macOS 的 MoltenVK）。

## 8. Wine 的 Direct3D 用到多少桌面 GL（只有测量，没有实现）

冒险岛客户端（Direct3D 8，经 Wine 的 wined3d），从启动到第一张地图，用 Wine 自带的 `WINEDEBUG=+opengl` 逐调用记录，着色器用
Mesa 的 `MESA_SHADER_CAPTURE_PATH`。**在原生 Linux 上、Mesa 的 llvmpipe 上录的**：wined3d 按驱动报告的能力选路径，网页里的 virgl
报告的能力不同，那里的调用没有核对过。

- 整段用到 107 个 GL 函数，`guest/gles` 已有 90 个。缺的 17 个里，每帧要用的只有 `glScissorArrayv`；其余只在启动时出现，多半是探测能力。
- 地图里每帧 2502 次调用、375 次绘制（300 帧的平均）：`glBindBuffer` 750，`glFlushMappedBufferRange` 375，`glDrawArrays` 375，
  `glBindTexture`、`glActiveTexture`、`glBindSampler` 各约 321，其余合计约 40。`glActiveTexture` 和 `glBindSampler` 几乎每次都设成
  原来的值；`glBindBuffer` 在顶点缓冲和 0 之间来回。驱动记着状态的话，要送到宿主的约为 1100 条。
- 一共链接 3 个着色器程序，画面用的是固定管线生成的 `#version 440`。改成 `#version 300 es` 要做的是：换版本行、加精度、把
  `layout(binding = N)` 换成设 uniform。
- WebGL2 没有、要在驱动里做的：一直映射着的 64 MiB 顶点缓冲（影子内存，写到哪里由 `glFlushMappedBufferRange` 说明）；
  BGRA 的顶点颜色（在顶点着色器里换通道）；`GL_BGRA` 配 `4_4_4_4_REV` 和 `8_8_8_8_REV` 的纹理上传（681 张纹理里 468 张是
  RGBA4）；`glGetTexImage`（经 FBO 读回）。

**它省不掉的。** 每次 GL 调用先经过 32 位的 `opengl32.dll`，再换到 64 位的 Unix 一侧，这些都在驱动之前，换驱动不减少次数。
