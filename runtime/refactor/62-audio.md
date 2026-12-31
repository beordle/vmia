# 62. 声音：一块声卡，一套宿主抽象

状态：播放已实现（ALSA 与 OSS 两个设备节点，五种宿主后端）。验证到什么程度见第 7 节。

目标：没有改过的 Linux 程序和经 Wine 跑的 Windows 程序（[57-windows.md](57-windows.md)）能发声，浏览器页面里也
一样；**声音相对画面的位置不变**，掉一小段声音可以接受，错位不可以。

## 1. 分层

```
guest：  Wine winealsa / alsa-lib / PulseAudio            老程序
           /dev/snd/controlC0、pcmC0D0p                    /dev/dsp
core/audio：card.c   pcm.c + pcm_params.c                 dsp.c
              时钟（playhead.h）、欠载、阻塞、poll、快照：只写一遍
              audio.c：实例的声音（KernelAudio）
core/host_audio.h：HostAudio —— open / write / drop / drain / close，lead_ms
host：   linux/audio_alsa  darwin/audio_aq  win32/audio_winmm  wasm/audio  posix/audio_file
                                                              └ embed/js/audio.mjs → embed/web/mixer.mjs
```

- **宿主只回答一件事：放这些样本。** 时间、缓冲区有多满、什么时候算欠载、谁该睡多久，都由 `core/audio` 按
  guest 的时钟算，所以同一个程序在每个宿主上看到同一块声卡。宿主不回调 core，也不向 core 报告它放到了哪。
- 每次打开 `pcmC0D0p` 是一个独立的 substream，宿主把它们混在一起；没有程序会遇到"设备忙"，不需要 dmix。
- `--audio` 才有声卡；浏览器页面默认带（`?audio=off` 关）。没有时节点不存在，与没有声卡的 Linux 相同。
- `--debug audio-file=FILE`（POSIX 宿主）把播放写进文件，带时间；`tests/linux/audio_file.py` 读它。

## 2. 时钟

`Playhead` 是（开始时刻，采样率）：放到第几帧 = 过去的时间 × 采样率。`pcm.c` 从上次 prepare 起数帧：`written`
是程序写到哪，`played` 是时钟走到哪；ABI 的 `appl_ptr`、`hw_ptr` 是它们加上 `origin`、对 `boundary` 取模。
没有周期中断：poll 和阻塞的写用 `next_deadline_ns` 算出下一次该醒的时刻。

程序写的样本立刻交给宿主（缓冲区只是一个上限），所以宿主手里总有程序写到的全部。

## 3. 提前量（`HostAudio.lead_ms`）

原生宿主是 0。浏览器里 guest 会晚：解释执行、垃圾回收、标签页调度。所以宿主**固定**比 guest 的时钟晚
`lead_ms` 播放；网页是 **50 ms**（仓库所有者定的：200 太大）。

- 程序晚了不到 50 ms：听不出来，core 也不告诉它欠载。它看到的是一个更空的缓冲区，于是把提前量补满。
- 晚过 50 ms：真的断了，与 Linux 一样是 `XRUN`。
- `SNDRV_PCM_IOCTL_DELAY` 把提前量算进去，自己对口型的播放器因此仍然对得准。

提前量不能代替算力：guest 若跟不上实时，多大的缓冲也只是把断开推迟。

## 4. 网页

`host/wasm/audio.c` 把每次调用连同 `order`（全实例的次序，在 C 里的锁下数）和 `at`（时刻）交给
`embed/js/audio.mjs`，后者经 `MessagePort` 直达 AudioWorklet，不经过页面的主线程。`vmia-mt.wasm` 的每个 worker 有
自己的端口，次序因此要由 `order` 恢复。

`mixer.mjs` 是一个纯计算的混音器（`tests/web/mixer_unit.mjs` 在假时钟上跑它）：

- 流的第一个样本在它写下之后 `lead` 播放，此后跟着时钟走。声卡晶振与系统时钟的偏差用最多 0.5% 的变速补。
- 页面还没有得到用户手势、标签页被挂起时该放的，过后**跳过**，不攒着晚放。
- 流断过而程序在半秒内又写了：说明这台机器上 50 ms 不够，提前量加 50 ms，最多 200 ms。guest 不知道这次增长，
  声音比它以为的晚那么多。增长归混音器（这台机器），不归某条流：之后开的流都用它，快照重开的流也是（第 5 节）。

## 5. 快照与 fork

