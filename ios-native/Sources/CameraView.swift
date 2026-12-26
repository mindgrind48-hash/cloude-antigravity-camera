import SwiftUI

struct CameraView: View {
    @EnvironmentObject private var camera: CameraManager
    @State private var gridEnabled = false
    @State private var showExposure = false
    @State private var focusPoint: CGPoint?
    @State private var showError = false

    var body: some View {
        GeometryReader { geometry in
            ZStack {
                Color.black.ignoresSafeArea()

                VStack(spacing: 0) {
                    topBar
                        .padding(.horizontal, 20)
                        .padding(.top, 12)
                        .padding(.bottom, 12)

                    ZStack {
                        CameraPreview(camera: camera)
                            .frame(width: geometry.size.width,
                                   height: min(geometry.size.width * 4.0 / 3.0,
                                               geometry.size.height * 0.66))
                            .clipped()
                            .contentShape(Rectangle())
                            .gesture(
                                SpatialTapGesture().onEnded { value in
                                    camera.focus(at: value.location)
                                    focusPoint = value.location
                                    DispatchQueue.main.asyncAfter(deadline: .now() + 1.2) {
                                        withAnimation(.easeOut(duration: 0.2)) {
                                            focusPoint = nil
                                        }
                                    }
                                }
                            )

                        if gridEnabled {
                            GridOverlay()
                                .allowsHitTesting(false)
                        }

                        if let point = focusPoint {
                            RoundedRectangle(cornerRadius: 3)
                                .stroke(Color.yellow, lineWidth: 1.4)
                                .frame(width: 72, height: 72)
                                .position(point)
                                .allowsHitTesting(false)
                        }
                    }

                    zoomSelector
                        .padding(.top, 16)

                    Spacer(minLength: 12)

                    if camera.captureMode == .cinematic {
                        cinematicApertureControl
                            .padding(.horizontal, 28)
                            .padding(.bottom, 10)
                    }

                    if showExposure {
                        exposureControl
                            .padding(.horizontal, 28)
                            .padding(.bottom, 12)
                    }

                    modeSelector
                        .padding(.bottom, 18)

                    bottomControls
                        .padding(.horizontal, 38)
                        .padding(.bottom, max(geometry.safeAreaInsets.bottom, 12))
                }
            }
            .frame(maxWidth: .infinity, maxHeight: .infinity)
        }
        .ignoresSafeArea()
        .onAppear { camera.start() }
        .alert("Camera", isPresented: $showError, presenting: camera.errorMessage) { _ in
            Button("OK", role: .cancel) { camera.errorMessage = nil }
        } message: { message in
            Text(message)
        }
        .onChange(of: camera.errorMessage) { _, message in
            showError = message != nil
        }
        .alert("Camera permission required", isPresented: Binding(
            get: { camera.permissionDenied },
            set: { _ in }
        )) {
            Button("OK", role: .cancel) { }
        } message: {
            Text("Enable Camera access for Gem Camera in Settings.")
        }
    }

