# Wayland protocols, compositors and the accessibility stack for an AI "computer use" agent on a headless Wayland desktop

Research date: 2026-12-05. Compositor support tables were read from wayland.app on that date. Older items carry their dates. The research budget was about 20 tool calls, so some items are in Gaps. Several are things that are widely believed but were not checked in this session.

## 1. Screen capture: ext-image-copy-capture-v1 / ext-image-capture-source-v1, wlr-screencopy, portal ScreenCast + PipeWire, dmabuf

### Takeaway
ext-image-copy-capture-v1 is the standard Wayland capture protocol. It is still in wayland-protocols *staging*. It supports shm and dmabuf buffers, damage tracking and cursor sessions. wlroots-family compositors and several newer compositors implement it. Mutter, KWin, Weston and Cage do not. KDE has explicitly refused it in favor of portals. For GNOME/KDE, capture goes through xdg-desktop-portal ScreenCast/PipeWire or private D-Bus APIs. Choosing between a wlroots-family compositor and GNOME/KDE therefore largely decides which capture path you use.

### Cited Findings
- ext-image-copy-capture-v1 was merged into wayland-protocols staging in August 2024 as the successor to wlr-screencopy-unstable-v1. — [Phoronix](https://phoronix.com/news/Wayland-Merges-Screen-Capture); [Andri Yngvason, "Making a Wayland Screen Capturing Protocol"](https://hn.jakechampion.name/reader/https://andri.yngvason.is/making-a-wayland-screen-capturing-protocol.html)
- Stage is "Staging", version 1. Compatible changes come with a version bump, and incompatible changes need a new major version. — [wayland.app ext-image-copy-capture-v1](https://wayland.app/protocols/ext-image-copy-capture-v1)
- Mechanics: the session advertises `shm_format`, `dmabuf_format` and `dmabuf_device`, followed by `buffer_size` and `done`. The client creates a frame, then `attach_buffer`, `damage_buffer` and `capture`. The compositor replies with `transform`, `damage`, `presentation_time`, then `ready` or `failed`. The first frame always carries full damage. `create_pointer_cursor_session` provides cursor enter/leave/position/hotspot. The `paint_cursors` option composites the cursor into frames. `stopped` ends the session. **dmabuf (GPU-side) capture is therefore part of the protocol.** — [wayland.app](https://wayland.app/protocols/ext-image-copy-capture-v1)
- wayland.app support matrix (snapshot 2026-12): **supported** by COSMIC 1.11.0, flakewm 3.0.5, Hyprland 0.57.2, Jay 1.14.0, Labwc 0.20.2, Mango 0.16.3, Mir 2.26, Pila 0.5.1, phoc 0.55, river 0.5.0, Sway 1.11, Treeland 0.8.0. **Not supported**: Cage 0.3.0, GameScope 3.17.0, KWin 6.7, Louvre 2.14.1, Muffin 6.7.4, Mutter 51, niri 26.04, Qtile 0.37.1, Wayfire 0.9.0, Weston 15.0.1. — [wayland.app](https://wayland.app/protocols/ext-image-copy-capture-v1)
- wlroots implements the source side (`wlr_ext_output_image_capture_source_manager_v1_create`). — [wlroots docs](https://wlroots-baa023.pages.freedesktop.org/wlr/types/wlr_ext_image_capture_source_v1.h.html)
- wlroots 0.20 (released 2026-03-26) added *foreign toplevel* support for ext-image-capture-source-v1, i.e. per-window capture. Sway 1.12 (2026-05) added capture of individual windows. Labwc 0.20 has initial, partial toplevel capture. — [Phoronix wlroots 0.20](https://www.phoronix.com/news/wlroots-0.20-Sway-1.12-rc1); [Phoronix Sway 1.12](https://phoronix.com/news/sway-1.12-released); [Linuxiac Labwc 0.20](https://linuxiac.com/labwc-0-20-wayland-compositor-released-with-wlroots-0-20-support/)
- Mir lists `ext_image_copy_capture_manager_v1` as required for whole-output screencasting. — [Canonical Mir docs](https://canonical.com/mir/docs/2.31/configuring/how-to/enable-screencasting/)
- **KDE refused the protocol** in bug 513785 (filed 2025-12-24, resolved INTENTIONAL). David Edmundson (2025-12-25): "Our priority is portals and improving this experience… Supporting two methods fragments this, we won't be adding this." He said KDE and upstream are working on the friction of having to accept a portal prompt every time. The reporter's complaints were that the Screenshot portal writes to a file on disk (latency) and that ScreenCast needs a PipeWire stream. — [KDE bug 513785](https://bugs.kde.org/show_bug.cgi?id=513785)
- KWin has a private ScreenShot2 D-Bus interface. kwin-mcp measures about 30–70 ms per screenshot through it, inside a `kwin_wayland --virtual` session. — [DEV.to kwin-mcp](https://dev.to/bhyoo/building-an-mcp-server-for-linux-desktop-gui-automation-on-wayland-30b2)
- On headless Mutter, WayDriver takes PNG screenshots and VP8/WebM recordings from PipeWire (Mutter ScreenCast). — [waydriver README](https://docs.rs/crate/waydriver/latest)
- Client libraries: libwayshot (Rust) and the wlr-capture crate use ext-image-copy-capture-v1. — [libwayshot](https://docs.rs/crate/libwayshot/latest/source/src/lib.rs); [wlr-capture](https://docs.rs/wlr-capture)
- Portal ScreenCast/RemoteDesktop persistence: `persist_mode` 0 = none, 1 = while the app runs, 2 = until revoked. `restore_token` is returned by `Start()` and is **single-use**, so a new token must be stored after each start. If restore fails, the user is prompted again. — [xdg-desktop-portal RemoteDesktop docs](https://flatpak.github.io/xdg-desktop-portal/docs/doc-org.freedesktop.portal.RemoteDesktop.html)

### Inferences
- For a custom or self-hosted headless compositor, ext-image-copy-capture-v1 with dmabuf buffers is the right primitive. It supports zero-copy GPU readback, damage tracking for cheap diffs between frames, and per-window capture via the toplevel capture source.
- On GNOME or KDE, an agent must use either the portal (prompts, restore tokens, PipeWire stream plumbing) or compositor-private D-Bus (Mutter ScreenCast directly, KWin ScreenShot2). In a self-owned isolated session with a private D-Bus, these private interfaces avoid prompts. This is what WayDriver and kwin-mcp do.
- Portals in a headless container need a portal backend plus a permission store. An agent owning the session can just call the compositor's D-Bus API directly and skip the portal.

### Gaps
- No primary source checked for: grim's current backend (it historically used wlr-screencopy-unstable-v1, and whether its latest release prefers ext-image-copy-capture is unverified); the deprecation status of wlr-screencopy-unstable-v1 and wlr-export-dmabuf-unstable-v1 in wlroots 0.20 (believed still shipped for compatibility, not verified); niri's own capture path (not in the ext list; presumably wlr-screencopy plus a portal, not verified).
- No benchmark data was found for ext-image-copy-capture latency versus PipeWire.

## 2. Input injection: virtual pointer/keyboard, libei/EIS, RemoteDesktop portal, uinput

### Takeaway
There are three families. (1) wlroots protocols (zwlr_virtual_pointer_v1, zwp_virtual_keyboard_v1, used by wtype and similar tools) on wlroots-family compositors. (2) libei/EIS, either through the RemoteDesktop portal's `ConnectToEIS` (Mutter, KWin) or through KWin's private EIS D-Bus. (3) Kernel uinput (ydotool), which works under any compositor but needs device access and has no notion of output layout. As of 2026, wlroots/Sway still have **no libei**.

### Cited Findings
- RemoteDesktop portal v2: device bitmask (1 keyboard, 2 pointer, 4 touchscreen). `NotifyPointerMotionAbsolute(stream, x, y)` takes coordinates **in the logical coordinate space of a specific PipeWire stream** (see the `logical_size` property). Touch uses the same convention. `ConnectToEIS()` (new in v2) returns a libei fd, may be called only once after `Start()`, and after it all `Notify*` calls fail. The `mapping_id` stream property maps a ScreenCast stream to an EIS device region. Clipboard support also arrived in v2. — [xdg-desktop-portal RemoteDesktop](https://flatpak.github.io/xdg-desktop-portal/docs/doc-org.freedesktop.portal.RemoteDesktop.html)
- libei 1.0 has shipped. It is the client side ("libei") of the Emulated Input Server (EIS), and compositors embed "libeis". — [Phoronix libei 1.0](https://phoronix.com/news/libei-1.0-Emulated-Input); [libei README (Debian 1.5.0)](https://sources.debian.org/src/libei/1.5.0-2/README.md)
- wlroots issue #2378, "Support libei for input emulation", has no resolution. Earlier commentary described tension between the wlroots and libei maintainers. — [wlroots #2378](https://gitlab.freedesktop.org/wlroots/wlroots/-/issues/2378); [HN thread](https://news.ycombinator.com/item?id=35981663)
- A mid-2026 project roadmap says Sway and stock wlroots still lack libei and that users rely on wtype until xdg-desktop-portal-wlr#323 lands. This is a secondary source. — [scribe libei roadmap](https://perrette.github.io/scribe/roadmap-libei/)
- KWin: kwin-mcp injects input into a `kwin_wayland --virtual` session through KWin's private `org.kde.KWin.EIS.RemoteDesktop` D-Bus interface. This avoids RemoteDesktop portal authorization dialogs because the session owns its private bus. Unicode text goes through `wtype`, and keyboard typing assumes US QWERTY. — [DEV.to kwin-mcp](https://dev.to/bhyoo/building-an-mcp-server-for-linux-desktop-gui-automation-on-wayland-30b2); [PyPI kwin-mcp](https://pypi.org/project/kwin-mcp/0.2.0/); [KDE Discuss](https://discuss.kde.org/t/kwin-mcp-mcp-server-for-gui-automation-using-kwins-eis-interface-and-virtual-sessions/44678)
- KWin's legacy `org_kde_kwin_fake_input` protocol was discouraged by KWin developers (2021) in favor of libei. — [kwin mailing list 2021](https://mail.kde.org/pipermail/kwin/2021-February/005215.html)
- KDE introduced "KWin-Type" to fill the gap in auto-typing text on Wayland. — [Phoronix KWin-Type](https://phoronix.com/news/KDE-KWin-Type)
- Mutter: WayDriver injects keyboard and pointer through Mutter RemoteDesktop (D-Bus) inside a headless session with a private D-Bus. — [waydriver README](https://docs.rs/crate/waydriver/latest)
- Hyprland: hypruse states it needs "no ydotool daemon, no root, and no portals". It uses native Wayland input plus Hyprland IPC. — [PyPI hypruse](https://pypi.org/project/hypruse/)
- Cua (cua.ai) on Linux: on Sway, GNOME and KDE, *background* key events into fields that aren't editable via AT-SPI return `background_unavailable`. Keyboard input is bound to focus on native Wayland. The workarounds are AT-SPI `type_text`/element actions, foreground delivery, or forcing XWayland (`GDK_BACKEND=x11`, `QT_QPA_PLATFORM=xcb`). — [Cua docs: Linux and Wayland](https://cua.ai/docs/explanation/linux-and-wayland)

### Inferences
- **Absolute pointer across multiple outputs.** With the portal, coordinates are per stream. With EIS, each device has regions mapped to outputs. With zwlr_virtual_pointer_v1, `motion_absolute` takes an x/y extent and can be bound to a specific output through `create_virtual_pointer_with_output` (from protocol knowledge, not re-verified here). With uinput, the device has no knowledge of the layout, so coordinates must be scaled to the compositor's whole layout box. For a single-output headless agent desktop these differences mostly disappear. Single output plus a known scale is strongly recommended.
- A custom wlroots- or Smithay-based compositor can implement injection internally, for example as an agent RPC that calls `wlr_seat_*` / `notify_*` directly. This is simpler and more precise than any external protocol and avoids focus and layout issues.

### Gaps
- No primary source checked for Mutter's in-process EIS implementation version, or for whether Mutter exposes EIS without a portal. WayDriver uses RemoteDesktop D-Bus, which is believed to support `ConnectToEIS` in GNOME 46+ (unverified).
- No source found for Smithay shipping a libeis integration (the `reis` Rust crate exists, but no compositor wiring was confirmed).
- No source checked for Hyprland libei status, or for whether xdg-desktop-portal-wlr#323 (EIS) has been merged.

## 3. Window/toplevel information and global coordinates

### Takeaway
None of the standard Wayland protocols expose window position. ext-foreign-toplevel-list-v1 gives only identifier/title/app_id, and wlr-foreign-toplevel-management adds state and actions but not geometry. Global window rectangles come only from compositor-specific IPC: sway IPC `get_tree`, Hyprland IPC, the COSMIC toplevel-info extension, KWin scripting/D-Bus, or a GNOME Shell extension (Shell.Eval has been locked down since GNOME 41).

### Cited Findings
- ext-foreign-toplevel-list-v1 (staging): handle events are `identifier` (stable, ≤32 ASCII bytes), `title`, `app_id`, `done` and `closed`. There is no geometry, PID or output. Supported by COSMIC, flakewm, Hyprland, Jay, Labwc, Louvre, Mango, Mir, niri, phoc, Pila, river, Sway 1.11 and Treeland. **Not** supported by Cage, GameScope, KWin 6.7, Muffin, Mutter 51, Qtile, Wayfire or Weston. — [wayland.app ext-foreign-toplevel-list-v1](https://wayland.app/protocols/ext-foreign-toplevel-list-v1)
- KDE tracks ext_foreign_toplevel_list support in bug 483227. — [KDE bug 483227](https://bugs.kde.org/show_bug.cgi?id=483227)
- wlr-foreign-toplevel-management historically has no geometry property (noted in 2022). The COSMIC toplevel-info extension adds geometry relative to an output. — [xfce4-dev 2022](https://mail.xfce.org/pipermail/xfce4-dev/2022-August/033002.html); [wayland.app cosmic-toplevel-info](https://wayland.app/protocols/cosmic-toplevel-info-unstable-v1)
- **sway IPC `GET_TREE`**: `rect` is the node's absolute geometry (borders included, decorations excluded), `window_rect` is the content geometry relative to the node, and `deco_rect` is relative to the parent. Window nodes include `pid` and `app_id`. So the global content rectangle is `rect.x + window_rect.x`, `rect.y + window_rect.y`. — [sway-ipc(7)](https://man.archlinux.org/man/sway-ipc.7.en)
- GNOME: `org.gnome.Shell.Eval` is restricted to `--unsafe-mode` (MetaContext:unsafe-mode) since GNOME 41 (commit Sept 2021). Unsafe mode can't be toggled by scripts except through the CLI flag or Looking Glass. Some reports say newer GNOME removed it outright. The supported way to expose window rectangles is a custom GNOME Shell extension that exports a D-Bus interface. — [gnome-shell commit](https://lists.gnome.org/archives/commits-list/2021-September/msg01051.html); [GNOME list 2022](https://lists.gnome.org/archives/gnome-shell-extensions-list/2022-July/msg00005.html); [Toggle Window extension](https://extensions.gnome.org/extension/5185/toggle-window)
- Mutter issue #2074 asks for "a mechanism for accessibility tools to obtain window coordinates" on Wayland. The page could not be fetched (HTTP 406), so its current status is unknown. — [mutter #2074](https://gitlab.gnome.org/GNOME/mutter/-/issues/2074)
- hypruse combines Hyprland IPC desktop state with screenshots, so window geometry comes from IPC. — [PyPI hypruse](https://pypi.org/project/hypruse/)

### Inferences
- In a self-owned compositor (wlroots/Smithay), window rectangles, stacking order, output membership and PID are all internal state. Exporting them is trivial and avoids all the ambiguity above. This is one of the strongest arguments for owning the compositor or forking a small one (Cage, labwc, sway).
- With sway as the base, `swaymsg -t get_tree` already gives everything an agent needs for the window list, including PID for joining with AT-SPI applications.

### Gaps
- Not verified in this session: the Hyprland `hyprctl clients -j` fields (`at`, `size` in layout coordinates are widely documented, but no source was fetched), the KWin scripting API (`workspace.windowList()` / `frameGeometry` via `org.kde.kwin.Scripting` D-Bus), and whether Mutter has added any a11y window-coordinate D-Bus API since 2024.
- No status found for a proposed ext protocol adding window geometry ("ext-placement" was mentioned only as an MR in a compatibility tracker, [wayland-x11-compat-protocols](https://awesome.ecosyste.ms/projects/github.com%2Fprobonopd%2Fwayland-x11-compat-protocols)).

## 4. Accessibility: AT-SPI2 on Wayland, screen coordinates, Newton, GTK4/Qt, browsers

### Takeaway
AT-SPI2 still works on Wayland as a D-Bus tree, and it is how today's agent tools (WayDriver, kwin-mcp, Cua) read the UI. But `GetExtents(SCREEN)` is wrong by design, because a Wayland client doesn't know its window position. GTK4 returns (0,0) or garbage, and Chromium reports the window at 0,0. The practical fix is window-relative extents (`ATSPI_COORD_TYPE_WINDOW`) plus the window origin from the compositor, mapped by PID or title, with care for CSD shadows and scale. Newton, the Wayland-native replacement, uses surface-relative coordinates and is *not* upstream: the last known public update was June 2024 and the branches were unmerged. GTK 4.18 merged an AccessKit backend, but Linux still defaults to AT-SPI.

### Cited Findings
- AT-SPI `GetExtents` coordinate types are screen, window and parent. — [Ubuntu docs org.a11y.atspi.Component](https://ubuntu.com/desktop/docs/en/latest/reference/accessibility/dbus/org.a11y.atspi.Component/)
- On Wayland, window frame coordinates are always 0,0, which blocks ATs that need a global view (old GNOME bug). — [GNOME bugzilla 797424](https://bugzilla.gnome.org/show_bug.cgi?id=797424)
- A GNOME Shell patch states: "absolute screen coordinates are impossible for Wayland clients to provide, because the clients don't know where the window is positioned". The magnifier therefore requests window-relative coordinates. — [gnome-shell magnifier patch (CentOS)](https://git.centos.org/rpms/gnome-shell/blob/c9/f/SOURCES/0001-magnifier-Request-window-relative-coordinates-for-fo.patch)
- GTK4 bugs: screen extents reported as garbage (e.g. -1677635824, 22009) in gtk4-demo (#5896), screen-coordinate regression since GTK 4.10 (#6343), and unscaled extents (#1505). — [gtk#5896](https://gitlab.gnome.org/GNOME/gtk/-/issues/5896); [gtk#6343](https://gitlab.gnome.org/GNOME/gtk/-/issues/6343); [gtk#1505](https://gitlab.gnome.org/GNOME/gtk/issues/1505)
- WayDriver's AT-SPI code notes that the GTK4 bridge reports `Component.GetExtents` in screen coordinates as (0,0) for every widget (citing gtk #1564 / #1739). — [waydriver atspi.rs](https://docs.rs/crate/waydriver/0.3.2/source/src/atspi.rs)
- at-spi2-core issues: "extent coordinate spaces other than 'screen' are not useful" (#72), and the request for a window-based `atspi_generate_mouse_event` (#158), because `generate_mouse_event` expects absolute coordinates, which fails on Wayland. — [at-spi2-core#72](https://gitlab.gnome.org/GNOME/at-spi2-core/-/issues/72); [at-spi2-core#158](https://gitlab.gnome.org/GNOME/at-spi2-core/-/issues/158)
- Chromium on Wayland: "the wayland window always returns 0,0 as position because in Wayland we don't know the position of the window in the screen". — [Chromium commit a5f7568](https://chromium.googlesource.com/chromium/src/+/a5f7568fe32e18aafd1795bc642faaf2abb04929)
- Firefox: bugs note that there are no screen-relative coordinates on Wayland. — [Mozilla bug 1857571](https://bugzilla.mozilla.org/show_bug.cgi?id=1857571); [bug 1790717](https://bugzilla.mozilla.org/show_bug.cgi?id=1790717)
- **Newton** (Matt Campbell). Announced 2023-10-27. The update on 2024-06-18 was funded by the Sovereign Tech Fund, managed by the GNOME Foundation, and the contract was ending. Design: toolkits *push* tree snapshots and updates over a draft Wayland accessibility protocol, synchronized with surface commits. Mutter forwards them through fd passing without parsing. ATs connect through D-Bus. AccessKit provides the toolkit abstraction, and serialization was JSON. **It exposes no screen coordinates**: ATs get the surface under the pointer plus surface-local coordinates. Explore-by-touch and overlays are unsolved. Synthesized mouse events are not supported on Wayland. Status: GTK/Mutter/Orca/wayland-protocols branches unmerged. Open issues include performance with large documents and the lack of an equivalent to plugs and sockets. — [GNOME a11y blog: Update on Newton](https://blogs.gnome.org/a11y/?author=460); [at-spi2-core "Next-generation accessibility architecture"](https://gnome.pages.gitlab.gnome.org/at-spi2-core/devel-docs/new-protocol.html)
- GTK blog (2025-05-12): the AccessKit backend was merged in GTK 4.18 (Windows/macOS a11y, `-Daccesskit=enabled`, `GTK_A11Y=accesskit`), and **Linux still defaults to AT-SPI**. GNOME 48 closed the Orca keyboard-shortcut gap on Wayland. WebKitGTK/GNOME Web is accessible under Flatpak. The new "Elevado" a11y-bus explorer was released. The post does not mention Newton. — [GTK blog](https://blog.gtk.org/2025/05/12/an-accessibility-update/)
- Cua treats `elements[].frame` as screen-absolute pixels and recommends `element_token` actions over coordinate conversion. Some apps on Cinnamon return an empty AT-SPI tree. — [Cua docs](https://cua.ai/docs/explanation/linux-and-wayland)
- kwin-mcp notes AT-SPI coverage varies by app. — [DEV.to kwin-mcp](https://dev.to/bhyoo/building-an-mcp-server-for-linux-desktop-gui-automation-on-wayland-30b2)

### Inferences
- **Practical recipe.** Query `GetExtents(WINDOW)` for each node. Find the window's global content origin from the compositor (sway `rect + window_rect`, or your own compositor's state). For GTK CSD windows, subtract the xdg_surface window-geometry offset, because shadows sit outside the window geometry. Multiply by the output scale where needed. Join the AT-SPI app to the toplevel through PID (`org.a11y.atspi.Application` → D-Bus connection PID) plus title. In a custom compositor you can store each surface's xdg window-geometry offset and expose it directly.
- **Prefer actions over coordinates.** AT-SPI `Action.DoAction`, `EditableText`, and `Component.GrabFocus`/`ScrollTo` avoid coordinates entirely. WayDriver and Cua both take this route.
- Chromium/Electron expose AT-SPI only when accessibility is activated. The usual triggers are the `org.a11y.Status IsEnabled` / ScreenReaderEnabled property, `--force-renderer-accessibility`, or `ACCESSIBILITY_ENABLED=1` for Electron (background knowledge, not verified here). Window position is 0,0 on Wayland (cited above), so the same combination recipe applies.
- Newton is not a near-term dependency. Plan on AT-SPI for 2026–2027.

### Gaps
- No post-2024 Newton status was found. Whether the draft protocol was merged into wayland-protocols, or work resumed, is unknown.
- No measured data was found on AT-SPI tree-dump performance (for example, a full Firefox/Chromium tree). From experience these are known to take from hundreds of ms to seconds through per-property D-Bus round trips. Caching via `GetItems`/the Cache interface helps, but no source was retrieved.
- Qt6 Wayland AT-SPI coordinate behavior was not researched. The current status of Mutter #2074 is unknown.

## 5. Compositor frameworks for a custom headless agent compositor, plus XWayland

### Takeaway
wlroots 0.20 (2026-03) is the most complete toolkit for this. It has a headless backend, GLES2/Vulkan renderers, and the whole wlr/ext protocol set, including toplevel capture and Xwayland. Smithay is the Rust alternative (COSMIC, niri, Jay). Mutter headless (`--headless --virtual-monitor WxH`) is the most mature *full-desktop* option and is what WayDriver and Deskwright use. KWin `--virtual` is the KDE equivalent with a private EIS D-Bus. Weston and Cage implement neither ext-image-copy-capture nor ext-foreign-toplevel-list.

### Cited Findings
- wlroots 0.20 was released 2026-03-26. It adds a full Vulkan renderer with HDR10, color-management v2, color-representation, ext-workspace, xdg-toplevel-tag and the toplevel capture source. Sway 1.12-rc1 shipped alongside it, and the final release followed in May 2026. — [Phoronix](https://www.phoronix.com/news/wlroots-0.20-Sway-1.12-rc1); [Phoronix Sway 1.12](https://phoronix.com/news/sway-1.12-released)
- Labwc 0.20 is built on wlroots 0.20. — [Linuxiac](https://linuxiac.com/labwc-0-20-wayland-compositor-released-with-wlroots-0-20-support/)
- Mutter headless: `mutter --wayland --headless --virtual-monitor 1280x720 --virtual-monitor 1280x720` (from the MR that introduced the headless native backend). gnome-shell headless plus gnome-remote-desktop must share a D-Bus session. A virtual monitor consumed VRAM on a GPU (#2623), and some headless setups failed with "No GPUs with outputs found" (2024). — [mutter MR 1698](https://gitlab.gnome.org/GNOME/mutter/-/merge_requests/1698/pipelines); [SUSE blog](https://www.suse.com/c/headless-remote-sessions-in-gnome-part-1); [mutter#2623](https://gitlab.gnome.org/GNOME/mutter/-/issues/2623); [wayland-devel 2024-04](https://lists.freedesktop.org/archives/wayland-devel/2024-April/043556.html)
- KWin virtual backend: `kwin_wayland --virtual` (packaged as kwin-wayland-backend-virtual). — [DEV.to kwin-mcp](https://dev.to/bhyoo/building-an-mcp-server-for-linux-desktop-gui-automation-on-wayland-30b2); [Linux Mint package](https://community.linuxmint.com/software/view/kwin-wayland-backend-virtual)
- Protocol support gaps for the headless candidates (wayland.app, 2026-12): Cage 0.3.0 and Weston 15.0.1 lack both ext-image-copy-capture and ext-foreign-toplevel-list. Labwc 0.20.2 and Sway 1.11 have both. niri 26.04 has the toplevel list but not ext copy-capture. — [wayland.app copy-capture](https://wayland.app/protocols/ext-image-copy-capture-v1); [wayland.app toplevel-list](https://wayland.app/protocols/ext-foreign-toplevel-list-v1)

### Inferences
- **Build vs reuse.**
  - *Reuse sway (or labwc) headless* (`WLR_BACKENDS=headless`, `WLR_RENDERER=gles2|vulkan|pixman`) and you get everything the agent needs out of the box. That covers capture (ext-image-copy-capture and wlr-screencopy, used by grim), input (virtual-pointer/keyboard, wtype), window list with global geometry (IPC `get_tree`, with PID), and Xwayland. The missing pieces are libei and portals without prompts, and neither is needed when you own the session.
  - *Build a thin compositor* on wlroots (based on tinywl or Cage) or Smithay only if you need agent-specific semantics. Examples: an in-process agent RPC (frame plus window tree plus a11y mapping in one call), deterministic frame pacing ("screenshot after the app has committed"), per-window offscreen rendering, and atomic input-then-capture.
  - *Use Mutter/KWin* if fidelity to the target apps' real desktop matters, such as GNOME/KDE apps that depend on portals, the settings daemon, or Shell. The cost is private D-Bus APIs and no standard window-geometry access.
- Headless GPU rendering: wlroots/Smithay can render via GLES/Vulkan on a render node (`/dev/dri/renderD*`) without KMS outputs. Pixman software rendering is a fallback for GPU-less containers. Not verified here: multi-GPU handling (wlroots `WLR_RENDER_DRM_DEVICE`).

### Gaps
- No primary source fetched for the wlroots headless backend specifics, Smithay's current version or headless backend, Weston headless/RDP backend details, Cage's protocol list, or Xwayland behavior in each. Xwayland is supported by wlroots (`wlr_xwayland`), Smithay, Mutter, KWin and Weston as general knowledge, but this was not re-verified in this session. One relevant point for agents: X11 apps under Xwayland report real X coordinates *within the Xwayland root*, and AT-SPI screen extents for X11 apps may be correct when the compositor places Xwayland windows at their X coordinates (not verified).

## 6. Existing projects exposing an agent API (screenshot + input + tree) on Wayland

### Takeaway
Several young (2026) open-source MCP-style projects exist. None is a standard. The headless isolated-session pattern (own compositor plus private D-Bus) is the common design.

### Cited Findings
- **WayDriver** (Rust, with the `waydriver-mcp` MCP server). It runs GTK apps in isolated headless Mutter sessions with a private D-Bus. It uses AT-SPI with XPath 1.0 locators and auto-waits, RemoteDesktop for input, and PipeWire for PNG/WebM. Its traits are `CompositorRuntime`, `InputBackend` and `CaptureBackend`. Only Mutter is implemented, and KWin/Sway are planned. Version 0.1.0 came out 2026-04-12 and 0.3.10 on 2026-07-03. — [waydriver](https://docs.rs/crate/waydriver/latest)
- **kwin-mcp** (Python). It uses KWin `--virtual` with a private D-Bus, KWin EIS D-Bus for input, ScreenShot2 for screenshots (30–70 ms), AT-SPI for the tree, and wtype for Unicode. It is KDE Plasma 6 only. — [DEV.to](https://dev.to/bhyoo/building-an-mcp-server-for-linux-desktop-gui-automation-on-wayland-30b2); [PyPI](https://pypi.org/project/kwin-mcp/0.2.0/)
- **Deskwright** (Python). It runs a separate headless GNOME session (`gnome-shell --headless`, virtual monitor, own session bus) so the agent does not take over the user's input. — [PyPI deskwright](https://pypi.org/project/deskwright/)
- **hypruse**. An MCP server for Hyprland that uses IPC state, screenshots and native Wayland input, with no ydotool, root or portals. — [PyPI hypruse](https://pypi.org/project/hypruse/)
- **kurojs wayland-mcp**. Screenshot plus VLM analysis plus mouse/keyboard control. Tested on Hyprland, and expected to work on Sway and other wlroots compositors. — [LobeHub](https://lobehub.com/ja/mcp/kurojs-wayland-mcp)
- **Cua Driver** (cua.ai). A cross-platform computer-use driver with Linux/Wayland support via AT-SPI, with the focus and background-input limitations described above. — [Cua docs](https://cua.ai/docs/explanation/linux-and-wayland)
- Glama lists further Wayland MCP servers. — [Glama](https://glama.ai/mcp/servers/integrations/wayland)

### Inferences
- No project found combines capture, injection, global window geometry *and* AT-SPI with correctly mapped global coordinates, on a purpose-built compositor. That remains the gap a custom (or lightly forked wlroots/Smithay) compositor could fill.

### Gaps
- Maintenance, security posture and production use of these projects were not assessed. No commercial or vendor "agent compositor" was found.

## 7. Which existing compositor or stack gives an agent the friendliest control surface today with the least custom work? (Linux desktop only)

### Takeaway
**Headless sway 1.12 on wlroots 0.20 is the least-work option for an agent control surface.** All four capabilities are available through standard or documented interfaces, with no portal and no prompt:
- capture via ext-image-copy-capture (whole output and per window)
- input via virtual-pointer/keyboard
- global window geometry plus PID via `swaymsg -t get_tree`
- AT-SPI over the session bus, mapped to global coordinates by adding the sway rectangle

**Headless GNOME (Mutter) is second.** It is the choice when the target apps are GNOME/GTK-centric and need a full desktop (portals, settings daemon). It has the best existing ready-made tooling (WayDriver, Deskwright), but window geometry requires a custom Shell extension. **KWin `--virtual`** is comparable for KDE/Qt apps (kwin-mcp), with the same geometry gap.

### Cited Findings
Scorecard for the three candidates. Each cell is backed by sources cited in sections 1–6.

| Capability | sway 1.12 / wlroots 0.20 (headless) | Mutter/gnome-shell `--headless --virtual-monitor` | KWin `--virtual` |
|---|---|---|---|
| Capture | ext-image-copy-capture-v1 with shm/dmabuf and damage, plus per-window toplevel capture ([wayland.app](https://wayland.app/protocols/ext-image-copy-capture-v1), [Phoronix](https://phoronix.com/news/sway-1.12-released)) | PipeWire ScreenCast over private D-Bus ([waydriver](https://docs.rs/crate/waydriver/latest)). ext copy-capture not supported | ScreenShot2 D-Bus, 30–70 ms ([kwin-mcp](https://dev.to/bhyoo/building-an-mcp-server-for-linux-desktop-gui-automation-on-wayland-30b2)). ext copy-capture refused ([KDE 513785](https://bugs.kde.org/show_bug.cgi?id=513785)) |
| Input | wlr virtual pointer/keyboard, wtype. **No libei** ([wlroots#2378](https://gitlab.freedesktop.org/wlroots/wlroots/-/issues/2378)) | RemoteDesktop D-Bus, with EIS via portal v2 `ConnectToEIS` ([portal docs](https://flatpak.github.io/xdg-desktop-portal/docs/doc-org.freedesktop.portal.RemoteDesktop.html)) | Private EIS D-Bus, no prompts ([PyPI kwin-mcp](https://pypi.org/project/kwin-mcp/0.2.0/)) |
| Window list + global geometry | `get_tree`: absolute `rect`, `window_rect`, `pid`, `app_id` ([sway-ipc(7)](https://man.archlinux.org/man/sway-ipc.7.en)). ext-foreign-toplevel-list also supported ([wayland.app](https://wayland.app/protocols/ext-foreign-toplevel-list-v1)) | No standard API. Shell.Eval locked since GNOME 41, so a custom extension is needed ([gnome-shell commit](https://lists.gnome.org/archives/commits-list/2021-September/msg01051.html)) | Not via ext-foreign-toplevel-list ([wayland.app](https://wayland.app/protocols/ext-foreign-toplevel-list-v1)). KWin scripting is presumed workable but was not verified |
| AT-SPI tree | Works (it is a session-bus service, independent of the compositor). Screen extents are wrong, so map with the `get_tree` rectangle | Works. Best-maintained a11y stack (GTK/Orca on GNOME 48) ([GTK blog](https://blog.gtk.org/2025/05/12/an-accessibility-update/)). Same coordinate problem | Works ([kwin-mcp](https://dev.to/bhyoo/building-an-mcp-server-for-linux-desktop-gui-automation-on-wayland-30b2)). Same coordinate problem |
| Ready-made agent tooling | hypruse / kurojs wayland-mcp (target Hyprland; wlroots claimed) ([LobeHub](https://lobehub.com/ja/mcp/kurojs-wayland-mcp)) | WayDriver + waydriver-mcp, Deskwright ([waydriver](https://docs.rs/crate/waydriver/latest), [PyPI](https://pypi.org/project/deskwright/)) | kwin-mcp |

- Hyprland is a close alternative to sway on the wlroots side. It has ext copy-capture and ext toplevel-list (Hyprland 0.57.2, [wayland.app](https://wayland.app/protocols/ext-image-copy-capture-v1)) and IPC-driven agent tooling (hypruse, [PyPI](https://pypi.org/project/hypruse/)). It is a desktop-oriented compositor that changes quickly, and its headless operation was not verified.
- Labwc 0.20.2 has the same protocol coverage as sway ([wayland.app](https://wayland.app/protocols/ext-image-copy-capture-v1)). It has no `get_tree`-style geometry IPC that was verified here.
- Cage and Weston lack both the ext capture and ext toplevel-list protocols, so they are poor starting points without modification ([wayland.app](https://wayland.app/protocols/ext-foreign-toplevel-list-v1)).

### Inferences
- **Minimum glue on sway.** About one small daemon is needed:
  1. Capture with a libwayshot-style or grim-style client.
  2. Inject input with virtual-pointer/keyboard. On a single output with fixed scale, absolute coordinates are trivial.
  3. Read `get_tree`.
  4. Walk AT-SPI, use `GetExtents(WINDOW)`, and add `rect + window_rect`, plus the CSD offset for GTK client-decorated windows. Map apps to windows by PID.

  This is likely a few hundred to a few thousand lines of code. It needs no compositor fork. The tiling layout is a quirk; floating rules or one fullscreen app per output can neutralize it.
- **Choose Mutter instead** when the app set is GNOME-heavy (libadwaita apps behave best on their native shell, and portals are available). The extra cost is a small GNOME Shell extension that exports window frame and buffer rectangles over D-Bus. WayDriver shows that the rest of the stack already works headless.
- **Fork or build a compositor** (wlroots or Smithay) only when the sway-based prototype hits limits. The likely limits are atomic "act then capture after commit" semantics, per-window offscreen rendering, multi-tenant scaling, or correct a11y coordinate mapping done inside the compositor using the xdg window-geometry offset.

### Gaps
- No head-to-head latency or reliability benchmark across these stacks was found.
- Not verified: sway headless with Xwayland and the Vulkan renderer in containers, KWin scripting geometry APIs, and Hyprland headless mode.
