import AppKit
import AVFoundation
import CoreImage
import CoreMedia
import CoreVideo
import Foundation
import QuartzCore
import VideoToolbox

final class VideoRenderer {
    let displayLayer: AVSampleBufferDisplayLayer

    private let lock = NSLock()
    private var sps: Data?
    private var pps: Data?
    private var formatDescription: CMVideoFormatDescription?
    private var waitingForKeyframe = true
    private var lastKeyframeSlices: [Data] = []

    private var baseTimestampMs: UInt32?
    private(set) var videoFrames: Int = 0
    private(set) var width: Int = 0
    private(set) var height: Int = 0

    private var fpsWindowStart = Date()
    private var fpsWindowFrames = 0
    private(set) var currentFps: Double = 0

    init() {
        displayLayer = AVSampleBufferDisplayLayer()
        displayLayer.videoGravity = .resizeAspect
        displayLayer.backgroundColor = NSColor.black.cgColor
    }

    func reset() {
        lock.lock()
        sps = nil
        pps = nil
        formatDescription = nil
        waitingForKeyframe = true
        lastKeyframeSlices = []
        baseTimestampMs = nil
        fpsWindowStart = Date()
        fpsWindowFrames = 0
        currentFps = 0
        lock.unlock()

        DispatchQueue.main.async { [weak self] in
            guard let self = self else { return }
            if #available(macOS 14.0, *) {
                self.displayLayer.sampleBufferRenderer.flush(removingDisplayedImage: false, completionHandler: nil)
            } else {
                self.displayLayer.flush()
            }
        }
    }

    func enqueueFrame(newSps: Data?, newPps: Data?, nals: [Data], timestampMs: UInt32, isKeyframe: Bool) {
        lock.lock()
        var formatChanged = false
        if let s = newSps, s != sps {
            sps = s
            formatChanged = true
        }
        if let p = newPps, p != pps {
            pps = p
            formatChanged = true
        }
        if formatChanged, let s = sps, let p = pps {
            if let desc = createFormatDescription(sps: s, pps: p) {
                formatDescription = desc
                let dims = CMVideoFormatDescriptionGetDimensions(desc)
                width = Int(dims.width)
                height = Int(dims.height)
            }
        }

        guard let fmtDesc = formatDescription, !nals.isEmpty else {
            lock.unlock()
            return
        }

        if waitingForKeyframe {
            guard isKeyframe else {
                lock.unlock()
                return
            }
            waitingForKeyframe = false
        }

        if isKeyframe {
            lastKeyframeSlices = nals
        }

        let relMs: Int64
        if let base = baseTimestampMs {
            let delta = timestampMs &- base
            relMs = delta > 0x8000_0000 ? 0 : Int64(delta)
        } else {
            baseTimestampMs = timestampMs
            relMs = 0
        }

        videoFrames += 1
        fpsWindowFrames += 1
        let now = Date()
        let elapsed = now.timeIntervalSince(fpsWindowStart)
        if elapsed >= 1.0 {
            currentFps = Double(fpsWindowFrames) / elapsed
            fpsWindowFrames = 0
            fpsWindowStart = now
        }
        lock.unlock()

        guard let sampleBuffer = createSampleBuffer(
            formatDescription: fmtDesc,
            nals: nals,
            ptsMs: relMs,
            isKeyframe: isKeyframe
        ) else {
            return
        }

        enqueueSampleBuffer(sampleBuffer)
    }

    private func enqueueSampleBuffer(_ sampleBuffer: CMSampleBuffer) {
        if #available(macOS 14.0, *) {
            let renderer = displayLayer.sampleBufferRenderer
            if renderer.status == .failed {
                renderer.flush()
            }
            renderer.enqueue(sampleBuffer)
        } else {
            if displayLayer.status == .failed {
                displayLayer.flush()
            }
            displayLayer.enqueue(sampleBuffer)
        }
    }

    private func createFormatDescription(sps: Data, pps: Data) -> CMVideoFormatDescription? {
        var fmtDesc: CMVideoFormatDescription?
        let status: OSStatus = sps.withUnsafeBytes { spsRaw in
            pps.withUnsafeBytes { ppsRaw in
                guard let spsPtr = spsRaw.bindMemory(to: UInt8.self).baseAddress,
                      let ppsPtr = ppsRaw.bindMemory(to: UInt8.self).baseAddress else {
                    return -1
                }
                let paramPointers: [UnsafePointer<UInt8>] = [spsPtr, ppsPtr]
                let paramSizes: [Int] = [sps.count, pps.count]
                return paramPointers.withUnsafeBufferPointer { ptrs in
                    paramSizes.withUnsafeBufferPointer { sizes in
                        CMVideoFormatDescriptionCreateFromH264ParameterSets(
                            allocator: kCFAllocatorDefault,
                            parameterSetCount: 2,
                            parameterSetPointers: ptrs.baseAddress!,
                            parameterSetSizes: sizes.baseAddress!,
                            nalUnitHeaderLength: 4,
                            formatDescriptionOut: &fmtDesc
                        )
                    }
                }
            }
        }
        return status == noErr ? fmtDesc : nil
    }

    private func buildAvccData(from nals: [Data]) -> Data {
        var total = 0
        for nal in nals { total += 4 + nal.count }
        var avcc = Data(capacity: total)
        for nal in nals {
            var beLen = UInt32(nal.count).bigEndian
            withUnsafeBytes(of: &beLen) { avcc.append(contentsOf: $0) }
            avcc.append(nal)
        }
        return avcc
    }

    private func createSampleBuffer(
        formatDescription: CMVideoFormatDescription,
        nals: [Data],
        ptsMs: Int64,
        isKeyframe: Bool
    ) -> CMSampleBuffer? {
        let avccData = buildAvccData(from: nals)
        var blockBuffer: CMBlockBuffer?
        let createStatus = CMBlockBufferCreateWithMemoryBlock(
            allocator: kCFAllocatorDefault,
            memoryBlock: nil,
            blockLength: avccData.count,
            blockAllocator: kCFAllocatorDefault,
            customBlockSource: nil,
            offsetToData: 0,
            dataLength: avccData.count,
            flags: 0,
            blockBufferOut: &blockBuffer
        )
        guard createStatus == kCMBlockBufferNoErr, let block = blockBuffer else { return nil }

        let copyStatus = avccData.withUnsafeBytes { raw -> OSStatus in
            guard let ptr = raw.baseAddress else { return -1 }
            return CMBlockBufferReplaceDataBytes(
                with: ptr,
                blockBuffer: block,
                offsetIntoDestination: 0,
                dataLength: avccData.count
            )
        }
        guard copyStatus == kCMBlockBufferNoErr else { return nil }

        var timing = CMSampleTimingInfo(
            duration: .invalid,
            presentationTimeStamp: CMTime(value: ptsMs, timescale: 1000),
            decodeTimeStamp: .invalid
        )
        var sampleSize = avccData.count
        var sampleBuffer: CMSampleBuffer?
        let sbStatus = CMSampleBufferCreateReady(
            allocator: kCFAllocatorDefault,
            dataBuffer: block,
            formatDescription: formatDescription,
            sampleCount: 1,
            sampleTimingEntryCount: 1,
            sampleTimingArray: &timing,
            sampleSizeEntryCount: 1,
            sampleSizeArray: &sampleSize,
            sampleBufferOut: &sampleBuffer
        )
        guard sbStatus == noErr, let sb = sampleBuffer else { return nil }

        if let attachments = CMSampleBufferGetSampleAttachmentsArray(sb, createIfNecessary: true),
           CFArrayGetCount(attachments) > 0 {
            let dict = unsafeBitCast(CFArrayGetValueAtIndex(attachments, 0), to: CFMutableDictionary.self)
            CFDictionarySetValue(
                dict,
                Unmanaged.passUnretained(kCMSampleAttachmentKey_DisplayImmediately).toOpaque(),
                Unmanaged.passUnretained(kCFBooleanTrue).toOpaque()
            )
            if !isKeyframe {
                CFDictionarySetValue(
                    dict,
                    Unmanaged.passUnretained(kCMSampleAttachmentKey_NotSync).toOpaque(),
                    Unmanaged.passUnretained(kCFBooleanTrue).toOpaque()
                )
            }
        }
        return sb
    }

    func captureSnapshot() -> CGImage? {
        lock.lock()
        let fmtDesc = formatDescription
        let keyNals = lastKeyframeSlices
        lock.unlock()

        guard let desc = fmtDesc, !keyNals.isEmpty,
              let sb = createSampleBuffer(formatDescription: desc, nals: keyNals, ptsMs: 0, isKeyframe: true) else {
            return nil
        }

        let destAttrs: [String: Any] = [
            kCVPixelBufferPixelFormatTypeKey as String: kCVPixelFormatType_32BGRA,
        ]
        var sessionOut: VTDecompressionSession?
        let createRc = VTDecompressionSessionCreate(
            allocator: kCFAllocatorDefault,
            formatDescription: desc,
            decoderSpecification: nil,
            imageBufferAttributes: destAttrs as CFDictionary,
            outputCallback: nil,
            decompressionSessionOut: &sessionOut
        )
        guard createRc == noErr, let session = sessionOut else { return nil }
        defer { VTDecompressionSessionInvalidate(session) }

        var decodedPixelBuffer: CVPixelBuffer?
        var infoFlags = VTDecodeInfoFlags()
        let sem = DispatchSemaphore(value: 0)

        let decodeRc = VTDecompressionSessionDecodeFrame(
            session,
            sampleBuffer: sb,
            flags: [],
            infoFlagsOut: &infoFlags
        ) { status, _, imageBuffer, _, _ in
            if status == noErr, let buf = imageBuffer {
                decodedPixelBuffer = buf
            }
            sem.signal()
        }
        guard decodeRc == noErr else { return nil }
        _ = sem.wait(timeout: .now() + 3.0)

        guard let pixelBuffer = decodedPixelBuffer else { return nil }
        let ciImage = CIImage(cvPixelBuffer: pixelBuffer)
        let context = CIContext()
        return context.createCGImage(ciImage, from: ciImage.extent)
    }
}