    private var topBar: some View {
        HStack {
            Button {
                camera.cycleFlash()
            } label: {
                Image(systemName: camera.flashMode.symbol)
                    .font(.system(size: 18, weight: .medium))
                    .frame(width: 42, height: 42)
                    .background(.black.opacity(0.35), in: Circle())
            }
            .accessibilityLabel("Flash \(camera.flashMode.rawValue.lowercased())")

            Spacer()

            Text("GEM CAMERA")
                .font(.system(size: 13, weight: .bold, design: .rounded))
                .tracking(2.2)

            Spacer()

            Button {
                camera.rawCaptureEnabled.toggle()
                if camera.rawCaptureEnabled {
                    camera.livePhotoEnabled = false
                }
            } label: {
                Text("RAW")
                    .font(.system(size: 11, weight: .bold, design: .rounded))
                    .tracking(0.8)
                    .foregroundStyle(camera.rawCaptureEnabled ? .black : .white)
                    .frame(width: 42, height: 42)
                    .background(
                        camera.rawCaptureEnabled ? Color.yellow : Color.black.opacity(0.35),
                        in: Circle()
                    )
            }
            .disabled(!camera.rawCaptureSupported || camera.captureMode.recordsVideo || camera.captureMode == .portrait)
            .opacity((!camera.rawCaptureSupported || camera.captureMode.recordsVideo || camera.captureMode == .portrait) ? 0.35 : 1)
            .accessibilityLabel(camera.rawCaptureEnabled ? "RAW capture on" : "RAW capture off")

            Button {
                camera.livePhotoEnabled.toggle()
                if camera.livePhotoEnabled {
                    camera.rawCaptureEnabled = false
                }
            } label: {
                Text("LIVE")
                    .font(.system(size: 10, weight: .bold, design: .rounded))
                    .tracking(0.5)
                    .foregroundStyle(camera.livePhotoEnabled ? .black : .white)
                    .frame(width: 42, height: 42)
                    .background(
                        camera.livePhotoEnabled ? Color.yellow : Color.black.opacity(0.35),
                        in: Circle()
                    )
            }
            .disabled(!camera.livePhotoSupported || camera.captureMode.recordsVideo || camera.rawCaptureEnabled)
            .opacity((!camera.livePhotoSupported || camera.captureMode.recordsVideo || camera.rawCaptureEnabled) ? 0.35 : 1)
            .accessibilityLabel(camera.livePhotoEnabled ? "Live Photo on" : "Live Photo off")

            Button {
                gridEnabled.toggle()
            } label: {
                Image(systemName: gridEnabled ? "square.grid.3x3.fill" : "square.grid.3x3")
                    .font(.system(size: 18, weight: .medium))
                    .frame(width: 42, height: 42)
                    .background(.black.opacity(0.35), in: Circle())
            }
            .accessibilityLabel("Toggle grid")
        }
        .foregroundStyle(.white)
    }

    private var zoomSelector: some View {
        HStack(spacing: 8) {
            ForEach(camera.availableZoomPresets, id: \.self) { preset in
                Button {
                    camera.setZoom(preset)
                } label: {
                    Text(preset == floor(preset) ? "\(Int(preset))×" : String(format: "%.1f×", preset))
                        .font(.system(size: 13, weight: .semibold, design: .rounded))
                        .foregroundStyle(abs(camera.zoomFactor - preset) < 0.15 ? .black : .white)
                        .frame(minWidth: 42, minHeight: 34)
                        .background(
                            abs(camera.zoomFactor - preset) < 0.15 ? Color.yellow : Color.white.opacity(0.12),
                            in: Capsule()
                        )
                }
                .accessibilityLabel("Zoom \(preset)x")
            }
        }
    }

    private var cinematicApertureControl: some View {
        VStack(spacing: 5) {
            HStack {
                Text("DEPTH")
                    .font(.system(size: 10, weight: .semibold, design: .rounded))
                    .tracking(1.2)
                Spacer()
                Text(String(format: "f/%.1f", camera.simulatedAperture))
                    .font(.system(size: 12, weight: .semibold, design: .rounded))
                    .monospacedDigit()
            }
            Slider(
                value: Binding(
                    get: { Double(camera.simulatedAperture) },
                    set: { camera.setSimulatedAperture(Float($0)) }
                ),
                in: Double(camera.simulatedApertureRange.lowerBound)...Double(camera.simulatedApertureRange.upperBound),
                step: 0.1
            )
            .tint(.yellow)
        }
        .foregroundStyle(.white)
    }

