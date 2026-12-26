import AVFoundation
import Combine
import Photos
import UIKit

enum CameraCaptureMode: String, CaseIterable, Identifiable {
    case photo = "PHOTO"
    case portrait = "PORTRAIT"
    case video = "VIDEO"
    case cinematic = "CINEMATIC"

    var id: String { rawValue }
    
    var recordsVideo: Bool {
        switch self {
        case .photo, .portrait: return false
        case .video, .cinematic: return true
        }
    }
}

enum CameraFlashMode: String, CaseIterable {
    case off = "OFF"
    case auto = "AUTO"
    case on = "ON"

    var symbol: String {
        switch self {
        case .off: return "bolt.slash"
        case .auto: return "bolt.badge.a"
        case .on: return "bolt.fill"
        }
    }

    var next: CameraFlashMode {
        switch self {
        case .off: return .auto
        case .auto: return .on
        case .on: return .off
        }
    }
}

final class CameraManager: NSObject, ObservableObject {
    let session = AVCaptureSession()

    @Published private(set) var isReady = false
    @Published private(set) var permissionDenied = false
    @Published private(set) var isRecording = false
    @Published private(set) var currentPosition: AVCaptureDevice.Position = .back
    @Published private(set) var availableZoomPresets: [Double] = [0.5, 1, 2, 4, 8]
    @Published private(set) var zoomFactor: Double = 1
    @Published private(set) var cinematicSupported = false
    @Published private(set) var portraitSupported = false
    @Published private(set) var rawCaptureSupported = false
    @Published var rawCaptureEnabled = false
    @Published private(set) var livePhotoSupported = false
    @Published var livePhotoEnabled = false
    @Published private(set) var isCapturingPhoto = false
    @Published private(set) var simulatedApertureRange: ClosedRange<Float> = 2...16
    @Published var simulatedAperture: Float = 2.8
    @Published private(set) var lastPhoto: UIImage?
    @Published var captureMode: CameraCaptureMode = .photo
    @Published var flashMode: CameraFlashMode = .auto
    @Published var exposureBias: Float = 0
    @Published private(set) var manualExposureSupported = false
    @Published var manualExposureEnabled = false
    @Published private(set) var manualISORange: ClosedRange<Float> = 25...1600
    @Published private(set) var manualShutterRange: ClosedRange<Double> = 1.0 / 8000.0...0.5
    @Published var manualISO: Float = 100
    @Published var manualShutterSeconds: Double = 1.0 / 60.0
    @Published private(set) var manualFocusSupported = false
    @Published var manualFocusEnabled = false
    @Published var manualFocusPosition: Float = 0.5
    @Published var errorMessage: String?

    private let sessionQueue = DispatchQueue(label: "com.mindgrind48hash.gemcamera.session")
    private let photoOutput = AVCapturePhotoOutput()
    private let movieOutput = AVCaptureMovieFileOutput()
    private var videoInput: AVCaptureDeviceInput?
    private var audioInput: AVCaptureDeviceInput?
    private var activeDevice: AVCaptureDevice?
    private weak var previewLayer: AVCaptureVideoPreviewLayer?
    private var rotationCoordinator: AVCaptureDevice.RotationCoordinator?
    private var previewRotationObservation: NSKeyValueObservation?
    private var captureRotationObservation: NSKeyValueObservation?

    // The capture button is locked to one still capture at a time so these
    // delegate results always belong to the same Live Photo request.
    private var pendingLivePhotoRequested = false
    private var pendingLivePhotoStillData: Data?
    private var pendingLivePhotoThumbnail: UIImage?
    private var pendingLivePhotoMovieURL: URL?

    func start() {
        switch AVCaptureDevice.authorizationStatus(for: .video) {
        case .authorized:
            requestMicrophoneAndConfigure()
        case .notDetermined:
            AVCaptureDevice.requestAccess(for: .video) { [weak self] granted in
                guard let self else { return }
                DispatchQueue.main.async {
                    self.permissionDenied = !granted
                }
                if granted {
                    self.requestMicrophoneAndConfigure()
                }
            }
        default:
            DispatchQueue.main.async { self.permissionDenied = true }
        }
    }

    private func requestMicrophoneAndConfigure() {
        let status = AVCaptureDevice.authorizationStatus(for: .audio)
        if status == .notDetermined {
            AVCaptureDevice.requestAccess(for: .audio) { [weak self] _ in
                self?.configureSession()
            }
        } else {
            configureSession()
        }
    }

