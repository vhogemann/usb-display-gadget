import CoreGraphics
import CoreMedia
import CoreVideo
import Foundation
import ScreenCaptureKit

/// Captures a single CGDirectDisplayID as BGRA8888 frames with dirty rects via ScreenCaptureKit.
final class ScreenCapture: NSObject, SCStreamOutput, SCStreamDelegate {
    typealias FrameHandler = (CVPixelBuffer, [dl165_rect_t]) -> Void
    typealias ErrorHandler = (Error) -> Void

    private let displayID: CGDirectDisplayID
    private let width: Int
    private let height: Int
    private let fps: Int
    private let verbose: Bool
    private let onFrame: FrameHandler
    private let onError: ErrorHandler

    private let sampleQueue = DispatchQueue(label: "com.usbdisplay.dl165host.capture", qos: .userInteractive)
    private let stateLock = NSLock()
    private var stream: SCStream?
    private var cancelled = false

    init(displayID: CGDirectDisplayID,
         width: Int,
         height: Int,
         fps: Int,
         verbose: Bool,
         onFrame: @escaping FrameHandler,
         onError: @escaping ErrorHandler) {
        self.displayID = displayID
        self.width = width
        self.height = height
        self.fps = max(1, min(60, fps))
        self.verbose = verbose
        self.onFrame = onFrame
        self.onError = onError
        super.init()
    }

    func start() {
        findDisplayAndStart(attempt: 1)
    }

    func stop() {
        stateLock.lock()
        cancelled = true
        let activeStream = stream
        stream = nil
        stateLock.unlock()

        if let activeStream = activeStream {
            activeStream.stopCapture { _ in }
        }
    }

    private func isCancelled() -> Bool {
        stateLock.lock()
        let flag = cancelled
        stateLock.unlock()
        return flag
    }

    private func findDisplayAndStart(attempt: Int) {
        guard !isCancelled() else { return }

        SCShareableContent.getExcludingDesktopWindows(false, onScreenWindowsOnly: false) { [weak self] content, error in
            guard let self = self, !self.isCancelled() else { return }

            if let error = error {
                self.onError(error)
                return
            }

            guard let content = content,
                  let scDisplay = content.displays.first(where: { $0.displayID == self.displayID }) else {
                if attempt < 20 {
                    DispatchQueue.global(qos: .userInitiated).asyncAfter(deadline: .now() + 0.1) { [weak self] in
                        self?.findDisplayAndStart(attempt: attempt + 1)
                    }
                    return
                }
                let err = NSError(
                    domain: "com.usbdisplay.dl165host",
                    code: -1,
                    userInfo: [NSLocalizedDescriptionKey: "Virtual display \(self.displayID) did not appear in ScreenCaptureKit."]
                )
                self.onError(err)
                return
            }

            if self.verbose {
                fputs("[capture] Starting SCStream for display \(self.displayID) (\(self.width)x\(self.height) @ \(self.fps) fps)\n", stderr)
            }

            let filter = SCContentFilter(display: scDisplay, excludingWindows: [])
            let cfg = SCStreamConfiguration()
            cfg.width = self.width
            cfg.height = self.height
            cfg.pixelFormat = kCVPixelFormatType_32BGRA
            cfg.showsCursor = true
            cfg.minimumFrameInterval = CMTime(value: 1, timescale: CMTimeScale(self.fps))
            cfg.queueDepth = 3
            cfg.scalesToFit = false

            let newStream = SCStream(filter: filter, configuration: cfg, delegate: self)
            do {
                try newStream.addStreamOutput(self, type: .screen, sampleHandlerQueue: self.sampleQueue)
            } catch {
                self.onError(error)
                return
            }

            self.stateLock.lock()
            if self.cancelled {
                self.stateLock.unlock()
                return
            }
            self.stream = newStream
            self.stateLock.unlock()

            newStream.startCapture { [weak self] startError in
                guard let self = self, !self.isCancelled() else { return }
                if let startError = startError {
                    self.onError(startError)
                }
            }
        }
    }

    func stream(_ stream: SCStream,
                didOutputSampleBuffer sampleBuffer: CMSampleBuffer,
                of type: SCStreamOutputType) {
        guard type == .screen, !isCancelled() else { return }
        guard CMSampleBufferIsValid(sampleBuffer) else { return }

        guard let attachmentsArray = CMSampleBufferGetSampleAttachmentsArray(sampleBuffer, createIfNecessary: false) as? [[SCStreamFrameInfo: Any]],
              let attachments = attachmentsArray.first else {
            return
        }

        if let statusRaw = attachments[.status] as? Int,
           let status = SCFrameStatus(rawValue: statusRaw),
           status != .complete {
            return
        }

        guard let pixelBuffer = CMSampleBufferGetImageBuffer(sampleBuffer) else {
            return
        }

        var rects: [dl165_rect_t] = []
        if let dirtyDicts = attachments[.dirtyRects] as? [NSDictionary] {
            rects.reserveCapacity(dirtyDicts.count)
            let wLimit = CGFloat(width)
            let hLimit = CGFloat(height)
            for dict in dirtyDicts {
                var rect = CGRect.zero
                if CGRectMakeWithDictionaryRepresentation(dict as CFDictionary, &rect) {
                    let clipped = rect.intersection(CGRect(x: 0, y: 0, width: wLimit, height: hLimit))
                    if !clipped.isNull && !clipped.isEmpty {
                        let x0 = UInt32(max(0, floor(clipped.minX)))
                        let y0 = UInt32(max(0, floor(clipped.minY)))
                        let x1 = UInt32(min(wLimit, ceil(clipped.maxX)))
                        let y1 = UInt32(min(hLimit, ceil(clipped.maxY)))
                        if x1 > x0 && y1 > y0 {
                            rects.append(dl165_rect_t(x: x0, y: y0, w: x1 - x0, h: y1 - y0))
                        }
                    }
                }
            }
        }

        onFrame(pixelBuffer, rects)
    }

    func stream(_ stream: SCStream, didStopWithError error: Error) {
        guard !isCancelled() else { return }
        onError(error)
    }
}
