import CoreGraphics
import CoreVideo
import Foundation

struct SessionStats {
    let width: Int
    let height: Int
    let refreshHz: Int
    let monitorName: String
    let productName: String
    let vid: UInt16
    let pid: UInt16
    let fps: Int
    let bytesPerSec: UInt64
}

/// Manages one active DisplayLink USB device: handshake, EDID, modeset, virtual display, and frame streaming.
final class DisplaySession {
    let entryID: UInt64
    let usbInfo: dl165_usb_info_t

    private let fps: Int
    private let verbose: Bool
    private let onStats: (SessionStats) -> Void
    private let onError: (String) -> Void
    private let onDisconnect: () -> Void

    private var usbDev: OpaquePointer?
    private var encoder = dl165_encoder_t()
    private var encoderReady = false
    private var vdisplay: OpaquePointer?
    private var capture: ScreenCapture?
    private var mode = dl165_mode_t()
    private var monitorName = "DL165-Display"
    private var productName = "DisplayLink USB"

    private let usbQueue = DispatchQueue(label: "com.usbdisplay.dl165host.usb", qos: .userInteractive)
    private let frameLock = NSLock()
    private var pendingBuffer: CVPixelBuffer?
    private var lastSentBuffer: CVPixelBuffer?
    private var pendingRects: [dl165_rect_t] = []
    private var pendingFullScan = false
    private var workerScheduled = false
    private var stopped = false
    private var consecutiveWriteErrors = 0

    private let statsLock = NSLock()
    private var framesThisSec = 0
    private var bytesThisSec: UInt64 = 0
    private var statsTimer: DispatchSourceTimer?

    init(info: dl165_usb_info_t,
         fps: Int,
         verbose: Bool,
         onStats: @escaping (SessionStats) -> Void,
         onError: @escaping (String) -> Void,
         onDisconnect: @escaping () -> Void) {
        self.entryID = info.entry_id
        self.usbInfo = info
        self.fps = fps
        self.verbose = verbose
        self.onStats = onStats
        self.onError = onError
        self.onDisconnect = onDisconnect

        var copy = info.product_name
        self.productName = withUnsafeBytes(of: &copy) { raw -> String in
            let ptr = raw.bindMemory(to: CChar.self).baseAddress!
            return String(cString: ptr)
        }
    }