    private var exposureControl: some View {
        VStack(spacing: 10) {
            HStack {
                Image(systemName: "sun.max")
                Slider(
                    value: Binding(
                        get: { Double(camera.exposureBias) },
                        set: { camera.setExposure(Float($0)) }
                    ),
                    in: -2...2,
                    step: 0.1
                )
                Image(systemName: "sun.max.fill")
            }
            .font(.system(size: 13))
            .tint(.yellow)
            .disabled(camera.manualExposureEnabled)

            Text(camera.manualExposureEnabled
                 ? "EXPOSURE  MANUAL"
                 : String(format: "EXPOSURE  %+.1f EV", camera.exposureBias))
                .font(.system(size: 10, weight: .semibold, design: .rounded))
                .tracking(1.2)
                .foregroundStyle(.white.opacity(0.8))

            Toggle(isOn: Binding(
                get: { camera.manualExposureEnabled },
                set: { camera.setManualExposureEnabled($0) }
            )) {
                Text("MANUAL ISO / SHUTTER")
                    .font(.system(size: 10, weight: .semibold, design: .rounded))
                    .tracking(0.8)
            }
            .disabled(!camera.manualExposureSupported)
            .tint(.yellow)

            if camera.manualExposureEnabled {
                VStack(spacing: 5) {
                    HStack {
                        Text("ISO")
                        Spacer()
                        Text("\(Int(camera.manualISO.rounded()))")
                            .monospacedDigit()
                    }
                    .font(.system(size: 10, weight: .semibold, design: .rounded))
                    Slider(
                        value: Binding(
                            get: { Double(camera.manualISO) },
                            set: {
                                camera.setManualExposure(
                                    iso: Float($0),
                                    shutterSeconds: camera.manualShutterSeconds
                                )
                            }
                        ),
                        in: Double(camera.manualISORange.lowerBound)...Double(camera.manualISORange.upperBound)
                    )
                    .tint(.yellow)

                    HStack {
                        Text("SHUTTER")
                        Spacer()
                        Text(shutterLabel(camera.manualShutterSeconds))
                            .monospacedDigit()
                    }
                    .font(.system(size: 10, weight: .semibold, design: .rounded))
                    Slider(
                        value: Binding(
                            get: { shutterProgress(camera.manualShutterSeconds) },
                            set: {
                                camera.setManualExposure(
                                    iso: camera.manualISO,
                                    shutterSeconds: shutterSeconds(for: $0)
                                )
                            }
                        ),
                        in: 0...1
                    )
                    .tint(.yellow)
                }
                .foregroundStyle(.white.opacity(0.92))
            }

            Toggle(isOn: Binding(
                get: { camera.manualFocusEnabled },
                set: { camera.setManualFocusEnabled($0) }
            )) {
                Text("MANUAL FOCUS")
                    .font(.system(size: 10, weight: .semibold, design: .rounded))
                    .tracking(0.8)
            }
            .disabled(!camera.manualFocusSupported)
            .tint(.yellow)

            if camera.manualFocusEnabled {
                HStack(spacing: 8) {
                    Text("NEAR")
                    Slider(
                        value: Binding(
                            get: { Double(camera.manualFocusPosition) },
                            set: { camera.setManualFocusPosition(Float($0)) }
                        ),
                        in: 0...1
                    )
                    .tint(.yellow)
                    Text("FAR")
                }
                .font(.system(size: 9, weight: .semibold, design: .rounded))
            }
        }
        .foregroundStyle(.white)
    }

    private func shutterProgress(_ seconds: Double) -> Double {
        let range = camera.manualShutterRange
        let lower = max(range.lowerBound, 0.000001)
        let upper = max(range.upperBound, lower)
        guard upper > lower else { return 0 }
        return min(max(log(max(seconds, lower) / lower) / log(upper / lower), 0), 1)
    }

    private func shutterSeconds(for progress: Double) -> Double {
        let range = camera.manualShutterRange
        let lower = max(range.lowerBound, 0.000001)
        let upper = max(range.upperBound, lower)
        guard upper > lower else { return lower }
        return lower * pow(upper / lower, min(max(progress, 0), 1))
    }

    private func shutterLabel(_ seconds: Double) -> String {
        guard seconds.isFinite, seconds > 0 else { return "—" }
        if seconds < 1 {
            let denominator = max(Int((1 / seconds).rounded()), 1)
            return "1/\(denominator)s"
        }
        return String(format: "%.1fs", seconds)
    }

    private var modeSelector: some View {
        HStack(spacing: 28) {
            ForEach(CameraCaptureMode.allCases) { mode in
                Button {
                    camera.selectCaptureMode(mode)
                } label: {
                    Text(mode.rawValue)
                        .font(.system(size: 13, weight: camera.captureMode == mode ? .bold : .medium))
                        .tracking(1.1)
                        .foregroundStyle(camera.captureMode == mode ? .yellow : .white.opacity(0.72))
                }
                .disabled((mode == .cinematic && !camera.cinematicSupported) ||
                          (mode == .portrait && !camera.portraitSupported))
                .opacity(((mode == .cinematic && !camera.cinematicSupported) ||
                          (mode == .portrait && !camera.portraitSupported)) ? 0.35 : 1)
            }
        }
    }

