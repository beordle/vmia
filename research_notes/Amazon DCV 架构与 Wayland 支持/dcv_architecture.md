# Amazon DCV (formerly NICE DCV) technical architecture on Linux

Research date: 2026-12-05. Latest release found: **DCV 2026.0-25174 (October 28, 2026)**, preceded by **2026.0-24952 (October 13, 2026)**, which is the first release with Wayland support. All facts come from AWS documentation or blogs unless marked as inference. Product renamed from NICE DCV to Amazon DCV in 2024.0 (October 1, 2024) — [Release notes](https://docs.aws.amazon.com/dcv/latest/adminguide/doc-history-release-notes.html).

## 1. Server components, session types, GPU sharing (Linux)

### Takeaway
Linux DCV has two session models. A **console session** captures the real desktop: one per host, root-only, X11 only. **Virtual sessions** are many per host and user-created. On X11 each one runs its own `Xdcv` X server, and GPU OpenGL comes from the licensed `dcv-gl` interposer, which renders on the host's real NVIDIA X server (`:0.N`). Since 2026.0, Wayland hosts (RHEL/Rocky/CentOS 10, Ubuntu 26.04, AL2027) support **only virtual sessions, only on GNOME and GDM, and only one virtual session per user**. Console and virtual sessions cannot run on the same server at the same time.

### Cited Findings
- Session comparison table. Console: "Windows, Linux with X11, and macOS servers", "only one console session allowed on each server", "Only the admin user can start and close sessions", direct screen capture "Yes", GPU OpenGL "Yes, without additional software". Virtual: "Linux servers only", "multiple virtual sessions are allowed on a single server", "Any user can start and close sessions", direct screen capture "No, a dedicated X server (Xdcv), runs for each virtual session. The screen is captured from the X server.", GPU OpenGL "Yes, but requires the DCV-GL package" — [Understanding DCV sessions](https://docs.aws.amazon.com/dcv/latest/adminguide/managing-sessions-intro.html)
- "You can't run console and virtual sessions on the same Amazon DCV server at the same time." "On Linux with Wayland, only virtual sessions are supported." — [same](https://docs.aws.amazon.com/dcv/latest/adminguide/managing-sessions-intro.html)
- Each X11 virtual session gets "a new dedicated X server instance" (`Xdcv`) that runs a desktop environment. Home folder, D-Bus services and devices are per-user and shared across that user's sessions, so AWS advises against running several sessions per user. "On Linux with Wayland, this limit is enforced: only one virtual session per user is allowed." — [same](https://docs.aws.amazon.com/dcv/latest/adminguide/managing-sessions-intro.html)
- In console sessions "Amazon DCV directly captures the content of the desktop screen… console sessions have direct access to the GPU." — [same](https://docs.aws.amazon.com/dcv/latest/adminguide/managing-sessions-intro.html)
- Xdcv is a patched X.Org server that follows upstream. It was updated to XServer 21.1.6 (Dec 2022), 21.1.7 (Feb 2023), 21.1.8 (Apr 2023) and 21.1.9 (Nov 2023, DCV 2023.1). — [Release notes](https://docs.aws.amazon.com/dcv/latest/adminguide/doc-history-release-notes.html)
- Packages shipped in 2026.0-25174: `nice-dcv-server` 25174, `nice-dcv-web-viewer` 25174, `nice-xdcv` 715, `nice-dcv-gl` 1124, `nice-dcv-gltest` 372, `nice-dcv-simple-external-authenticator` 301. Clients: Windows 14158, macOS/Linux viewer 14555. — [Release notes](https://docs.aws.amazon.com/dcv/latest/adminguide/doc-history-release-notes.html)
- GPU sharing prerequisites: `dcv-gl` and `nice-Xdcv` installed, "at least one supported NVIDIA GPU", "The official NVIDIA drivers are required. The open-source NVIDIA drivers aren't supported", "Install an X Server and configure the Device and Screen sections in the xorg.conf file", "Ensure that the X Server is running." GPUs are listed as `[display/linux] gl-displays = [':0.0',':0.1']`. If none are listed, only `:0.0` is used. — [Enabling GPU sharing](https://docs.aws.amazon.com/dcv/latest/adminguide/manage-gpu.html)
- "An NVIDIA GPU is required for GPU sharing across virtual sessions. Only console sessions are supported on Linux servers with AMD GPUs." GPU sharing is listed as Linux-only, and virtual sessions as Linux-only. — [Understanding DCV servers](https://docs.aws.amazon.com/dcv/latest/adminguide/servers.html)
- `enable-gl-in-virtual-sessions` (default `'default-on'`): "Whether to use the dcv-gl feature (a license is required)." — [Parameter reference](https://docs.aws.amazon.com/dcv/latest/adminguide/config-param-ref.html)
- A 2023 dcv-gl fix: "Fixed a memory leak in DCV-GL related to the handling of X Pixmaps. Integrate DCV-GL with the xrestop tool" (Jan 2023). This shows dcv-gl works at the GLX/X-pixmap level. — [Release notes](https://docs.aws.amazon.com/dcv/latest/adminguide/doc-history-release-notes.html)
- Wayland (2026.0): "Support for RHEL 10, Rocky Linux 10, CentOS 10, and Ubuntu 26.04 (virtual sessions) based on Wayland" (Oct 13, 2026). Amazon Linux 2027 support followed on Oct 28, 2026. Amazon Linux 2 support was dropped. — [Release notes](https://docs.aws.amazon.com/dcv/latest/adminguide/doc-history-release-notes.html)
- "With the Wayland display protocol, Amazon DCV works only with the GNOME desktop environment and the GDM desktop manager." The host must boot to `graphical.target`. OpenGL is checked with `eglinfo -p gbm` for hardware or `-p surfaceless` (Mesa) for software. "The GRID drivers support up to four 4K displays for each GPU installed. The gaming drivers support only one 4K display for each GPU installed." — [Wayland prerequisites](https://docs.aws.amazon.com/dcv/latest/adminguide/setting-up-installing-linux-wayland-prerequisites.html)
- The Wayland install steps list only `nice-dcv-server`, the optional `nice-dcv-web-viewer`, USB DKMS drivers, `pulseaudio-utils` and `nice-dcv-gnome-shell-extension` (for SSO). **No `nice-xdcv` or `nice-dcv-gl` step is listed.** On Ubuntu 26.04 the `dcv` user must be added to the `video` group. Packages exist for x86_64 and aarch64. — [Wayland installation](https://docs.aws.amazon.com/dcv/latest/adminguide/setting-up-installing-linux-wayland-installation.html)
- Server OS list (late 2026): AL2023, AL2027, CentOS Stream 9/10, RHEL 8/9/10, SLES 15 SP6+, Rocky 8.5+/9/10, Ubuntu 22.04/24.04/26.04. ARM64 is "supported with Amazon EC2 instances only". Recommended EC2 types: G3, G4dn, G4ad, G5, G6. — [Understanding DCV servers](https://docs.aws.amazon.com/dcv/latest/adminguide/servers.html)
- 2024.0: "For Console sessions on a Linux server, DCV blanks the local screen and blocks the input." — [Release notes](https://docs.aws.amazon.com/dcv/latest/adminguide/doc-history-release-notes.html)
- An AWS-China announcement says that with 2026.0 "Linux hosts and sessions now run on the Wayland display server". It also lists H.264 slice decoding "to reduce latency". — [AWS China What's New](https://www.amazonaws.cn/en/new/2026/amazon-dcv-releases-version-2026-with-wayland-support-and-new-clients/)

### Inferences
- dcv-gl works like VirtualGL. The OpenGL calls of an app on the GPU-less `Xdcv` display are redirected so they render on a GPU-backed X screen (`:0.N`), and the result is read back into the Xdcv framebuffer. This is inferred from the `gl-displays` config, the requirement for a running X server on the NVIDIA GPU, and the X Pixmap handling. AWS does not document the mechanism (LD_PRELOAD/GLX interposition).
- On Wayland, the absence of Xdcv/dcv-gl, the GNOME+GDM requirement, the one-session-per-user rule and the EGL/GBM checks together suggest this design. DCV starts a per-user GNOME Shell (Mutter) session through GDM, probably headless or virtual-monitor, and captures and injects input through Mutter's remote-desktop/screencast interfaces (PipeWire/DMA-BUF). GPU access would then come from the compositor rendering via GBM/EGL, not from interposition. This is **unverified**; no AWS doc describes the Wayland capture path. The one-session-per-user limit fits a design that relies on the systemd user session and D-Bus of one logged-in GNOME session.
- Implication for an AI-agent Wayland desktop: AWS's own Wayland port gave up compositor-agnosticism (GNOME only) and per-user multi-session. That suggests they chose to integrate with Mutter rather than ship their own compositor equivalent to Xdcv.

### Gaps
- No public AWS doc describes the internal process model. From general knowledge (not verified this session): `dcvserver` is a systemd daemon running as user `dcv`, with a per-session `dcvagent` process and `dcvsessionlauncher`, plus a `dcv` CLI (`dcv create-session --type virtual|console`). These names should be checked against the docs before anyone relies on them.
- The exact maximum number of virtual sessions per host is not documented. It is limited by resources and licensing.
- Whether Wayland virtual sessions get GPU acceleration on NVIDIA through the compositor, and whether Vulkan works, is not documented.

## 2. Capture and encoding

### Takeaway
DCV captures frames by dirty region and encodes them with a video codec, H.264 in every documented case: NVENC on NVIDIA, AMF/VAAPI on AMD, software otherwise. On top of that it does a progressive **"build-to-lossless"** refinement using a separate lossless codec, and offers YUV 4:4:4 "high color accuracy". The frame rate limit is set by `target-fps`, which auto-selects 60 FPS for console sessions on NVIDIA. I found **no AWS documentation of HEVC or AV1** in DCV.

### Cited Findings
- Hardware encoding: "NVIDIA GPUs require NVENC… compute capabilities >= 3.5"; "AMD GPUs require Advanced Media Framework (AMF) for Linux or Windows… on Ubuntu… amf-amdgpu-pro"; "If your server does not have a GPU, software-based video encoding is used." — [Understanding DCV servers](https://docs.aws.amazon.com/dcv/latest/adminguide/servers.html)
- History of the encoder pipeline: NvIFR was originally used for capture and encoding on NVIDIA. 2017.1 (Jun 2018) "Changed the default HW encoder on NVIDIA devices to NVENC to avoid problems with NvIFR in new NVIDIA drivers". 2020.0 (Apr 2020) "Removed support for the legacy NVIDIA NvIFR library". "The H.264 High Profile is now supported when the NVENC encoder is used". 2022.2 (Nov 2022) "Added VAAPI based encoder on AMD GPUs when using the open source drivers". AMD G4ad GPU encoding on Linux was also added. — [Release notes](https://docs.aws.amazon.com/dcv/latest/adminguide/doc-history-release-notes.html)
- `cuda-devices` (2017.2, Oct 2018): "list of local CUDA devices which DCV uses to distribute encoding and CUDA workloads… If the option is not set, DCV uses an incremental session index starting from 0 to pick the next device." This is round-robin NVENC load spreading across GPUs per session. — [Parameter reference](https://docs.aws.amazon.com/dcv/latest/adminguide/config-param-ref.html)
- `use-grabber-dirty-region` (default true): "the grabber tries to compute new frames out of the dirty regions from the screen." `grabber-target-fps` (default 0): "Not all frame capture backends honor this setting". This shows there are several capture backends. — [Parameter reference](https://docs.aws.amazon.com/dcv/latest/adminguide/config-param-ref.html)
- `target-fps` default -1: "determined according to the server characteristics and the session type… With versions < 2020.2… default value is 25". 0 means no limit. 2020.2: "Changed the default… frame rate limiter to 60 FPS for console sessions… with an NVIDIA GPU". — [Parameter reference](https://docs.aws.amazon.com/dcv/latest/adminguide/config-param-ref.html); [Release notes](https://docs.aws.amazon.com/dcv/latest/adminguide/doc-history-release-notes.html)
- `max-compressor-threads` default 4. `enable-qu` ("Whether to send quality updates", default true) is the lossless refinement pass. — [Parameter reference](https://docs.aws.amazon.com/dcv/latest/adminguide/config-param-ref.html)
- `enable-yuv444-encoding` (since 2022.0-11954, default `'default-off'`): "'always-on' the server will prefer the YUV444 format that is optimized for high color accuracy… 'default-on' and 'default-off' have the same semantics, which is to let the client decide." The "high color accuracy" client option was added to all clients in 2022.0. — [Parameter reference](https://docs.aws.amazon.com/dcv/latest/adminguide/config-param-ref.html); [Release notes](https://docs.aws.amazon.com/dcv/latest/adminguide/doc-history-release-notes.html)
- Lossless: 2021.2 "better 'build-to-lossless' performance when using the QUIC protocol". 2025.0 (Oct 2025) "Improved performance of the codec used for lossless updates". 2026.0 "H.264 frame slice support, with multithreaded slice software decoding on the Linux and macOS clients". — [Release notes](https://docs.aws.amazon.com/dcv/latest/adminguide/doc-history-release-notes.html)
- Display limits: `max-head-resolution` default (4096, 2160), max (4096, 4096). `max-num-heads` default 4. `web-client-max-head-resolution` default (1920, 1080). — [Parameter reference](https://docs.aws.amazon.com/dcv/latest/adminguide/config-param-ref.html)
- An AWS Games blog says the "NICE DCV codec 'aims to deliver the best responsiveness possible and balance these variables against bandwidth'" and that AppStream 2.0 and Nimble Studio are built on it (Sep 2021). — [AWS Game Tech blog](https://aws.amazon.com/blogs/gametech/stream-a-remote-qa-or-press-environment-with-nice-dcv-over-quic-udp-for-a-4k-monitor-at-60-fps/)

### Inferences
- The architecture is a hybrid: video codec (H.264) for moving content plus progressive lossless "quality updates" for static regions, driven by dirty-region tracking. This is the same pattern as RDP's AVC444/progressive codec and Citrix's "build to lossless". An agent desktop that needs pixel-exact screenshots/OCR should copy this design: lossy while moving, then converge to lossless.
- The X11 grabber in virtual sessions reads the Xdcv framebuffer in system memory and uploads it to the GPU for NVENC. This is probably not zero-copy (inference). Console sessions on NVIDIA likely use a GPU-side capture path (NvFBC-like) after NvIFR was removed, but AWS does not document this.

### Gaps
- Whether DCV uses HEVC or AV1 at all: no AWS source found, and the release notes searched mention only H.264. The name and algorithm of the lossless codec are undocumented.
- The capture backend on Linux console sessions (NvFBC vs XDamage+XShm vs DRM/KMS) and on Wayland (PipeWire?) is undocumented.
- Intel GPU (QSV/VAAPI) encoding is not mentioned for Linux.

## 3. Transport and peripherals

### Takeaway
DCV listens on **8443 TCP (HTTPS/WebSocket)** and **8443 UDP (QUIC with datagram extension)**. QUIC has been enabled by default on the server since 2024.0, and clients fall back to WebSocket/TCP. Peripherals on Linux: multi-monitor (default 4 heads, up to 4096×4096 each), 5.1 audio, mic, USB remotization through DKMS drivers, smart card, touch and stylus, printing, clipboard, file transfer, WebAuthn and time-zone redirection. Webcam and gamepad are Windows-server only.

### Cited Findings
- `web-port` default 8443 (TCP). `quic-port` default 8443 (UDP, since 2020.2-9508). `enable-quic-frontend` default true on Linux. Listen endpoints default `['0.0.0.0', '::']`. — [Parameter reference](https://docs.aws.amazon.com/dcv/latest/adminguide/config-param-ref.html)
- QUIC was added in 2020.2 (Nov 2020). "Changed the default for clients to the QUIC protocol if the protocol is enabled on the server". 2024.0 (Oct 2024): "QUIC UDP is enabled by default on the Amazon DCV Server". Earlier fixes covered QUIC "incorrect bandwidth estimation and visual artifacts" and "QUIC packet size negotiation". — [Release notes](https://docs.aws.amazon.com/dcv/latest/adminguide/doc-history-release-notes.html)
- The client UI shows "QUIC (with Datagram Extension)/UDP" with TCP and UDP both on 8443 (2021). — [AWS Game Tech blog](https://aws.amazon.com/blogs/gametech/stream-a-remote-qa-or-press-environment-with-nice-dcv-over-quic-udp-for-a-4k-monitor-at-60-fps/)
- Linux server feature matrix. Yes: QUIC, GPU sharing, USB remotization, smart card, file transfer, clipboard, custom HTTP headers, printing, stereo playback, surround up to 5.1, stereo recording, touchscreen, stylus, time-zone redirection, WebAuthn, Extensions SDK. No: webcam, gamepad, full-screen on selected monitors. — [Understanding DCV servers](https://docs.aws.amazon.com/dcv/latest/adminguide/servers.html)
- USB remotization on Linux requires DKMS plus `dcvusbdriverinstaller`. Mic redirection uses `pulseaudio-utils`. — [Wayland installation](https://docs.aws.amazon.com/dcv/latest/adminguide/setting-up-installing-linux-wayland-installation.html)
- Idle disconnect: `idle-timeout` default 60 min. — [Parameter reference](https://docs.aws.amazon.com/dcv/latest/adminguide/config-param-ref.html)

### Inferences
- QUIC datagrams carry the video, which lets DCV avoid TCP head-of-line blocking. The TCP WebSocket path is the fallback for UDP-blocked networks, so an agent platform needs both.

### Gaps
- No AWS-published latency numbers, adaptive-bitrate algorithm details or QUIC-vs-TCP benchmark table were found. The HPC blog "Putting bitrates into perspective" could not be fetched. IME behavior on Linux is documented only through client fixes.

## 4. Clients and SDKs

### Takeaway
There are native clients for Windows, macOS (a new native client in 2026.0, macOS 14+) and Linux (Wayland-capable since 2024.0), plus a browser client and a JavaScript **Web Client SDK** for embedding. The browser client decodes with **WebCodecs** (Chrome/Edge 94+), runs over WebSocket and is limited by default to 2 screens at 1080p. There is no documented WebRTC or native mobile client.

### Cited Findings
- Web client: latest three major versions of Chrome, Firefox, Edge and Safari. "can use WebCodecs… automatically use it if supported", on "Google Chrome version 94 and later, Microsoft Edge version 94 and later". Limitation: "up to two screens with a maximum resolution of 1920x1080" (can be overridden on the server). It uses the browser proxy. — [Web browser client](https://docs.aws.amazon.com/dcv/latest/userguide/client-web.html)
- WebCodecs history: experimental support in 2021.2 (Sep 2021), used by default where supported in 2022.0 (Feb 2022). — [Release notes](https://docs.aws.amazon.com/dcv/latest/adminguide/doc-history-release-notes.html)
- 2024.0: web client upload limits raised to "10 Mbps and 100 Mbps", plus drag windows between displays, a network-degradation banner, high pixel density on macOS and "Wayland support for Linux native client". — [Release notes](https://docs.aws.amazon.com/dcv/latest/adminguide/doc-history-release-notes.html)
- Web Client SDK: "a JavaScript library that you can use to develop your own Amazon DCV web browser client applications". Supports DCV server 2020+, JavaScript (ES6)/TypeScript and semantic versioning. Features: Linux and Windows servers, streaming modes, file transfer, printing, clipboard, stereo audio, recording (Windows servers only), touchscreen, stylus, multi-monitor. — [Web Client SDK guide](https://docs.aws.amazon.com/dcv/latest/websdkguide/what-is.html)
- The Extensions SDK is supported on Windows and Linux servers. 2023.1 added "Support to retrieve Window handles in DCV extensions on Windows client". — [Understanding DCV servers](https://docs.aws.amazon.com/dcv/latest/adminguide/servers.html); [Release notes](https://docs.aws.amazon.com/dcv/latest/adminguide/doc-history-release-notes.html)
- "Amazon DCV clients don't require a license." — [Licensing](https://docs.aws.amazon.com/dcv/latest/adminguide/setting-up-license.html)

### Inferences
- The web client most likely uses only WebSocket over TCP 8443, since the docs mention no QUIC/WebTransport for browsers. So browser users lose the QUIC advantage (inference).

### Gaps
- Official iOS/Android support is not stated. The docs list only desktop browsers. Details of the Extensions SDK (Protobuf over named pipes/stdio between server and client extensions) were not verified this session.

## 5. Authentication and fleet integration

### Takeaway
DCV delegates authentication to PAM by default, or to an **external token verifier**: an HTTP POST with session ID and token that returns XML yes/no plus a username. **Session Manager** (a broker plus a per-host agent, with an OAuth-protected REST API) orchestrates sessions across a fleet. The **Connection Gateway** is a single ingress that maps session ID to a host through a Session Resolver. Both are free on EC2/for DCV users.

### Cited Findings
- External auth: `[security] auth-token-verifier=url:port`. The browser URL is `https://host:8443/?authToken=TOKEN#SESSION_ID`. The DCV server sends `POST /` with `sessionId=…&authenticationToken=…&clientAddress=…`. The response is `<auth result="yes"><username>…</username></auth>` or `<auth result="no"><message>…</message></auth>`. The reference implementation is `DcvSimpleExternalAuthenticator`, a Python script on port 8444. — [External authentication](https://docs.aws.amazon.com/dcv/latest/adminguide/external-authentication.html)
- Session Manager: "Broker is a web server that hosts and exposes the Session Manager APIs… must be installed on a host that is separate from your Amazon DCV servers". "Agent is installed on each Amazon DCV server… monitor the state… send periodic status updates". REST APIs come with a Swagger-generated client API. Access tokens come from the Broker or an external authorization server. Session states are CREATING, READY, DELETING, DELETED and UNKNOWN. The Broker includes a built-in external authenticator. It "does not provide resource provisioning capabilities" (use EC2 Auto Scaling). It is "available at no cost for AWS customers running EC2 instances", and on-premises use needs a DCV Plus or Professional Plus license. — [Session Manager](https://docs.aws.amazon.com/dcv/latest/sm-admin/what-is-sm.html)
- Connection Gateway: clients send a session ID, and the gateway "consults a Session Resolver to map the session ID… to a specific server and then forwards the connection". It can proxy HTTP to a "Web Resources Server" that hosts a custom SDK-based web app. QUIC needs DCV ≥2021.2. It "requires that Amazon DCV is configured to use the External Authentication". "Available at no cost". — [Connection Gateway](https://docs.aws.amazon.com/dcv/latest/gw-admin/what-is-gw.html)

### Inferences
- An agent platform could reuse the same split: a stateless token verifier, a session-ID-routed gateway, and a broker/agent control plane.

### Gaps
- Session Manager API rate or scale limits were not found.

## 6. Licensing and pricing

### Takeaway
DCV is free on EC2 (including Outposts and Local Zones), where the license is checked through S3. Off EC2 it uses floating per-concurrent-session licenses served by RLM. There is a 30-day automatic evaluation license.

### Cited Findings
- On EC2 "You do not need a license server… periodically connects to an S3 bucket". IAM: `s3:GetObject` on `arn:aws:s3:::dcv-license.<region>/*`. — [Licensing](https://docs.aws.amazon.com/dcv/latest/adminguide/setting-up-license.html)
- Off EC2: automatic 30-day evaluation, extended evaluation, and production "floating licenses… managed by a license server… one license for each concurrent Amazon DCV session… Reprise License Manager (RLM)", either perpetual or subscription (typically 1 year). Bought through resellers. — [Licensing](https://docs.aws.amazon.com/dcv/latest/adminguide/setting-up-license.html)
- The EU Sovereign Cloud got DCV EC2 licensing in 2026.0. — [Release notes](https://docs.aws.amazon.com/dcv/latest/adminguide/doc-history-release-notes.html)

### Gaps
- List prices for on-prem licenses are not public.

## 7. Limitations and performance numbers

### Takeaway
There are few hard numbers. Documented limits: 4 heads × 4096×2160 by default (4096² max), web client 2 × 1080p by default, NVIDIA GRID 4×4K per GPU versus gaming drivers 1×4K, Wayland GNOME-only with one session per user, and AMD only for console sessions. Reported performance is anecdotal: 60 FPS on g4dn.4xlarge (2021) and ~50–70 Mbps, 15–20 ms, 30–50 FPS from one re:Post user.

### Cited Findings
- 60 FPS for a game on g4dn.4xlarge (T4) over QUIC, from Atlanta to us-east-1, at 3072×1920, Sep 2021. No bandwidth or latency data. — [AWS Game Tech blog](https://aws.amazon.com/blogs/gametech/stream-a-remote-qa-or-press-environment-with-nice-dcv-over-quic-udp-for-a-4k-monitor-at-60-fps/)
- A community user reported ~50–70 Mbps and 15–20 ms with FPS fluctuating between 30 and 50 when game streaming. This is anecdotal and the transport is unspecified (seen in search snippet only). — [re:Post](https://www.repost.aws/questions/QUxl0ee_JvTFmUBgot7Qy1ww/using-nice-dcv-for-game-streaming-poor-fps)
- AWS suggests using Local Zones to reduce DCV latency. — [AWS Desktop & App Streaming blog](https://aws.amazon.com/blogs/desktop-and-application-streaming/optimize-nice-dcv-session-latency-with-aws-local-zones)
- The display and session limits are listed in sections 1–4 above.

### Inferences
- For headless AI agents (many sessions per host, mostly static UI), the relevant DCV design points are dirty-region capture, lossless convergence, NVENC session spreading via `cuda-devices` and a capped FPS. DCV's Wayland model (one GNOME session per Linux user) means agents would need a distinct Unix user per session to get density.

### Gaps
- No rigorous, independent benchmark of DCV latency or bandwidth was found. The AWS HPC "Pushing pixels" and "Putting bitrates into perspective" posts were not retrievable this session.