    func start() -> Bool {
        var devPtr: OpaquePointer?
        guard dl165_usb_open(entryID, &devPtr) == 0, let dev = devPtr else {
            onError(String(format: "Failed to open USB device %04x:%04x.", usbInfo.vid, usbInfo.pid))
            return false
        }
        self.usbDev = dev

        var edid = [UInt8](repeating: 0, count: 128)
        var skuPixels: UInt32 = 0
        if dl165_usb_handshake_and_edid(dev, &edid, &skuPixels) != 0 {
            onError("EP0 handshake or EDID read failed.")
            dl165_usb_close(dev)
            self.usbDev = nil
            return false
        }

        if dl165_edid_parse_mode(edid, &mode) != 0 {
            fputs("[dl165] Invalid EDID; falling back to 1280x800@60.\n", stderr)
            dl165_mode_make_fallback(1280, 800, 60, &mode)
        }

        var nameCopy = mode.monitor_name
        monitorName = withUnsafeBytes(of: &nameCopy) { raw -> String in
            let ptr = raw.bindMemory(to: CChar.self).baseAddress!
            return String(cString: ptr)
        }

        if verbose {
            fputs("[dl165] Device \(productName) (\(String(format: "%04x:%04x", usbInfo.vid, usbInfo.pid))) -> \(monitorName) \(mode.width)x\(mode.height)@\(mode.refresh_hz)Hz (pclk=\(mode.clock_khz)kHz, sku=\(skuPixels)px)\n", stderr)
        }

        var modesetBuf = [UInt8](repeating: 0, count: Int(DL165_WIRE_MAX_MODESET_BYTES))
        let modesetLen = dl165_wire_build_modeset(&mode, &modesetBuf, modesetBuf.count)
        guard modesetLen > 0, dl165_usb_bulk_write(dev, modesetBuf, modesetLen, 1000) == 0 else {
            onError("Failed to send DL-1x5 modeset command.")
            dl165_usb_close(dev)
            self.usbDev = nil
            return false
        }

        guard dl165_encoder_init(&encoder, UInt32(mode.width), UInt32(mode.height)) == 0 else {
            onError("Failed to allocate frame encoder.")
            dl165_usb_close(dev)
            self.usbDev = nil
            return false
        }
        encoderReady = true

        let serial = UInt32(truncatingIfNeeded: entryID == 0 ? 1 : entryID)
        let vd = monitorName.withCString { cName in
            dl165_vdisplay_create(
                UInt32(mode.width),
                UInt32(mode.height),
                Double(mode.refresh_hz),
                Double(mode.width_mm),
                Double(mode.height_mm),
                UInt32(usbInfo.vid),
                UInt32(usbInfo.pid),
                serial,
                cName
            )
        }
        guard let validVD = vd else {
            onError("Failed to create CGVirtualDisplay.")
            stop(sendBlank: true)
            return false
        }
        self.vdisplay = validVD
        let displayID = CGDirectDisplayID(dl165_vdisplay_get_id(validVD))

        if verbose {
            fputs("[dl165] Created virtual display ID \(displayID)\n", stderr)
        }

        let sc = ScreenCapture(
            displayID: displayID,
            width: Int(mode.width),
            height: Int(mode.height),
            fps: fps,
            verbose: verbose,
            onFrame: { [weak self] buffer, rects in
                self?.enqueueFrame(buffer: buffer, rects: rects)
            },
            onError: { [weak self] error in
                guard let self = self else { return }
                self.onError("Screen capture error: \(error.localizedDescription)")
            }
        )
        self.capture = sc
        sc.start()

        startStatsTimer()
        return true
    }

    func forceRedraw() {
        usbQueue.async { [weak self] in
            guard let self = self, let dev = self.usbDev, self.encoderReady else { return }
            var modesetBuf = [UInt8](repeating: 0, count: Int(DL165_WIRE_MAX_MODESET_BYTES))
            let modesetLen = dl165_wire_build_modeset(&self.mode, &modesetBuf, modesetBuf.count)
            if modesetLen > 0 {
                _ = dl165_usb_bulk_write(dev, modesetBuf, modesetLen, 1000)
            }
            dl165_encoder_invalidate(&self.encoder)
            if let buf = self.lastSentBuffer {
                self.encodeAndSend(buffer: buf, fullScan: true, rects: [])
            }
        }
    }

    func stop(sendBlank: Bool) {
        frameLock.lock()
        if stopped {
            frameLock.unlock()
            return
        }
        stopped = true
        pendingBuffer = nil
        pendingRects.removeAll()
        frameLock.unlock()

        statsTimer?.cancel()
        statsTimer = nil

        capture?.stop()
        capture = nil

        usbQueue.sync {
            self.lastSentBuffer = nil
            if sendBlank, let dev = self.usbDev {
                var blankBuf = [UInt8](repeating: 0, count: Int(DL165_WIRE_MAX_BLANK_BYTES))
                let blankLen = dl165_wire_build_blank(true, &blankBuf, blankBuf.count)
                if blankLen > 0 {
                    _ = dl165_usb_bulk_write(dev, blankBuf, blankLen, 500)
                }
            }
            if let dev = self.usbDev {
                dl165_usb_close(dev)
                self.usbDev = nil
            }
            if self.encoderReady {
                dl165_encoder_destroy(&self.encoder)
                self.encoderReady = false
            }
        }

        if let vd = vdisplay {
            dl165_vdisplay_destroy(vd)
            vdisplay = nil
        }
    }