**快照前后，声音相对其他一切的偏移不变。** guest 的单调时钟跨快照是连续的（`core/task/clock.h`），程序用它
排画面，所以声卡的时钟也必须连续：

- 快照记下 `written`、`played`、`origin` 和开始时刻，恢复出来的设备**仍在播放**，程序看不到任何事件。早先的做法
  是恢复成欠载、让程序自己重来；那样在途的几十毫秒被抽掉，之后的声音整体提前，偏多少还取决于程序，所以弃用。
- 样本不随快照走。恢复后的第一次写（`align`）在宿主上新开一条流，按时钟给它位置：时钟还没走到的部分（在途的
  那几十毫秒）放静音，时钟已经走过的样本丢掉。
- 程序停住期间的迟到（最多 10 秒，`RESUME_SECONDS`）不算欠载；它追上时钟之后照旧。
- **拍了快照继续跑的那个实例走同一条路**：它也停住过。它的旧流把手里的放完，新流接在后面。
- prepare 之后、start 之前写下的样本恢复成静音，个数不变。
- 恢复到没有 `--audio` 的实例：对设备的每个调用是 `ENODEV`，与拔掉的声卡相同。
- `/dev/dsp` 开着时仍然拒绝快照（未做）。

mmap 的环是实例 tmpfs 里的一个无名文件（与 `/dev/fb0` 的像素相同，`core/fs/fbdev.c`），共享、fork、快照都按 tmpfs
的规则。样本在程序移动 `appl_ptr`（`SYNC_PTR`、`FORWARD`）时交给宿主。

fork：子进程不继承父进程的声音（宿主的连接、线程、锁是父进程的），它手里的描述符是 `ENODEV`。打开设备后 fork、
由子进程播放的程序因此没有声音；这是与 Linux 的已知差别。

## 6. 参数协商

`pcm_params.c` 实现 `HW_REFINE`/`HW_PARAMS` 的约束传播：S16LE，1–2 声道，8000–96000 Hz，缓冲最多 64 KiB，
`RW_INTERLEAVED` 与 `MMAP_INTERLEAVED`。其他格式由 alsa-lib 的 `plug` 转，它要求设备可以 mmap。被拒绝时不改
调用者的参数，与 Linux 相同（alsa-lib 会拿同一份再问一次）。

## 7. 验证

| 跑过 | 结果 |
| --- | --- |
| Linux，`tests/linux/sound.c`（检查 L） | 控制设备、协商、写、mmap、poll、欠载、信号、fork；录下的样本与程序写的逐字节相同 |
| Linux，快照（检查 L） | 源实例继续跑、恢复的实例接着跑，都一直在 RUNNING，位置与时钟相差不到 2 帧 |
| `tests/core/test_pcm.c`（检查 E） | 假宿主上：50 ms 提前量；快照后停 0、150、300 ms，每一帧的播放时刻与快照前算出的相差不到 2 ms |
| Linux，Wine 11.21，`tests/windows/sound/tone.c`（手动） | waveOut 与 DirectSound 都按时放完，音高正确 |
| Linux，Wine 11.21，一个 32 位游戏客户端（手动） | 77 秒连续有声，共断 2 次、合 10 ms |
| `vmia.wasm`、`vmia-mt.wasm`，Node，同一个 Wine 程序（手动） | 两条流各 1 秒，0 次断开，提前量没有增长 |
| `vmia.wasm`，Node，`sound.c` 与快照（检查 V） | 通过 |
| 页面，无头 Chromium，隔离与不隔离（检查 H） | 在扬声器前录：长度、音高正确，没有断开 |
| 页面里的 32 位 Windows 游戏（Wine，`vmia-mt.wasm`，无头 Chromium，手动） | 恢复后 30 到 160 秒：断过 3 次，在实例里另一个进程占满 CPU 的前后两秒里，其余时候缓冲不低于 14 ms。之前每隔十几秒断半秒，原因在 GPU（`41-gpu.md` 第 3.2 节） |

没有跑过：

- 真声卡上的 Linux 播放（`audio_alsa.c` 只编译，开发机没有声卡），以及原生 `snd-dummy` 上的 `sound.c`；
- macOS、iOS、Windows 上的播放：只编译；
- Firefox、Safari、手机；

没有做：ALSA 录音设备（`/dev/dsp` 仍可录）、status/control 页的 mmap（给 `ENXIO`，alsa-lib 改用 `SYNC_PTR`）、
混音器控件、暂停、MIDI 与 sequencer（`/dev/snd/seq`）、`/dev/dsp` 的快照、Linux AArch64 worker 的 `--audio`。
