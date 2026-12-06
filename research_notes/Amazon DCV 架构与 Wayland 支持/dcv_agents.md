# Amazon DCV for AI agents and embedded live views (AgentCore Browser, WorkSpaces, Nova Act, third parties)

Research date: 2026-12-05. Sources are mostly AWS primary documentation and AWS GitHub repos. Two fetches failed: the AWS ML blog (body not returned) and an HKU mirror (404). Claims from those pages rely on search snippets and the sample repo README, and are marked as such.

## Q1. AgentCore Browser live view: architecture, embedding, auth, takeover, recording, viewport, mobile, latency, desktop/OS

### Takeover
AgentCore Browser runs one dedicated DCV server per browser session. A browser-side DCV Web Client gets the stream over a WebSocket authenticated by a SigV4-presigned URL. AWS wraps that client in a `BrowserLiveView` React component in the `bedrock-agentcore` npm package.

Human takeover is a control-plane switch, `UpdateBrowserStream` with automationStream ENABLED/DISABLED, that gates the agent's CDP channel. It is not a DCV feature.

Session "recording" is a DOM/CDP/network event log (ndjson.gz in S3), not a DCV video capture.

### Cited Findings
**Architecture and DCV**
- "Amazon Bedrock AgentCore's Live View is powered by AWS DCV. Each browser session launches a dedicated DCV server that streams the browser interface and enables real-time user interaction." — [AgentCore docs: Rendering live view using AWS DCV Web Client](https://docs.aws.amazon.com/bedrock-agentcore/latest/devguide/browser-dcv-integration.md)
- Each session has two streams, returned by `GetBrowserSession`:
  - `automationStream`: `wss://bedrock-agentcore.<Region>.amazonaws.com/browser-streams/aws.browser.v1/sessions/<id>/automation`, which is CDP and has a `streamStatus` of ENABLED/DISABLED.
  - `liveViewStream`: `https://bedrock-agentcore.<Region>.amazonaws.com/browser-streams/aws.browser.v1/sessions/<id>/live-view`.
  - Source: [AgentCore docs: Managing browser sessions](https://docs.aws.amazon.com/bedrock-agentcore/latest/devguide/browser-managing-sessions.html)
- DCV handshake: `dcv.authenticate(url)` opens the `/live-view/auth` WebSocket, then the DCV viewer opens the `/live-view` main channel. — [bedrock-agentcore-sdk-typescript docs/BROWSER_LIVE_VIEW.md](https://github.com/aws/bedrock-agentcore-sdk-typescript/blob/main/docs/BROWSER_LIVE_VIEW.md)
- The live view stream goes "straight from AgentCore to your browser over Amazon DCV". It does not pass through the app's server. — [awslabs/bedrock-agentcore-samples-typescript browser-live-view-agent](https://github.com/awslabs/bedrock-agentcore-samples-typescript/tree/main/use-cases/browser-live-view-agent); the same point appears in a search snippet of the [AWS ML blog "Embed a live AI browser agent in your React app"](https://aws.amazon.com/blogs/machine-learning/embed-a-live-ai-browser-agent-in-your-react-app-with-amazon-bedrock-agentcore), which syndicated around 2026-04-10.

**React component and embedding**
- Install with `npm install bedrock-agentcore`. Usage: `import { BrowserLiveView } from 'bedrock-agentcore/browser/live-view'` and `<BrowserLiveView signedUrl={presignedUrl} remoteWidth={1920} remoteHeight={1080} />`.
- The component "handles WebSocket connection, DCV protocol negotiation, video stream decoding, and frame rendering. It auto-scales to fit its parent container while preserving aspect ratio."
- remoteWidth/remoteHeight must match the session viewport. If they don't, the result is "cropping or black bars."
- Source: [AgentCore DCV integration doc](https://docs.aws.amazon.com/bedrock-agentcore/latest/devguide/browser-dcv-integration.md)
- The DCV Web Client SDK "is not published to npm", so the SDK vendors it at `nice-dcv-web-client-sdk/` (about 4.5 MB).
  - Bundlers must alias it as `dcv` and `dcv-ui` and copy `dcvjs-esm/` and `dcv-ui/` (workers and WASM decoders) to the build output. Without them the result is a blank screen.
  - The UI piece depends on `@cloudscape-design/components`.
  - Scaling uses a `ResizeObserver` plus a pure `calculateScale()`.
  - Under React StrictMode, duplicate connections are guarded by module-level `moduleAuth` state.
  - Source: [BROWSER_LIVE_VIEW.md](https://github.com/aws/bedrock-agentcore-sdk-typescript/blob/main/docs/BROWSER_LIVE_VIEW.md)

**Authentication and session URLs**
- `generateLiveViewUrl(expiresIn = 300)` SigV4-presigns the live-view endpoint for service `bedrock-agentcore`, with auth in query parameters. It is "suitable for browser-side WebSocket connections where custom headers cannot be sent."
  - The code sets no explicit max expiry.
  - It throws "No active session. Call startSession() first."
  - Source: [bedrock-agentcore-sdk-typescript src/tools/browser/client.ts](https://github.com/aws/bedrock-agentcore-sdk-typescript/blob/main/src/tools/browser/client.ts)
- Signing gotchas:
  - Live-view must be signed with an `https:` scheme. "If you sign with `wss:`, the SigV4 canonical request differs" (symptom: auth works, then the stream fails with code 1006).
  - Server-side automation uses `generateWebSocketUrl()` with header-based `sign()`.
  - Don't bundle Node credential providers into browser code. Presign server-side, or use `@smithy/signature-v4` directly.
  - Source: [BROWSER_LIVE_VIEW.md](https://github.com/aws/bedrock-agentcore-sdk-typescript/blob/main/docs/BROWSER_LIVE_VIEW.md)
- The sample app presigns on the server (Express on 127.0.0.1:3001) after `startSession` and hands the URL, which expires after 5 minutes, to the React client. The agent is a Strands agent with BedrockModel, and its tools are navigate/click/type/getText/getHtml/evaluate. — [browser-live-view-agent sample](https://github.com/awslabs/bedrock-agentcore-samples-typescript/tree/main/use-cases/browser-live-view-agent)
- The DCV Web Client SDK added the hooks that make SigV4 possible in 1.9.100 (2025-07-02):
  - `httpExtraSearchParamsCallback` ("customize the URL when establishing a WebSocket connection to the Amazon DCV server (eg adding SigV4)")
  - `httpExtraHeadersCallback`
  - Release 1.13.2 (2026-02-19) exposed both on the `DCVViewer` React component via `observers`.
  - Source: [DCV Web Client SDK release notes](https://docs.aws.amazon.com/dcv/latest/websdkguide/doc-history-release-notes.html)

**Takeover / human in the loop**
- `UpdateBrowserStream` with `automationStreamUpdate.streamStatus` DISABLED or ENABLED is documented as "useful when you need to enter sensitive information like login credentials that you don't want the agent to see." — [Managing browser sessions](https://docs.aws.amazon.com/bedrock-agentcore/latest/devguide/browser-managing-sessions.html)
- The console live view offers "Interactive controls to take over or release control from automation" and "Ability to interact directly with the browser when control is enabled." — [Session recording and replay doc](https://docs.aws.amazon.com/bedrock-agentcore/latest/devguide/browser-session-recording.html)
- The AWS "complete browser experience" sample lists "Live view with interactive control (take/release)" and "Adjust display resolution on the fly." — [same doc](https://docs.aws.amazon.com/bedrock-agentcore/latest/devguide/browser-session-recording.html), pointing to [amazon-bedrock-agentcore-samples 02-browser](https://github.com/awslabs/amazon-bedrock-agentcore-samples/tree/main/01-features/03-connect-your-agent-to-anything/02-browser)
- The TS SDK has no "takeover" method. The closest is `updateBrowserStream(params)`, which toggles the automation stream. — [client.ts](https://github.com/aws/bedrock-agentcore-sdk-typescript/blob/main/src/tools/browser/client.ts)
- Third-party usage: Boise State's agentcore-public-stack has PRs titled "mint a live view for a browser takeover" and "add the sign-in viewer", which suggests use for human sign-in handoff. Titles only; I did not read the content. — [PR #1166](https://github.com/Boise-State-Development/agentcore-public-stack/pull/1166), [PR #1177](https://github.com/Boise-State-Development/agentcore-public-stack/pull/1177)

**Recording / session replay**
- Recording is enabled per custom browser (`create_browser(recording={"enabled": True, "s3Location": {...}})`) and needs an execution role with S3 PutObject etc.
- It captures "DOM changes and mutations", user actions, console logs, CDP events and network events.
- It uploads in chunks as `s3://bucket/prefix/<session-id>/batch_N.ndjson.gz`.
- The console replay offers a "Video Player" with a timeline plus Pages/User Actions/DOM/Console/CDP/Network panels.
- Source: [Session recording and replay](https://docs.aws.amazon.com/bedrock-agentcore/latest/devguide/browser-session-recording.html)

**Viewport, resolution and OS-level control**
- The default viewport is 1456×819, set via `viewPort` on `StartBrowserSession`. The session timeout is configurable (examples use 300–3600 s). — [Managing browser sessions](https://docs.aws.amazon.com/bedrock-agentcore/latest/devguide/browser-managing-sessions.html); [Browser OS action](https://docs.aws.amazon.com/bedrock-agentcore/latest/devguide/browser-invoke.html)
- The `InvokeBrowser` API (`POST /browsers/{id}/sessions/invoke`) gives OS-level control alongside CDP:
  - mouseClick/Move/Drag/Scroll
  - keyType (ASCII only, ≤10,000 chars)
  - keyPress
  - keyShortcut (≤5 keys)
  - screenshot (PNG of the "full OS desktop (not just the browser viewport)")
  - It is aimed at print/file dialogs, JS alerts, context menus and cross-window drag-and-drop.
  - Source: [Browser OS action](https://docs.aws.amazon.com/bedrock-agentcore/latest/devguide/browser-invoke.html)
- In the Nova Act README, AgentCore Browser warns that keyboard commands "may not translate correctly between systems." — [aws/nova-act README](https://raw.githubusercontent.com/aws/nova-act/main/README.md)

### Inferences
- The two-stream design is the reusable pattern: CDP for the agent, DCV pixels for the human, and an orchestrator flag gating the agent's channel. During takeover, the human drives input through DCV while the agent's CDP is disabled.
- "Recording" is evidently rrweb-style DOM capture, not encoded DCV video. The "video player" in the console is probably a DOM-replay renderer. This is unconfirmed; the docs never say the recording is pixel video.
- AgentCore Browser is functionally a small OS desktop, not just a headless Chrome. InvokeBrowser screenshots the "full OS desktop" and handles OS dialogs, and a DCV server needs a display. AWS does not document the OS or display server; Linux with an X11 (Xvfb/Xdcv-style) virtual display is a reasonable guess but unverified.
- Per-session DCV servers combined with presigned WebSocket URLs mean AWS runs a gateway-like auth layer at `bedrock-agentcore.<region>.amazonaws.com/browser-streams/...`. That layer validates SigV4 and proxies to the session's DCV server, likely in a role analogous to the DCV Connection Gateway. This is inference.

### Gaps
- I found no AWS doc on the browser host's OS or display server (X11 vs Wayland), or the DCV server version.
- I found no documented general-purpose AgentCore "desktop" (OS-level computer-use) environment beyond Browser plus InvokeBrowser. A search for an AgentCore Linux virtual desktop returned only third-party projects.
- There is no documented latency/fps claim for AgentCore live view, and no doc on whether takeover input actually travels over DCV or another channel.
- Mobile support for the AgentCore live view itself isn't documented. The underlying DCV SDK ≥1.10.1 supports mobile browsers (see Q3); I can't confirm which SDK version is vendored in `bedrock-agentcore`.
- I couldn't fetch the full AWS ML blog text, so details such as the exact IAM permissions are unverified. A search snippet says Live View "requires only Amazon Bedrock AgentCore permissions."
- The max presign lifetime and behavior on expiry mid-stream are undocumented. The doc only says to check expiry if the view is blank.

## Q2. Other AWS products using DCV for agents or live views (Code Interpreter, Nova Act, Quick Suite, WorkSpaces, Secure Browser, AppStream)

### Takeaway
DCV is documented for:
- AgentCore Browser live view
- Nova Act's UI-takeover "Human Intervention Service"
- the managed EUC family (WorkSpaces, AppStream 2.0, WorkSpaces Secure Browser)

I found no evidence that AgentCore Code Interpreter or Amazon Quick Suite agents stream pixels over DCV.

### Cited Findings
- Nova Act HITL: you subclass `HumanInputCallbacksBase` with `approve` (async human approval) and `ui_takeover` ("real-time human control of a remote browser session", e.g. CAPTCHAs). These are passed via `human_input_callbacks`.
  - The state guardrail is suspended during takeover and re-armed when control returns.
  - Time in takeover is excluded from "Approx. Time Worked".
  - To view and interact with the remote browser outside the AWS Console, you deploy a "Human Intervention Service" whose UI takeover pattern "streams the live browser session to your local browser via DCV."
  - Nova Act integrates with AgentCore Browser via `AgentCoreBrowserSessionProvider`, which passes the CDP endpoint and headers.
  - Source: [aws/nova-act README](https://raw.githubusercontent.com/aws/nova-act/main/README.md)
- Nova Act's HITL capabilities were announced at re:Invent 2025, in a secondary write-up of session AIM3334. — [DEV Community recap](https://dev.to/kazuya_dev/aws-reinvent-2025-beyond-web-browsers-hitl-and-tool-integration-for-nova-agents-aim3334-18e)
- WorkSpaces Secure Browser (formerly WorkSpaces Web, renamed May 2024) streams encrypted pixels of a remote Chrome. It is described (via search snippets of the AWS FAQ/docs) as powered by the Amazon DCV web browser client. — [WorkSpaces Secure Browser browser/device compatibility](https://docs.aws.amazon.com/workspaces-web/latest/adminguide/browser-device-compatibility.html); [rename announcement](https://aws.amazon.com/about-aws/whats-new/2024/05/amazon-workspaces-web-amazon-workspaces-secure-browser)
- The AWS HPC blog says the managed EUC services (WorkSpaces, AppStream 2.0, WorkSpaces Web) all use DCV as the display protocol. — [AWS HPC Blog: DCV in 2022, a year in review](https://aws.amazon.com/blogs/hpc/dcv-in-2022-a-year-in-review)

### Inferences
- Secure Browser is architecturally the closest precedent to AgentCore Browser: a managed, isolated Chrome pixel-streamed over DCV to a web client. AgentCore Browser looks like the same idea, plus a CDP automation port and API-gated control.
- Code Interpreter shares AgentCore's pricing and API shape (InvokeBrowser "follows the same pattern as InvokeCodeInterpreter"), but it has no visual surface and nothing indicates a DCV stream.

### Gaps
- I found no source on WorkSpaces-specific "agent" features (e.g., agents operating inside a WorkSpace over DCV) or on Amazon Quick Suite / Quick Automate using DCV. These were not researched in depth due to the call budget.
- I couldn't confirm whether Nova Act's Human Intervention Service uses the AgentCore live-view endpoint or a separate DCV deployment. The README phrasing suggests the former.

## Q3. DCV Web Client SDK: API surface, licensing, samples, browser and mobile support

### Takeaway
The SDK is a downloadable, unpublished-to-npm JS library with two layers:
- `dcvjs`, a UMD/ESM core with `authenticate`/`connect`
- `dcv-ui`, a `DCVViewer` React component using Cloudscape

Since 2025 it has gained exactly what agent products need: SigV4 hooks, mobile browsers, a WebCodecs default, and a probe API. License terms for non-AWS use were not found in public docs.

### Cited Findings
- Core flow:
  - `dcv.setLogLevel(...)`
  - `dcv.authenticate(serverUrl, {promptCredentials, error, success})`. The success callback returns `[{sessionId, authToken}]` and the credentials callback uses `auth.sendCredentials({...})`.
  - `dcv.connect({url, sessionId, authToken, divId, callbacks: {firstFrame, ...}})` returns a Promise of the Connection.
  - The SDK is importable as UMD, or as ESM since 1.1.0.
  - Source: [Web Client SDK: Connect and get first frame](https://docs.aws.amazon.com/dcv/latest/websdkguide/establish-connection.html)
- Features: Windows and Linux servers, streaming modes, file transfer, printing, clipboard, stereo audio, touchscreen, stylus, multi-monitor. The SDK supports DCV server 2020+. — [What is the DCV Web Client SDK](https://docs.aws.amazon.com/dcv/latest/websdkguide/what-is.html)
- Desktop browser support: Chrome, Firefox, Edge and Safari (macOS), each for the latest three major versions. — [What is the DCV Web Client SDK](https://docs.aws.amazon.com/dcv/latest/websdkguide/what-is.html)
- Release history highlights, from [release notes](https://docs.aws.amazon.com/dcv/latest/websdkguide/doc-history-release-notes.html):
  - 1.1.0 (2022-02): `DCVViewer` React component (Web UI SDK).
  - 1.0.3: experimental WebCodecs (`enableWebCodecs`), image/png clipboard, server screenshot observer.
  - 1.0.4: multiple connections per page, CDN loading.
  - 1.2.0: max frame 4096×2160 noted.
  - 1.8.4 (2024-10): renamed "Amazon DCV Web Client SDK"; `enableHighPixelDensity`; new errors (GATEWAY_BUSY, TRANSPORT_ERROR...).
  - **1.9.100 (2025-07-02):** `httpExtraSearchParamsCallback` and `httpExtraHeadersCallback` (SigV4).
  - **1.10.1 (2025-10-22):** "Added mobile browser support (Chrome on Android, Chrome and Safari on iOS)", `gestureEvent` callback, `setTrackpadMode`, `probe` API, gamepad.
  - **1.13.2 (2026-02-19):** `observers` on DCVViewer for the SigV4 callbacks; `getMaxAllowedMonitorDimensions`.
  - **1.15.5 (2026-10-13):** WebGL now required (new closing reason `UNSUPPORTED_RENDERER`); `enableWebCodecs` defaults to true; `locale`/`messages` localization for DCVViewer; 4K on Safari via the Broadway decoder.
- Distribution: download plus GPG signature from the DCV download site. The developer guide asks that `third-party-licenses.txt` include the SDK package's third-party license file. Per search snippets of the [Getting started guide](https://docs.aws.amazon.com/dcv/latest/websdkguide/getting-started.html), the SDK must be used with DCV server software.
- Samples:
  - [aws/bedrock-agentcore-sdk-typescript live-view](https://github.com/aws/bedrock-agentcore-sdk-typescript/tree/main/src/tools/browser/live-view), a production wrapper
  - [browser-live-view-agent sample](https://github.com/awslabs/bedrock-agentcore-samples-typescript/tree/main/use-cases/browser-live-view-agent)
  - The Python `BrowserViewerServer` local viewer in [amazon-bedrock-agentcore-samples](https://github.com/awslabs/amazon-bedrock-agentcore-samples/tree/main/01-features/03-connect-your-agent-to-anything/02-browser)
  - A community workshop that installs `dcvjs` manually: [ihatesea69/Bedrock-AgentCore-Workshop-FPT-University](https://github.com/ihatesea69/Bedrock-AgentCore-Workshop-FPT-University)

### Inferences
- An independent team can reuse the stock SDK against its own DCV servers (EC2 or on-prem). For a token-gated multi-tenant design it can mirror AWS: per-session DCV server plus an auth proxy validating a signed query parameter, injected via `httpExtraSearchParamsCallback`.
- The AWS SDK's vendoring of `nice-dcv-web-client-sdk` (about 4.5 MB, including workers and WASM decoders) under the `bedrock-agentcore` package (Apache-2.0 SDK repo) suggests AWS permits redistribution of the client in that context. Whether that extends to arbitrary third-party apps isn't stated.
- Mobile embedding is only viable from SDK ≥1.10.1 (Oct 2025). Earlier agent viewers would have been desktop-only.

### Gaps
- I couldn't retrieve the exact license/EULA text governing the Web Client SDK for use outside AWS; it is likely inside the archive.
- I did not fetch the full API reference (e.g., `requestDisplayLayout`, clipboard and keyboard APIs). Names beyond those in the release notes are unverified here.

## Q4. Third-party and open-source agent products using DCV

### Takeaway
Public evidence of non-AWS agent products using DCV is thin. The visible ecosystem is AWS samples plus community projects built on AgentCore's live view. Open agent sandboxes overwhelmingly use VNC/noVNC (and Cloudflare offers its own HITL live view).

### Cited Findings
- [Boise-State-Development/agentcore-public-stack](https://github.com/Boise-State-Development/agentcore-public-stack/pull/1166) mints AgentCore live views for browser takeover.
- [awslabs/media-resource-manager PR #104](https://github.com/awslabs/media-resource-manager/pull/104) opens sessions in a console viewer and adds a TCP option for the native DCV client.
- Coder publishes an "Amazon DCV Windows" workspace module. — [Coder registry](https://registry.coder.com/modules/coder/amazon-dcv-windows)
- Open-managed-agents adds an agent-desktop view using noVNC, not DCV. — [krahimov/open-managed-agents PR #61](https://github.com/krahimov/open-managed-agents/pull/61)
- Agentastic runs each Linux computer as a TigerVNC display with Openbox, per a search snippet. — [agentastic.dev](https://www.agentastic.dev/blog/computer-use-agents)
- Cloudflare Browser Run has a competing "human in the loop" live-view feature, with a 2026-07-28 changelog. — [Cloudflare docs](https://developers.cloudflare.com/browser-run/features/human-in-the-loop)

### Inferences
- DCV's adoption barrier for third parties is distribution and licensing (not on npm, a download-and-vendor model, DCV server licensing off-EC2) rather than capability. That likely explains the VNC dominance in open-source agent sandboxes.

### Gaps
- I found no commercial non-AWS computer-use vendor (e.g., E2B, Browserbase, Anthropic/OpenAI agent sandboxes) documented as using DCV.

## Q5. Pricing implications

### Takeaway
AgentCore Browser is billed on consumed vCPU and peak memory per second, with no separate charge listed for Live View or Session Replay beyond S3 storage and data transfer. DCV itself on EC2 is not separately charged (per long-standing AWS DCV pricing; not re-verified in this pass).

### Cited Findings
- Browser and Code Interpreter rates:
  - $0.0895 per vCPU-hour and $0.00945 per GB-hour.
  - Billed per second (1 s minimum). CPU is billed on actual consumption ("no CPU charges" during I/O wait); memory on peak usage, with a 128 MB minimum.
  - Live View and Session Replay are listed as features with no separate price.
  - Browser Profiles storage is billed at S3 Standard rates from 2026-04-15. Data transfer is at EC2 rates.
  - Source: [AgentCore pricing](https://aws.amazon.com/bedrock/agentcore/pricing/)
- AWS worked example: 10-minute session, 80% I/O wait, 2 vCPU, 4 GB, giving $0.012267/session ($1,226.67 for 100K sessions/month). — [AgentCore pricing](https://aws.amazon.com/bedrock/agentcore/pricing/)

### Inferences
- Because CPU used by the DCV encoder counts as consumed CPU, an open live view probably raises per-session cost relative to headless automation. AWS doesn't quantify this.
- Live view egress (pixel streaming) is plausibly billed as data transfer, but this is unconfirmed.

### Gaps
- I did not re-fetch the DCV pricing page in this pass to confirm "free on EC2" and the off-EC2 license price.
- There is no AWS figure for live-view bandwidth per session.