    private func enqueueFrame(buffer: CVPixelBuffer, rects: [dl165_rect_t]) {
        frameLock.lock()
        if stopped {
            frameLock.unlock()
            return
        }
        pendingBuffer = buffer
        if rects.isEmpty {
            pendingFullScan = true
            pendingRects.removeAll(keepingCapacity: true)
        } else if !pendingFullScan {
            pendingRects.append(contentsOf: rects)
        }
        let shouldSchedule = !workerScheduled
        if shouldSchedule {
            workerScheduled = true
        }
        frameLock.unlock()

        if shouldSchedule {
            usbQueue.async { [weak self] in
                self?.drainPendingFrames()
            }
        }
    }

    private func drainPendingFrames() {
        while true {
            frameLock.lock()
            if stopped || pendingBuffer == nil {
                workerScheduled = false
                frameLock.unlock()
                return
            }
            let buf = pendingBuffer!
            let fullScan = pendingFullScan
            let rects = pendingRects
            pendingBuffer = nil
            pendingFullScan = false
            pendingRects.removeAll(keepingCapacity: true)
            frameLock.unlock()

            encodeAndSend(buffer: buf, fullScan: fullScan, rects: rects)
        }
    }

    private func encodeAndSend(buffer: CVPixelBuffer, fullScan: Bool, rects: [dl165_rect_t]) {
        guard usbDev != nil, encoderReady else { return }

        CVPixelBufferLockBaseAddress(buffer, .readOnly)
        defer { CVPixelBufferUnlockBaseAddress(buffer, .readOnly) }

        guard let basePtr = CVPixelBufferGetBaseAddress(buffer) else { return }
        let stride = CVPixelBufferGetBytesPerRow(buffer)
        let bgra = basePtr.assumingMemoryBound(to: UInt8.self)

        var bytesSent: Int = 0
        let selfPtr = Unmanaged.passUnretained(self).toOpaque()
        let emitCB: dl165_chunk_cb_t = { data, len, ctx in
            guard let data = data, let ctx = ctx else { return -1 }
            let session = Unmanaged<DisplaySession>.fromOpaque(ctx).takeUnretainedValue()
            guard let activeDev = session.usbDev else { return -1 }
            return dl165_usb_bulk_write(activeDev, data, len, 1000)
        }

        let rc: Int32
        if fullScan || rects.isEmpty {
            rc = dl165_encoder_encode_bgra(&encoder, bgra, stride, nil, 0, emitCB, selfPtr, &bytesSent)
        } else {
            rc = rects.withUnsafeBufferPointer { rbuf in
                dl165_encoder_encode_bgra(&encoder, bgra, stride, rbuf.baseAddress, rbuf.count, emitCB, selfPtr, &bytesSent)
            }
        }

        if rc != 0 {
            consecutiveWriteErrors += 1
            if consecutiveWriteErrors >= 3 {
                fputs("[dl165] USB bulk write failed 3 times; disconnecting session.\n", stderr)
                DispatchQueue.main.async { [weak self] in
                    self?.onDisconnect()
                }
            }
            return
        }

        consecutiveWriteErrors = 0
        lastSentBuffer = buffer
        if bytesSent > 0 {
            statsLock.lock()
            framesThisSec += 1
            bytesThisSec += UInt64(bytesSent)
            statsLock.unlock()
        }
    }

    private func startStatsTimer() {
        let timer = DispatchSource.makeTimerSource(queue: DispatchQueue.main)
        timer.schedule(deadline: .now() + 1.0, repeating: 1.0)
        timer.setEventHandler { [weak self] in
            guard let self = self else { return }
            self.statsLock.lock()
            let fpsCount = self.framesThisSec
            let byteCount = self.bytesThisSec
            self.framesThisSec = 0
            self.bytesThisSec = 0
            self.statsLock.unlock()

            self.onStats(SessionStats(
                width: Int(self.mode.width),
                height: Int(self.mode.height),
                refreshHz: Int(self.mode.refresh_hz),
                monitorName: self.monitorName,
                productName: self.productName,
                vid: self.usbInfo.vid,
                pid: self.usbInfo.pid,
                fps: fpsCount,
                bytesPerSec: byteCount
            ))
        }
        statsTimer = timer
        timer.resume()
    }
}
