# Amazon DCV Wayland support (DCV 2026.0) and the earlier X11 design

Research date: 2026-12-05. Main sources: AWS DCV Administrator Guide (docs.aws.amazon.com / docs.amazonaws.cn mirror), AWS What's New, NI SP partner blog, one GitHub issue from a DCV integrator (EPAM cloud-pipeline), Red Hat / GNOME / Fedora pages on X11 removal.

Overall: AWS documents **what** is supported (distros, GNOME+GDM only, virtual sessions only, one session per user, systemd autostart, EGL checks), but **not how** capture and input work under Wayland. Nothing official mentions PipeWire, xdg-desktop-portal, libei, Mutter ScreenCast/RemoteDesktop D-Bus APIs, dmabuf, or a DCV compositor. Those internals are **unknown** below.

---

## 1. Exact release notes for DCV 2026.0 / 2026.x about Wayland; supported OS; preview or limitation notes

### Takeaway
DCV 2026.0-24952 (October 13, 2026) is the first release with Wayland. The release note reads: "Support for RHEL 10, Rocky Linux 10, CentOS 10, and Ubuntu 26.04 (virtual sessions) based on Wayland." DCV 2026.0-25174 (October 28, 2026) adds "Support for Amazon Linux 2027", which the docs install through the Wayland path. The release notes contain no "preview" label. The limitations appear on the admin-guide pages, not in the release notes.

