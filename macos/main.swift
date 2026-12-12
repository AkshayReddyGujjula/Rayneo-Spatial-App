import AppKit
import ScreenCaptureKit
import CoreMedia
import CoreVideo
import QuartzCore

func selectedDisplayID(_ ids: [UInt32], requested: UInt32?) -> UInt32? {
    guard let requested, ids.contains(requested) else { return nil }
    return requested
}

final class CaptureController: NSObject, SCStreamOutput, SCStreamDelegate {
    private var stream: SCStream?
    private let imageView = NSImageView()
    private let status = NSTextField(labelWithString: "Capture is stopped. Choose an external display, then press Start.")
    private let popup = NSPopUpButton()
    private let window = NSWindow(contentRect: NSRect(x: 100, y: 100, width: 900, height: 600), styleMask: [.titled, .closable, .miniaturizable, .resizable], backing: .buffered, defer: false)
    private var displays: [SCDisplay] = []
    private var transitioning = false
    private let imageContext = CIContext()

    func launch() {
        let root = NSStackView()
        root.orientation = .vertical
        root.spacing = 12
        root.edgeInsets = NSEdgeInsets(top: 18, left: 18, bottom: 18, right: 18)
        let row = NSStackView()
        popup.addItems(withTitles: ["Loading displays…"])
        let refresh = NSButton(title: "Refresh displays", target: self, action: #selector(loadDisplays))
        let start = NSButton(title: "Start capture", target: self, action: #selector(startCapture))
        let stop = NSButton(title: "Stop", target: self, action: #selector(stopCapture))
        row.addArrangedSubview(popup); row.addArrangedSubview(refresh); row.addArrangedSubview(start); row.addArrangedSubview(stop)
        imageView.imageScaling = .scaleProportionallyUpOrDown
        imageView.wantsLayer = true; imageView.layer?.backgroundColor = NSColor.black.cgColor
        root.addArrangedSubview(row); root.addArrangedSubview(status); root.addArrangedSubview(imageView)
        window.contentView = root; window.title = "RayNeo Spatial — macOS Capture Preview"
        window.center(); window.makeKeyAndOrderFront(nil)
        loadDisplays()
    }

    @objc private func loadDisplays() {
        Task { @MainActor in
            do {
                let content = try await SCShareableContent.excludingDesktopWindows(false, onScreenWindowsOnly: true)
                displays = content.displays
                popup.removeAllItems()
                for d in displays {
                    let label = "Display \(d.displayID) — \(Int(d.width)) × \(Int(d.height))"
                    popup.addItem(withTitle: label)
                }
                popup.selectItem(at: -1)
                if displays.isEmpty { popup.addItem(withTitle: "No connected displays") }
                status.stringValue = displays.isEmpty ? "No available displays. Connect a display and refresh." : "Select a display explicitly. Capture begins only after Start capture."
            } catch { status.stringValue = "Display enumeration failed: \(error.localizedDescription)" }
        }
    }

    @objc private func startCapture() {
        guard stream == nil, !transitioning else { return }
        guard popup.indexOfSelectedItem >= 0, popup.indexOfSelectedItem < displays.count,
              let displayID = selectedDisplayID(displays.map(\.displayID), requested: displays[popup.indexOfSelectedItem].displayID),
              let display = displays.first(where: { $0.displayID == displayID }) else {
            status.stringValue = "No valid explicitly selected display. Refresh and select one."; return
        }
        transitioning = true
        Task { @MainActor in
            defer { transitioning = false }
            do {
                let content = try await SCShareableContent.excludingDesktopWindows(false, onScreenWindowsOnly: true)
                guard let fresh = content.displays.first(where: { $0.displayID == display.displayID }) else { throw NSError(domain: "RayNeoSpatial", code: 1, userInfo: [NSLocalizedDescriptionKey: "Selected display disconnected"]) }
                let excluded = content.applications.filter { $0.processID == ProcessInfo.processInfo.processIdentifier }
                let filter = SCContentFilter(display: fresh, excludingApplications: excluded, exceptingWindows: [])
                let config = SCStreamConfiguration(); config.width = Int(fresh.width); config.height = Int(fresh.height); config.minimumFrameInterval = CMTime(value: 1, timescale: 30); config.queueDepth = 3
                let capture = SCStream(filter: filter, configuration: config, delegate: self)
                try capture.addStreamOutput(self, type: .screen, sampleHandlerQueue: DispatchQueue(label: "rayneo.capture.frames"))
                try await capture.startCapture()
                stream = capture; status.stringValue = "Capturing display \(fresh.displayID); this preview app is excluded to prevent feedback."
            } catch { status.stringValue = "Capture did not start: \(error.localizedDescription)" }
        }
    }

    @objc private func stopCapture() {
        guard let stream else { return }
        self.stream = nil
        Task { @MainActor in do { try await stream.stopCapture(); status.stringValue = "Capture stopped." } catch { status.stringValue = "Stop error: \(error.localizedDescription)" } }
    }

    func stream(_ stream: SCStream, didOutputSampleBuffer sampleBuffer: CMSampleBuffer, of type: SCStreamOutputType) {
        guard type == .screen, let buffer = sampleBuffer.imageBuffer else { return }
        let ci = CIImage(cvImageBuffer: buffer)
        guard let cg = imageContext.createCGImage(ci, from: ci.extent) else { return }
        DispatchQueue.main.async { self.imageView.image = NSImage(cgImage: cg, size: NSSize(width: cg.width, height: cg.height)) }
    }
    func stream(_ stream: SCStream, didStopWithError error: Error) { DispatchQueue.main.async { self.status.stringValue = "Capture stopped: \(error.localizedDescription)" } }
}

if CommandLine.arguments.contains("--selftest") {
    let ids: [UInt32] = [11, 22]
    precondition(selectedDisplayID(ids, requested: 22) == 22)
    precondition(selectedDisplayID(ids, requested: nil) == nil)
    precondition(selectedDisplayID(ids, requested: 99) == nil)
    print("PASS explicit display selection, rejects missing/stale IDs")
    print("NOTE head tracking unavailable: no verified macOS GT IMU transport")
} else if CommandLine.arguments.contains("--list-displays") {
    let semaphore = DispatchSemaphore(value: 0)
    Task {
        do {
            let content = try await SCShareableContent.excludingDesktopWindows(false, onScreenWindowsOnly: true)
            if content.displays.isEmpty { print("No available displays") }
            for d in content.displays { print("\(d.displayID)\t\(d.width)x\(d.height)") }
        } catch { fputs("Display enumeration failed: \(error.localizedDescription)\n", stderr) }
        semaphore.signal()
    }
    semaphore.wait()
} else {
    let app = NSApplication.shared
    app.setActivationPolicy(.regular)
    let controller = CaptureController()
    let delegate = AppDelegate(controller: controller)
    app.delegate = delegate
    withExtendedLifetime(delegate) { app.run() }
}

final class AppDelegate: NSObject, NSApplicationDelegate {
    let controller: CaptureController
    init(controller: CaptureController) { self.controller = controller }
    func applicationDidFinishLaunching(_ notification: Notification) { controller.launch() }
    func applicationShouldTerminateAfterLastWindowClosed(_ sender: NSApplication) -> Bool { true }
}
