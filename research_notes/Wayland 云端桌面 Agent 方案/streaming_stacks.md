# Streaming stacks for a cloud headless Wayland desktop (desktop browser + phone), for an AI agent product

Research date: 2026-12-05. About 17 tool calls. Where a source carries no date, that is noted. Claims in "Inferences" come from background knowledge or reasoning and are NOT verified by a source fetched in this session. Treat them as hypotheses to check.

## Q1. Wayland support per stack: native, through a headless compositor, or X11/Xvfb only? Which compositor?

### Takeaway
As of late 2026 there are three groups. (a) Selkies is the only open-source browser-first stack that ships its own headless Wayland compositor (pixelflux, Rust/Smithay) in a container. (b) The desktop-environment-native RDP servers depend on a full desktop session: gnome-remote-desktop with headless Mutter and GDM remote login is the most mature, and KDE KRdp/KWin is still catching up. (c) Neko, KasmVNC, noVNC/xrdp and similar are still X11-based. Commercial Amazon DCV added Wayland hosts only in DCV 2026.0 (Oct 2026).

### Cited Findings
**Selkies (selkies-project, LinuxServer.io)**
- The current Selkies is "a single Rust program" that serves the client and stream, hosts the compositor, and manages windows, audio and print queue. The display server is either "a Smithay-based Wayland compositor or XLibre Xvfb", and everything runs in one OCI container under s6. — [LinuxServer Selkies docs](https://docs.linuxserver.io/selkies/)
- pixelflux is a Rust library and a headless Wayland compositor built on Smithay that runs in-process: "pixelflux does not capture a Wayland compositor, it is the compositor." It synthesizes the output, seat and clipboard, runs Xwayland for X11 apps, and hands window policy to the Selkies window manager. KWin, labwc (under XFCE/LXQt) and Sway can run nested as clients. — [LinuxServer pixelflux docs](https://docs.linuxserver.io/selkies/components/pixelflux/)
- Wayland mode is switched on with `PIXELFLUX_WAYLAND=true`, reported as the default on current images (not double-checked on the page itself). — [LinuxServer Selkies Desktop docs](https://docs.linuxserver.io/selkies/components/selkies-desktop/) (via search summary)
- The README says it supports "Linux X11 and Wayland". The license is MPL-2.0. The image is `ghcr.io/selkies-project/selkies/desktop` with tags such as `latest-ubuntu26.04` and `debiantrixie`. — [GitHub selkies-project/selkies](https://github.com/selkies-project/selkies)
- Note: this is a rewrite. The older Python/GStreamer "selkies-gstreamer" (WebRTC-first, X11 via Xvfb/Xorg) is what most pre-2025 articles describe. Do not mix the two up.

**Sunshine + Moonlight**
- Sunshine captures an existing compositor; it is not a compositor itself. Release notes: headless monitor support on Wayland (v2025.628.4510, Jun 28 2025); XDG Portal, PipeWire and KWin direct screencast capture plus Vulkan encoding (v2026.516, May 16 2026); wlroots multi-plane DMA-BUF fixes, KWin variable-rate fixes and NVENC without CUDA (v2026.914, Sep 15 2026, current "Latest", with a high-severity Linux security fix); portal capture fallback (pre-release v2026.1202, Dec 2 2026). — [Sunshine releases](https://github.com/LizardByte/Sunshine/releases)
- Linux capture paths are therefore KMS, wlroots screencopy/DMA-BUF, KWin and XDG portal/PipeWire. In the cloud you still need a headless compositor such as Sway/wlroots, KWin or Mutter to capture from. — [Sunshine releases](https://github.com/LizardByte/Sunshine/releases)

**GNOME: Mutter + gnome-remote-desktop (g-r-d)**
- g-r-d offers single-user headless, headless remote login (through GDM) and remote assistance modes. It has an RDP backend (FreeRDP) and a VNC backend (LibVNCServer). Pixels go through PipeWire and input through libei. — [GitHub GNOME/gnome-remote-desktop mirror](https://github.com/GNOME/gnome-remote-desktop)
- Each headless login or user session gets a new Mutter instance and a handover daemon. A system daemon redirects the RDP client with a `ServerRedirection` PDU, first to the GDM login session and then to the user session. First shipped in GNOME 46. Persistent sessions (disconnect and reconnect without logout) arrived in GNOME 47. A session already open on a physical display cannot be taken over remotely. — [SUSE: Headless remote sessions in GNOME, Part 3 (Mar 13 2025)](https://www.suse.com/c/headless-remote-sessions-in-gnome-part-3)
- RHEL 10 and SLES 16.1 document both a single-user headless mode and GDM-integrated multi-user RDP login. Setup uses `grdctl --system rdp` plus a TLS cert. — [RHEL 10 docs](https://docs.redhat.com/en/documentation/red_hat_enterprise_linux/10/html/administering_rhel_by_using_the_gnome_desktop_environment/remotely-accessing-the-desktop); [SLES 16.1 docs](https://documentation.suse.com/sles/16.1/html/SLES-gnome-remote-desktop/index.html)

**KDE: KRdp / KWin**
- KRdp has an "exclusive mode" in which KDE creates a virtual display sized for the remote client, and resizing the client window resizes the virtual desktop. Community users describe KRdp as user-level "session shadowing" (a PipeWire screen-scraper), not a system-level headless login. KDE devs are looking at multi-user headless "post Plasma 6.8", and the Plasma Login Manager is being built partly to start headless Wayland sessions for RDP. — [search summary of discuss.kde.org threads, bugs.kde.org #481912, Phoronix "Plasma 6.8 Better Remote Desktop"](https://discuss.kde.org/t/inquiry-regarding-true-headless-multi-monitor-rdp-remote-sessions-on-plasma-wayland/45327); [Bug 481912](https://bugs.kde.org/show_bug.cgi?id=481912); [Phoronix](https://www.phoronix.com/news/Plasma-68-Better-Remote-Desktop) (Phoronix returned 403, so only the search snippet was seen)
- Plasma 6.8 drops the X11 session. KDE plans to drop Xorg entirely in early 2027. — same search results (community guides; secondary)

**Weston (reference compositor)**
- Backends: drm, wayland, x11, **rdp** ("runs as an RDP server with no local input or output"), **headless**, **pipewire**. **VNC** can be loaded as a secondary backend (for example `-B drm,vnc`). Multi-backend mode is supported, and only PipeWire and VNC can be secondary. Renderers are gl, vulkan and pixman. — [Weston docs: Running Weston](https://wayland.pages.freedesktop.org/weston/toc/running-weston.html)
- Weston 15.0 alpha is out. — [search result referencing Phoronix](https://phoronix.com/news/TigerVNC-1.16) (date and details not confirmed)

**wayvnc**
- A VNC server for wlroots-based compositors (Sway, labwc and others). v0.8 added auto-resize of headless outputs on client request and ext-transient-seat-v1. H.264 encoding has existed since v0.5 (2022). 0.9.x shipped in early 2025, and 0.10 is out (date not found). — [Phoronix WayVNC 0.8](https://Phoronix.com/news/WayVNC-0.8-Released); [wayland-devel announce v0.5.0](https://lists.freedesktop.org/archives/wayland-devel/2022-July/042271.html); [Debian tracker](https://tracker.debian.org/pkg/wayvnc)

**TigerVNC**: 1.16 added `w0vncserver` for sharing an existing local Wayland session. — [Phoronix TigerVNC 1.16](https://phoronix.com/news/TigerVNC-1.16)

**Neko (m1k1o/neko)**: Streams a desktop inside Docker over WebRTC. Apache-2.0. Recent releases (v3.1.5 Aug, v3.1.6 Sep 30, v3.2.0 Oct 15; year not shown on the page, presumably 2026) mention Xorg/XTest input and no Wayland at all. — [neko README](https://github.com/m1k1o/neko); [neko releases](https://github.com/m1k1o/neko/releases)

**KasmVNC / Kasm Workspaces**: No source mentions Wayland support. KasmVNC releases mention DRI3 GPU acceleration and IME fixes. The latest seen is KasmVNC 1.5.0 (systemd multi-instance; "29 Jul", year unclear). KasmVNC deliberately breaks from the RFB spec. — [KasmVNC releases](https://github.com/KasmTech/KasmVNC/releases); [KasmVNC docs](https://kasm.com/kasmvnc/docs/latest/index.html)

**Amazon DCV (formerly NICE DCV)**: DCV 2026.0, announced Oct 13 2026, adds Wayland display-server support on Linux hosts (RHEL 10, Rocky 10, CentOS 10, Ubuntu 26.04) and new macOS, Windows and Linux clients. Earlier, DCV 2024.0 (around Jun 2025) added Wayland support only to the Linux *client*. — [AWS announcement](https://www.amazonaws.cn/en/new/2026/amazon-dcv-releases-version-2026-with-wayland-support-and-new-clients/); [DCV release notes](https://docs.aws.amazon.com/dcv/latest/userguide/doc-history-release-notes.html)

**RealVNC Connect**: does not support Wayland on Linux. — [RealVNC help](https://help.realvnc.com/hc/en-us/articles/4417193011857)

### Inferences
- For a containerized multi-tenant agent product, the only option that is Wayland-native, browser-first and container-first is Selkies (pixelflux). Everything else either needs a full DE session with systemd/logind/GDM (GNOME g-r-d, KRdp) or sits on X11 (Neko, KasmVNC, xrdp/xorgxrdp, noVNC on top of an X VNC server).
- Lightweight DIY option: Sway/labwc (wlroots) headless backend (`WLR_BACKENDS=headless`) + wayvnc + noVNC, or + Sunshine. It works but is assembled from parts. Unverified in this session.
- noVNC is only an HTML5 VNC client. Its Wayland support is whatever the VNC server behind it provides (wayvnc, Weston VNC, g-r-d VNC). xrdp is X11 (xorgxrdp). Neither was researched further here.
- waypipe is per-application Wayland forwarding over SSH (a "network-transparent Wayland proxy"). It is not a desktop streaming solution and has no browser or mobile client, so it is not a candidate for user-facing streaming. Not researched here.
- Parsec: commercial, Windows/macOS hosts, and it has historically not supported Linux hosts. Not verified this session.

### Gaps
- Exact Selkies release numbers and dates were not retrieved (the GitHub releases section rendered empty).
- KRdp's current (Plasma 6.5–6.8) headless and virtual-output status comes from community and Phoronix snippets only. No official KDE doc was found.
- Weston 15 RDP/VNC backend details (codecs, GFX, TLS) were not found.
- Kasm Workspaces 2025–2026 release notes were not retrieved, so it is not confirmed whether Kasm added any Wayland path.
- Parsec and other commercial products (HP Anyware/Teradici, Citrix, Omnissa Horizon Linux) were not researched.

## Q2. GPU: NVIDIA vs AMD vs Intel in headless containers; dmabuf zero-copy into NVENC/VAAPI/QSV; NVIDIA-on-Wayland headless issues

### Takeaway
Selkies/pixelflux documents a true zero-copy path: the compositor renders into GBM/DMA-BUF and hands the buffers straight to NVENC (NVIDIA) or VA-API (Intel/AMD) when the render and encode GPU are the same. g-r-d (GNOME 50) and Sunshine (2026) have also moved to DMA-BUF zero-copy. NVIDIA still adds friction: GBM backend requirements and library-loading failures in g-r-d. No fresh 2026 source on NVIDIA headless EGL was found.

### Cited Findings
- pixelflux on Wayland: when the compositor renders on a GPU and the encoder sits on the same GPU, "DMA-BUF handles go straight to NVENC or VA-API", so pixels never touch system RAM. Otherwise it falls back to readback and logs the decision. On X11 it allocates a GBM DMA-BUF pool shared with Xvfb (glamor) over DRI3, does one GPU blit per frame, and the encoder imports in place. — [LinuxServer pixelflux docs](https://docs.linuxserver.io/selkies/components/pixelflux/)
- pixelflux vendors and codecs: NVIDIA uses NVENC through the driver's `libnvidia-encode` + `libcuda`, with no CUDA toolkit needed. Intel (i915/xe) and AMD (amdgpu) use VA-API. Jetson uses V4L2. Codecs: H.264 and H.265 on NVENC and VA-API; AV1 on NVENC needs Ada or newer; VP9 on VA-API. Software encoders are x264, x265, OpenH264, kvazaar, libvpx, SVT-AV1 and libjpeg-turbo. FFmpeg is not used. GPU selection walks `/sys/class/drm`. VA-API has no H.264 4:4:4 profile, so a 4:4:4 request falls back to x264. — [LinuxServer pixelflux docs](https://docs.linuxserver.io/selkies/components/pixelflux/)
- pixelflux 2.1.0 registers capture buffers with NVENC in place instead of copying them each frame. — [pixelflux 2.1.0 release](https://github.com/selkies-project/pixelflux/releases/tag/2.1.0) (via search summary)
- Sunshine 2026: DMA-BUF modifiers and multi-plane export for wlroots, HW YUV 4:4:4 and HDR on NVIDIA Linux via CUDA/CUDA-GL, NVENC without CUDA, VA-API rate-control options, Vulkan encoding, split-frame encode on GPUs with 2+ NVENC engines, and async NVENC (Jun 2025). — [Sunshine releases](https://github.com/LizardByte/Sunshine/releases)
- GNOME 46 screencast/remote-desktop hardware encoding: VA-API, with NVENC fallback and V4L2 for ARM. — [Phoronix GNOME 46](https://Phoronix.com/news/GNOME-46-Screencast-Pending)
- GNOME 50: g-r-d supports explicit DMA-BUF sync and enables zero-copy Vulkan and VA-API by default. — [Phoronix GNOME 50 RC](https://www.phoronix.com/news/GNOME-50-Release-Candidate) (search snippet)
- Field reports: a g-r-d 48.1 log shows VA-API rejected with "missing required AVC encoding entrypoint" (no H.264 HW encode on that device) and NVIDIA libraries failing to load. A GNOME Discourse thread is titled "Re-enabling NVIDIA DMA-buf in remote desktop", which suggests NVIDIA DMA-BUF was disabled at some point. A NixOS thread reports g-r-d not loading NVIDIA libraries. — [GNOME Discourse min requirements](https://discourse.gnome.org/t/minimum-requirements-for-hardware-accelerated-rdp-in-mutter-gnome-remote-desktop-daemon/19043); [Re-enabling NVIDIA DMA-buf](https://discourse.gnome.org/t/re-enabling-nvidia-dma-buf-in-remote-desktop/36637); [NixOS discourse](https://discourse.nixos.org/t/gnome-remote-desktop-not-loading-nvidia-linked-library-and-failing-to-connect/72102)
- NVIDIA's driver ships a GBM backend, which needs Mesa libgbm ≥ 21.2 and egl-wayland ≥ 1.1.8 (doc from driver 510, 2022). NVIDIA also provides EGLDevice as a headless rendering path, used by Mutter and KWin. EGLStreams is the legacy path. — [NVIDIA README ch.39 (510.39.01)](https://download.nvidia.com/XFree86/Linux-x86_64/510.39.01/README/gbm.html); [ArchWiki DRI page](https://wiki.archlinux.org/title/User:CodingKoopa/Direct_Rendering_Infrastructure)
- Neko: NVIDIA encoding moved to GStreamer `nvautogpuh264enc` for driver ≥ 590, and H.265 was added (v3.1.5). — [neko releases](https://github.com/m1k1o/neko/releases)
- KasmVNC: DRI3 GPU acceleration (X11). — [KasmVNC releases](https://github.com/KasmTech/KasmVNC/releases)

### Inferences
- Zero-copy needs the compositor's render GPU and the encoder GPU to be the same device. In K8s this means passing both `/dev/dri/renderD*` and the NVIDIA device/driver libs (NVIDIA container toolkit with the `video,graphics` capabilities) into the same pod.
- On NVIDIA, wlroots/Smithay compositors use the GBM path (driver ≥ 495). Older EGLStreams-only compositors (forks such as wlroots-eglstreams) are obsolete.
- Datacenter GPUs without display engines (for example A100/H100) have no NVENC on some SKUs (A100/H100 lack NVENC; L4/L40S/A10/T4 have it). Choose L4/L40S/A10-class GPUs for streaming. Background knowledge, not verified this session.
- NVIDIA consumer GPUs historically capped concurrent NVENC sessions (the limit was raised to 8 in 2024 drivers, as recalled). Datacenter cards have no cap. Not verified this session, but important for multi-session density.

### Gaps
- No 2026 primary source on NVIDIA headless Wayland in containers (driver 570–590 behavior, `nvidia-drm.modeset`, GBM in containers without KMS).
- No source confirmed QSV specifically. Intel encode in these stacks goes through VA-API (iHD), not the oneVPL/QSV API.
- No published per-stack GPU memory or encoder utilization numbers.

## Q3. Transport/protocol and clients (browser, iOS, Android); latency and bandwidth

### Takeaway
Browser-first options: Selkies (WebSocket + WebCodecs by default, WebRTC opt-in), Neko (WebRTC), KasmVNC/noVNC (WebSocket VNC). RDP-based servers (g-r-d, KRdp, Weston, xrdp) need native RDP clients (Microsoft Windows App on iOS/Android, FreeRDP/Remmina) or a gateway such as Guacamole. Moonlight has excellent native iOS/Android clients, but browser access needs a third-party moonlight-web or Sunshine's experimental WebRTC page. No independent latency measurements were found.

### Cited Findings
- Selkies: "Frames are delivered over a WebSocket connection and decoded in the browser with WebCodecs". WebRTC is opt-in for lossy or high-latency links (UDP with loss repair), and users can switch at runtime. Client features include touch and a virtual trackpad for mobile, IME input, clipboard sync, gamepad and multi-user session sharing. FullColor 4:4:4 H.264 "paint-over". The docs claim 1080p60 on budget mini PCs and ARM boards. No numeric latency figures. — [LinuxServer Selkies docs](https://docs.linuxserver.io/selkies/); [GitHub selkies](https://github.com/selkies-project/selkies)
- Sunshine/Moonlight: the official Moonlight clients include Android and iOS/Apple TV. — [moonlight-stream.org](https://moonlight-stream.org/)
- moonlight-web (third-party, linckosz) is a browser client that embeds moonlight-common-c and relays to the browser over WebRTC (DataChannels + RTP), with WSS fallback. It claims up to 4K HDR 240 FPS (a claim, not a benchmark). Sunshine's web UI has an experimental `/webrtc` page, and Sunshine runs either GameStream/RTSP or WebRTC, not both at once. — [moonlight-web](https://github.com/linckosz/moonlight-web); search summary of Sunshine docs (secondary; not opened directly)
- Sunshine docs: low latency with low variance and minimal packet loss matter more than bandwidth. Guidance is packet loss < 5% and jitter < 1 ms. — [Sunshine troubleshooting](https://docs.lizardbyte.dev/projects/sunshine/latest/md_docs_2troubleshooting.html)
- Neko: WebRTC streaming. Multi-participant control. v3.2.0 has a React 19 client with a touch overlay and binary WebRTC DataChannel input that falls back to WebSocket. H.265 added. — [neko](https://github.com/m1k1o/neko); [neko releases](https://github.com/m1k1o/neko/releases)
- g-r-d: RDP (FreeRDP) and VNC. — [GitHub GNOME/gnome-remote-desktop](https://github.com/GNOME/gnome-remote-desktop)
- KasmVNC: web-native, deliberately deviates from RFB. — [KasmVNC docs](https://kasm.com/kasmvnc/docs/latest/index.html)
- DCV 2026.0 ships new native clients. DCV also has a web browser client (long-standing). — [AWS announcement](https://www.amazonaws.cn/en/new/2026/amazon-dcv-releases-version-2026-with-wayland-support-and-new-clients/)

### Inferences
- For "desktop browser + phone browser" with no app install, the realistic transports are WebRTC or WebSocket+WebCodecs. WebCodecs is in Safari on iOS 16.4+ / 17, which should let Selkies' default WebSocket path work on iPhone. Verify on a real device.
- WebRTC needs TURN for users behind NAT and corporate firewalls. A WebSocket-over-TLS (443) transport is more firewall-friendly but suffers TCP head-of-line blocking on lossy mobile links. That is why Selkies offers both.
- RDP GFX with AVC420/AVC444 is efficient for desktop/text content but has no first-class browser client. Guacamole transcodes to its own protocol and loses H.264.

### Gaps
- No measured glass-to-glass latency or bandwidth numbers for any stack from independent sources.
- g-r-d's RDP GFX/AVC420/AVC444 support was not confirmed from a primary source in this session.
- DCV web client and mobile story in 2026.0 not detailed.

## Q4. Multi-session / multi-tenant: one GPU shared by many sessions, containers, per-session compositors

### Takeaway
Selkies is designed as one container = one session = one in-process compositor, which maps cleanly onto Kubernetes pods sharing a GPU through device passthrough. GNOME g-r-d creates one headless Mutter per user via GDM on a single host, which is VM/host-oriented rather than container-oriented. KDE has no multi-user headless sessions yet. Sunshine is single-host/single-stream by design.

### Cited Findings
- Selkies: everything runs in one OCI container under s6. SealSkin provides a multi-user VDI layer on top. "Multi user session sharing" (several viewers on one session) is a client feature. — [LinuxServer Selkies docs](https://docs.linuxserver.io/selkies/)
- GNOME: per-session new Mutter + handover daemon. GDM creates a headless login session, then a headless user session. Persistent sessions since GNOME 47. Headful and headless sessions cannot be swapped. — [SUSE Part 3](https://www.suse.com/c/headless-remote-sessions-in-gnome-part-3); RHEL 10 calls it "remote login for multiple users" — [RHEL 10 docs](https://docs.redhat.com/en/documentation/red_hat_enterprise_linux/10/html/administering_rhel_by_using_the_gnome_desktop_environment/remotely-accessing-the-desktop)
- KDE: KRdp is user-level session shadowing. Multi-user headless is being looked at only after Plasma 6.8. — [KDE discuss](https://discuss.kde.org/t/inquiry-regarding-true-headless-multi-monitor-rdp-remote-sessions-on-plasma-wayland/45327); [Phoronix](https://www.phoronix.com/news/Plasma-68-Better-Remote-Desktop)
- KasmVNC 1.5.0: systemd integration supporting multiple KasmVNC instances per user. Kasm Workspaces uses KasmVNC in its container images. — [KasmVNC releases](https://github.com/KasmTech/KasmVNC/releases)
- Sunshine: split-frame encoding on GPUs with 2+ NVENC engines, which is single-stream performance and not multi-tenant. — [Sunshine releases](https://github.com/LizardByte/Sunshine/releases)

### Inferences
- GPU sharing across N containers on one NVIDIA GPU: use the NVIDIA device plugin with time-slicing, or MIG. MIG slices on A100/H100 lack NVENC/display, and MIG is not available on L4/L40S. Time-sliced pods all share the NVENC engines (L4: 2 NVENC; L40S: 3). The NVENC session count and throughput (for example about N × 1080p30 streams per engine) will cap density. Not verified this session.
- Intel/AMD: many containers can share `/dev/dri/renderD128` with VA-API concurrently. This is a cheap option for higher density with modest per-session quality.
- An agent product needs per-session isolation (separate compositor, input seat and clipboard per agent). Selkies' one-compositor-per-container model gives that for free. GNOME's model ties isolation to Unix users and logind.

### Gaps
- No source gave concrete sessions-per-GPU density for Selkies, g-r-d or others.
- No source on Kubernetes operators or Helm charts for current Selkies (older selkies-gstreamer had GKE examples; not re-verified).

## Q5. Input path back (keyboard, touch, clipboard, IME) and injection on Wayland

### Takeaway
On Wayland, injection happens either inside the compositor (Selkies/pixelflux owns the seat, so it injects directly and also offers a JSON "Computer Use API" for agents) or through standard plumbing (libei/EIS for g-r-d/Mutter, the RemoteDesktop portal, wlroots virtual-keyboard/pointer, uinput for Sunshine). For an AI-agent product, pixelflux's built-in agent API stands out.

### Cited Findings
- pixelflux: input is injected through pixelflux's API, not xdotool. The **Computer Use API** offers JSON actions (`left_click`, `type`, `key`, `scroll`, ...) on its own port, protected by the bearer token `SELKIES_COMPUTER_USE_TOKEN`. Clipboard is synthesized by the compositor. Fractional scaling and HiDPI are supported on the Wayland backend. — [LinuxServer pixelflux docs](https://docs.linuxserver.io/selkies/components/pixelflux/)
- Selkies "Pelorus" enables agent-driven desktop control. Client features: IME, clipboard (text and images), touch/virtual trackpad, gamepad. — [LinuxServer Selkies docs](https://docs.linuxserver.io/selkies/); [GitHub selkies](https://github.com/selkies-project/selkies)
- g-r-d: input via libei. — [GitHub GNOME/gnome-remote-desktop](https://github.com/GNOME/gnome-remote-desktop)
- wayvnc ≥ 0.8: ext-transient-seat-v1 (a separate seat per client). — [Phoronix WayVNC 0.8](https://Phoronix.com/news/WayVNC-0.8-Released)
- Sunshine: uhid autoload fix (Sep 2025). Legacy input option removed (Jan 2025). — [Sunshine releases](https://github.com/LizardByte/Sunshine/releases)
- Neko: touch overlay. Binary DataChannel input. Xorg XTest keyboard injection. Safari clipboard fallback button. — [neko releases](https://github.com/m1k1o/neko/releases)
- KasmVNC: IME fixes in releases. — [KasmVNC releases](https://github.com/KasmTech/KasmVNC/releases)

### Inferences
- Sunshine on Linux injects through uinput/uhid virtual devices at kernel level, which needs `/dev/uinput` in the container. That is less container-friendly than compositor-level injection. Background knowledge, not verified.
- IME on Wayland: the clean approach is to send composed text from the browser (the browser IME produces the text) and commit it through the compositor's text-input/virtual-keyboard path. That matters for Chinese input. How Selkies implements "IME input" was not detailed.

### Gaps
- No details on Selkies IME internals or on multi-touch gesture mapping (pinch-zoom versus app touch events).
- How g-r-d maps RDP touch input and Unicode keyboard events was not verified.

## Q6. Activity / maturity (2025–2026) and licensing

### Takeaway
Very active in 2026: Selkies/pixelflux (rewritten in Rust, LinuxServer.io-backed), Sunshine (frequent releases, several critical security fixes in 2025–2026), GNOME g-r-d (GNOME 50/51 with zero-copy), Neko (v3.2.0 in Oct). Slower or in progress: KRdp headless, wayvnc (0.10), KasmVNC (1.5.0). DCV is commercial and only just Wayland-capable.

### Cited Findings
| Project | Recent activity (sourced) | License |
|---|---|---|
| Selkies / pixelflux | Active. pixelflux 2.1.0 (NVENC in-place registration). Docs updated 2026. | MPL-2.0 ([GitHub](https://github.com/selkies-project/selkies)). Default pixelflux builds are GPL (x264/x265), with a GPL-free build option ([pixelflux docs](https://docs.linuxserver.io/selkies/components/pixelflux/)) |
| Sunshine | v2026.914 Latest (Sep 15 2026), pre-releases Dec 2 2026. Repeated "critical/high-severity security fix" notes. ([releases](https://github.com/LizardByte/Sunshine/releases)) | GPL-3.0 (background knowledge; not verified this session) |
| GNOME g-r-d | GNOME 50 zero-copy ([Phoronix](https://www.phoronix.com/news/GNOME-50-Release-Candidate)). Debian has 51.0 ([tracker](https://tracker.debian.org/pkg/gnome-remote-desktop)). In RHEL 10 / SLES 16.1. | GPL-2.0+ (background; not verified) |
| KDE KRdp | Exclusive/virtual-display mode. Headless multi-user after 6.8 ([KDE discuss](https://discuss.kde.org/t/inquiry-regarding-true-headless-multi-monitor-rdp-remote-sessions-on-plasma-wayland/45327)) | LGPL/GPL (not verified) |
| Weston | 15.0 alpha ([Phoronix via search](https://phoronix.com/news/TigerVNC-1.16)) | MIT (background) |
| wayvnc | 0.9.1 (early 2025), 0.10 (date unknown) ([Debian](https://tracker.debian.org/pkg/wayvnc)) | ISC (background) |
| Neko | v3.1.5 Aug, v3.1.6 Sep 30, v3.2.0 Oct 15 ([releases](https://github.com/m1k1o/neko/releases)) | Apache-2.0 ([README](https://github.com/m1k1o/neko)) |
| KasmVNC | 1.5.0 (date ambiguous) ([releases](https://github.com/KasmTech/KasmVNC/releases)) | GPL-2.0 (background) |
| Amazon DCV | 2026.0, Oct 13 2026, Wayland hosts ([AWS](https://www.amazonaws.cn/en/new/2026/amazon-dcv-releases-version-2026-with-wayland-support-and-new-clients/)) | Proprietary. Free on EC2, licensed elsewhere (background) |
| TigerVNC | 1.16 with w0vncserver ([Phoronix](https://phoronix.com/news/TigerVNC-1.16)) | GPL-2.0 (background) |

### Inferences
- Shortlist for a cloud, multi-tenant, browser + phone, Wayland AI-agent desktop:
  1. **Selkies (pixelflux)**: best fit. It is the Wayland compositor itself, has zero-copy NVENC/VA-API, uses WebSocket/WebCodecs with WebRTC as an option, supports mobile touch and IME, has a built-in Computer Use API, is one container per session, and is MPL-2.0.
  2. **Sway/labwc headless + Sunshine + moonlight-web**: good codec and latency engineering, but gaming-oriented. Browser access is third-party, and it is one stream per host process.
  3. **GNOME headless + g-r-d RDP**: most enterprise-mature (RHEL/SLES) and good for VM-per-user. It needs systemd/GDM and RDP clients, so it is not browser-native.
  4. **Amazon DCV 2026.0**: a commercial option if locked into AWS, but its Wayland support is brand new.
  - Neko, KasmVNC and xrdp/noVNC are X11 only, so they do not meet the Wayland requirement. They are useful only as an X11 fallback or for reference designs (for example, Neko's WebRTC multi-participant control).
- Licensing note: GPL encoders (x264/x265) in pixelflux's default build matter if the product redistributes images. A GPL-free build exists.

### Gaps
- Licenses marked "background" above need checking against each repo's LICENSE file.
- Selkies' release cadence and version numbers were not captured.