### Cited Findings
- Release notes, **DCV 2026.0-24952 — October 13, 2026**. Build numbers: nice-dcv-server 24952, nice-dcv-client (Windows) 13455, nice-dcv-viewer (macOS/Linux) 14405, nice-dcv-web-viewer 24952, nice-xdcv 714, nice-dcv-gl 1122, nice-dcv-gltest 371, nice-dcv-simple-external-authenticator 300. New features, quoted exactly: "Support for RHEL 10, Rocky Linux 10, CentOS 10, and Ubuntu 26.04 (virtual sessions) based on Wayland." The release also lists a new native macOS client (macOS 14+), a renewed Linux client UX, a minimize button in the full-screen toolbar, gamepad on the macOS client, URL redirection on Windows hosts, printer preferences redirection, "H.264 frame slice support, with multithreaded slice software decoding on the Linux and macOS clients", DCV EC2 licensing in the AWS European Sovereign Cloud, and macOS 27 server on EC2 Mac. Changes, quoted exactly: "Support for Amazon Linux 2 was discontinued." "The Windows client requires the Microsoft Visual C++ Redistributable version 14.50 or later (Visual Studio 2026)." — [DCV release notes](https://docs.aws.amazon.com/dcv/latest/adminguide/doc-history-release-notes.html)
- Release notes, **DCV 2026.0-25174 — October 28, 2026**. Builds: nice-dcv-server 25174, Windows client 14158, macOS/Linux viewer 14555, web viewer 25174, nice-xdcv 715, nice-dcv-gl 1124, gltest 372, simple-external-authenticator 301. New features: "Support for Amazon Linux 2027." Changes: "Bug fixes and security improvements." — [DCV release notes](https://docs.aws.amazon.com/dcv/latest/adminguide/doc-history-release-notes.html)
- No Wayland items appear in the earlier 2025 releases: 2025.0-20103 (Oct 22, 2025), 2025.0-20177 (Nov 11, 2025, macOS server), and 2025.0-21744 (Apr 1, 2026, macOS 26). — [DCV release notes](https://docs.aws.amazon.com/dcv/latest/adminguide/doc-history-release-notes.html)
- AWS What's New (October 2026), titled "Amazon DCV releases version 2026.0 with RHEL 10 support and new clients". It says 2026.0 "is now available, adding support for RHEL 10, Rocky Linux 10, CentOS 10, and Ubuntu 26.04" and lists "Linux hosts and sessions running on the modern Wayland display server" as a key feature. It does not mention console or virtual sessions. — [AWS What's New](https://aws.amazon.com/about-aws/whats-new/2026/10/amazon-dcv-2026-0/); China-region mirror titled "...with Wayland support and new clients": [amazonaws.cn](https://www.amazonaws.cn/en/new/2026/amazon-dcv-releases-version-2026-with-wayland-support-and-new-clients/)
- Current Linux server OS list in the admin guide: Amazon Linux 2023, Amazon Linux 2027, CentOS Stream 9, CentOS Stream 10, RHEL 8.x, 9.x, 10.x, SUSE Linux Enterprise 15 SP6+, Rocky Linux 8.5+, 9, 10, Ubuntu 22.04, 24.04, 26.04. Architectures are x86-64 and ARM64 (ARM64 on EC2 only, and not on SLES 15). — [Understanding Amazon DCV Servers](https://docs.aws.amazon.com/dcv/latest/adminguide/servers.md)
- How the guide splits Linux by display stack:
  - The Wayland installation page covers only Amazon Linux 2027, RHEL/CentOS/Rocky Linux 10, and Ubuntu 26.04, each on x86-64 and ARM64. — [Installing the DCV Server on Linux with Wayland](https://docs.aws.amazon.com/dcv/latest/adminguide/setting-up-installing-linux-wayland-installation.html)
  - The X11 installation page covers AL2023, RHEL/CentOS/Rocky 8 and 9, SLES 15, and Ubuntu 22.04/24.04. — [Installing the DCV Server on Linux with X11](https://docs.aws.amazon.com/dcv/latest/adminguide/setting-up-installing-linux-server.html)
- Partner NI SP: "DCV 2026.0 runs virtual sessions on Wayland, the display stack the major enterprise Linux distributions are moving to." It also says "DCV also works great on AlmaLinux 10". AlmaLinux 10 is not on AWS's official list. — [NI SP blog](https://www.ni-sp.com/amazon-dcv-2026-0-whats-new/)

### Inferences
- Ubuntu 24.04 stays on the X11 path, using Xorg or Xdcv with GDM's Wayland disabled. Wayland is used only where the distro has no Xorg session (EL10, Ubuntu 26.04, AL2027). In practice, Wayland support is a per-distro split, not a choice between modes on the same distro.
- The What's New wording, "Linux hosts and sessions running on ... Wayland", is looser than the release note's "(virtual sessions)". The release note and admin guide are more precise and say virtual only.

### Gaps
- I found no "preview" or "beta" label, and no separate "known limitations for Wayland" page. The limitations are spread across the pages cited in Q2 and Q5.
- I could not confirm whether any 2026.x release after 25174 exists. None was listed as of this research date.

---

## 2. Console vs virtual sessions under Wayland; how virtual sessions work without Xdcv; multi-user

### Takeaway
Under Wayland, DCV supports **virtual sessions only**, with **GNOME + GDM only** and **one virtual session per user (enforced)**. There is no Xdcv and no dcv-gl package for the Wayland distros. Automatic console sessions do not apply; AWS documents a systemd unit that runs `dcv create-session --type virtual` instead. One integrator reports that a Wayland virtual session starts at a GDM login screen inside the stream. That suggests DCV drives a GDM-managed, per-user headless GNOME session rather than its own X server. AWS does not document the mechanism.

### Cited Findings
- Wayland prerequisites page: "With Wayland, Amazon DCV supports virtual sessions only." "With the Wayland display protocol, Amazon DCV works only with the GNOME desktop environment and the GDM desktop manager." Setup steps:
  - Install GNOME with `dnf group install "Desktop"` (AL2027), `"Server with GUI"` (RHEL/CentOS/Rocky 10), or `apt install ubuntu-desktop` (Ubuntu 26.04).
  - Set `graphical.target` as default and start it with `systemctl isolate`.
  - Install `egl-utils` (EL/AL) or `mesa-utils` (Ubuntu).
  — [Wayland prerequisites (amazonaws.cn mirror)](https://docs.amazonaws.cn/en_us/dcv/latest/adminguide/setting-up-installing-linux-wayland-prerequisites.md); [docs.aws.amazon.com version](https://docs.aws.amazon.com/dcv/latest/adminguide/setting-up-installing-linux-wayland-prerequisites.html)
- Sessions overview table: console sessions are supported on "Windows, Linux with X11, and macOS servers". Notes: "On Linux with Wayland, only virtual sessions are supported." "For virtual sessions on Linux with X11, Amazon DCV starts an X server instance, `Xdcv`..." On per-user resources: "On Linux with Wayland, this limit is enforced: only one virtual session per user is allowed." — [Understanding Amazon DCV sessions](https://docs.aws.amazon.com/en_us/dcv/latest/adminguide/managing-sessions-intro.html)
- Starting sessions: "On Linux with Wayland, console sessions are not supported, so automatic console sessions can't be created." The documented workaround is a systemd unit `dcv-automatic-virtual-session.service` (`After=dcvserver.service graphical.target`, `ExecStart=/usr/bin/dcv create-session --type virtual --owner <owner> <id>`, `WantedBy=graphical.target`). — [Starting Amazon DCV sessions](https://docs.aws.amazon.com/dcv/latest/adminguide/managing-sessions-start.html)
- The Wayland installation page for EL10 / Ubuntu 26.04 / AL2027 lists these packages: nice-dcv-server, nice-dcv-web-viewer (optional), USB drivers via DKMS (optional), pulseaudio-utils for mic (optional), and "If you need to use SSO with system auth": `nice-dcv-gnome-shell-extension-2026.0.81`. Unlike the X11 page, it has **no** nice-xdcv or nice-dcv-gl step. Ubuntu 26.04 also needs `usermod -aG video dcv`. — [Installing on Linux with Wayland](https://docs.aws.amazon.com/dcv/latest/adminguide/setting-up-installing-linux-wayland-installation.html)
- The GNOME Shell extension is open source (GPLv2) at aws/dcv-gnome-shell-extension. Its README describes it as "A GNOME Shell extension to provide functionalities required by Amazon DCV" and lists one feature, Single Sign On. Its last GitHub release, v42.2 (2022), says "Implement screenshield unlocking". — [aws/dcv-gnome-shell-extension](https://github.com/aws/dcv-gnome-shell-extension); [releases](https://github.com/aws/dcv-gnome-shell-extension/releases)
- Integrator report (EPAM cloud-pipeline issue #4887, a proposal tested in a privileged container on Rocky Linux 10.2, not AWS documentation):
  - "Rocky Linux 10 (and RHEL 10) has no X11 desktop". Xorg, Xvfb, Xvnc, and Xfce are unavailable even from EPEL 10, and GNOME 49 "Server with GUI" is Wayland-only.
  - The el10 tarball contains nice-dcv-server, nice-dcv-web-viewer, and nice-dcv-gnome-shell-extension, with "no nice-xdcv for el10".
  - A Wayland session "starts at the GDM login screen". DCV can log in there only with a password (`authentication="system"`). With external auth tokens it fails with "Cannot trigger credential provider without auth data".
  - DCV "does not support `--init` on Wayland". `os-auto-lock=false` was needed because GNOME locks the session when the last client disconnects.
  - "Each user gets one virtual session on Wayland."
  - Tested result: the web client reached the GDM greeter, then the GNOME 49 desktop.
  — [epam/cloud-pipeline #4887](https://github.com/epam/cloud-pipeline/issues/4887)

### Inferences
- Under Wayland, a "virtual session" appears to be a per-user GNOME session launched through GDM, not on a physical seat. The user logs in at a remote GDM greeter, and the DCV GNOME Shell extension handles SSO/unlock. This looks like GNOME's own remote-login model (GDM remote displays plus a headless gnome-shell per user, as used by gnome-remote-desktop's "remote login"). This is an inference from the greeter behaviour, the GNOME+GDM-only requirement, the per-user limit, and the missing Xdcv. AWS has not documented it.
- The one-session-per-user rule is consistent with GNOME/systemd-logind's one graphical session per user (per-user D-Bus, per-user gnome-shell). The X11 docs already warned about shared per-user D-Bus; under Wayland that limit becomes hard.
- `--init` custom desktop scripts do not work. This follows from DCV no longer spawning the desktop itself; GDM/gnome-session does.

### Gaps
- It is not documented whether DCV uses GDM's remote-display D-Bus API, `gnome-shell --headless`, or something else to create the session. The same goes for whether gnome-remote-desktop is involved.
- It is not documented whether console sessions (capturing the physical seat's Wayland session) are planned.
- Session Manager / Connection Gateway behaviour with Wayland hosts was not researched in depth.

---

## 3. Capture and input-injection mechanism under Wayland; permission prompts; restore tokens; headless operation

### Takeaway
**Unknown.** No AWS document, blog, or release note says whether DCV uses PipeWire, the xdg-desktop-portal ScreenCast/RemoteDesktop portals, Mutter's private `org.gnome.Mutter.ScreenCast` / `org.gnome.Mutter.RemoteDesktop` D-Bus APIs, libei, or a compositor of its own. No permission prompts or restore tokens are documented. The GNOME-only requirement plus a GNOME Shell extension point to GNOME/Mutter-specific APIs rather than the generic portals, but this is unverified.

### Cited Findings
- The Wayland docs mention only GNOME/GDM, EGL checks (`eglinfo -p surfaceless`, `eglinfo -p gbm`), the GNOME Shell extension (SSO), and the `video` group for the `dcv` user on Ubuntu 26.04. They do not mention PipeWire, portals, or libei. — [Wayland prerequisites](https://docs.amazonaws.cn/en_us/dcv/latest/adminguide/setting-up-installing-linux-wayland-prerequisites.md); [Wayland installation](https://docs.aws.amazon.com/dcv/latest/adminguide/setting-up-installing-linux-wayland-installation.html)
- The Wayland post-installation checks page covers only port reachability and DEB signature checks. It has no Wayland-specific diagnostic; the X11 path has `dcvgldiag`. — [Wayland post-installation checks](https://docs.aws.amazon.com/dcv/latest/adminguide/setting-up-installing-linux-wayland-post-installation-checks.html)
- For comparison, how other projects remote a headless GNOME on Wayland (developer reports, not DCV):
  - Mutter's `org.gnome.Mutter.ScreenCast` produces PipeWire streams, and `RecordVirtual`, linked to a `RemoteDesktop` session, creates a virtual monitor.
  - Headless GNOME Shell 50 can run without a physical seat.
  - FreeRDP and xrdp have Mutter backends that wait for `org.gnome.Mutter.RemoteDesktop` on the session bus.
  — [FreeRDP PR #14006](https://github.com/FreeRDP/FreeRDP/pull/14006); [xrdp PR #3904](https://github.com/neutrinolabs/xrdp/pull/3904); [Phoronix: GNOME 40 headless backend & virtual monitors](https://www.phoronix.com/news/GNOME-40-Headless-Virtual)

### Inferences
- Because DCV supports only GNOME and needs no user interaction to start, it most likely uses the Mutter D-Bus APIs (ScreenCast plus RemoteDesktop, with input via RemoteDesktop notify-* calls or libei through `ConnectToEIS`) from a privileged per-session agent. That is the same mechanism gnome-remote-desktop uses, and it avoids portal permission dialogs and restore tokens. This is an informed guess only; mark it **unverified**.

### Gaps
- PipeWire vs other capture path: not documented.
- Portal vs Mutter-private API: not documented.
- libei vs RemoteDesktop notify calls for input: not documented.
- Permission prompts or restore tokens: not documented, and no user reports found.
- Clipboard, multi-monitor, resolution resizing, and cursor handling under Wayland: not documented. The general feature table does not distinguish X11 from Wayland.

---

## 4. GPU: NVIDIA/AMD under Wayland, hardware encode path

### Takeaway
On Wayland, GPU rendering is the GNOME/Mesa/vendor **EGL/GBM** stack. Verification uses `eglinfo -p gbm` for hardware and `eglinfo -p surfaceless` for software. Hardware encode still requires NVENC with compute capability 3.5 or higher (or AMD AMF), otherwise DCV falls back to software. GPU sharing via **dcv-gl is X11-only** (it needs Xdcv and an X server, and is not packaged for EL10). Whether frames travel zero-copy via dmabuf is **not documented**.

### Cited Findings
- Wayland prerequisites:
  - Non-GPU servers: verify Mesa OpenGL with `eglinfo -p surfaceless`.
  - NVIDIA: install drivers. Hardware video encoding requires NVENC and compute capability 3.5 or higher, "otherwise, encoding falls back to software". Verify hardware OpenGL with `eglinfo -p gbm`.
  - AMD: install AMD drivers on supported instances such as G4ad.
  — [Wayland prerequisites](https://docs.amazonaws.cn/en_us/dcv/latest/adminguide/setting-up-installing-linux-wayland-prerequisites.md)
- Server requirements: "An NVIDIA or AMD GPU is required for hardware-based video encoding... NVIDIA GPUs require NVENC... compute capabilities >= 3.5... AMD GPUs require Advanced Media Framework (AMF) for Linux..." Also: "An NVIDIA GPU is required for GPU sharing across virtual sessions. Only console sessions are supported on Linux servers with AMD GPUs." — [Understanding Amazon DCV Servers](https://docs.aws.amazon.com/dcv/latest/adminguide/servers.md)
- GPU sharing prerequisites: "Install the Amazon DCV `dcv-gl` and `nice-Xdcv` packages", the official NVIDIA driver (open-source NVIDIA drivers aren't supported), and a running X server with `xorg.conf`. Configuration uses `gl-displays = [':0.0', ...]`. — [Enabling GPU sharing](https://docs.aws.amazon.com/dcv/latest/adminguide/manage-gpu.html)

### Inferences
- Under Wayland, gnome-shell/Mutter renders directly on the GPU through KMS/GBM/EGL, so applications get GPU acceleration natively (Wayland EGL/Vulkan, or Xwayland for X11 apps) without dcv-gl's GL interposition. This is why the Wayland docs check `eglinfo -p gbm` instead of `glxinfo` on `:0`.
- There is a documentation contradiction. The general requirements say AMD GPUs support **console sessions only** on Linux, but Wayland supports only **virtual** sessions, and the Wayland prerequisites still tell you to install AMD drivers on G4ad. The status of AMD-GPU Wayland virtual sessions is ambiguous. The requirements table may be outdated X11 wording.
- How many concurrent per-user GNOME sessions can share one GPU under Wayland, without dcv-gl, is not documented. Mutter headless sessions would each open the render node, but this is unverified.

### Gaps
- dmabuf zero-copy from the compositor into NVENC/AMF: not documented.
- NVIDIA open-kernel-module vs proprietary requirements on Wayland: not documented.
- Multi-GPU selection on Wayland (no `gl-displays` equivalent): not documented.

---

## 5. Limitations of Wayland vs X11 (as documented)

### Takeaway
Compared with X11, the documented Wayland limitations are: no console sessions; GNOME+GDM only; one virtual session per user; no `--init` custom desktop scripts (community report); no Xdcv or dcv-gl GPU sharing; no automatic-console-session config (use systemd); no Wayland-specific diagnostics. LightDM is unsupported in general.

### Cited Findings
- Virtual only, GNOME+GDM only. — [Wayland prerequisites](https://docs.aws.amazon.com/dcv/latest/adminguide/setting-up-installing-linux-wayland-prerequisites.html)
- One virtual session per user, enforced. Console sessions only on "Linux with X11". — [Understanding Amazon DCV sessions](https://docs.aws.amazon.com/en_us/dcv/latest/adminguide/managing-sessions-intro.html)
- No automatic console session; systemd workaround. — [Starting Amazon DCV sessions](https://docs.aws.amazon.com/dcv/latest/adminguide/managing-sessions-start.html)
- No nice-xdcv or nice-dcv-gl install steps on the Wayland distros. — [Installing on Linux with Wayland](https://docs.aws.amazon.com/dcv/latest/adminguide/setting-up-installing-linux-wayland-installation.html)
- `--init` unsupported on Wayland, GDM greeter login inside the session, external auth tokens can't log in to GNOME, auto-lock on disconnect. — [epam/cloud-pipeline #4887](https://github.com/epam/cloud-pipeline/issues/4887) (community, not AWS)
- "LightDM isn't supported with Amazon DCV." — [Linux X11 prerequisites](https://docs.aws.amazon.com/dcv/latest/adminguide/setting-up-installing-linux-prereq.html)

### Inferences
- Wayland support targets GNOME desktops on enterprise distros that no longer ship Xorg. Workloads that need KDE, Xfce, custom `--init` desktops, many sessions per user, or dcv-gl-style GPU sharing will stay on EL9, Ubuntu 24.04, or AL2023 with X11 while those remain supported.

### Gaps
- No official, complete feature-parity matrix for X11 vs Wayland (USB, smart card, printing, clipboard, audio, stylus, multi-monitor). The features table does not split by display server.

---

## 6. Background: DCV on X11 before 2026.0, and why AWS added Wayland

### Takeaway
Before 2026.0 the docs said: "Amazon DCV doesn't support the Wayland protocol". GDM users had to set `WaylandEnable=false`. Console sessions captured the real Xorg `:0` (NVIDIA via `nvidia-xconfig`, or the Xdummy driver on non-GPU hosts). Virtual sessions ran a per-session `Xdcv` X server, with optional `dcv-gl` to share the GPU. RHEL 10 removed the Xorg server (Xwayland only), and upstream GNOME disabled (49) and then removed (50) the X11 session. Without a Wayland path, DCV could not host a GNOME desktop on EL10 or Ubuntu 26.04.

### Cited Findings
- X11 prerequisites (current page for AL2023, EL8/9, SLES 15, Ubuntu 22.04/24.04): "Amazon DCV doesn't support the Wayland protocol. If you're using the GDM desktop manager, you must disable the Wayland protocol." This is done by setting `WaylandEnable=false` in `/etc/gdm/custom.conf`. "If you intend to use a console session or GPU sharing, you must ensure that your Linux server has a properly configured and running X server... If you intend to use virtual sessions without GPU sharing, you don't need an X server." The page also covers NVIDIA `nvidia-xconfig --preserve-busid --enable-all-gpus` and Xdummy for non-GPU console sessions. — [Linux X11 prerequisites](https://docs.aws.amazon.com/dcv/latest/adminguide/setting-up-installing-linux-prereq.html)
- Session model on X11. Console: "Amazon DCV directly captures the content of the desktop screen", one per server, root-only, direct GPU access. Virtual: "Amazon DCV starts an X server instance, `Xdcv`, and runs a desktop environment inside the X server... a new dedicated X server instance for each virtual session". GPU-accelerated OpenGL in virtual sessions "requires the DCV-GL package". Console and virtual sessions can't run simultaneously. — [Understanding Amazon DCV sessions](https://docs.aws.amazon.com/en_us/dcv/latest/adminguide/managing-sessions-intro.html)
- Red Hat: "we've decided to remove Xorg server and other X servers (except Xwayland) from RHEL 10 and the following releases." — [Red Hat blog: RHEL 10 plans for Wayland and Xorg server](https://www.redhat.com/en/blog/rhel-10-plans-wayland-and-xorg-server). The GNOME-on-Xorg session (gnome-session-xsession) was dropped for RHEL 10. — [RHEL Jira RHEL-45697](https://issues.redhat.com/browse/RHEL-45697)
- GNOME/Fedora: the upstream target is "to drop it for GNOME 50, with it being disabled by default at compile time for GNOME 49". — [Fedora Change: WaylandOnlyGNOME](https://fedoraproject.org/wiki/Changes/WaylandOnlyGNOME). The GNOME developer FAQ says only the GNOME-on-Xorg session goes away and "This does not affect XWayland". — [GNOME blog: X11 Session Removal FAQ (June 2025)](https://blogs.gnome.org/alatiera/2025/06/). Ubuntu 25.10 and Fedora 43 dropped the GNOME X11 session. — [The Register](https://www.theregister.com/2025/06/12/ubuntu_2510_to_drop_x11/)
- Integrator: on RL10, "Cannot install system prerequisites for DCV" with the old X11/Xfce setup. The el9 build installs on RL10 but needs an X11 desktop that RL10 lacks. — [epam/cloud-pipeline #4887](https://github.com/epam/cloud-pipeline/issues/4887)
- NI SP frames the change as following "the display stack the major enterprise Linux distributions are moving to." — [NI SP blog](https://www.ni-sp.com/amazon-dcv-2026-0-whats-new/)

### Inferences
- The release-note wording ties Wayland exactly to the distros without Xorg sessions: EL10, Ubuntu 26.04 (GNOME 50), and AL2027. That strongly suggests the change was driven by the distros removing X11 rather than being an optional modernisation.
- GNOME's own answer to headless multi-user remote login is gnome-remote-desktop (RDP) with GDM remote login and headless gnome-shell sessions. DCV's Wayland design (GDM greeter in the stream, GNOME only, one session per user) looks architecturally similar, but AWS does not say whether it builds on gnome-remote-desktop or the same Mutter/GDM interfaces.

### Gaps
- AWS has not published a blog or statement giving its rationale for Wayland.
- GNOME 50's final shipped status (X11 session code removed) was not confirmed by a GNOME 50 release-notes source in this research. The cited sources are 2025 plans. The EPAM report confirms GNOME 49 on RL10 is Wayland-only.
- A detailed comparison of gnome-remote-desktop's headless remote-login architecture with DCV's was not researched here.
