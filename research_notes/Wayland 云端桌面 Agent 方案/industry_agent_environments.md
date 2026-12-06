# Industry practice: desktop environments, display servers and streaming in AI computer-use / browser-use agents

Scope note: code facts come from shallow clones of the repos' default branches made on 2026-12-05 (the "HEAD" state at research time). Product facts come from official docs and announcements, with dates marked. Where a closed product's internals are not documented, this says so.

## Anthropic computer-use reference implementation and Claude for Chrome

### Takeaway
Anthropic's open reference container is a classic X11 stack: Xvfb, mutter as window manager, tint2 panel, x11vnc, noVNC/websockify, xdotool for input, and gnome-screenshot or scrot for screenshots, at a default 1024x768. Claude for Chrome (Aug 2025 preview, GA for paid plans Aug 2026) is a different design: an extension acting inside the user's own Chrome, with no remote desktop at all.

### Cited Findings
- The Dockerfile installs `xvfb`, `mutter`, `x11vnc`, `xterm`, `xdotool`, `scrot`, `imagemagick` and `tint2`. It clones noVNC v1.5.0 and websockify v0.12.0 into /opt/noVNC, and its defaults are `WIDTH=1024`, `HEIGHT=768` and `DISPLAY_NUM=1`. — [anthropic-quickstarts computer-use-demo Dockerfile](https://github.com/anthropics/anthropic-quickstarts/blob/main/computer-use-demo/Dockerfile)
- Startup order in `start_all.sh` is xvfb, then tint2, mutter and x11vnc. `entrypoint.sh` then starts noVNC on port 6080, an HTTP server on 8080 and Streamlit on 8501. Xvfb runs at `${WIDTH}x${HEIGHT}x24` with DPI 96. mutter is launched as `XDG_SESSION_TYPE=x11 mutter --replace --sm-disable`, and x11vnc as `x11vnc -display $DISPLAY -forever -shared -wait 50 -rfbport 5900 -nopw`. — [computer-use-demo/image/](https://github.com/anthropics/anthropic-quickstarts/tree/main/computer-use-demo/image)
- Input in `computer.py` goes entirely through `xdotool`, for example `mousemove --sync`, `key --`, `click` and `getmouselocation`. Screenshots use `gnome-screenshot -f <path> -p` and fall back to `scrot -p`. The code also defines scaling targets: XGA 1024x768, WXGA 1280x800 and FWXGA 1366x768, with the comment "sizes above XGA/WXGA are not recommended". — [computer_use_demo/tools/computer.py](https://github.com/anthropics/anthropic-quickstarts/blob/main/computer-use-demo/computer_use_demo/tools/computer.py)
- Claude for Chrome launched as a research preview on 2025-08-26. It is a Chrome extension with a sidebar ("sidecar window") in which Claude acts on the user's browser. — [TechCrunch 2025-08-26](https://techcrunch.com/2025/08/26/anthropic-launches-a-claude-ai-agent-that-lives-in-chrome/)
- Without mitigations, Claude for Chrome followed malicious instructions 23.6% of the time in Anthropic's testing. Mitigations include site-level permissions and action confirmations. — [Geekflare / TechCrunch coverage](https://geekflare.com/news/anthropic-launches-claude-for-chrome-in-research-preview/)
- General availability for paid plans was reported on 2026-08-26, and Claude Cowork became available inside the extension. — [Gigazine](https://gigazine.net/gsc_news/en/20260827-claude-chrome-available/); [Engadget](https://engadget.com/2235919/claude-cowork-can-now-run-in-a-chrome-sidebar)

### Inferences
- The reference design captures the "default recipe" that many third parties copied, often down to the same app list (tint2, xpaint, galculator, pcmanfm, xpdf). E2B's template is an example; see the next section.
- The low default resolution (XGA) reflects a model-side constraint (screenshot token cost and coordinate accuracy), not a display-server limit.

### Gaps
- Anthropic's hosted products (claude.ai or Cowork VMs, if any) do not publicly document their display server or streaming stack.
- The source fetched did not confirm whether Claude for Chrome observes pages via screenshots, the DOM, or both.

## OpenAI Operator / CUA / ChatGPT agent

### Takeaway
Operator (Jan 2025) and ChatGPT agent (Jul 2025, later retired in favor of "ChatGPT Work") run a remote browser or virtual computer on OpenAI servers. The model sees screenshots, and the user can watch and "take over". The display server, window manager and streaming protocol are not publicly documented.

### Cited Findings
- Operator's CUA model combines GPT-4o vision with RL-trained reasoning. It works from screenshots and acts with mouse and keyboard actions in a browser. — [Operator System Card, 2025-01-23](https://openai.com/index/operator-system-card); [Computer-Using Agent](https://openai.com/index/computer-using-agent/)
- Operator uses a remote browser on OpenAI servers. Users can take over at any time, and Operator asks them to take over for logins and payments. In takeover mode Operator does not collect or screenshot what the user types. "Watch mode" requires supervision on sensitive sites. — [Introducing Operator](https://openai.com/index/introducing-operator/)
- ChatGPT agent runs "on its own virtual computer" with a visual browser (GUI driven by screenshots), a text browser and a terminal. On-screen narration shows what it is doing. Users choose "Take over browser", and screenshots are not captured while the user is in control. — [Introducing ChatGPT agent](https://openai.com/index/introducing-chatgpt-agent/); [Help: ChatGPT agent](https://help.openai.com/en/articles/11752874-chatgpt-agent)
- A help page now states that ChatGPT agent is no longer available and points to ChatGPT Work. — [Help: ChatGPT agent](https://help.openai.com/en/articles/11752874-chatgpt-agent)
- On mobile, the only documented behavior found is a push notification when the task completes. — [Help: ChatGPT agent](https://help.openai.com/en/articles/11752874-chatgpt-agent)

### Inferences
- Takeover is a property of the remote browser stream, so it is interactive, not view-only. The stream technology is unknown.

### Gaps
- No public documentation was found on X11 vs Wayland, the window manager, the codec, the transport (VNC, WebRTC or CDP screencast), GPU use or latency.
- It is unknown whether the ChatGPT mobile app ever offered live viewing or takeover of agent sessions.

## Developer sandboxes: E2B, Daytona, Bytebot, Cua, Kernel, Scrapybara, UI-TARS

### Takeaway
Almost every open sandbox is Xvfb (or Xorg with the dummy driver) plus a lightweight window manager or desktop (Xfce, mutter, openbox), with x11vnc or TigerVNC served over noVNC. Kernel is the notable exception for streaming: it moved to WebRTC via a Neko fork because noVNC was too laggy. Cua is the notable exception for display servers: by 2026 it had native Wayland drivers (Hyprland, Sway, KWin, GNOME, portal and libei) alongside X11.

### Cited Findings
**E2B Desktop**
- The template is `ubuntu:22.04` with apt packages `xserver-xorg`, `xvfb`, `xfce4`, `xfce4-goodies`, `xdotool`, `scrot`, `ffmpeg`, `x11vnc` and `tint2`. noVNC comes from an E2B fork (`e2b-dev/noVNC`, branch `e2b-desktop`) plus websockify v0.12.0. Firefox ESR, Chrome and VS Code are preinstalled. The production template is built with 8 vCPU and 8 GB. Autostart runs `xset s off; xset -dpms`. — [e2b-dev/desktop template/template.py](https://github.com/e2b-dev/desktop/blob/main/template/template.py)
- The README says the desktop is "based on Linux and Xfce at the moment". The SDK exposes `desktop.stream.start()` and `get_url()` for the live view, plus `screenshot()`, `left_click()` and `write()`. — [e2b-dev/desktop README](https://github.com/e2b-dev/desktop)

**Daytona**
- `computer_use.start()` launches "all VNC processes (Xvfb, xfce4, x11vnc, novnc)". Required packages are xvfb, xfce4, xfce4-terminal and x11vnc. — [Daytona VNC Access docs](https://www.daytona.io/docs/vnc-access/); [Daytona Computer Use](https://www.daytona.io/docs/en/computer-use)

**Bytebot (open source)**
- Ubuntu 22.04 with XFCE. Its supervisord runs `Xvfb :0 -screen 0 1280x960x24 -ac -nolisten tcp`, xfce4, `x11vnc -display :0 -N -forever -shared -rfbport 5900` and `websockify 6080 localhost:5900` (noVNC). Input and screenshots go through `@nut-tree/nut-js` and libnut rather than xdotool. — [bytebot supervisord.conf](https://github.com/bytebot-ai/bytebot/blob/main/packages/bytebotd/root/etc/supervisor/conf.d/supervisord.conf); [bytebot README](https://github.com/bytebot-ai/bytebot)
- The web UI offers "Live Desktop View" and "Takeover Mode". — [bytebot README](https://github.com/bytebot-ai/bytebot)

**Kernel (onkernel)**
- The `chromium-headful` image runs `Xorg :1 -config /etc/neko/xorg.conf` using `xserver-xorg-video-dummy` and a custom `xf86-input-neko` input driver. Its window manager is `openbox --replace --sm-disable`, and `neko serve` provides the WebRTC live view. The `chromium-headless` image uses Xvfb. — [kernel/kernel-images](https://github.com/kernel/kernel-images)
- The README says WebRTC supports "read/write, window resizing, and copy/paste" and is "much faster than VNC". noVNC remains as a fallback with `ENABLE_WEBRTC=false`. Unikraft Cloud deployment needs a TURN server because UDP is not exposed. WebRTC audio was "currently non-functional". "Our WebRTC implementation is adapted from Neko." — [kernel-images README](https://github.com/kernel/kernel-images)
- The Kernel team's Show HN post (2025) said they moved from noVNC to WebRTC because "NoVNC is okay but it's super laggy with any JS-heavy website". — [Show HN: Live streaming for CUA models using WebRTC](https://news.ycombinator.com/item?id=44510778) (read via mirror [hnews-reader](https://hnews-reader.vercel.app/top/44510778))
- The product exposes `browser_live_view_url`, which supports iframe embedding and a read-only mode. — [Kernel docs: Live view](https://kernel.sh/docs/browsers/live-view)

**Cua (trycua)**
- The repo contains Linux container images based on Xfce with TigerVNC and noVNC/websockify (`libs/xfce/Dockerfile`), and a KasmVNC-based image (`libs/kasm`, `FROM kasmweb/core-ubuntu-jammy:1.17.0`). It also has QEMU-in-Docker images for Linux, Windows and Android (`libs/qemu-docker/*`) and Lume/Lumier for macOS VMs on Apple's Virtualization.framework. — [trycua/cua](https://github.com/trycua/cua)
- `libs/cua-driver` contains native Wayland backends in `rust/crates/platform-linux/src/wayland/`: `ext_screencopy.rs`, `ext_toplevel.rs`, `libei.rs`, `libpipewire.rs`, `portal_screencast.rs`, `portal_screenshot.rs`, `virtual_keyboard.rs`, `sway_ipc.rs`, `hyprland_*.rs`, `kwin_*.rs` and `niri`. There is also a Hyprland plugin. The docs say Linux "validates X11 and Wayland separately". Generic Wayland without exact compositor identity stays read-only or refuses mutation, and support begins with validated Sway and GNOME paths. — [trycua/cua libs/cua-driver](https://github.com/trycua/cua/tree/main/libs/cua-driver)
- The `omarchy` image is described as "Hyprland under SDDM autologin ... OS-level input through two compositor agent seats ... VM only: Hyprland needs a DRM device". It ships as a KubeVirt or QEMU container disk. — [cua libs/images/omarchy/image.json](https://github.com/trycua/cua/tree/main/libs/images/omarchy)

**UI-TARS-desktop (ByteDance)**
- v0.2.0 added "Remote Computer Operator" and "Remote Browser Operator". Third-party guides describe the remote computer as a cloud VM with a VNC streaming preview. — [UI-TARS-desktop README](https://raw.githubusercontent.com/bytedance/UI-TARS-desktop/HEAD/README.md); [aicybr setup guide](https://aicybr.com/blog/ui-tars-desktop-complete-setup-guide) (secondary)

**Scrapybara, Agent S / Simular**
- No primary sources were retrieved in this pass; see Gaps.

### Inferences
- The de facto standard is X11 because the toolchain (xdotool, scrot or XGetImage, x11vnc, XTEST) works headlessly with no GPU and no compositor. Xvfb needs no DRM device, which suits containers and Firecracker microVMs. Cua's Hyprland image explicitly needs a DRM device and therefore a VM.
- Streaming has split into two tiers. noVNC (RFB over WebSocket, TCP) is the default because it is simple and works through HTTP proxies. WebRTC (Neko, video codec over UDP, needing STUN/TURN) is adopted when latency matters.

### Gaps
- Scrapybara's display server and stream protocol, Agent S/Simular's cloud desktop, and Manus's sandbox internals were not verified.
- No vendor published latency numbers (ms) or GPU usage for these sandboxes. Kernel's "laggy" remark is qualitative.

## Cloud browser infrastructure: Browserbase, Steel, Browser Use, Hyperbrowser, Anchor, Cloudflare, AWS AgentCore

### Takeaway
Browser-only vendors give each session an embeddable iframe "live view" URL, which can be interactive or read-only via `pointer-events: none` or a flag. Most do not document the transport. Recordings come in two forms: DOM replay with rrweb (Cloudflare, Hyperbrowser, AWS AgentCore's DOM data) or video (Browser Use MP4, Steel HLS, AWS video player, Hyperbrowser optional MP4).

### Cited Findings
- **Browserbase** live view is an iframe from `sessions.debug()` that lets users "watch, click, type, and scroll in real-time". Read-only embeds use `pointer-events: none`. For mobile, set the viewport to 360x800 ("Standard android mobile dimensions"). "Mobile keyboards aren't officially supported", so key events must be forwarded to `page.keyboard.press()`. The transport is not documented. — [Browserbase Live View docs](https://docs.browserbase.com/features/session-live-view)
- **Steel** returns a debug URL with a multi-tab view. Headful sessions are recommended. Legacy headless sessions "display content using Chrome's screencasting" (CDP `Page.screencastFrame`). Replay is an HLS playlist from `/hls`, and debug URLs are unauthenticated. — [Steel: View and Embed Live Sessions](https://docs.steel.dev/overview/guides/view-and-embed-live-sessions); [Steel Live Sessions](https://docs.steel.dev/overview/sessions-api/embed-sessions/live-sessions)
- **Browser Use Cloud** serves live view from `live.browser-use.com` as an iframe, with a read-only mode. Its options mention "screencast" retry buttons. `fit=1` resizes the remote browser to the preview, giving phone-width viewports, but the UA stays desktop and it requires `allowResizing`. Recording is MP4, available after the browser stops. — [Browser Use: Live preview & recording](https://docs.browser-use.com/cloud/browser/live-preview)
- **Hyperbrowser** records by default with rrweb ("web recordings") and offers optional MP4. `liveUrl` is embeddable and can be view-only with `viewOnlyLiveView`. — [Hyperbrowser recordings](https://docs.hyperbrowser.ai/sessions/recordings); [Hyperbrowser live view](https://docs.hyperbrowser.ai/sessions/live-view)
- **Anchor Browser** embeds `live_view_url` in an iframe, with `pointer-events: none` for view-only. A live-view token cannot connect over CDP. — [Anchor Browser live view](https://docs.anchorbrowser.io/advanced/browser-live-view)
- **Cloudflare Browser Run** recording "captures DOM changes, mouse and keyboard events, and page navigation as structured JSON events — not a video" (rrweb). It does not capture canvas, WebGL or cross-origin iframes, and masks inputs by default (doc modified 2026-09-26). Live View URLs on `live.browser.run` come in tab, full and devtools modes. — [Cloudflare session recording](https://developers.cloudflare.com/browser-run/features/session-recording/); [Cloudflare Live View](https://developers.cloudflare.com/browser-run/features/live-view/)
- **AWS Bedrock AgentCore Browser** offers a live view with a "real-time video stream" and take/release control. Replay combines a video player with DOM mutations, user actions, CDP events and network logs, stored as `ndjson.gz` batches in S3. — [AgentCore session recording](https://docs.aws.amazon.com/bedrock-agentcore/latest/devguide/browser-session-recording.md)

### Inferences
- For browser-only agents, CDP screencast (JPEG frames) and rrweb DOM replay remove the need for a display server or VNC. That only works when the content is a web page.
- Phone support is mostly a matter of iframe embedding plus viewport resizing. Mobile soft-keyboard input is a known weak spot (Browserbase says so explicitly).

### Gaps
- Browserbase, Browser Use, Hyperbrowser and Anchor do not document their live-view transport (CDP screencast vs WebRTC vs VNC).

## Consumer agents: Manus, Project Mariner / Gemini Agent, Perplexity Comet, Microsoft agent workspace

### Takeaway
Consumer products show the agent's screen as an embedded live view plus step narration or a timeline. Manus and Microsoft provide a takeover path. None of them document display server, codec or protocol.

### Cited Findings
- Google moved Project Mariner onto cloud VMs (May 2025), where it ran up to about 10 tasks at once. Users could watch through live views, screen captures and written step lists. — [TechCrunch 2025-05-20](https://techcrunch.com/2025/05/20/google-rolls-out-project-mariner-its-web-browsing-ai-agent/); [DeepMind Project Mariner](https://deepmind.google/technologies/project-mariner/)
- Mariner was reportedly shut down on 2026-05-04 and folded into Gemini Agent and the Gemini API. This comes from secondary reports only, with no official Google post found. — [WebProNews](https://www.webpronews.com/google-shuts-down-project-mariner-as-browser-agents-give-way-to-smarter-ai-workflows/); [Digital Trends](https://digitaltrends.com/computing/google-pulls-the-plug-on-project-mariner-the-ai-agent-that-browsed-the-web-like-a-human/)
- Manus runs tasks in a separate cloud sandbox. Manus Studio (formerly Desktop) lets users open the mobile app and "watch the desktop live" while instructing by voice or text, and an authorized device "can view your screen and control your computer". — [Manus docs: desktop](https://manus.im/docs/features/desktop); [Manus blog: sandbox](https://www.manus.im/blog/manus-sandbox)
- Microsoft's agent workspace (Copilot Actions, Insider rollout from 2025-11-17, off by default) runs "in a separate Windows session" under a separate standard agent account. Users can "authorize, monitor, and take over" agent actions. A June 2026 post describes session isolation from the user's desktop, clipboard and input devices. — [Microsoft Support: Experimental agentic features](https://support.microsoft.com/en-us/windows/ai/ai-features/experimental-agentic-features); [Windows Insider blog 2025-11-17](https://blogs.windows.com/windows-insider/2025/11/17/copilot-on-windows-copilot-actions-begins-rolling-out-to-windows-insiders/); [Windows developer blog 2026-06-02](https://blogs.windows.com/windowsdeveloper/2026/06/02/windows-platform-security-for-ai-agents/)

### Inferences
- Microsoft's design is a second Windows session on the user's own PC, not a cloud VM. It is closer to multi-session RDP than to Xvfb.

### Gaps
- Perplexity Comet was not researched in this pass. It is a local browser, so no remote display would be expected, but this is unverified.
- The Manus mobile live view protocol is not documented.

## Benchmarks: OSWorld, Windows Agent Arena, macOSWorld, AndroidWorld

### Takeaway
OSWorld uses a full Ubuntu GNOME VM that is explicitly switched from Wayland to Xorg. It offers screenshot, a11y tree (via AT-SPI/pyatspi), screenshot plus a11y tree, and set-of-marks observations, with pyautogui actions. Windows Agent Arena runs Windows in QEMU/KVM (dockur), uses UIA for its a11y tree and OmniParser or set-of-marks for grounding, with a browser VNC view.

### Cited Findings
- OSWorld's `run.py` supports `--observation_type` in {`screenshot`, `a11y_tree`, `screenshot_a11y_tree`, `som`}. — [OSWorld run.py](https://github.com/xlang-ai/OSWorld/blob/main/run.py)
- The in-VM server (`desktop_env/server/main.py`) imports `pyatspi` and builds the tree with `pyatspi.Registry.getDesktop(0)`. Screenshots come from `pyautogui.screenshot()` on Linux and `ImageGrab` elsewhere. — [OSWorld desktop_env/server/main.py](https://github.com/xlang-ai/OSWorld/blob/main/desktop_env/server/main.py)
- The OSWorld VM setup guide says: "we need to ensure that Ubuntu displays images using the Xorg protocol instead of Wayland. Since Wayland is typically the default setting for Ubuntu, we will need to manually change the settings", meaning "Ubuntu on Xorg" is selected and checked with `echo $XDG_SESSION_TYPE`. For headless use it installs `xserver-xorg-video-dummy` with a custom `xorg.conf` and runs `x11vnc -display :0 -rfbport 5900 -forever` as a systemd service. — [OSWorld desktop_env/server/README.md](https://github.com/xlang-ai/OSWorld/blob/main/desktop_env/server/README.md)
- OSWorld providers include VMware, VirtualBox, Docker (QEMU-in-Docker, with a VNC port 8006 web view) and AWS. — [OSWorld repo](https://github.com/xlang-ai/OSWorld)
- The Windows Agent Arena code and README reference UIA, pywinauto and uiautomation for the a11y tree, OmniParser and set-of-marks for grounding, and dockur/QEMU/KVM, with a web viewer on port 8006. — [microsoft/WindowsAgentArena](https://github.com/microsoft/WindowsAgentArena)

### Inferences
- OSWorld's explicit "switch to Xorg" instruction is the clearest public primary-source statement that agent tooling (pyautogui screenshots and input, x11vnc) presumes X11.

### Gaps
- macOSWorld and AndroidWorld were not examined in this pass. AndroidWorld presumably uses an Android emulator with screenshots and the Android a11y tree (unverified here).

## Wayland adoption and rationale for X11

### Takeaway
Hosted agent sandboxes in production remain X11 (Xvfb or Xorg-dummy). Wayland use is limited to (a) Cua's 2026 cua-driver, which targets real compositors (Hyprland, Sway, KWin, GNOME) through portals, libei, ext-screencopy or compositor plugins and needs a VM with DRM, and (b) small open-source projects for running agents on a user's Wayland desktop. The stated reason is tooling: xdotool and scrot depend on X11.

### Cited Findings
- The xdotool README warns that it relies on X11's XTEST and that much functionality does not work on Wayland. — [jordansissel/xdotool](https://github.com/jordansissel/xdotool)
- The `wdotool` project offers xdotool-compatible input on Wayland via libei and wlroots protocols. It is not a drop-in replacement and has no window API. — [cushycush/wdotool](https://github.com/cushycush/wdotool)
- An agenticos PR keeps an in-sandbox Xvfb, XFCE, xdotool and scrot desktop, noting that on a Wayland host scrot and xdotool reach only XWayland windows. — [vstorm-co/agenticos PR #2397](https://github.com/vstorm-co/agenticos/pull/2397)
- `agent-workspace-linux` offers an X11 or "native Wayland" agent display across several backends, with native Wayland "still maturing". — [agent-sh/agent-workspace-linux](https://github.com/agent-sh/agent-workspace-linux)
- A `wayland-computer-use` PyPI package exists. — [PyPI wayland-computer-use](https://pypi.org/project/wayland-computer-use/)
- Cua's driver treats "standard Wayland and the optional compositor-owned injection environment" as separate products. Mutation is refused on generic Wayland without exact compositor identity. — [trycua/cua libs/cua-driver docs](https://github.com/trycua/cua/tree/main/libs/cua-driver/docs)

### Inferences
- Moving an agent sandbox to Wayland means choosing a specific compositor and wiring capture (ext-image-copy-capture, wlr-screencopy, or portal ScreenCast via PipeWire) and input (libei, virtual-keyboard and virtual-pointer protocols, or a compositor plugin). This is per-compositor work, which is what Cua's driver does. A headless wlroots compositor (for example Sway with the headless backend, or cage) can avoid the DRM requirement, but no vendor documents doing this in production.
- None of the vendors studied publicly mention GPU-accelerated agent desktops. All documented stacks are CPU or software-rendered (Xvfb, Xorg-dummy). Kernel's Neko WebRTC encodes video, but GPU encoding is not documented.

### Gaps
- No public vendor discussion was found of migrating a production agent sandbox from X11 to Wayland, and no latency or GPU benchmarks were found.

## Presentation on phones: live video vs screenshots timeline vs DOM replay

### Takeaway
Three patterns appear. (1) A live interactive stream in an iframe: noVNC, WebRTC or CDP screencast. (2) A step timeline of screenshots with narration (OpenAI, Mariner). (3) Post-hoc replay as DOM/rrweb or video (MP4 or HLS). Explicit mobile support is thin. Browserbase documents mobile viewports and lack of mobile keyboard support, Browser Use documents fit-to-viewport, and Manus documents live viewing from its phone app.

### Cited Findings
- Browserbase: mobile viewport 360x800, and "Mobile keyboards aren't officially supported". — [Browserbase Live View](https://docs.browserbase.com/features/session-live-view)
- Browser Use: `fit=1` resizes the remote browser to the preview size for phone-width viewing. — [Browser Use live preview](https://docs.browser-use.com/cloud/browser/live-preview)
- Manus: the phone app can "watch the desktop live" and control it. — [Manus docs: desktop](https://manus.im/docs/features/desktop)
- ChatGPT agent: on-screen narration while working, and a phone notification on completion. — [Introducing ChatGPT agent](https://openai.com/index/introducing-chatgpt-agent/); [Help](https://help.openai.com/en/articles/11752874-chatgpt-agent)
- Mariner: live views, screen captures and written steps. — [TechCrunch 2025-05-20](https://techcrunch.com/2025/05/20/google-rolls-out-project-mariner-its-web-browsing-ai-agent/)
- rrweb DOM replay (Cloudflare, Hyperbrowser) is lightweight but misses canvas, WebGL and cross-origin iframes. — [Cloudflare session recording](https://developers.cloudflare.com/browser-run/features/session-recording/)

### Inferences
- For a full desktop (not just a browser), DOM replay does not apply, so phone viewing needs either a pixel stream (VNC or WebRTC) or a screenshot timeline. noVNC works in mobile browsers but has the lag Kernel reported. WebRTC's hardware video decoding on phones is the typical reason to prefer it, though no vendor states this explicitly.

### Gaps
- No vendor published phone-specific bandwidth, latency or touch-input mapping details for full-desktop streams.

## Windows apps via Wine on a Linux agent desktop

### Takeaway
No agent or computer-use product was found that runs Windows apps through Wine, Proton or CrossOver. Every vendor that supports Windows runs a real Windows VM (QEMU/KVM) or Windows Sandbox. Wine's Wayland driver has been enabled by default since Wine 10 (Jan 2025), and Wine 11 (2026-01-13) added clipboard and IME support. However, Wine still prefers winex11 whenever `DISPLAY` is set, so on Xvfb or XWayland, winex11 is what runs. No UIA/MSAA-to-AT-SPI bridge exists, so Wine apps give a Linux agent only pixels, with no accessibility tree. Office 365 is rated "will not run" by CodeWeavers.

### Cited Findings
- Agent products' Windows support uses real Windows. Kubernetes Agent Sandbox nests a Windows 11 VM in a Linux container and requires `/dev/kvm`. Cua offers a Windows Sandbox provider. Windows Agent Arena uses dockur/QEMU/KVM. No Wine-based agent sandbox appeared in searches. — [Agent Sandbox: Windows sandbox](https://agent-sandbox.sigs.k8s.io/docs/use-cases/examples/windows-sandbox/); [Cua blog: Windows sandbox](https://cua.ai/blog/windows-sandbox); [microsoft/WindowsAgentArena](https://github.com/microsoft/WindowsAgentArena)
- In Wine 10.0 (Jan 2025) the Wayland driver is "active by default", but "Wine 10.0 prefers the X11 driver if it has also been activated", and `DISPLAY` must be unset to force Wayland. — [heise: Wine 10.0](https://heise.de/-10252014)
- Wine 9.22 (Nov 2024) first listed the Wayland driver as "enabled in default configuration". — [GamingOnLinux](https://www.gamingonlinux.com/2024/11/wine-922-released-noting-the-wayland-driver-enabled-in-default-configuration)
- Wine 11.0 (2026-01-13) added clipboard support and input methods to the Wayland driver, which is still called "experimental", along with shaped and color-keyed windows. Drag-and-drop from Wayland apps into Wine is reported, with the direction inconsistent across sources. EGL became the default OpenGL backend on X11. The release also completed WoW64 and added NTSync. — [Wine 11.0 ANNOUNCE](https://raw.githubusercontent.com/wine-mirror/wine/wine-11.0/ANNOUNCE.md); [Phoronix](https://phoronix.com/news/wine-11.0-released); [Linuxiac](https://linuxiac.com/?p=205414)
- Accessibility history: Wine "has almost none of the internal MSAA or UIA hooks" (2011). In 2013 there was "no known way to make Wine apps work with Orca" without a large bridge. — [orca-list 2011](https://lists.gnome.org/archives/orca-list/2011-March/msg00266.html); [orca-list 2013](https://lists.gnome.org/archives/orca-list/2013-May/msg00077.html)
- Since 2022–2023 Wine has implemented `uiautomationcore`, including a default MSAA-to-UIA proxy provider (commit dated 2023-03-23) and WinEvent translation. This work runs inside Wine, for Windows-side UIA clients. — [wine-commits: MSAA proxy provider](https://list.winehq.org/mailman3/hyperkitty/list/wine-commits@winehq.org/thread/57NZWOR4XGQI2KAWRSDUPFFQ2BAMCKQQ)
- DXVK needs Vulkan; DXVK 2.x requires Vulkan 1.3. — [DXVK README](https://raw.githubusercontent.com/doitsujin/dxvk/master/README.md)
- Headless Wine with Xvfb in Docker exists as old community images, for example a Wine32 + Xvfb image last updated about 7 years ago. — [benjymous/docker-wine-headless](https://hub.docker.com/r/benjymous/docker-wine-headless)
- linuxserver's Selkies images can start Xvfb "without the GPU, so applications render on the CPU". — [linuxserver Selkies GPU docs](https://docs.linuxserver.io/selkies/user-guide/gpu/)
- CodeWeavers' compatibility database lists Microsoft Office 365 as "Installs, Will Not Run" in recent CrossOver (26.x). A Bottles developer reported running M365 via "Soda" on 2026-09-10; this is not upstream Wine. — [CodeWeavers compatibility: 365](https://www.codeweavers.com/compatibility?name=365); [It's FOSS](https://itsfoss.com/news/bottles-microsoft-365-early-look/); [WindowsForum caution](https://windowsforum.com/news/microsoft-365-on-linux-why-the-bottles-claim-needs-caution.444273/)

### Inferences
- In an Xvfb sandbox, Wine apps behave like any X11 client. xdotool, XTEST and x11vnc work unchanged, so X11 is the lower-risk host for Wine. On a Wayland-only compositor, winewayland.drv still lacks some features, and inputs would have to go through compositor-level injection (libei or a plugin).
- Without an AT-SPI bridge, the agent has no semantic tree for Wine apps. Bridging would require an in-prefix UIA client (for example a Windows-side helper that queries Wine's uiautomationcore and exports a tree), or the agent must rely on screenshots or set-of-marks via vision parsers such as OmniParser.
- DXVK and VKD3D in a GPU-less container would need lavapipe (Mesa software Vulkan). Whether it meets DXVK 2.x's Vulkan 1.3 requirement, and how fast it is, is unverified. Most office apps use GDI/D2D and do not need DXVK. WineD3D-on-llvmpipe is the usual fallback.

### Gaps
- No 2026 primary-source evaluation was found of a Wine-based agent sandbox, of lavapipe with DXVK in containers, or of an AT-SPI bridge for Wine.
- Per-app status for other productivity suites (WPS Office for Windows, older MS Office 2016 or 2013, Adobe) was not checked. WineHQ AppDB ratings should be consulted per app.

## Agent-friendliness of Linux computer-use environments (assessment and ranking)

### Takeaway
On Linux, the most agent-friendly environments combine X11 (Xvfb or Xorg-dummy), a light window manager, a programmatic action API (an HTTP or SDK layer over xdotool, XTEST or nut-js), screenshots, and preferably an AT-SPI a11y tree and a low-latency stream. No single open product has all of these. OSWorld has the richest observations, Kernel the best streaming, Cua the broadest action and observation drivers (including Wayland), and E2B and Daytona the easiest managed path. None documents GPU use.

### Cited Findings
- **OSWorld:** offers screenshot, a11y tree (pyatspi), combined, and set-of-marks observations, with pyautogui actions. It runs a full Ubuntu GNOME VM forced onto Xorg, with an x11vnc view. — [OSWorld run.py](https://github.com/xlang-ai/OSWorld/blob/main/run.py); [server/README](https://github.com/xlang-ai/OSWorld/blob/main/desktop_env/server/README.md)
- **Kernel kernel-images:** its HTTP API has `/computer/screenshot`, `click_mouse`, `move_mouse`, `drag_mouse`, `scroll`, `type`, `press_key`, `clipboard/read|write` and `batch`, implemented with xdotool. It uses Xorg-dummy with openbox and Neko WebRTC ("much faster than VNC"), plus CDP for Chromium. It is Apache-2.0 and self-hostable via Docker or unikernel. — [kernel/kernel-images](https://github.com/kernel/kernel-images)
- **Cua:** the Rust `cua-driver` has Linux X11 (XTEST) and Wayland (libei, ext-screencopy, portal, Hyprland/KWin/Sway) backends, plus AT-SPI-based element identity (`AtspiNode`). A separate `som` package does set-of-marks. Images include Xfce/TigerVNC/noVNC, KasmVNC, QEMU and Hyprland VMs. — [trycua/cua](https://github.com/trycua/cua)
- **E2B Desktop:** has SDK actions (`screenshot`, clicks, `write`, stream URL) on Xvfb + Xfce + xdotool/scrot + x11vnc/noVNC. It runs on Firecracker microVMs (8 vCPU / 8 GB template) and is open-source with a managed service. — [e2b-dev/desktop](https://github.com/e2b-dev/desktop)
- **Daytona:** `computer_use` exposes mouse, keyboard, screenshot and process management (Xvfb, xfce4, x11vnc, novnc) with per-process logs. — [Daytona Computer Use](https://www.daytona.io/docs/en/computer-use)
- **Bytebot:** a REST action set (`move_mouse`, `click_mouse`, `drag_mouse`, `scroll`, `type_text`, `paste_text`, `press_keys`, `screenshot`, `application`, `read_file`/`write_file`) via nut-js on Xvfb 1280x960 + XFCE + x11vnc/websockify, with takeover in the web UI. It is a self-hosted Docker Compose deployment. — [bytebot supervisord.conf](https://github.com/bytebot-ai/bytebot/blob/main/packages/bytebotd/root/etc/supervisor/conf.d/supervisord.conf); [computer-use.service.ts](https://github.com/bytebot-ai/bytebot/blob/main/packages/bytebotd/src/computer-use/computer-use.service.ts)
- **Anthropic computer-use-demo:** shells out to xdotool and gnome-screenshot/scrot on Xvfb + mutter + tint2 at XGA, with noVNC. It is a reference demo, not a hardened service. — [anthropic-quickstarts computer-use-demo](https://github.com/anthropics/anthropic-quickstarts/tree/main/computer-use-demo)
- Latency: Kernel states noVNC is "super laggy with any JS-heavy website". No vendor publishes ms figures. — [HN 44510778](https://news.ycombinator.com/item?id=44510778)

### Inferences
Ranked for a Linux-desktop-first, self-hosted agent product. This ranking is my judgment from the evidence above.

1. **Cua (trycua)**: the most complete agent-facing driver layer. It covers XTEST and Wayland input and capture, AT-SPI element identity, set-of-marks, multiple runtimes (container, QEMU, Hyprland VM) and is self-hostable. On the downside it is complex, generic Wayland is refused for mutation, and the Wayland images need DRM/VM.
2. **Kernel kernel-images**: the best viewing and latency story (WebRTC via Neko, read-only toggle, resize, clipboard) and a clean HTTP action API, all self-hostable. On the downside it is browser-centric (Chromium plus openbox, not a full desktop), has no a11y tree for desktop apps (CDP gives DOM for web), and needs TURN for WebRTC.
3. **OSWorld-style VM**: the richest observations (a11y tree via AT-SPI, set-of-marks) and a realistic full GNOME desktop. On the downside it uses heavy VMs and is designed for evaluation, not product serving, with a VNC-only view.
4. **E2B Desktop / Daytona**: the simplest managed SDKs with fast microVM or sandbox startup and a full Xfce desktop, but noVNC latency and no a11y tree. E2B's template is open, so it can be self-hosted.
5. **Bytebot**: a good turnkey self-hosted full desktop with a broad REST action set and takeover UI, but noVNC, no a11y tree and Xvfb at a fixed resolution.
6. **Anthropic computer-use-demo**: the canonical minimal reference. It is best used as a template, not run as-is.

Cross-cutting points:
- X11 still wins on reliability, because xdotool and XTEST are deterministic and work without a compositor or GPU.
- A11y trees (AT-SPI) are the biggest observation-quality differentiator, and only OSWorld and Cua implement them on Linux.
- WebRTC is the only documented latency improvement over noVNC.
- A combined design would be Xvfb or Xorg-dummy, a light WM, XTEST or xdotool actions behind an HTTP API, an AT-SPI tree plus set-of-marks, and Neko-style WebRTC for viewing, with Wayland as a later option following Cua's per-compositor approach.

### Gaps
- No vendor publishes quantitative latency, frame-rate or GPU data for agent desktops, so the ranking is qualitative.
- The E2B and Daytona backend streaming implementations (beyond noVNC packages) and their GPU options were not verified.