    private func configureSession() {
        sessionQueue.async { [weak self] in
            guard let self, !self.isReady else { return }

            self.session.beginConfiguration()
            self.session.sessionPreset = .photo

            guard let device = self.makeCamera(position: .back),
                  let input = try? AVCaptureDeviceInput(device: device),
                  self.session.canAddInput(input) else {
                self.session.commitConfiguration()
                DispatchQueue.main.async {
                    self.errorMessage = "The back camera could not be opened."
                }
                return
            }

            self.session.addInput(input)
            self.videoInput = input
            self.activeDevice = device

            if AVCaptureDevice.authorizationStatus(for: .audio) == .authorized,
               let microphone = AVCaptureDevice.default(for: .audio),
               let input = try? AVCaptureDeviceInput(device: microphone),
               self.session.canAddInput(input) {
                self.session.addInput(input)
                self.audioInput = input
            }

            if self.session.canAddOutput(self.photoOutput) {
                self.session.addOutput(self.photoOutput)
                self.photoOutput.maxPhotoQualityPrioritization = .quality
                self.photoOutput.isDepthDataDeliveryEnabled = self.photoOutput.isDepthDataDeliverySupported
                self.photoOutput.isPortraitEffectsMatteDeliveryEnabled =
                    self.photoOutput.isPortraitEffectsMatteDeliverySupported

                // Select the largest still-image dimensions exposed by this
                // active camera format (48MP where the hardware supports it).
                if let dimensions = device.activeFormat.supportedMaxPhotoDimensions.max(by: {
                    Int64($0.width) * Int64($0.height) < Int64($1.width) * Int64($1.height)
                }) {
                    self.photoOutput.maxPhotoDimensions = dimensions
                }
            }

            if self.session.canAddOutput(self.movieOutput) {
                self.session.addOutput(self.movieOutput)
            }

            let portraitAvailable = self.photoOutput.isPortraitEffectsMatteDeliverySupported
            let proRAWAvailable = self.photoOutput.isAppleProRAWSupported
            if proRAWAvailable {
                // Apple requires ProRAW to be enabled before the capture
                // session starts running.
                self.photoOutput.isAppleProRAWEnabled = true
            }
            let rawAvailable = !self.photoOutput.availableRawPhotoPixelFormatTypes.isEmpty
            let livePhotoAvailable = self.photoOutput.isLivePhotoCaptureSupported
            self.photoOutput.isLivePhotoCaptureEnabled = livePhotoAvailable

            let format = device.activeFormat
            let minISO = format.minISO
            let maxISO = format.maxISO
            let minShutter = CMTimeGetSeconds(format.minExposureDuration)
            let maxShutter = CMTimeGetSeconds(format.maxExposureDuration)
            let manualExposureAvailable = device.isExposureModeSupported(.custom) &&
                minISO > 0 && maxISO >= minISO &&
                minShutter.isFinite && maxShutter.isFinite &&
                minShutter > 0 && maxShutter >= minShutter
            let manualFocusAvailable = device.isLockingFocusWithCustomLensPositionSupported
            let initialISO = min(max(device.iso, minISO), maxISO)
            let initialShutter = min(max(CMTimeGetSeconds(device.exposureDuration), minShutter), maxShutter)
            let initialFocus = device.lensPosition

            let cinematicCapability: (Bool, Float, Float, Float)
            if #available(iOS 26.0, *), input.isCinematicVideoCaptureSupported {
                let format = device.activeFormat
                let minimum = format.minSimulatedAperture
                let maximum = format.maxSimulatedAperture
                let initial = min(max(format.defaultSimulatedAperture, minimum), maximum)
                cinematicCapability = (minimum > 0 && maximum >= minimum, minimum, maximum, initial)
            } else {
                cinematicCapability = (false, 2, 16, 2.8)
            }

            self.session.commitConfiguration()
            self.session.startRunning()

            DispatchQueue.main.async {
                self.currentPosition = .back
                self.isReady = true
                self.cinematicSupported = cinematicCapability.0
                self.portraitSupported = portraitAvailable
                self.rawCaptureSupported = rawAvailable
                if !rawAvailable { self.rawCaptureEnabled = false }
                self.livePhotoSupported = livePhotoAvailable
                if !livePhotoAvailable { self.livePhotoEnabled = false }
                self.manualExposureSupported = manualExposureAvailable
                self.manualFocusSupported = manualFocusAvailable
                self.manualExposureEnabled = false
                self.manualFocusEnabled = false
                if manualExposureAvailable {
                    self.manualISORange = minISO...maxISO
                    self.manualShutterRange = minShutter...maxShutter
                    self.manualISO = initialISO
                    self.manualShutterSeconds = initialShutter
                }
                if manualFocusAvailable {
                    self.manualFocusPosition = initialFocus
                }
                self.simulatedApertureRange = cinematicCapability.1...cinematicCapability.2
                self.simulatedAperture = cinematicCapability.3
                self.refreshZoomPresets(for: device)
                self.updateRotationCoordinator()
            }
        }
    }

    private func makeCamera(position: AVCaptureDevice.Position) -> AVCaptureDevice? {
        if position == .front {
            return AVCaptureDevice.default(.builtInTrueDepthCamera, for: .video, position: .front)
                ?? AVCaptureDevice.default(.builtInWideAngleCamera, for: .video, position: .front)
        }
        return AVCaptureDevice.default(.builtInTripleCamera, for: .video, position: .back)
            ?? AVCaptureDevice.default(.builtInWideAngleCamera, for: .video, position: .back)
    }

    func attachPreviewLayer(_ layer: AVCaptureVideoPreviewLayer) {
        previewLayer = layer
        layer.session = session
        layer.videoGravity = .resizeAspectFill
        updateRotationCoordinator()
    }

    private func updateRotationCoordinator() {
        guard let device = activeDevice, let layer = previewLayer else { return }

        previewRotationObservation?.invalidate()
        captureRotationObservation?.invalidate()
        rotationCoordinator = AVCaptureDevice.RotationCoordinator(device: device, previewLayer: layer)

        guard let coordinator = rotationCoordinator else { return }

        // Apply the initial angles immediately, then marshal every observation
        // update to the main queue before touching preview/output connections.
        applyPreviewRotation(coordinator.videoRotationAngleForHorizonLevelPreview)
        applyCaptureRotation(coordinator.videoRotationAngleForHorizonLevelCapture)

        previewRotationObservation = coordinator.observe(
            \.videoRotationAngleForHorizonLevelPreview,
            options: [.new]
        ) { [weak self] coordinator, _ in
            let angle = coordinator.videoRotationAngleForHorizonLevelPreview
            DispatchQueue.main.async {
                self?.applyPreviewRotation(angle)
            }
        }

        captureRotationObservation = coordinator.observe(
            \.videoRotationAngleForHorizonLevelCapture,
            options: [.new]
        ) { [weak self] coordinator, _ in
            let angle = coordinator.videoRotationAngleForHorizonLevelCapture
            DispatchQueue.main.async {
                self?.applyCaptureRotation(angle)
            }
        }
    }

    private func applyPreviewRotation(_ angle: CGFloat) {
        guard let connection = previewLayer?.connection,
              connection.isVideoRotationAngleSupported(angle) else { return }
        connection.videoRotationAngle = angle
        if connection.isVideoMirroringSupported {
            connection.automaticallyAdjustsVideoMirroring = true
        }
    }

    private func applyCaptureRotation(_ angle: CGFloat) {
        if let connection = photoOutput.connection(with: .video),
           connection.isVideoRotationAngleSupported(angle) {
            connection.videoRotationAngle = angle
        }
        if let connection = movieOutput.connection(with: .video),
           connection.isVideoRotationAngleSupported(angle) {
            connection.videoRotationAngle = angle
        }
    }

    /// Selects a real capture pipeline mode. Cinematic is exposed only when
    /// the active device input and format report native Cinematic support.
    func selectCaptureMode(_ mode: CameraCaptureMode) {
        guard !isRecording else { return }

        sessionQueue.async { [weak self] in
            guard let self, let input = self.videoInput else { return }

            var selectedMode = mode
            var isCinematicAvailable = false
            var range: ClosedRange<Float> = self.simulatedApertureRange
            var aperture = self.simulatedAperture

            if #available(iOS 26.0, *) {
                isCinematicAvailable = input.isCinematicVideoCaptureSupported
                if mode == .cinematic && isCinematicAvailable {
                    let format = self.activeDevice?.activeFormat
                    let minimum = format?.minSimulatedAperture ?? 0
                    let maximum = format?.maxSimulatedAperture ?? 0
                    if minimum > 0 && maximum >= minimum {
                        range = minimum...maximum
                        aperture = min(max(aperture, minimum), maximum)
                    } else {
                        isCinematicAvailable = false
                    }
                }
                if mode == .cinematic && !isCinematicAvailable {
                    selectedMode = .video
                }

                self.session.beginConfiguration()
                if isCinematicAvailable {
                    input.isCinematicVideoCaptureEnabled = selectedMode == .cinematic
                    if selectedMode == .cinematic, range.lowerBound > 0 {
                        input.simulatedAperture = aperture
                    }
                }
                self.session.commitConfiguration()
            } else if mode == .cinematic {
                selectedMode = .video
            }

            DispatchQueue.main.async {
                self.cinematicSupported = isCinematicAvailable
                self.simulatedApertureRange = range
                self.simulatedAperture = aperture
                self.captureMode = selectedMode
                if selectedMode.recordsVideo || selectedMode == .portrait {
                    self.rawCaptureEnabled = false
                }
                if selectedMode.recordsVideo {
                    self.livePhotoEnabled = false
                }
                if mode == .cinematic && selectedMode != .cinematic {
                    self.errorMessage = "Cinematic capture is not supported by the active camera."
                }
            }
        }
    }

    /// Cinematic's simulated aperture is a native capture-input setting.
    /// AVFoundation requires it to be set before the movie recording begins.
    func setSimulatedAperture(_ value: Float) {
        guard !isRecording else { return }
        sessionQueue.async { [weak self] in
            guard let self,
                  let input = self.videoInput,
                  let device = self.activeDevice else { return }

            guard #available(iOS 26.0, *),
                  input.isCinematicVideoCaptureEnabled else { return }

            let format = device.activeFormat
            let minimum = format.minSimulatedAperture
            let maximum = format.maxSimulatedAperture
            guard minimum > 0, maximum >= minimum else { return }

            let adjusted = min(max(value, minimum), maximum)
            input.simulatedAperture = adjusted

            DispatchQueue.main.async {
                self.simulatedAperture = adjusted
            }
        }
    }

    func takePhoto() {
        guard isReady, !isRecording, !isCapturingPhoto else { return }
        let rawType = rawCaptureEnabled
            ? (photoOutput.availableRawPhotoPixelFormatTypes.first(where: {
                AVCapturePhotoOutput.isAppleProRAWPixelFormat($0)
            }) ?? photoOutput.availableRawPhotoPixelFormatTypes.first)
            : nil

        if rawCaptureEnabled && rawType == nil {
            errorMessage = "RAW capture is not available for the active camera."
            return
        }

        let settings: AVCapturePhotoSettings
        if let rawType {
            settings = AVCapturePhotoSettings(rawPixelFormatType: rawType)
        } else {
            settings = AVCapturePhotoSettings()
        }

        settings.photoQualityPrioritization = .quality
        settings.isDepthDataDeliveryEnabled =
            !rawCaptureEnabled && photoOutput.isDepthDataDeliveryEnabled
        settings.isPortraitEffectsMatteDeliveryEnabled =
            !rawCaptureEnabled &&
            captureMode == .portrait &&
            photoOutput.isPortraitEffectsMatteDeliveryEnabled
        settings.maxPhotoDimensions = photoOutput.maxPhotoDimensions

        let shouldCaptureLivePhoto = livePhotoEnabled &&
            livePhotoSupported &&
            !rawCaptureEnabled &&
            photoOutput.isLivePhotoCaptureEnabled

        pendingLivePhotoRequested = shouldCaptureLivePhoto
        pendingLivePhotoStillData = nil
        pendingLivePhotoThumbnail = nil
        pendingLivePhotoMovieURL = nil

        if shouldCaptureLivePhoto {
            settings.livePhotoMovieFileURL = FileManager.default.temporaryDirectory
                .appendingPathComponent("GemCamera-Live-\(UUID().uuidString).mov")
        }

        isCapturingPhoto = true

        if activeDevice?.hasFlash == true {
            switch flashMode {
            case .off: settings.flashMode = .off
            case .auto: settings.flashMode = .auto
            case .on: settings.flashMode = .on
            }
        }
        if let coordinator = rotationCoordinator {
            applyCaptureRotation(coordinator.videoRotationAngleForHorizonLevelCapture)
        }
        photoOutput.capturePhoto(with: settings, delegate: self)
    }

    func toggleRecording() {
        guard isReady else { return }
        let captureAngle = rotationCoordinator?.videoRotationAngleForHorizonLevelCapture
        sessionQueue.async { [weak self] in
            guard let self else { return }
            if self.movieOutput.isRecording {
                self.movieOutput.stopRecording()
            } else {
                let url = FileManager.default.temporaryDirectory
                    .appendingPathComponent("GemCamera-\(UUID().uuidString).mov")
                if let angle = captureAngle,
                   let connection = self.movieOutput.connection(with: .video),
                   connection.isVideoRotationAngleSupported(angle) {
                    connection.videoRotationAngle = angle
                }
                self.movieOutput.startRecording(to: url, recordingDelegate: self)
            }
        }
    }

    func switchCamera() {
        guard isReady, !isRecording else { return }
        sessionQueue.async { [weak self] in
            guard let self else { return }
            let currentPosition = self.activeDevice?.position ?? .back
            let newPosition: AVCaptureDevice.Position = currentPosition == .back ? .front : .back
            guard let newDevice = self.makeCamera(position: newPosition),
                  let newInput = try? AVCaptureDeviceInput(device: newDevice) else { return }

            self.session.beginConfiguration()

            if let oldInput = self.videoInput {
                self.session.removeInput(oldInput)
            }

            guard self.session.canAddInput(newInput) else {
                if let oldInput = self.videoInput, self.session.canAddInput(oldInput) {
                    self.session.addInput(oldInput)
                }
                self.session.commitConfiguration()
                return
            }

            self.session.addInput(newInput)
            self.videoInput = newInput
            self.activeDevice = newDevice

            var keepCinematic = false
            if #available(iOS 26.0, *) {
                let format = newDevice.activeFormat
                let minimum = format.minSimulatedAperture
                let maximum = format.maxSimulatedAperture
                keepCinematic = self.captureMode == .cinematic
                    && newInput.isCinematicVideoCaptureSupported
                    && minimum > 0
                    && maximum >= minimum
                if keepCinematic {
                    newInput.isCinematicVideoCaptureEnabled = true
                    newInput.simulatedAperture = min(max(self.simulatedAperture, minimum), maximum)
                }
            }
            self.photoOutput.isDepthDataDeliveryEnabled = self.photoOutput.isDepthDataDeliverySupported
            self.photoOutput.isPortraitEffectsMatteDeliveryEnabled =
                self.photoOutput.isPortraitEffectsMatteDeliverySupported
            let portraitAvailable = self.photoOutput.isPortraitEffectsMatteDeliverySupported
            let livePhotoAvailable = self.photoOutput.isLivePhotoCaptureSupported
            self.photoOutput.isLivePhotoCaptureEnabled = livePhotoAvailable

            let proRAWAvailable = self.photoOutput.isAppleProRAWSupported
            if proRAWAvailable && !self.photoOutput.isAppleProRAWEnabled {
                self.photoOutput.isAppleProRAWEnabled = true
            } else if !proRAWAvailable && self.photoOutput.isAppleProRAWEnabled {
                self.photoOutput.isAppleProRAWEnabled = false
            }
            let rawAvailable = !self.photoOutput.availableRawPhotoPixelFormatTypes.isEmpty
            let newFormat = newDevice.activeFormat
            let minISO = newFormat.minISO
            let maxISO = newFormat.maxISO
            let minShutter = CMTimeGetSeconds(newFormat.minExposureDuration)
            let maxShutter = CMTimeGetSeconds(newFormat.maxExposureDuration)
            let manualExposureAvailable = newDevice.isExposureModeSupported(.custom) &&
                minISO > 0 && maxISO >= minISO &&
                minShutter.isFinite && maxShutter.isFinite &&
                minShutter > 0 && maxShutter >= minShutter
            let manualFocusAvailable = newDevice.isLockingFocusWithCustomLensPositionSupported
            let initialISO = min(max(newDevice.iso, minISO), maxISO)
            let initialShutter = min(max(CMTimeGetSeconds(newDevice.exposureDuration), minShutter), maxShutter)
            let initialFocus = newDevice.lensPosition

            self.session.commitConfiguration()

            var apertureRange: ClosedRange<Float> = 2...16
            var aperture: Float = 2.8
            var cinematicAvailable = false
            if #available(iOS 26.0, *), newInput.isCinematicVideoCaptureSupported {
                let format = newDevice.activeFormat
                let minimum = format.minSimulatedAperture
                let maximum = format.maxSimulatedAperture
                if newInput.isCinematicVideoCaptureSupported && minimum > 0 && maximum >= minimum {
                    apertureRange = minimum...maximum
                    aperture = min(max(self.simulatedAperture, minimum), maximum)
                    cinematicAvailable = true
                }
            }

            DispatchQueue.main.async {
                self.currentPosition = newPosition
                self.zoomFactor = 1
                self.cinematicSupported = cinematicAvailable
                self.portraitSupported = portraitAvailable
                self.rawCaptureSupported = rawAvailable
                if !rawAvailable { self.rawCaptureEnabled = false }
                self.livePhotoSupported = livePhotoAvailable
                if !livePhotoAvailable { self.livePhotoEnabled = false }
                self.manualExposureSupported = manualExposureAvailable
                self.manualFocusSupported = manualFocusAvailable
                if manualExposureAvailable {
                    self.manualISORange = minISO...maxISO
                    self.manualShutterRange = minShutter...maxShutter
                    self.manualISO = initialISO
                    self.manualShutterSeconds = initialShutter
                } else {
                    self.manualExposureEnabled = false
                }
                if manualFocusAvailable {
                    self.manualFocusPosition = initialFocus
                } else {
                    self.manualFocusEnabled = false
                }
                self.simulatedApertureRange = apertureRange
                self.simulatedAperture = aperture
                if self.captureMode == .cinematic && !keepCinematic {
                    self.captureMode = .video
                } else if self.captureMode == .portrait && !portraitAvailable {
                    self.captureMode = .photo
                }
                if self.captureMode.recordsVideo {
                    self.livePhotoEnabled = false
                }
                self.refreshZoomPresets(for: newDevice)
                self.updateRotationCoordinator()
            }
        }
    }

    func setZoom(_ factor: Double) {
        sessionQueue.async { [weak self] in
            guard let self, let device = self.activeDevice else { return }
            let target = min(max(factor, Double(device.minAvailableVideoZoomFactor)),
                             Double(device.activeFormat.videoMaxZoomFactor))
            do {
                try device.lockForConfiguration()
                device.videoZoomFactor = CGFloat(target)
                device.unlockForConfiguration()
                DispatchQueue.main.async {
                    self.zoomFactor = target
                }
            } catch {
                DispatchQueue.main.async {
                    self.errorMessage = "Zoom could not be changed: \(error.localizedDescription)"
                }
            }
        }
    }

    func setExposure(_ bias: Float) {
        sessionQueue.async { [weak self] in
            guard let self, let device = self.activeDevice else { return }
            let value = min(max(bias, device.minExposureTargetBias), device.maxExposureTargetBias)
            do {
                try device.lockForConfiguration()
                device.setExposureTargetBias(value)
                device.unlockForConfiguration()
                DispatchQueue.main.async {
                    self.exposureBias = value
                }
            } catch {
                DispatchQueue.main.async {
                    self.errorMessage = "Exposure could not be changed."
                }
            }
        }
    }

    func setManualExposureEnabled(_ enabled: Bool) {
        sessionQueue.async { [weak self] in
            guard let self, let device = self.activeDevice else { return }
            guard device.isExposureModeSupported(.custom) else {
                DispatchQueue.main.async { self.manualExposureEnabled = false }
                return
            }

            do {
                try device.lockForConfiguration()
                if enabled {
                    let format = device.activeFormat
                    let minISO = format.minISO
                    let maxISO = format.maxISO
                    let minSeconds = CMTimeGetSeconds(format.minExposureDuration)
                    let maxSeconds = CMTimeGetSeconds(format.maxExposureDuration)
                    guard minISO > 0, maxISO >= minISO,
                          minSeconds.isFinite, maxSeconds.isFinite,
                          minSeconds > 0, maxSeconds >= minSeconds else {
                        device.unlockForConfiguration()
                        DispatchQueue.main.async { self.manualExposureEnabled = false }
                        return
                    }

                    let iso = min(max(device.iso, minISO), maxISO)
                    let seconds = min(max(CMTimeGetSeconds(device.exposureDuration), minSeconds), maxSeconds)
                    let duration = CMTime(seconds: seconds, preferredTimescale: 1_000_000_000)
                    device.setExposureModeCustom(duration: duration, iso: iso, completionHandler: nil)

                    DispatchQueue.main.async {
                        self.manualISORange = minISO...maxISO
                        self.manualShutterRange = minSeconds...maxSeconds
                        self.manualISO = iso
                        self.manualShutterSeconds = seconds
                        self.manualExposureEnabled = true
                    }
                } else if device.isExposureModeSupported(.continuousAutoExposure) {
                    device.exposureMode = .continuousAutoExposure
                    DispatchQueue.main.async {
                        self.manualExposureEnabled = false
                    }
                }
                device.unlockForConfiguration()
            } catch {
                DispatchQueue.main.async {
                    self.errorMessage = "Manual exposure could not be changed: \\(error.localizedDescription)"
                }
            }
        }
    }

    func setManualExposure(iso requestedISO: Float, shutterSeconds requestedSeconds: Double) {
        sessionQueue.async { [weak self] in
            guard let self, let device = self.activeDevice,
                  self.manualExposureEnabled,
                  device.isExposureModeSupported(.custom) else { return }

            let format = device.activeFormat
            let minimumISO = format.minISO
            let maximumISO = format.maxISO
            let minimumSeconds = CMTimeGetSeconds(format.minExposureDuration)
            let maximumSeconds = CMTimeGetSeconds(format.maxExposureDuration)
            guard minimumISO > 0, maximumISO >= minimumISO,
                  minimumSeconds.isFinite, maximumSeconds.isFinite,
                  minimumSeconds > 0, maximumSeconds >= minimumSeconds else { return }

            let iso = min(max(requestedISO, minimumISO), maximumISO)
            let seconds = min(max(requestedSeconds, minimumSeconds), maximumSeconds)
            let duration = CMTime(seconds: seconds, preferredTimescale: 1_000_000_000)

            do {
                try device.lockForConfiguration()
                device.setExposureModeCustom(duration: duration, iso: iso, completionHandler: nil)
                device.unlockForConfiguration()
                DispatchQueue.main.async {
                    self.manualISO = iso
                    self.manualShutterSeconds = seconds
                }
            } catch {
                DispatchQueue.main.async {
                    self.errorMessage = "Manual exposure could not be applied."
                }
            }
        }
    }

    func setManualFocusEnabled(_ enabled: Bool) {
        sessionQueue.async { [weak self] in
            guard let self, let device = self.activeDevice else { return }
            guard device.isLockingFocusWithCustomLensPositionSupported else {
                DispatchQueue.main.async { self.manualFocusEnabled = false }
                return
            }

            do {
                try device.lockForConfiguration()
                if enabled {
                    let position = min(max(device.lensPosition, 0), 1)
                    device.setFocusModeLocked(lensPosition: position, completionHandler: nil)
                    DispatchQueue.main.async {
                        self.manualFocusPosition = position
                        self.manualFocusEnabled = true
                    }
                } else if device.isFocusModeSupported(.continuousAutoFocus) {
                    device.focusMode = .continuousAutoFocus
                    DispatchQueue.main.async {
                        self.manualFocusEnabled = false
                    }
                }
                device.unlockForConfiguration()
            } catch {
                DispatchQueue.main.async {
                    self.errorMessage = "Manual focus could not be changed."
                }
            }
        }
    }

    func setManualFocusPosition(_ requestedPosition: Float) {
        sessionQueue.async { [weak self] in
            guard let self, let device = self.activeDevice,
                  self.manualFocusEnabled,
                  device.isLockingFocusWithCustomLensPositionSupported else { return }

            let position = min(max(requestedPosition, 0), 1)
            do {
                try device.lockForConfiguration()
                device.setFocusModeLocked(lensPosition: position, completionHandler: nil)
                device.unlockForConfiguration()
                DispatchQueue.main.async {
                    self.manualFocusPosition = position
                }
            } catch {
                DispatchQueue.main.async {
                    self.errorMessage = "Manual focus could not be applied."
                }
            }
        }
    }

    func focus(at layerPoint: CGPoint) {
        guard let layer = previewLayer else { return }
        let point = layer.captureDevicePointConverted(fromLayerPoint: layerPoint)
        if manualFocusEnabled {
            setManualFocusEnabled(false)
        }
        let preserveManualExposure = manualExposureEnabled
        sessionQueue.async { [weak self] in
            guard let device = self?.activeDevice else { return }
            do {
                try device.lockForConfiguration()
                if device.isFocusPointOfInterestSupported {
                    device.focusPointOfInterest = point
                    device.focusMode = .autoFocus
                }
                if device.isExposurePointOfInterestSupported {
                    device.exposurePointOfInterest = point
                    if !preserveManualExposure && device.isExposureModeSupported(.continuousAutoExposure) {
                        device.exposureMode = .continuousAutoExposure
                    }
                }
                device.unlockForConfiguration()
            } catch {
                // Focus remains on the last valid camera setting.
            }
        }
    }

    func cycleFlash() {
        flashMode = flashMode.next
    }

    private func refreshZoomPresets(for device: AVCaptureDevice) {
        let maxZoom = Double(device.activeFormat.videoMaxZoomFactor)
        let minZoom = Double(device.minAvailableVideoZoomFactor)
        let candidates: [Double] = currentPosition == .back ? [0.5, 1, 2, 4, 8] : [1, 2]
        let valid = candidates.filter { $0 >= minZoom && $0 <= maxZoom }
        availableZoomPresets = valid.isEmpty ? [1] : valid
    }

    private func savePhotoData(_ data: Data, thumbnail: UIImage? = nil) {
        let save: () -> Void = { [weak self] in
            PHPhotoLibrary.shared().performChanges({
                let request = PHAssetCreationRequest.forAsset()
                request.addResource(with: .photo, data: data, options: nil)
            }) { success, error in
                DispatchQueue.main.async {
                    if success {
                        self?.lastPhoto = thumbnail ?? UIImage(data: data)
                    } else {
                        self?.errorMessage = error?.localizedDescription ?? "Could not save the photo."
                    }
                }
            }
        }

        switch PHPhotoLibrary.authorizationStatus(for: .addOnly) {
        case .authorized, .limited:
            save()
        case .notDetermined:
            PHPhotoLibrary.requestAuthorization(for: .addOnly) { status in
                if status == .authorized || status == .limited {
                    save()
                } else {
                    DispatchQueue.main.async {
                        self?.errorMessage = "Allow Gem Camera to add photos in Settings."
                    }
                }
            }
        default:
            errorMessage = "Allow Gem Camera to add photos in Settings."
        }
    }

    private func saveLivePhoto(_ imageData: Data, movieURL: URL, thumbnail: UIImage?) {
        let save: () -> Void = { [weak self] in
            PHPhotoLibrary.shared().performChanges({
                let request = PHAssetCreationRequest.forAsset()
                request.addResource(with: .photo, data: imageData, options: nil)
                let videoOptions = PHAssetResourceCreationOptions()
                videoOptions.shouldMoveFile = true
                request.addResource(with: .pairedVideo, fileURL: movieURL, options: videoOptions)
            }) { success, error in
                DispatchQueue.main.async {
                    if success {
                        self?.lastPhoto = thumbnail ?? UIImage(data: imageData)
                    } else {
                        try? FileManager.default.removeItem(at: movieURL)
                        self?.errorMessage = error?.localizedDescription ?? "Could not save the Live Photo."
                    }
                }
            }
        }

        switch PHPhotoLibrary.authorizationStatus(for: .addOnly) {
        case .authorized, .limited:
            save()
        case .notDetermined:
            PHPhotoLibrary.requestAuthorization(for: .addOnly) { status in
                if status == .authorized || status == .limited {
                    save()
                } else {
                    try? FileManager.default.removeItem(at: movieURL)
                    DispatchQueue.main.async {
                        self?.errorMessage = "Allow Gem Camera to add photos in Settings."
                    }
                }
            }
        default:
            try? FileManager.default.removeItem(at: movieURL)
            errorMessage = "Allow Gem Camera to add photos in Settings."
        }
    }

    private func saveVideo(at url: URL) {
        PHPhotoLibrary.shared().performChanges({
            PHAssetChangeRequest.creationRequestForAssetFromVideo(atFileURL: url)
        }) { [weak self] success, error in
            try? FileManager.default.removeItem(at: url)
            DispatchQueue.main.async {
                if !success {
                    self?.errorMessage = error?.localizedDescription ?? "Could not save the video."
                }
            }
        }
    }
}

