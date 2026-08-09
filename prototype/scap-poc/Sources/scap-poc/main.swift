// scap-poc
//
// Standalone spike to validate the assumption behind jit.airplay.receive:
// that macOS's built-in AirPlay Receiver can be captured cleanly with
// ScreenCaptureKit, and to find out whether it targets a specific display
// (so we could point it at a dedicated/virtual display instead of hijacking
// the main screen).
//
// Usage:
//   swift run scap-poc                      -> lists capturable displays and exits
//   swift run scap-poc --display 0           -> captures display index 0 for 30s,
//                                                dropping a PNG snapshot every 2s
//                                                into ./captures, plus audio stats
//   swift run scap-poc --display 0 --duration 60 --interval 1 --out ./captures
//
// Before running: Apple menu > System Settings > General > AirDrop & Handoff >
// AirPlay Receiver must be ON. Then AirPlay to this Mac from an iPhone/iPad
// *while this tool is capturing* to see whether the mirrored content shows up
// in the snapshots.
//
// First run will prompt for Screen Recording permission for the process that
// launched this (Terminal, or your IDE) - that's expected, grant it and re-run.

import AppKit
import ScreenCaptureKit
import CoreMedia
import CoreImage

struct Args {
    var displayIndex: Int?
    var duration: Double = 30
    var interval: Double = 2
    var outDir: String = "./captures"
}

func parseArgs() -> Args {
    var a = Args()
    let raw = CommandLine.arguments.dropFirst()
    var it = raw.makeIterator()
    while let flag = it.next() {
        switch flag {
        case "--display":
            if let v = it.next() { a.displayIndex = Int(v) }
        case "--duration":
            if let v = it.next() { a.duration = Double(v) ?? a.duration }
        case "--interval":
            if let v = it.next() { a.interval = Double(v) ?? a.interval }
        case "--out":
            if let v = it.next() { a.outDir = v }
        default:
            break
        }
    }
    return a
}

func screenInfo(for displayID: CGDirectDisplayID) -> (name: String, scale: CGFloat) {
    for screen in NSScreen.screens {
        if let num = screen.deviceDescription[NSDeviceDescriptionKey("NSScreenNumber")] as? NSNumber,
           num.uint32Value == displayID {
            return (screen.localizedName, screen.backingScaleFactor)
        }
    }
    return ("(unknown / not in NSScreen.screens - possibly headless or virtual)", 2.0)
}

final class Recorder: NSObject, SCStreamOutput, SCStreamDelegate {
    let outDir: String
    let interval: TimeInterval
    var lastSnapshot: Date = .distantPast
    var frameCount = 0
    var audioBufferCount = 0
    var lastLoggedSize: CGSize = .zero
    let ciContext = CIContext()

    init(outDir: String, interval: TimeInterval) {
        self.outDir = outDir
        self.interval = interval
    }

    func stream(_ stream: SCStream, didOutputSampleBuffer sampleBuffer: CMSampleBuffer, of type: SCStreamOutputType) {
        guard sampleBuffer.isValid else { return }

        switch type {
        case .screen:
            handleScreen(sampleBuffer)
        case .audio:
            audioBufferCount += 1
            if audioBufferCount % 100 == 1 {
                print("[audio] buffers received so far: \(audioBufferCount)")
            }
        default:
            break
        }
    }

    private func handleScreen(_ sampleBuffer: CMSampleBuffer) {
        guard let pixelBuffer = CMSampleBufferGetImageBuffer(sampleBuffer) else { return }
        frameCount += 1

        let w = CVPixelBufferGetWidth(pixelBuffer)
        let h = CVPixelBufferGetHeight(pixelBuffer)
        let size = CGSize(width: w, height: h)
        if size != lastLoggedSize {
            print("[video] frame size changed -> \(w)x\(h) (frame #\(frameCount))")
            lastLoggedSize = size
        }

        // Log SCK's own status for this frame (idle/blank/complete/etc) if present -
        // useful to see whether the receiver reports "no signal" vs "streaming".
        if let attachmentsArray = CMSampleBufferGetSampleAttachmentsArray(sampleBuffer, createIfNecessary: false) as? [[SCStreamFrameInfo: Any]],
           let attachments = attachmentsArray.first,
           let statusRaw = attachments[.status] as? Int,
           let status = SCFrameStatus(rawValue: statusRaw) {
            if frameCount % 60 == 1 {
                print("[video] frame #\(frameCount) status = \(status)")
            }
        }

        let now = Date()
        guard now.timeIntervalSince(lastSnapshot) >= interval else { return }
        lastSnapshot = now
        saveSnapshot(pixelBuffer, width: w, height: h)
    }