    private var bottomControls: some View {
        HStack(alignment: .center) {
            Group {
                if let image = camera.lastPhoto {
                    Image(uiImage: image)
                        .resizable()
                        .scaledToFill()
                } else {
                    Image(systemName: "photo.on.rectangle")
                        .font(.system(size: 22, weight: .regular))
                        .foregroundStyle(.white)
                }
            }
            .frame(width: 48, height: 48)
            .background(Color.white.opacity(0.14), in: RoundedRectangle(cornerRadius: 10))
            .clipShape(RoundedRectangle(cornerRadius: 10))
            .accessibilityLabel("Last captured photo")

            Spacer()

            Button {
                if !camera.captureMode.recordsVideo {
                    camera.takePhoto()
                } else {
                    camera.toggleRecording()
                }
            } label: {
                ZStack {
                    Circle()
                        .fill(Color.white)
                        .frame(width: 76, height: 76)
                    Circle()
                        .stroke(Color.white.opacity(0.85), lineWidth: 3)
                        .frame(width: 68, height: 68)

                    if camera.captureMode.recordsVideo {
                        RoundedRectangle(cornerRadius: camera.isRecording ? 5 : 20)
                            .fill(Color.red)
                            .frame(width: camera.isRecording ? 26 : 54,
                                   height: camera.isRecording ? 26 : 54)
                            .animation(.spring(response: 0.25), value: camera.isRecording)
                    } else {
                        Circle()
                            .fill(Color.white)
                            .frame(width: 58, height: 58)
                    }
                }
            }
            .disabled(!camera.isReady || camera.isCapturingPhoto)
            .accessibilityLabel(!camera.captureMode.recordsVideo ? "Take photo" :
                                (camera.isRecording ? "Stop recording" : "Start recording"))

            Spacer()

            Button {
                camera.switchCamera()
            } label: {
                Image(systemName: "camera.rotate")
                    .font(.system(size: 22, weight: .medium))
                    .foregroundStyle(.white)
                    .frame(width: 48, height: 48)
                    .background(Color.white.opacity(0.14), in: Circle())
            }
            .disabled(!camera.isReady || camera.isRecording || camera.isCapturingPhoto)
            .accessibilityLabel("Switch camera")
        }
        .foregroundStyle(.white)
        .overlay(alignment: .top) {
            HStack {
                Button {
                    showExposure.toggle()
                } label: {
                    Image(systemName: "plusminus")
                        .font(.system(size: 16, weight: .semibold))
                        .frame(width: 38, height: 38)
                        .background(.black.opacity(0.35), in: Circle())
                }
                Spacer()
                if camera.isRecording {
                    HStack(spacing: 6) {
                        Circle().fill(.red).frame(width: 7, height: 7)
                        Text("REC")
                            .font(.system(size: 11, weight: .bold, design: .rounded))
                            .tracking(1)
                    }
                    .padding(.horizontal, 10)
                    .padding(.vertical, 7)
                    .background(.black.opacity(0.45), in: Capsule())
                }
            }
            .offset(y: -48)
        }
    }
}

private struct GridOverlay: View {
    var body: some View {
        GeometryReader { proxy in
            Path { path in
                let width = proxy.size.width
                let height = proxy.size.height
                path.move(to: CGPoint(x: width / 3, y: 0))
                path.addLine(to: CGPoint(x: width / 3, y: height))
                path.move(to: CGPoint(x: width * 2 / 3, y: 0))
                path.addLine(to: CGPoint(x: width * 2 / 3, y: height))
                path.move(to: CGPoint(x: 0, y: height / 3))
                path.addLine(to: CGPoint(x: width, y: height / 3))
                path.move(to: CGPoint(x: 0, y: height * 2 / 3))
                path.addLine(to: CGPoint(x: width, y: height * 2 / 3))
            }
            .stroke(Color.white.opacity(0.42), lineWidth: 0.6)
        }
    }
}