extension CameraManager: AVCapturePhotoCaptureDelegate {
    func photoOutput(_ output: AVCapturePhotoOutput,
                     didFinishProcessingPhoto photo: AVCapturePhoto,
                     error: Error?) {
        if let error {
            DispatchQueue.main.async {
                self.errorMessage = error.localizedDescription
            }
            return
        }
        guard let data = photo.fileDataRepresentation() else {
            DispatchQueue.main.async {
                self.errorMessage = "The camera returned an empty photo."
            }
            return
        }
        let thumbnail = photo.previewCGImageRepresentation().map { UIImage(cgImage: $0) }
        if pendingLivePhotoRequested {
            pendingLivePhotoStillData = data
            pendingLivePhotoThumbnail = thumbnail
        } else {
            savePhotoData(data, thumbnail: thumbnail)
        }
    }

    func photoOutput(_ output: AVCapturePhotoOutput,
                     didFinishProcessingLivePhotoToMovieFileAt outputFileURL: URL,
                     duration: CMTime,
                     photoDisplayTime: CMTime,
                     resolvedSettings: AVCaptureResolvedPhotoSettings,
                     error: Error?) {
        if let error {
            try? FileManager.default.removeItem(at: outputFileURL)
            DispatchQueue.main.async {
                self.errorMessage = "Live Photo video could not be processed: \(error.localizedDescription)"
            }
            return
        }
        pendingLivePhotoMovieURL = outputFileURL
    }

