# Showing a Remote Agent-Controlled Browser to Users in Real Time (Mobile Focus): DOM Streaming vs Pixel Streaming

Research date: 2026-12-05. Dates are marked where the source gives one. "CDP JSON" means the Chrome DevTools Protocol definition file at https://raw.githubusercontent.com/ChromeDevTools/devtools-protocol/master/json/browser_protocol.json (fetched 2026-12-05). The human-readable CDP pages at chromedevtools.github.io only redirect, so the JSON was used.

## 1. DOM/structural streaming (rrweb and session-replay products)

### Takeaway
rrweb works as a live stream: a full snapshot followed by incremental mutation events, played by `Replayer` in `liveMode` with a configurable buffer. Text is sharp because the client renders it, and bandwidth is low (on the order of 100 kB/min for commercial replay SDKs). It is lossy for canvas/WebGL, video, cross-origin iframes, closed shadow DOM and fonts, and an agent-browser vendor (Browserbase, Jan 2026) abandoned it for exactly these reasons. No agent-browser vendor found uses DOM streaming for its *live* view; rrweb appears only in recording/replay (Cloudflare Browser Run, legacy Steel).

### Cited Findings
- **Live mode mechanics:** create a `Replayer` with an empty event array and `liveMode: true`, call `startLive()`, then push each event as it arrives (e.g. over WebSocket) with `replayer.addEvent(event)`. `startLive(baseline)` defaults to `Date.now()`, which can look laggy because of transport delay and because some events, such as mouse moves, are throttled by default. `startLive(Date.now() - 1000)` adds a fixed ~1 s buffer that hides jitter. — [rrweb live-mode recipe](https://github.com/rrweb-io/rrweb/blob/master/docs/recipes/live-mode.md)
- **Recorder options relevant to fidelity and bandwidth:**
  - `checkoutEveryNth` / `checkoutEveryNms`: take a new full snapshot periodically, which serves as a keyframe for late joiners.
  - `recordCanvas` defaults to false.
  - `collectFonts` defaults to false.
  - `recordCrossOriginIframes` defaults to false and requires rrweb injected into each child iframe.
  - `inlineStylesheet` (default true) and `inlineImages` (default false) are deprecated since 2.0.0 in favour of future `captureAssets` APIs.
  - Masking: `maskAllInputs`, `maskInputOptions` (password masked by default), `blockClass` `rr-block`.

  — [rrweb guide.md](https://github.com/rrweb-io/rrweb/blob/master/guide.md)
- **Replay security:** the replay runs in a sandboxed iframe where scripts do not execute. `UNSAFE_replayCanvas` adds `allow-scripts` to that sandbox and "opts out of the sandbox script-execution protection". `insertStyleRules` injects CSS. `loadTimeout` governs loading of remote stylesheets during replay, which means the client may fetch third-party assets. — [rrweb guide.md](https://github.com/rrweb-io/rrweb/blob/master/guide.md)
- **adoptedStyleSheets:** rrweb 2.0.0 added recording and replay of constructable `adoptedStyleSheets`, covering stylesheet mutations, `replace`/`replaceSync`, shadow roots, iframes, live mode and virtual-DOM replay. Replay works only if the viewing browser supports the API. — [rrweb 2.0.0 release notes](https://newreleases.io/project/github/rrweb-io/rrweb/release/rrweb@2.0.0)
- **Canvas inside shadow DOM** is not recorded (rrweb issue #1412, as summarized). A canvas tainted by cross-origin images cannot be captured. `recordCrossOriginIframes` coordinates participating recorders but does not bypass the same-origin policy. — [OneUptime blog, 2026-08-12](https://oneuptime.com/blog/post/2026-08-12-session-replay-blank-incomplete-iframes-canvas-shadow-dom/view) (secondary source)
- **Closed shadow DOM:** Datadog's rrweb-derived replay supports open shadow DOM from Browser SDK 4.31.0 but lists closed shadow DOM, dynamic shadow DOM and dynamic CSS-style changes as unsupported. This is a Datadog limit, not necessarily an rrweb one. — [Datadog Session Replay troubleshooting](https://docs.datadoghq.com/real_user_monitoring/session_replay/troubleshooting)
- **Bandwidth figures (vendor-published):**
  - Datadog Session Replay expects less than 100 kB/min of network impact and does compression in a web worker. — [Datadog Browser Session Replay](https://docs.datadoghq.com/real_user_monitoring/session_replay/browser/)
  - New Relic sends one large gzip payload for the initial full DOM capture, then small incremental payloads. It harvests at 16 kB compressed or every 30 s, and its planning figure is ~5.3 MB per replay. — [New Relic: optimize session replay data volume](https://docs.newrelic.com/docs/browser/browser-monitoring/browser-pro-features/session-replay/optimize-session-replay-data-volume/)
  - Sentry compresses with fflate in a web worker. — [Sentry blog](https://blog.sentry.io/session-replay-sdk-bundle-size-optimizations/)
  - No per-minute figures were found for PostHog or LogRocket.
- **Agent-browser vendors moved away from DOM replay:** Browserbase's blog post of 2026-01-15 lists the failure modes of its rrweb/DOM replay:
  - Nested iframes left large sections that never rendered.
  - Canvas, WebGL, video and shadow DOM were "flaky or invisible".
  - Inconsistent HTML/CSS made replays incomplete or subtly wrong.
  - Replays could show the *current* state of remote assets (weather widget, clock, API response) rather than what the agent saw.

  Browserbase replaced it with CDP screencast PNG frames encoded to H.264 HLS. — [Browserbase blog: session recordings](https://browserbase.com/blog/session-recordings)
- Steel replaced "rrweb's event-based DOM recreation" with MP4 recordings, "1:1 with what the agent saw" (2025-10-16). — [Steel blog: headful sessions / WebRTC](https://steel.dev/blog/webrtc)
- Kernel (onkernel) noted that DOM-mutation methods can be lossy and miss key transitions. — [Kernel: Introducing Browser Session Replays](https://onkernel.substack.com/p/introducing-browser-session-replays) (snippet only)
- Cloudflare Browser Run session recording is powered by rrweb, for after-the-fact replay rather than live view. — [Cloudflare Browser Run session recording](https://developers.cloudflare.com/browser-run/features/session-recording/)

### Inferences
- For an agent product, rrweb streaming is not a drop-in "live view" for arbitrary sites. It suits a "sharp text, tiny bandwidth" mode on mostly static, document-like pages, ideally with a pixel fallback per region (canvas, video, cross-origin iframe) or per session.
- The security risk is real: the client re-renders attacker-controlled HTML/CSS and may fetch remote assets (stylesheets, images, fonts) from the phone. This leaks the user's IP and cookies-less requests, and the page could change between agent fetch and user fetch. A safer design proxies or inlines assets through the backend and enforces a strict CSP on the replay iframe (no scripts, `img-src`/`font-src` limited to the asset proxy).
- Because the replayed DOM is not the agent's DOM, a "tap" on the replay must be translated back, either through rrweb node IDs mapped to the remote node or through coordinates. Layout can differ on the phone (fonts, viewport), so coordinate mapping is unreliable unless the replay viewport exactly matches the remote viewport.

### Gaps
- No public agent-browser product was found that uses DOM streaming for its *live* view (as of 2026-12). OpenReplay, PostHog, LogRocket and Highlight live-mode internals were not researched in depth.
- No rrweb-specific bandwidth benchmark from the rrweb project itself was found.

## 2. Pixel streaming: CDP screencast, Playwright, and vendor live views

### Takeaway
CDP `Page.startScreencast` is an experimental, damage-driven JPEG/PNG frame stream with ack-based flow control. It now has `maxFramesInFlight` (default 3) and `sendLastFrame` (trade throughput for latency) parameters. It is simple but frame rate is low and unstable (Steel: 4–12 fps), and it misses OS-level UI. Commercial vendors split:
- **Steel:** moved to WebRTC H.264 at 25 fps from a headful, OS-level capture (2025-10).
- **AWS AgentCore:** uses the Amazon DCV protocol.
- **Cloudflare Browser Run:** CDP-based DevTools frontend.
- **Browserbase, Hyperbrowser, Anchor:** expose an iframe URL without documenting the transport.

### Cited Findings
- **`Page.startScreencast` parameters** (experimental), per the CDP JSON:
  - `format`: jpeg or png.
  - `quality`: 0–100.
  - `maxWidth`, `maxHeight`.
  - `everyNthFrame`.
  - `maxFramesInFlight`: "Maximum number of frames sent until screencastFrameAck is required. Defaults to 3."
  - `sendLastFrame`: "enables storing the last produced frame in memory, which is immediately sent upon screencastFrameAck … overall performance is traded for a better latency".

  — [CDP JSON](https://raw.githubusercontent.com/ChromeDevTools/devtools-protocol/master/json/browser_protocol.json)
- **Screencast events and metadata**, per the CDP JSON:
  - `Page.screencastFrame` carries `data` (base64 image), `metadata` and `sessionId` (frame number). It must be acknowledged with `Page.screencastFrameAck(sessionId)`.
  - `ScreencastFrameMetadata` contains `offsetTop`, `pageScaleFactor`, `deviceWidth`/`deviceHeight` (DIP), `scrollOffsetX`/`scrollOffsetY` (CSS px), `timestamp`, and `monotonicTimestamp`.
  - A `screencastVisibilityChanged` event also exists.

  — [CDP JSON](https://raw.githubusercontent.com/ChromeDevTools/devtools-protocol/master/json/browser_protocol.json)
- Frames are produced only on repaint: if the page doesn't change, no new frames are sent. — [chromium headless-dev thread](https://groups.google.com/a/chromium.org/g/chromium-discuss/c/FtbY6eawWI8) (forum)
- Repeated `captureScreenshot` polling measured about 6 screenshots/s in one report, so polling is a poor alternative to screencast. — [headless-dev: screenshot slow](https://groups.google.com/a/chromium.org/g/headless-dev/c/aVZw00nzxTU) (forum, undated)
- **Playwright `page.screencast`** (added v1.59):
  - `start({ onFrame, size, quality, path })` delivers JPEG `Buffer` frames with `timestamp` and `viewportWidth`/`viewportHeight`.
  - Default `size` is the viewport scaled to fit within 800×800.
  - `fps` (v1.64) applies only to video `path`, with a default of 25.
  - Firefox and WebKit capture at most 25 fps.

  — [Playwright Screencast API](https://playwright.dev/docs/api/class-screencast)
- Playwright's older video recorder is hard-coded to VP8 with no fps or quality tuning ("won't do"). — [DEV: Replacing Playwright's VP8 encoder](https://dev.to/mutsuntsai/replacing-playwrights-hardcoded-vp8-encoder-a-deep-dive-into-pagescreencast-43ee)
- **agent-browser (open source), a reference design** for a CDP-screencast live view over WebSocket:
  - The server sends JSON `frame` messages with a base64 JPEG, a monotonic `seq`, and metadata (device size, page scale, scroll offsets, capture timestamp for measuring frame age).
  - It also sends `url` and `status` messages.
  - It keeps only the newest frame and drops stale ones.
  - Pacing is either "push" (default) or "ack" (one frame in flight, cumulative acks, so a stalled client resumes on the current frame).
  - Clients can set `maxFps` (1–120).
  - Input goes back as `input_mouse` (CSS-px coordinates), `input_keyboard` (keyDown/keyUp/char plus a modifier bitmask) and `input_touch` (multi-touch points).
  - Clicks must be scaled by the frame's `deviceWidth`/`deviceHeight`.
  - Settings: `AGENT_BROWSER_STREAM_QUALITY`, `..._MAX_WIDTH`, `..._MAX_HEIGHT`.
  - Origin checks restrict browser clients to loopback.

  — [agent-browser.dev/streaming](https://agent-browser.dev/streaming)
- **Steel** (blog 2025-10-16):
  - Chrome screencast "ran at 4–12fps and was unstable", frame rate varied with page complexity, and it missed native alerts, permission dialogs, dropdowns and PDF viewers.
  - Steel moved all sessions to headful mode and OS-level WebRTC streaming at 25 fps. Its docs say H.264.
  - Its embed accepts `?interactive=true|false`.
  - Legacy headless sessions still use screencast.

  — [Steel blog](https://steel.dev/blog/webrtc); [Steel docs: Live Sessions](https://docs.steel.dev/overview/sessions-api/embed-sessions/live-sessions)
- **Browserbase live view:**
  - It is an iframe of `debuggerFullscreenUrl` (or `debuggerUrl` with browser chrome), with `&navbar=false` to hide the navbar.
  - Each tab has its own URL in `pages`.
  - The iframe posts `browserbase-disconnected` when the session ends.
  - It is read/write by default. Read-only is done with `pointer-events: none` on the iframe.
  - For a mobile view, set the viewport to 360×800.
  - "Mobile keyboards aren't officially supported." Apps must capture key events and forward them to the automation script (`page.keyboard.press()`), remap virtual keys such as `{ent}`→Enter, and override Tab.
  - Transport is not documented.

  — [Browserbase docs: Session Live View](https://docs.browserbase.com/features/session-live-view); [md version](https://docs.browserbase.com/platform/browser/observability/session-live-view.md)
- Browserbase's recording pipeline (2026-01-15) captures CDP screencast frames "when the screen meaningfully changes" as **lossless PNG**, because PNG is cheaper for the browser than JPEG encoding. It avoids encoding video or WebRTC near the browser for CPU reasons. Frames are encoded to 10-second H.264 fMP4 HLS segments by separate workers, just-in-time (only ~8% of sessions are ever replayed). — [Browserbase blog](https://browserbase.com/blog/session-recordings)
- **Hyperbrowser:** `liveUrl` per session, token expires after 12 h, `viewOnlyLiveView` for read-only, iframe embed. **Anchor:** `live_view_url` iframe, headful by default, read-only token with scope `live_view_read_only`. Neither documents its transport. — [Hyperbrowser live view](https://docs.hyperbrowser.ai/sessions/live-view); [Anchor live view](https://docs.anchorbrowser.io/advanced/browser-live-view)
- **Cloudflare Browser Run Live View** (page last modified 2026-10-14):
  - It connects to a page target via CDP, using a hosted DevTools-frontend `devtoolsFrontendUrl` in `tab`, `full` or `devtools` modes.
  - It is interactive by default. The read-only link blocks navigation, input and JS evaluation.
  - The URL is signed and must be started within 5 min (configurable up to 1 h).
  - Human-in-the-loop handoff is supported.

  — [Cloudflare Browser Run Live View](https://developers.cloudflare.com/browser-run/features/live-view/)
- **AWS Bedrock AgentCore Browser:** Live View is powered by Amazon DCV, with a dedicated DCV server per session. The `BrowserLiveView` React component wraps the DCV Web Client and handles the WebSocket, DCV protocol negotiation and video decode. `remoteWidth`/`remoteHeight` must match the session viewport, or the view is cropped or shows black bars. The URL is a SigV4-presigned URL. — [AWS AgentCore DCV integration](https://docs.aws.amazon.com/bedrock-agentcore/latest/devguide/browser-dcv-integration.html)
- **Neko:** a self-hosted virtual browser that captures X server display frames and streams video and audio over WebRTC to multiple clients. It is written in Go with a Vue front end. An open issue lists latency reduction by dropping A/V sync. — [dev.co Neko overview](https://dev.co/devops/open-source/neko); [Neko issue #371](https://www.github.com/m1k1o/neko/issues/371)

### Inferences
- **CDP screencast** is the cheapest to build and works with headless Chrome.
  - Expect low and variable fps and JPEG artifacts on text.
  - It does not capture native popups or `<select>` dropdowns in headless mode.
  - Use `maxFramesInFlight=1` plus `sendLastFrame=true` (or agent-browser-style ack pacing) for "latest frame wins" low latency on cellular.
- **WebRTC/H.264 from a headful, Xvfb-style display** (Steel, Neko, DCV) gives smooth 25+ fps and adaptive bitrate.
  - It costs server CPU/GPU encode per session.
  - Text can blur at low bitrates, which is the classic pixel-pushing complaint.
- **For phones**, run the remote viewport at the phone's CSS size (e.g. 360–430 px wide) with DPR 2–3, so pixels map 1:1 and no client-side downscaling blurs text. A 1920×1080 desktop stream shrunk to a phone screen is unreadable.

### Gaps
- Exact transports for Browserbase, Hyperbrowser and Anchor live views are undocumented. They are possibly CDP screencast relayed through a DevTools-like viewer, but this is not confirmed.
- No reliable source was found on how Chromium's "new headless" mode affects screencast rendering or GPU compositing.
- No measured bandwidth (kbps) or end-to-end latency numbers were found for any vendor's live view.
- Mighty (the 2021–2022 streamed-browser startup) published no technical architecture that this search found.

## 3. Remote browser isolation approaches: draw commands and DOM reconstruction; agent-specific browsers

### Takeaway
Cloudflare's Network Vector Rendering (NVR) is the main public example of a third path between DOM and pixels:
- It intercepts Chromium's pre-rasterization **Skia draw commands**, tokenizes, compresses and encrypts them, and replays them in a **WebAssembly Skia** renderer in any HTML5 browser, desktop or mobile.
- The result is sharp text, low bandwidth, and no site code on the endpoint.
- Canvas remoting (vectorizing canvas draws) was added in April 2026.

DOM reconstruction (Menlo/Ericom-style) is criticized for fragility and residual risk.

For agent-focused browsers:
- **Lightpanda** deliberately has no graphical renderer, so it offers no visual live view.
- **Carbonyl** hooks Skia text and bitmap devices to render to a terminal, which is a proof that glyph-run interception is feasible.

### Cited Findings
- **Cloudflare white paper (Q2 2023), approach comparison:**
  - Pixel pushing: "image streaming is also bandwidth-hungry", "pixel density increases exponentially with resolution … (particularly fonts) on certain devices can appear fuzzy or out of focus", and continuous video encoding is compute-costly.
  - DOM reconstruction: "can sometimes result in websites rendering improperly due to its attempts to remove malicious active code, reconstruct HTML and CSS", "frequent changes to a site may break the ability to reconstruct it", it "still involves sending untrusted third-party code to local devices", it "can also struggle to support … Microsoft 365 and Google Workspace", and it carries high server compute for parsing and sanitizing.

  — [Cloudflare Browser Isolation White Paper Q2 2023 (PDF)](https://cf-assets.www.cloudflare.com/slt3lc6tev37/19fjHx0VVV5a8yUooL0tKu/8c6349ce9df80485ec1639c880bfc77b/Cloudflare_Browser_Isolation_White_Paper_-_Q2_2023.pdf)
- **NVR mechanism:** "intercepts the remote Chromium browser's Skia draw commands, tokenizes and compresses them, then encrypts and transmits them across the wire to any HTML5-compliant web browser running locally on the endpoint desktop or mobile device. The Skia API commands captured by NVR are pre-rasterization, which means they are highly compact." The client-side diagram shows NVR Wasm, then Skia draw commands, then local rasterization. Cloudflare runs "a headless version of the Chromium browser". Admins can disable copy/paste, upload/download, printing and form inputs. — same white paper
- The draw commands are replayed in the client via an NVR WebAssembly library with embedded Skia, "with speed that approaches native device code". — [The Register, 2020-10-15](https://www.theregister.com/2020/10/15/cloudflare_browser_isolation/)
- **Canvas Remoting (changelog 2026-04-10):** Browser Isolation now captures HTML5 Canvas draw commands, converts them to vector instructions, and renders them on the client instead of sending rasterized bitmaps. This reduces bandwidth and improves frame rate for productivity apps. — [Cloudflare changelog: canvas remoting performance](https://developers.cloudflare.com/changelog/post/2026-04-10-canvas-remoting-performance/); [Cloudflare docs: canvas remoting](https://developers.cloudflare.com/cloudflare-one/remote-browser-isolation/canvas-remoting/index.md)
- **Carbonyl:** a Chromium-based terminal browser that hooks Skia's bitmap and text-drawing devices. Text capture intercepts glyph runs, converts glyph IDs to Unicode, and emits ANSI characters rather than bitmap blocks. It renders at terminal resolution instead of downscaling a window. It is not regularly updated, and Carboxyl is a community fork. — [DEV: Carbonyl, forking Chromium](https://dev.to/mrpunkdasilva/carbonyl-forking-chromium-to-render-live-in-a-terminal-2j9o); [GitHub fathyb/carbonyl](https://github.com/fathyb/carbonyl); [LinuxLinks: Carboxyl](https://www.linuxlinks.com/carboxyl-community-maintained-fork-carbonyl/)
- **Lightpanda:**
  - A headless browser in Zig that intentionally omits graphical rendering.
  - It exposes a CDP server for Puppeteer, Playwright and chromedp.
  - It is in beta with partial Web API and CDP coverage.
  - Screenshot support is contested between sources.
  - It reportedly has native markdown output.

  — [Show HN: Lightpanda](https://hn.svelte.dev/item/42817439); [AlphaSignal](https://alphasignal.ai/news/lightpanda-replaces-chrome-for-ai-agents-running-9x-faster-at-16x-less-memory) (secondary)

### Inferences
- NVR-like Skia command streaming is the approach that best meets "sharp text, low bandwidth, low latency, safe on phone". It is also the hardest to build: it needs a forked Chromium (a Skia/`cc` paint-op recorder), a Wasm Skia client, font handling and per-frame diffing. No open-source equivalent was found.
- A pragmatic middle ground uses Chromium's existing serialized paint ops (`cc::PaintOpBuffer`), as seen in Chromium's own OOP-raster/GPU process IPC. This is an engineering inference, not sourced.
- Lightpanda cannot provide a visual live view. An agent using it would need a semantic or text UI (markdown or the accessibility tree) shown on the phone instead of a browser view.

### Gaps
- No public protocol specifications from Menlo Security (Adaptive Clientless Rendering) or Ericom were found. Their DOM-reconstruction details remain undocumented here.
- Cloudflare has published no NVR bandwidth numbers (the claim of "significantly less bandwidth" is qualitative), and no description of how fonts and glyphs are shipped to the client.

## 4. Interaction mapping: taps, text/IME, scrolling, takeover

### Takeaway
With pixel streams, taps map by coordinate scaling using the frame metadata (`deviceWidth`/`deviceHeight`, `pageScaleFactor`, scroll offsets) and are injected through the CDP `Input` domain. CDP provides proper primitives for text and IME (`Input.insertText`, `Input.imeSetComposition`) and for gestures (`dispatchTouchEvent`, `synthesizeScrollGesture`, `synthesizeTapGesture`, `synthesizePinchGesture`). Mobile soft keyboards are the weak spot: Browserbase explicitly does not support them, so a native input field on the phone that forwards text is needed.

### Cited Findings
- **CDP `Input` commands:** `dispatchKeyEvent`, `insertText`, `imeSetComposition`, `dispatchMouseEvent`, `dispatchTouchEvent`, `emulateTouchFromMouseEvent`, `setIgnoreInputEvents`, `synthesizeScrollGesture`, `synthesizeTapGesture`, `synthesizePinchGesture`, `dispatchDragEvent`, `setInterceptDrags`, `cancelDragging`. — [CDP JSON](https://raw.githubusercontent.com/ChromeDevTools/devtools-protocol/master/json/browser_protocol.json)
- **Coordinate mapping:** agent-browser maps clicks using the frame's `deviceWidth`/`deviceHeight`, not the status viewport. It sends mouse events in CSS pixels and touch events with multi-touch IDs. — [agent-browser.dev/streaming](https://agent-browser.dev/streaming)
- **Mobile keyboard:** Browserbase says mobile keyboards are not supported. The app must capture keys, forward them to the backend, call `page.keyboard.press()`, remap virtual keys, and override Tab. — [Browserbase live view](https://docs.browserbase.com/features/session-live-view)
- **Takeover modes and handoff:**
  - Steel: `interactive=true/false`.
  - Hyperbrowser: `viewOnlyLiveView`.
  - Anchor: `live_view_read_only` token scope.
  - Cloudflare: read-only link blocks input; operator handoff via `Cloudflare.getLiveView`.
  - Browserbase: `pointer-events:none` for read-only.

  — sources in section 2
- `Input.setIgnoreInputEvents` exists in CDP and can be used to lock out one party during handoff. — [CDP JSON](https://raw.githubusercontent.com/ChromeDevTools/devtools-protocol/master/json/browser_protocol.json)

### Inferences
- **Recommended takeover design:**
  - Use explicit control ownership (agent vs human) on the server. Pause the agent loop while the human controls, then give the agent a fresh observation (screenshot plus AX tree) on handback.
  - Map taps by coordinates. Optionally resolve the tap server-side with `DOM.getNodeForLocation` to show the element and confirm.
  - For text, show a native phone text field, send committed text with `Input.insertText`, and send in-progress CJK composition with `Input.imeSetComposition`. This matters for Chinese input.
  - For scrolling, forward pan gestures as `synthesizeScrollGesture` or touch events rather than wheel deltas.
- In DOM-streaming mode, selectors or rrweb node IDs can drive the remote element directly (for example, focus and type), which avoids coordinate drift.
- `DOM.getNodeForLocation` exists in CDP, but its parameters were not verified in this session.

### Gaps
- No vendor documentation was found on CJK/IME handling for live views.
- No vendor documentation was found on pinch-zoom (client-side zoom of the image vs remote `synthesizePinchGesture`).

## 5. Mobile considerations and the accessibility tree / DOMSnapshot

### Takeaway
Run the agent browser at a mobile viewport (Browserbase suggests 360×800) and stream at native size, so that text is not blurred by downscaling.

The cheapest ways to save cellular bandwidth and battery:
- Damage-driven frames: no frames when idle.
- Latest-frame-wins pacing.
- Optionally a non-pixel "summary" mode built from the accessibility tree.

`DOMSnapshot.captureSnapshot` (flattened DOM with layout and computed styles, shadow DOM flattened, iframes included) and `Accessibility.getFullAXTree` are the CDP primitives for agent perception, and could also drive a lightweight structural phone view.

### Cited Findings
- **Mobile viewport:** Browserbase recommends 360×800 ("Standard android mobile dimensions"). — [Browserbase md](https://docs.browserbase.com/platform/browser/observability/session-live-view.md)
- **Viewport match:** AgentCore requires `remoteWidth`/`remoteHeight` to match the session viewport. — [AWS](https://docs.aws.amazon.com/bedrock-agentcore/latest/devguide/browser-dcv-integration.html)
- **`DOMSnapshot.captureSnapshot`** (DOMSnapshot domain is experimental):
  - Returns the full DOM tree "including iframes, template contents, and imported documents" in a flattened array, with layout and whitelisted computed styles. "Shadow DOM in the returned DOM tree is flattened."
  - Parameters: `computedStyles` (whitelist), `includePaintOrder`, `includeDOMRects`, `includeBlendedBackgroundColors`, `includeTextColorOpacities`.

  — [CDP JSON](https://raw.githubusercontent.com/ChromeDevTools/devtools-protocol/master/json/browser_protocol.json)
- **`Accessibility.getFullAXTree`** (domain experimental) takes optional `depth` and `frameId` and returns `nodes: AXNode[]`. — [CDP JSON](https://raw.githubusercontent.com/ChromeDevTools/devtools-protocol/master/json/browser_protocol.json)
- **Damage-driven capture:** screencast and Browserbase's capture produce frames only on change, so idle periods produce no frames. — [Browserbase blog](https://browserbase.com/blog/session-recordings)
- **Encoding CPU:** JPEG encoding is CPU-heavy on the browser host compared with PNG, which matters for host density rather than phone battery. — [Browserbase blog](https://browserbase.com/blog/session-recordings)
- **Latency vs quality in capture pipelines:** interactive content benefits from low end-to-end latency, and pipelines may lower quality to avoid dropping frames. — [Chromium design doc: auto-throttled screen capture](https://chromium.org/developers/design-documents/auto-throttled-screen-capture-and-mirroring)

### Inferences
- **Suggested tiered strategy for the product:**
  1. Default "watch" mode: CDP screencast at the native mobile viewport (DPR 2), JPEG quality around 60–80, `maxFramesInFlight=1` with `sendLastFrame`, and frame drops under poor network.
  2. "Take over" mode: upgrade to WebRTC H.264 (hardware decode on phones, so better for battery than decoding many JPEGs in JS) with lower latency, or keep screencast with an increased fps cap.
  3. Optional "reader" mode built from the AX tree or `DOMSnapshot`: crisp native text with tiny payloads, but not a faithful view.
- An NVR-style draw-command stream is the long-term ideal but demands a Chromium fork.
- Hardware video decode on mobile is generally more energy-efficient than continuous software JPEG decode plus canvas paint at high fps. This is a general engineering inference; no source measured it for this use case.

### Gaps
- No measured battery or bandwidth comparisons on phones between JPEG screencast, WebRTC and DOM streaming were found.
- No vendor publishes kbps figures for mobile live view.
