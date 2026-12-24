import CoreMedia
import CoreMediaIO
import CoreVideo
import Darwin
import Foundation

// Matches dcapture::VirtualCameraSharedHeader (64-byte ABI-pinned layout).
private let kVirtualCameraShmMagic: UInt32 = 0x4D41_4356 // "VCAM"
private let kVirtualCameraShmVersion: UInt32 = 1
private let kVirtualCameraPixelFormatBgra32: UInt32 = 1
private let kVirtualCameraHeaderSize = 64
private let kDefaultShmName = "/dcapture_vcam_v1"

private struct SharedHeaderSnapshot {
    var magic: UInt32
    var version: UInt32
    var width: UInt32
    var height: UInt32
    var pixFmt: UInt32
    var stride: UInt32
    var fpsNum: UInt32
    var fpsDen: UInt32
    var seq: UInt64
    var timestampNs: UInt64
    var active: UInt32
}

private func readHeader(from base: UnsafeRawPointer) -> SharedHeaderSnapshot {
    return SharedHeaderSnapshot(
        magic: base.load(fromByteOffset: 0, as: UInt32.self),
        version: base.load(fromByteOffset: 4, as: UInt32.self),
        width: base.load(fromByteOffset: 8, as: UInt32.self),
        height: base.load(fromByteOffset: 12, as: UInt32.self),
        pixFmt: base.load(fromByteOffset: 16, as: UInt32.self),
        stride: base.load(fromByteOffset: 20, as: UInt32.self),
        fpsNum: base.load(fromByteOffset: 24, as: UInt32.self),
        fpsDen: base.load(fromByteOffset: 28, as: UInt32.self),
        seq: base.load(fromByteOffset: 32, as: UInt64.self),
        timestampNs: base.load(fromByteOffset: 40, as: UInt64.self),
        active: base.load(fromByteOffset: 48, as: UInt32.self)
    )
}

final class DCaptureStreamSource: NSObject, CMIOExtensionStreamSource {
    private(set) var stream: CMIOExtensionStream!
    private let device: CMIOExtensionDevice
    private let streamFormat: CMIOExtensionStreamFormat
    private let queue = DispatchQueue(label: "dcapture.vcam.stream", qos: .userInteractive)
    private var timer: DispatchSourceTimer?
    private var shmFd: Int32 = -1
    private var shmPtr: UnsafeMutableRawPointer?
    private var shmSize: Int = 0
    private var streamingClients: UInt32 = 0

    init(localizedName: String, streamID: UUID, streamFormat: CMIOExtensionStreamFormat, device: CMIOExtensionDevice) {
        self.device = device
        self.streamFormat = streamFormat
        super.init()
        self.stream = CMIOExtensionStream(
            localizedName: localizedName,
            streamID: streamID,
            direction: .source,
            clockType: .hostTime,
            source: self
        )
    }

    var formats: [CMIOExtensionStreamFormat] { [streamFormat] }

    var availableProperties: Set<CMIOExtensionProperty> {
        [.streamActiveFormatIndex, .streamFrameDuration]
    }

    func streamProperties(forProperties properties: Set<CMIOExtensionProperty>) throws -> CMIOExtensionStreamProperties {
        let props = CMIOExtensionStreamProperties(dictionary: [:])
        if properties.contains(.streamActiveFormatIndex) {
            props.activeFormatIndex = 0
        }
        if properties.contains(.streamFrameDuration) {
            props.frameDuration = streamFormat.minFrameDuration
        }
        return props
    }

    func setStreamProperties(_ streamProperties: CMIOExtensionStreamProperties) throws {}

    func authorizedToStartStream(for client: CMIOExtensionClient) -> Bool { true }

    func startStream() throws {
        queue.async { [weak self] in
            guard let self else { return }
            self.streamingClients += 1
            if self.streamingClients == 1 {
                self.startTimer()
            }
        }
    }

    func stopStream() throws {
        queue.async { [weak self] in
            guard let self else { return }
            if self.streamingClients > 0 {
                self.streamingClients -= 1
            }
            if self.streamingClients == 0 {
                self.stopTimer()
                self.unmapShm()
            }
        }
    }