    func photoOutput(_ output: AVCapturePhotoOutput,
                     didFinishCaptureFor resolvedSettings: AVCaptureResolvedPhotoSettings,
                     error: Error?) {
        if pendingLivePhotoRequested {
            if let data = pendingLivePhotoStillData,
               let movieURL = pendingLivePhotoMovieURL {
                saveLivePhoto(data, movieURL: movieURL, thumbnail: pendingLivePhotoThumbnail)
            } else if let data = pendingLivePhotoStillData {
                savePhotoData(data, thumbnail: pendingLivePhotoThumbnail)
                if let movieURL = pendingLivePhotoMovieURL {
                    try? FileManager.default.removeItem(at: movieURL)
                }
            } else if let movieURL = pendingLivePhotoMovieURL {
                try? FileManager.default.removeItem(at: movieURL)
                DispatchQueue.main.async {
                    self.errorMessage = error?.localizedDescription ?? "Live Photo capture failed."
                }
            }
        } else if let error {
            DispatchQueue.main.async {
                self.errorMessage = error.localizedDescription
            }
        }

        pendingLivePhotoRequested = false
        pendingLivePhotoStillData = nil
        pendingLivePhotoThumbnail = nil
        pendingLivePhotoMovieURL = nil
        DispatchQueue.main.async {
            self.isCapturingPhoto = false
        }
    }
}

extension CameraManager: AVCaptureFileOutputRecordingDelegate {
    func fileOutput(_ output: AVCaptureFileOutput,
                    didStartRecordingTo fileURL: URL,
                    from connections: [AVCaptureConnection]) {
        DispatchQueue.main.async {
            self.isRecording = true
        }
    }

    func fileOutput(_ output: AVCaptureFileOutput,
                    didFinishRecordingTo outputFileURL: URL,
                    from connections: [AVCaptureConnection],
                    error: Error?) {
        DispatchQueue.main.async {
            self.isRecording = false
        }

        let recordingSucceeded = error == nil ||
            ((error as NSError?)?.userInfo[AVErrorRecordingSuccessfullyFinishedKey] as? Bool == true)

        if recordingSucceeded {
            saveVideo(at: outputFileURL)
        } else {
            try? FileManager.default.removeItem(at: outputFileURL)
            DispatchQueue.main.async {
                self.errorMessage = error?.localizedDescription ?? "Video recording failed."
            }
        }
    }
}