final class ALawAudioPlayer {
    private let engine = AVAudioEngine()
    private let playerNode = AVAudioPlayerNode()
    private let format: AVAudioFormat
    private let lock = NSLock()

    private var pendingBuffers = 0
    private let maxPendingBuffers = 6
    private(set) var audioFrames: Int = 0
    private(set) var isMuted: Bool = false
    private(set) var volume: Float = 1.0
    private static let volumeDefaultsKey = "FreeSpotCamVolume"

    init(sampleRate: Double = 8000.0) {
        self.format = AVAudioFormat(commonFormat: .pcmFormatFloat32, sampleRate: sampleRate, channels: 1, interleaved: false)!

        if UserDefaults.standard.object(forKey: Self.volumeDefaultsKey) != nil {
            let saved = UserDefaults.standard.float(forKey: Self.volumeDefaultsKey)
            self.volume = min(1.0, max(0.0, saved))
        } else {
            self.volume = 1.0
        }
        self.isMuted = (self.volume <= 0.001)

        engine.attach(playerNode)
        engine.connect(playerNode, to: engine.mainMixerNode, format: format)
        engine.mainMixerNode.outputVolume = isMuted ? 0.0 : volume
    }

    func start() {
        do {
            if !engine.isRunning {
                try engine.start()
            }
            if !playerNode.isPlaying {
                playerNode.play()
            }
        } catch {
            // Audio device unavailable (e.g. headless self-test); keep running silently.
        }
    }