    private func startTimer() {
        let t = DispatchSource.makeTimerSource(flags: .strict, queue: queue)
        let intervalNs = UInt64(
            (Double(streamFormat.minFrameDuration.value) / Double(streamFormat.minFrameDuration.timescale)) * 1_000_000_000.0
        )
        t.schedule(deadline: .now(), repeating: .nanoseconds(Int(max(intervalNs, 16_000_000))))
        t.setEventHandler { [weak self] in
            self?.emitNextFrame()
        }
        timer = t
        t.resume()
    }

    private func stopTimer() {
        timer?.cancel()
        timer = nil
    }

    private func mapShmIfNeeded() {
        guard shmPtr == nil else { return }
        let fd = shm_open(kDefaultShmName, O_RDONLY, 0)
        guard fd >= 0 else { return }

        var st = stat()
        guard fstat(fd, &st) == 0, st.st_size >= kVirtualCameraHeaderSize else {
            close(fd)
            return
        }
        let size = Int(st.st_size)
        guard let ptr = mmap(nil, size, PROT_READ, MAP_SHARED, fd, 0), ptr != MAP_FAILED else {
            close(fd)
            return
        }
        shmFd = fd
        shmPtr = ptr
        shmSize = size
    }

    private func unmapShm() {
        if let ptr = shmPtr {
            munmap(ptr, shmSize)
            shmPtr = nil
            shmSize = 0
        }
        if shmFd >= 0 {
            close(shmFd)
            shmFd = -1
        }
    }

    private func emitNextFrame() {
        mapShmIfNeeded()

        let dims = CMVideoFormatDescriptionGetDimensions(streamFormat.formatDescription)
        let width = Int(dims.width)
        let height = Int(dims.height)

        var pixelBuffer: CVPixelBuffer?
        let attrs: [String: Any] = [
            kCVPixelBufferIOSurfacePropertiesKey as String: [:],
            kCVPixelBufferWidthKey as String: width,
            kCVPixelBufferHeightKey as String: height,
            kCVPixelBufferPixelFormatTypeKey as String: kCVPixelFormatType_32BGRA,
        ]
        guard CVPixelBufferCreate(kCFAllocatorDefault, width, height, kCVPixelFormatType_32BGRA, attrs as CFDictionary, &pixelBuffer) == kCVReturnSuccess,
              let pb = pixelBuffer
        else { return }

        CVPixelBufferLockBaseAddress(pb, [])
        defer { CVPixelBufferUnlockBaseAddress(pb, []) }

        if let dstBase = CVPixelBufferGetBaseAddress(pb) {
            let dstStride = CVPixelBufferGetBytesPerRow(pb)
            var copied = false

            if let base = shmPtr {
                let hdr = readHeader(from: base)
                if hdr.magic == kVirtualCameraShmMagic,
                   hdr.version == kVirtualCameraShmVersion,
                   hdr.active != 0,
                   hdr.pixFmt == kVirtualCameraPixelFormatBgra32,
                   hdr.width == UInt32(width),
                   hdr.height == UInt32(height)
                {
                    let required = kVirtualCameraHeaderSize + Int(hdr.stride) * Int(hdr.height)
                    if required <= shmSize {
                        for _ in 0..<3 {
                            let seq1 = base.load(fromByteOffset: 32, as: UInt64.self)
                            OSMemoryBarrier()
                            if (seq1 & 1) != 0 { continue }
                            let srcPayload = base.advanced(by: kVirtualCameraHeaderSize)
                            let rowBytes = min(Int(hdr.stride), dstStride)
                            for y in 0..<height {
                                memcpy(dstBase.advanced(by: y * dstStride),
                                       srcPayload.advanced(by: y * Int(hdr.stride)),
                                       rowBytes)
                            }
                            OSMemoryBarrier()
                            let seq2 = base.load(fromByteOffset: 32, as: UInt64.self)
                            if seq1 == seq2 && (seq2 & 1) == 0 {
                                copied = true
                                break
                            }
                        }
                    } else {
                        unmapShm()
                    }
                } else if hdr.active == 0 {
                    unmapShm()
                }
            }

            if !copied {
                memset(dstBase, 0, dstStride * height)
            }
        }

        var timing = CMSampleTimingInfo(
            duration: streamFormat.minFrameDuration,
            presentationTimeStamp: CMClockGetTime(CMClockGetHostTimeClock()),
            decodeTimeStamp: .invalid
        )
        var formatDesc: CMFormatDescription?
        CMVideoFormatDescriptionCreateForImageBuffer(allocator: kCFAllocatorDefault, imageBuffer: pb, formatDescriptionOut: &formatDesc)
        guard let desc = formatDesc else { return }

        var sampleBuffer: CMSampleBuffer?
        guard CMSampleBufferCreateReadyWithImageBuffer(
            allocator: kCFAllocatorDefault,
            imageBuffer: pb,
            formatDescription: desc,
            sampleTiming: &timing,
            sampleBufferOut: &sampleBuffer
        ) == noErr, let sb = sampleBuffer
        else { return }

        stream.send(sb, discontinuity: [], hostTimeInNanoseconds: UInt64(timing.presentationTimeStamp.seconds * 1_000_000_000.0))
    }
}