    private func saveSnapshot(_ pixelBuffer: CVPixelBuffer, width: Int, height: Int) {
        let ciImage = CIImage(cvPixelBuffer: pixelBuffer)
        guard let cgImage = ciContext.createCGImage(ciImage, from: ciImage.extent) else { return }
        let rep = NSBitmapImageRep(cgImage: cgImage)
        guard let data = rep.representation(using: .png, properties: [:]) else { return }

        let ts = ISO8601DateFormatter().string(from: Date()).replacingOccurrences(of: ":", with: "-")
        let path = (outDir as NSString).appendingPathComponent("frame-\(ts).png")
        do {
            try data.write(to: URL(fileURLWithPath: path))
            print("[video] wrote \(path) (\(width)x\(height))")
        } catch {
            print("[video] failed to write snapshot: \(error)")
        }
    }

    func stream(_ stream: SCStream, didStopWithError error: Error) {
        print("[stream] stopped with error: \(error)")
    }
}

@main
struct Main {
    static func main() async {
        let args = parseArgs()

        do {
            try FileManager.default.createDirectory(atPath: args.outDir, withIntermediateDirectories: true)
        } catch {
            print("Could not create output dir \(args.outDir): \(error)")
            exit(1)
        }

        let content: SCShareableContent
        do {
            content = try await SCShareableContent.excludingDesktopWindows(false, onScreenWindowsOnly: false)
        } catch {
            print("""
            Failed to get shareable content: \(error)

            This almost always means Screen Recording permission hasn't been
            granted to this process yet. Go to System Settings > Privacy &
            Security > Screen Recording and enable it for Terminal (or
            whatever launched this binary), then re-run.
            """)
            exit(1)
        }

        guard args.displayIndex != nil else {
            print("Capturable displays:")
            for (i, display) in content.displays.enumerated() {
                let info = screenInfo(for: display.displayID)
                print("  [\(i)] displayID=\(display.displayID) \(display.width)x\(display.height) name=\"\(info.name)\" backingScale=\(info.scale)")
            }
            print("\nRe-run with --display <index> to start capturing. Turn on AirPlay Receiver")
            print("(System Settings > General > AirDrop & Handoff) and AirPlay to this Mac")
            print("from an iPhone/iPad while capturing, then inspect the PNGs written to")
            print("\(args.outDir) to see whether the mirrored content was captured.")
            exit(0)
        }

        let idx = args.displayIndex!
        guard idx >= 0, idx < content.displays.count else {
            print("Display index \(idx) out of range (0..<\(content.displays.count)). Run without --display to list.")
            exit(1)
        }

        let display = content.displays[idx]
        let info = screenInfo(for: display.displayID)
        let scale = info.scale

        print("Capturing display [\(idx)] \"\(info.name)\" (\(display.width)x\(display.height) pt, scale \(scale)) for \(args.duration)s, snapshot every \(args.interval)s -> \(args.outDir)")
        print("Make sure AirPlay Receiver is ON and AirPlay to this Mac now.")

        let filter = SCContentFilter(display: display, excludingWindows: [])

        let config = SCStreamConfiguration()
        config.width = Int(CGFloat(display.width) * scale)
        config.height = Int(CGFloat(display.height) * scale)
        config.pixelFormat = kCVPixelFormatType_32BGRA
        config.showsCursor = false
        config.minimumFrameInterval = CMTime(value: 1, timescale: 30)
        config.queueDepth = 5
        config.capturesAudio = true
        config.sampleRate = 48000
        config.channelCount = 2

        let recorder = Recorder(outDir: args.outDir, interval: args.interval)
        let stream = SCStream(filter: filter, configuration: config, delegate: recorder)

        do {
            try stream.addStreamOutput(recorder, type: .screen, sampleHandlerQueue: DispatchQueue(label: "scap.video"))
            try stream.addStreamOutput(recorder, type: .audio, sampleHandlerQueue: DispatchQueue(label: "scap.audio"))
            try await stream.startCapture()
        } catch {
            print("Failed to start capture: \(error)")
            exit(1)
        }

        try? await Task.sleep(nanoseconds: UInt64(args.duration * 1_000_000_000))

        do {
            try await stream.stopCapture()
        } catch {
            print("Failed to stop capture cleanly: \(error)")
        }

        print("Done. \(recorder.frameCount) video frames, \(recorder.audioBufferCount) audio buffers seen.")
        print("Inspect \(args.outDir) for snapshots.")
    }
}
