// Minimal SwiftUI iOS demo app hosting Linux AArch64 programs via VMIA.xcframework.
// Bundle `alpine-aarch64.pack` in the app's Resources to boot a login shell + Wayland display.

import SwiftUI
import UIKit

@main
public struct VmiaDemoApp: App {
    @StateObject private var session = VmiaSession()

    public init() {}

    public var body: some Scene {
        WindowGroup {
            VmiaContentView(session: session)
        }
    }
}

struct VmiaContentView: View {
    @ObservedObject var session: VmiaSession
    @State private var inputLine: String = ""

    var body: some View {
        TabView {
            terminalTab
                .tabItem { Label("Terminal", systemImage: "terminal") }
            displayTab
                .tabItem { Label("Display", systemImage: "rectangle.on.rectangle") }
        }
    }

    private var terminalTab: some View {
        VStack(spacing: 8) {
            HStack {
                Text(session.running ? "Running (no-JIT)" : "Stopped")
                    .font(.caption.monospaced())
                    .foregroundStyle(session.running ? .green : .secondary)
                Spacer()
                if session.running {
                    Button("Stop", role: .destructive) { session.stop() }
                } else {
                    Button("Start Alpine") { startBundledAlpine() }
                }
            }
            .padding(.horizontal)

            if let err = session.lastError {
                Text(err)
                    .font(.caption.monospaced())
                    .foregroundStyle(.red)
                    .padding(.horizontal)
            }

            ScrollView {
                Text(session.terminalText.isEmpty ? "Tap Start Alpine to boot Linux ARM64..." : session.terminalText)
                    .font(.system(size: 12, design: .monospaced))
                    .frame(maxWidth: .infinity, alignment: .leading)
                    .padding(8)
            }
            .background(Color.black.opacity(0.92))
            .foregroundStyle(Color.green)
            .clipShape(RoundedRectangle(cornerRadius: 8))
            .padding(.horizontal)

            HStack {
                TextField("Command...", text: $inputLine)
                    .textFieldStyle(.roundedBorder)
                    .textInputAutocapitalization(.never)
                    .autocorrectionDisabled()
                    .onSubmit(sendCurrentLine)
                Button("Send", action: sendCurrentLine)
                    .disabled(!session.running)
            }
            .padding([.horizontal, .bottom])
        }
    }

    private var displayTab: some View {
        VmiaDisplayView(session: session)
            .background(Color.black)
            .ignoresSafeArea(edges: .bottom)
    }

    private func sendCurrentLine() {
        guard session.running else { return }
        session.sendInput(inputLine + "\n")
        inputLine = ""
    }

    private func startBundledAlpine() {
        let pack = Bundle.main.path(forResource: "alpine-aarch64", ofType: "pack") ?? ""
        session.start(rootPath: pack)
    }
}

final class VmiaSurfaceUIView: UIView {
    weak var session: VmiaSession?

    override init(frame: CGRect) {
        super.init(frame: frame)
        layer.contentsGravity = .resizeAspect
        isMultipleTouchEnabled = false
    }

    required init?(coder: NSCoder) { nil }

    override func touchesBegan(_ touches: Set<UITouch>, with event: UIEvent?) {
        guard let pt = touches.first?.location(in: self) else { return }
        session?.forwardPointerMotion(x: pt.x, y: pt.y)
        session?.forwardPointerButton(pressed: true)
    }

    override func touchesMoved(_ touches: Set<UITouch>, with event: UIEvent?) {
        guard let pt = touches.first?.location(in: self) else { return }
        session?.forwardPointerMotion(x: pt.x, y: pt.y)
    }

    override func touchesEnded(_ touches: Set<UITouch>, with event: UIEvent?) {
        guard let pt = touches.first?.location(in: self) else { return }
        session?.forwardPointerMotion(x: pt.x, y: pt.y)
        session?.forwardPointerButton(pressed: false)
    }
}

struct VmiaDisplayView: UIViewRepresentable {
    let session: VmiaSession

    func makeUIView(context: Context) -> VmiaSurfaceUIView {
        let view = VmiaSurfaceUIView()
        view.session = session
        session.displayLayer = view.layer
        return view
    }

    func updateUIView(_ uiView: VmiaSurfaceUIView, context: Context) {
        uiView.session = session
        session.displayLayer = uiView.layer
    }
}