final class DCaptureDeviceSource: NSObject, CMIOExtensionDeviceSource {
    private(set) var device: CMIOExtensionDevice!
    private var streamSource: DCaptureStreamSource!

    init(localizedName: String) {
        super.init()
        let deviceID = UUID()
        self.device = CMIOExtensionDevice(
            localizedName: localizedName,
            deviceID: deviceID,
            legacyDeviceID: nil,
            source: self
        )

        var desc: CMFormatDescription?
        CMVideoFormatDescriptionCreate(
            allocator: kCFAllocatorDefault,
            codecType: kCVPixelFormatType_32BGRA,
            width: 720,
            height: 576,
            extensions: nil,
            formatDescriptionOut: &desc
        )
        let format = CMIOExtensionStreamFormat(
            formatDescription: desc!,
            maxFrameDuration: CMTime(value: 1, timescale: 25),
            minFrameDuration: CMTime(value: 1, timescale: 25),
            validFrameDurations: nil
        )
        self.streamSource = DCaptureStreamSource(
            localizedName: "DCapture Video",
            streamID: UUID(),
            streamFormat: format,
            device: self.device
        )
        try? self.device.addStream(self.streamSource.stream)
    }

    var availableProperties: Set<CMIOExtensionProperty> { [.deviceTransportType, .deviceModel] }

    func deviceProperties(forProperties properties: Set<CMIOExtensionProperty>) throws -> CMIOExtensionDeviceProperties {
        let props = CMIOExtensionDeviceProperties(dictionary: [:])
        if properties.contains(.deviceTransportType) {
            props.transportType = kIOAudioDeviceTransportTypeVirtual
        }
        if properties.contains(.deviceModel) {
            props.model = "DCapture Virtual Cam"
        }
        return props
    }

    func setDeviceProperties(_ deviceProperties: CMIOExtensionDeviceProperties) throws {}
}

final class DCaptureCameraProvider: NSObject, CMIOExtensionProviderSource {
    private(set) var provider: CMIOExtensionProvider!
    private var deviceSource: DCaptureDeviceSource!

    init(clientQueue: DispatchQueue?) {
        super.init()
        self.provider = CMIOExtensionProvider(source: self, clientQueue: clientQueue)
        self.deviceSource = DCaptureDeviceSource(localizedName: "DCapture Virtual Cam")
        try? self.provider.addDevice(self.deviceSource.device)
    }

    func connect(to client: CMIOExtensionClient) throws {}
    func disconnect(from client: CMIOExtensionClient) {}

    var availableProperties: Set<CMIOExtensionProperty> { [.providerManufacturer] }

    func providerProperties(forProperties properties: Set<CMIOExtensionProperty>) throws -> CMIOExtensionProviderProperties {
        let props = CMIOExtensionProviderProperties(dictionary: [:])
        if properties.contains(.providerManufacturer) {
            props.manufacturer = "dcapture"
        }
        return props
    }

    func setProviderProperties(_ providerProperties: CMIOExtensionProviderProperties) throws {}
}