    func stop() {
        playerNode.stop()
        engine.stop()
        lock.lock()
        pendingBuffers = 0
        lock.unlock()
    }

    func setVolume(_ newVolume: Float) {
        let clamped = min(1.0, max(0.0, newVolume))
        volume = clamped
        UserDefaults.standard.set(clamped, forKey: Self.volumeDefaultsKey)
        isMuted = (clamped <= 0.001)
        engine.mainMixerNode.outputVolume = isMuted ? 0.0 : clamped
    }

    func adjustVolume(by delta: Float) {
        let base = isMuted ? 0.0 : volume
        setVolume(base + delta)
    }

    func setMuted(_ muted: Bool) {
        isMuted = muted
        if !muted && volume <= 0.001 {
            volume = 0.5
            UserDefaults.standard.set(volume, forKey: Self.volumeDefaultsKey)
        }
        engine.mainMixerNode.outputVolume = isMuted ? 0.0 : volume
    }

    func feed(g711ALaw: Data) {
        guard !g711ALaw.isEmpty else { return }

        lock.lock()
        audioFrames += 1
        if pendingBuffers >= maxPendingBuffers {
            lock.unlock()
            return
        }
        pendingBuffers += 1
        lock.unlock()

        if !engine.isRunning {
            lock.lock()
            pendingBuffers = max(0, pendingBuffers - 1)
            lock.unlock()
            return
        }

        let frameCount = AVAudioFrameCount(g711ALaw.count)
        guard let buffer = AVAudioPCMBuffer(pcmFormat: format, frameCapacity: frameCount),
              let ch = buffer.floatChannelData?[0] else {
            lock.lock()
            pendingBuffers = max(0, pendingBuffers - 1)
            lock.unlock()
            return
        }
        buffer.frameLength = frameCount
        var pcm16 = [Int16](repeating: 0, count: g711ALaw.count)
        g711ALaw.withUnsafeBytes { raw in
            guard let src = raw.bindMemory(to: UInt8.self).baseAddress else { return }
            fsc_alaw_decode(src, &pcm16, g711ALaw.count)
        }
        for i in 0..<pcm16.count {
            ch[i] = Float(pcm16[i]) / 32768.0
        }

        playerNode.scheduleBuffer(buffer) { [weak self] in
            guard let self = self else { return }
            self.lock.lock()
            self.pendingBuffers = max(0, self.pendingBuffers - 1)
            self.lock.unlock()
        }
    }
}
