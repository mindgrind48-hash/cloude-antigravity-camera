import SwiftUI
import AVFoundation
import PhotosUI

struct PreviewView: UIViewRepresentable {
    let session: AVCaptureSession
    func makeUIView(context: Context) -> PreviewUIView {
        let v = PreviewUIView()
        v.previewLayer.session = session
        v.previewLayer.videoGravity = .resizeAspect
        return v
    }
    func updateUIView(_ uiView: PreviewUIView, context: Context) {
        if uiView.previewLayer.session !== session { uiView.previewLayer.session = session }
        uiView.previewLayer.connection?.isEnabled = true
    }
    static func dismantleUIView(_ uiView: PreviewUIView, coordinator: ()) {
        uiView.previewLayer.connection?.isEnabled = false
        uiView.previewLayer.session = nil
    }
}

final class PreviewUIView: UIView {
    override class var layerClass: AnyClass { AVCaptureVideoPreviewLayer.self }
    var previewLayer: AVCaptureVideoPreviewLayer { layer as! AVCaptureVideoPreviewLayer }
}

private struct InfoPopup: Identifiable {
    let id = UUID()
    let title: String
    let pros: String
    let cons: String
}

/// Blackmagic Camera-inspired interactive HUD with full Camo Studio controls,
/// live audio meters, external mic picker, pro face retouch, guides, (i) pros/cons popovers,
/// and 1-minute PC-connected pure-black GPU-saving blank screen.
struct ContentView: View {
    @EnvironmentObject var e: StreamEngine
    @State private var activeTab = 0 // 0=Cam, 1=Exposure, 2=Color, 3=Beauty, 4=Audio, 5=Guides
    @State private var showDrawer = true
    @State private var photoItem: PhotosPickerItem?
    @State private var showLUTPicker = false
    @State private var infoPopup: InfoPopup?

    var body: some View {
        ZStack {
            if !e.dimScreen {
                // Live preview + frame guides overlay
                GeometryReader { geo in
                    ZStack {
                        PreviewView(session: e.camera.session)
                            .contentShape(Rectangle())
                            .onTapGesture { p in
                                guard geo.size.width > 0, geo.size.height > 0 else { return }
                                e.touch()
                                e.tapFocus(CGPoint(x: p.x / geo.size.width, y: p.y / geo.size.height))
                            }
                        guidesOverlay(size: geo.size)
                            .allowsHitTesting(false)
                    }
                }.ignoresSafeArea()

                // Blackmagic HUD chrome
                VStack(spacing: 6) {
                    hudTopBar
                    Spacer()
                    if showDrawer { drawerCard }
                    hudBottomBar
                }
                .padding(.horizontal, 10)
                .padding(.vertical, 6)
            }
        }
        .background(Color.black.ignoresSafeArea())
        .simultaneousGesture(DragGesture(minimumDistance: 0).onChanged { _ in
            if !e.dimScreen { e.touch() }
        })
        .statusBarHidden(e.dimScreen)
        .persistentSystemOverlays(e.dimScreen ? .hidden : .automatic)
        .overlay {
            if e.dimScreen {
                Color.black.ignoresSafeArea().onTapGesture { e.dimScreen = false }
            }
        }
        .alert(item: $infoPopup) { info in
            Alert(
                title: Text(info.title),
                message: Text("PROS:\n\(info.pros)\n\nCONS:\n\(info.cons)"),
                dismissButton: .default(Text("Got it"))
            )
        }
        .fileImporter(isPresented: $showLUTPicker, allowedContentTypes: [.data, .plainText, .item]) { result in
            if case .success(let url) = result { e.importLUT(from: url) }
        }
        .onChange(of: photoItem) { _, item in
            Task {
                if let data = try? await item?.loadTransferable(type: Data.self) {
                    e.setReplacementImage(UIImage(data: data))
                }
            }
        }
    }

    // MARK: Blackmagic HUD Top Bar

    private var hudTopBar: some View {
        ScrollView(.horizontal, showsIndicators: false) {
            HStack(spacing: 6) {
                Circle().fill(e.connected ? .green : .orange).frame(width: 8, height: 8)
                hudPill(e.lens.rawValue, e.mode.label + "@" + "\(e.fps)") { activeTab = 0; showDrawer = true }
                hudPill("CODEC", "\(e.codec.rawValue)") { activeTab = 0; showDrawer = true }
                hudPill("COLOR", e.colorProfile.rawValue.uppercased() + (e.rawPassthrough ? " RAW" : "")) { activeTab = 2; showDrawer = true }
                hudPill("CROP", CameraController.cropNames[e.crop]) { activeTab = 0; showDrawer = true }
                if e.cinematicActive {
                    hudPill("IRIS", "f/\(String(format: "%.1f", e.aperture))") { activeTab = 0; showDrawer = true }
                }
                hudPill("ISO", e.manualExposure ? "\(Int(e.iso))" : "AUTO") { activeTab = 1; showDrawer = true }
                hudPill("WB", e.manualWB ? "\(Int(e.kelvin))K" : "AUTO") { activeTab = 1; showDrawer = true }
                if e.lowestLatency {
                    Text("LOW LAT").font(.caption2.bold()).padding(.horizontal, 6).padding(.vertical, 3)
                        .background(Color.green.opacity(0.28)).cornerRadius(5)
                }
                vuBarCompact
                if let ip = e.addresses.first {
                    Text(ip).font(.caption2.monospaced()).foregroundStyle(.white.opacity(0.75))
                        .padding(.horizontal, 6).padding(.vertical, 3).background(Color.black.opacity(0.55)).cornerRadius(5)
                }
            }
        }
        .padding(6)
        .background(Color.black.opacity(0.62))
        .cornerRadius(10)
    }

    private func hudPill(_ title: String, _ val: String, action: @escaping () -> Void) -> some View {
        Button(action: { e.touch(); action() }) {
            VStack(spacing: 1) {
                Text(title).font(.system(size: 8, weight: .semibold)).foregroundStyle(.white.opacity(0.6))
                Text(val).font(.system(size: 11, weight: .bold).monospacedDigit()).foregroundStyle(.white)
            }
            .padding(.horizontal, 7).padding(.vertical, 3)
            .background(Color.white.opacity(0.10))
            .cornerRadius(6)
        }
    }

    private var vuBarCompact: some View {
        HStack(spacing: 2) {
            vuMini(e.vuPeakL)
            vuMini(e.vuPeakR)
        }.padding(.horizontal, 4).padding(.vertical, 4).background(Color.black.opacity(0.55)).cornerRadius(5)
    }

    private func vuMini(_ db: Float) -> some View {
        let norm = max(0, min(1, (db + 60) / 60))
        return ZStack(alignment: .bottom) {
            RoundedRectangle(cornerRadius: 1).fill(Color.white.opacity(0.18)).frame(width: 4, height: 18)
            RoundedRectangle(cornerRadius: 1).fill(db > -3 ? Color.red : (db > -12 ? Color.yellow : Color.green))
                .frame(width: 4, height: CGFloat(norm) * 18)
        }
    }

    // MARK: Bottom Action Bar

    private var hudBottomBar: some View {
        HStack(spacing: 5) {
            ScrollView(.horizontal, showsIndicators: false) {
                HStack(spacing: 5) {
                    ForEach(Array(["Cam", "Exp", "Color", "Beauty", "Audio", "Guides"].enumerated()), id: \.offset) { idx, name in
                        Button(name) {
                            e.touch()
                            if activeTab == idx && showDrawer { showDrawer = false }
                            else { activeTab = idx; showDrawer = true }
                        }
                        .font(.caption.bold())
                        .padding(.horizontal, 8).padding(.vertical, 6)
                        .background(showDrawer && activeTab == idx ? Color.white : Color.white.opacity(0.14))
                        .foregroundStyle(showDrawer && activeTab == idx ? .black : .white)
                        .cornerRadius(8)
                    }
                }
            }
            Button(action: { e.touch(); e.setLocalRecording(!e.localRecording) }) {
                Circle().fill(e.localRecording ? .red : .white.opacity(0.25))
                    .overlay(Circle().stroke(Color.white, lineWidth: 2))
                    .frame(width: 26, height: 26)
            }
            Button(action: { e.dimScreen = true }) {
                Image(systemName: "moon.fill").foregroundStyle(.white)
                    .padding(6).background(Color.white.opacity(0.14)).cornerRadius(8)
            }
        }
        .padding(.horizontal, 8).padding(.vertical, 6)
        .background(Color.black.opacity(0.68))
        .cornerRadius(12)
    }

    // MARK: Tabbed Inspector Drawer

    private var drawerCard: some View {
        VStack(alignment: .leading, spacing: 6) {
            if !e.status.isEmpty {
                Text(e.status).font(.caption2.bold()).foregroundStyle(.white.opacity(0.85)).lineLimit(2)
            }
            ScrollView {
                VStack(alignment: .leading, spacing: 9) {
                    switch activeTab {
                    case 0: cameraTab
                    case 1: exposureTab
                    case 2: colorTab
                    case 3: retouchTab
                    case 4: audioTab
                    default: guidesTab
                    }
                }.padding(.bottom, 4)
            }
            .frame(maxHeight: 230)
            if !e.camera.unsupportedNote.isEmpty {
                Text(e.camera.unsupportedNote).font(.caption2).foregroundStyle(.orange).lineLimit(3)
            }
            if !e.localRecordNote.isEmpty {
                Text(e.localRecordNote).font(.caption2).foregroundStyle(.green).lineLimit(1)
            }
        }
        .padding(10)
        .background(Color.black.opacity(0.76))
        .cornerRadius(12)
    }

    private var cameraTab: some View {
        VStack(alignment: .leading, spacing: 8) {
            infoToggle("Process Everything on PC (Stable FPS)", $e.pcOffload,
                       "Phone sends a pure zero-GPU hardware-encoded stream (locked 30/60/120 fps, minimal heat & ultra-low delay). Windows PC simulates Cinematic bokeh, skin retouch, background blur, Rec.709 & grading!",
                       "Disables Apple's native depth-map Cinematic engine on iPhone while ON (uses PC software portrait bokeh instead). Requires Windows PC app.")
            infoToggle("Lowest Latency Mode", $e.lowestLatency,
                       "Lowest possible glass-to-glass delay (8-bit sRGB, stab off, zero effects, zero frame delay).",
                       "Disables 10-bit Log/HDR, face retouch, background blur, and stabilization.")
            Picker("Lens", selection: $e.lens) {
                ForEach(Lens.allCases.filter { $0.device(cinematic: e.cinematic) != nil }) { Text($0.rawValue).tag($0) }
            }.pickerStyle(.segmented)
            HStack {
                Picker("Res", selection: $e.mode) {
                    ForEach(e.options.map(\.mode)) { Text($0.label).tag($0) }
                }.pickerStyle(.segmented)
                Picker("FPS", selection: $e.fps) {
                    ForEach(e.fpsOptions, id: \.self) { Text("\($0)").tag($0) }
                }.pickerStyle(.segmented).frame(width: 170)
            }
            Picker("Codec", selection: $e.codec) {
                ForEach(VideoCodec.allCases) { Text($0.rawValue).tag($0) }
            }.pickerStyle(.segmented)
            HStack {
                Picker("Crop", selection: $e.crop) {
                    ForEach(0..<CameraController.cropNames.count, id: \.self) { Text(CameraController.cropNames[$0]).tag($0) }
                }.pickerStyle(.menu)
                Picker("Rotate", selection: $e.orientation) {
                    Text("Auto (Horizon)").tag(0); Text("0°").tag(1); Text("90°").tag(2); Text("180°").tag(3); Text("270°").tag(4)
                }.pickerStyle(.menu)
                Toggle("Mirror", isOn: $e.mirrored).font(.caption)
            }
            infoToggle("Cinematic Video (default f/2.0)", $e.cinematic,
                       "Natural hardware-accelerated bokeh and rack focus tracking.",
                       "Slightly more latency; Apple restricts dynamic sensor crop (center-crop used instead).")
                .disabled(!e.cinematicSupported && !e.cinematic)
            if e.cinematicActive {
                slider("Aperture f/\(String(format: "%.1f", e.aperture))", $e.aperture, e.apertureRange)
            }
            Toggle("Auto bitrate (\(Int(e.effectiveBitrateMbps)) Mbps)", isOn: $e.autoBitrate).font(.caption)
            if !e.autoBitrate { slider("Bitrate \(Int(e.bitrateMbps)) Mbps", $e.bitrateMbps, 4...200) }
            Picker("Stabilization", selection: $e.stabilization) {
                ForEach(0..<StreamEngine.stabModes.count, id: \.self) { Text(StreamEngine.stabModes[$0].0).tag($0) }
            }.pickerStyle(.menu)
            slider("Zoom \(String(format: "%.1f", e.zoom))x", $e.zoom, e.zoomRange)
            HStack {
                ForEach([0.5, 1.0, 2.0, 3.0, 5.0], id: \.self) { z in
                    Button(z < 1 ? "0.5x" : "\(Int(z))x") { e.zoom = max(e.zoomRange.lowerBound, min(z, e.zoomRange.upperBound)) }
                        .buttonStyle(.bordered).font(.caption2)
                }
            }
            HStack {
                infoToggle("Low-light boost", $e.lowLightBoost,
                           "Brightens dim rooms cleanly at 24–30 fps by extending exposure automatically when light drops.",
                           "Automatically pauses above 30 fps (60/120 fps shutters are too short); can add mild motion blur in very dark rooms. Currently: \(e.camera.lowLightActive ? "ACTIVE" : (e.fps > 30 ? "Standby (>30 fps)" : "Standby (bright / unsupported)")).")
                Toggle("Center Stage", isOn: $e.centerStage).disabled(e.cinematic)
            }.font(.caption)
        }
    }

    private var exposureTab: some View {
        VStack(alignment: .leading, spacing: 8) {
            slider("Exposure \(String(format: "%+.1f", e.exposureBias)) EV", $e.exposureBias, -3...3)
            slider("Flash / Torch \(Int(e.torchPct))%", $e.torchPct, 0...100)
            HStack {
                Toggle("Lock AE", isOn: $e.lockExposure)
                Toggle("Lock AF", isOn: $e.lockFocus)
            }.font(.caption)
            Toggle("Manual exposure", isOn: $e.manualExposure).font(.caption)
            if e.manualExposure {
                slider("ISO \(Int(e.iso))", $e.iso, 25...3200)
                slider("Shutter 1/\(Int(e.shutterDenominator))", $e.shutterDenominator, 30...1000)
            }
            Toggle("Manual focus", isOn: $e.manualFocus).font(.caption).disabled(e.cinematicActive)
            if e.cinematicActive {
                Text("Cinematic active: tap the live preview to rack-focus or use Lock AF.").font(.caption2).foregroundStyle(.secondary)
            } else if e.manualFocus {
                slider("Focus", $e.focusPosition, 0...1)
            }
            Toggle("Manual white balance", isOn: $e.manualWB).font(.caption)
            if e.manualWB { slider("\(Int(e.kelvin)) K", $e.kelvin, 2500...8000) }
        }
    }

    private var colorTab: some View {
        VStack(alignment: .leading, spacing: 8) {
            HStack {
                Picker("Color Profile", selection: $e.colorProfile) {
                    ForEach(e.availableProfiles) { Text($0.label).tag($0) }
                }.pickerStyle(.menu)
                infoBtn("Color Profiles & Hardware Check",
                        "Standard HDR enables non-Log Video HDR (EDR). HLG BT.2020 & Apple Log / Log 2 stream genuine 10-bit HEVC Main10. Selecting Apple Log auto-switches to a compatible lens format (e.g. 4K) if available.",
                        "Plain HLG live streams are NOT labeled Dolby Vision 8.4 (no live RPU metadata). Un-graded Log looks flat unless Rec.709 conversion or a LUT is enabled.\n\nDetected: \(e.colorDebug)")
            }
            infoToggle("Raw Passthrough (grade elsewhere)", $e.rawPassthrough,
                       "Untouched 10-bit stream with zero phone-side grading/effects loss.",
                       "Bypasses LUTs, retouch, Rec.709 conversion, and background blur. Note: 10-bit HEVC Main10 stays active for Log/HLG even with Raw Passthrough OFF.")
            if e.colorProfile != .srgb {
                infoToggle("Convert HDR / Log -> Rec.709 Output", $e.toneMapLog,
                           "Sends crisp Rec.709-converted video straight to PC, Zoom, OBS & macOS (no flat gray Log or washed-out HDR).",
                           "Converts 10-bit HDR/Log to 8-bit Rec.709 on iPhone. Leave OFF when grading raw 10-bit on PC or DaVinci Resolve.")
            }
            if !e.lastConfigError.isEmpty {
                Text(e.lastConfigError).font(.caption2).foregroundStyle(.orange).lineLimit(3)
            }
            HStack {
                Button(e.lutName.map { "LUT: \($0)" } ?? "Import .cube LUT") { showLUTPicker = true }
                if e.lutName != nil { Button("Clear") { e.clearLUT() } }
            }.font(.caption)
            if e.lutName != nil { slider("LUT intensity", $e.lutIntensity, 0...1) }
            slider("Brightness", $e.brightness, -0.5...0.5)
            slider("Contrast", $e.contrast, 0.5...1.8)
            slider("Saturation", $e.saturation, 0...2)
            slider("Sharpness", $e.sharpness, 0...2)
            slider("Vignette", $e.vignette, 0...2)
        }
    }

    private var retouchTab: some View {
        VStack(alignment: .leading, spacing: 8) {
            if e.lowestLatency || e.rawPassthrough {
                Text(e.lowestLatency ? "Bypassed while Lowest Latency Mode is ON." : "Bypassed while Raw Passthrough is ON (grade elsewhere).")
                    .font(.caption2).foregroundStyle(.orange)
            }
            infoToggle("Pro Face Retouch (Native Metal Y+UV)", $e.retouchEnabled,
                       "Direct single-pass Metal compute shader on native Y+UV planes (~1 ms @ 4K60, zero RGB roundtrip, zero 180° flip, zero HLG/Log red shift!). Preserves pores, eyes & hair via edge-preserving bilateral filtering.",
                       "Note: Apple's iPhone 18 Pro Max Photographic Styles Soft Skin is still-photo only (not a public 60fps video streaming API). Toggle 'Process Everything on PC' in Cam for 0% phone GPU load.")
                .disabled(e.lowestLatency || e.rawPassthrough)
            if e.retouchEnabled {
                slider("Skin smoothing \(Int(e.retouchSmooth * 100))%", $e.retouchSmooth, 0...1)
                slider("Pore texture keep \(Int(e.retouchTexture * 100))%", $e.retouchTexture, 0...1)
                slider("Oil / shine control \(Int(e.retouchShine * 100))%", $e.retouchShine, 0...1)
                slider("Under-eye lift \(Int(e.retouchUnderEye * 100))%", $e.retouchUnderEye, 0...1)
                slider("Eye clarity \(Int(e.retouchEyeClarity * 100))%", $e.retouchEyeClarity, 0...1)
                slider("Teeth brighten \(Int(e.retouchTeeth * 100))%", $e.retouchTeeth, 0...1)
                slider("Soft-skin glow \(Int(e.retouchGlow * 100))%", $e.retouchGlow, 0...1)
                slider("Natural skin warmth \(String(format: "%+.2f", e.retouchWarmth))", $e.retouchWarmth, -1...1)
                Text("Async Vision + ¼-res GPU blur tuned for smooth 4K 60fps. Soft-skin glow & skin-protected warmth are software CoreImage styles inspired by Photographic Styles 3.")
                    .font(.caption2).foregroundStyle(.secondary)
            }
            Divider()
            Picker("Background", selection: $e.background) {
                ForEach(BackgroundMode.allCases) { Text($0.rawValue).tag($0) }
            }.pickerStyle(.segmented)
            if e.background == .blur { slider("Blur \(Int(e.blurRadius))", $e.blurRadius, 4...50) }
            if e.background == .replace || e.background == .chroma || e.background == .blueKey {
                PhotosPicker("Choose background image", selection: $photoItem, matching: .images)
            }
        }
    }

    private var audioTab: some View {
        VStack(alignment: .leading, spacing: 8) {
            HStack {
                Toggle("Stream Audio", isOn: $e.audioEnabled)
                Toggle("Mute", isOn: $e.audioMuted)
            }.font(.caption)
            Picker("Microphone", selection: $e.selectedMicUID) {
                Text("System Default").tag("")
                ForEach(e.micOptions) { m in Text(m.name).tag(m.uid) }
            }.pickerStyle(.menu)
            if !e.micDataSources.isEmpty {
                Picker("Mic Capsule", selection: $e.selectedDataSource) {
                    Text("Default").tag("")
                    ForEach(e.micDataSources, id: \.self) { Text($0).tag($0) }
                }.pickerStyle(.menu)
            }
            if !e.micPolars.isEmpty {
                Picker("Polar Pattern", selection: $e.selectedPolar) {
                    Text("Default").tag("")
                    ForEach(e.micPolars, id: \.self) { Text($0).tag($0) }
                }.pickerStyle(.menu)
            }
            HStack {
                Picker("Rate", selection: $e.audioSampleRate) {
                    Text("44.1 kHz").tag(44100.0); Text("48 kHz").tag(48000.0)
                }.pickerStyle(.segmented)
                Picker("Ch", selection: $e.audioChannelMode) {
                    Text("Mono").tag(0); Text("Stereo").tag(1); Text("Dual").tag(2)
                }.pickerStyle(.segmented)
            }
            slider("Gain \(String(format: "%.1fx", e.audioGain))", $e.audioGain, 0...4)
            HStack {
                Toggle("80Hz HPF", isOn: $e.audioHPF)
                infoToggle("Voice Iso.", $e.audioVoiceIso,
                           "Reduces room fan/background hum for calls.",
                           "Slightly colors natural voice; turn off for studio/external mics.")
            }.font(.caption)
            Text(String(format: "Peak L: %.0f dB   R: %.0f dB  (%@)", e.vuPeakL, e.vuPeakR, e.audio.activeInputName))
                .font(.caption2.monospaced()).foregroundStyle(.secondary)
            Text("\(e.audio.statusMessage)  •  \(e.audio.packetsCaptured) pkts")
                .font(.caption2).foregroundStyle(e.audio.isRunning ? .green : .orange).lineLimit(2)
        }
    }

    private var guidesTab: some View {
        VStack(alignment: .leading, spacing: 8) {
            HStack {
                Toggle("Thirds grid", isOn: $e.showGrid)
                Toggle("Crosshair", isOn: $e.showCrosshair)
                Toggle("Safe area", isOn: $e.showSafeArea)
            }.font(.caption)
            Toggle("Timecode overlay", isOn: $e.showTimecode).font(.caption)
            Picker("Frame guide", selection: $e.guideAspect) {
                Text("Off").tag(0); Text("16:9").tag(1); Text("9:16").tag(2); Text("2.39:1").tag(3); Text("4:3").tag(4); Text("1:1").tag(5)
            }.pickerStyle(.segmented)
            Divider()
            Toggle("Auto blank iPhone screen after 1 min", isOn: $e.autoDim).font(.caption)
            Button("Reset all defaults (Back 4K30 Cinematic)") { e.resetDefaults() }.font(.caption)
        }
    }

    // MARK: Frame Guides Overlay

    private func guidesOverlay(size: CGSize) -> some View {
        ZStack {
            if e.showGrid {
                Path { p in
                    for i in 1...2 {
                        let x = size.width * CGFloat(i) / 3
                        let y = size.height * CGFloat(i) / 3
                        p.move(to: CGPoint(x: x, y: 0)); p.addLine(to: CGPoint(x: x, y: size.height))
                        p.move(to: CGPoint(x: 0, y: y)); p.addLine(to: CGPoint(x: size.width, y: y))
                    }
                }.stroke(Color.white.opacity(0.45), lineWidth: 1)
            }
            if e.showSafeArea {
                Rectangle().stroke(Color.white.opacity(0.35), style: StrokeStyle(lineWidth: 1, dash: [4, 4]))
                    .padding(size.width * 0.05)
            }
            if e.showCrosshair {
                Path { p in
                    let cx = size.width / 2, cy = size.height / 2
                    p.move(to: CGPoint(x: cx - 14, y: cy)); p.addLine(to: CGPoint(x: cx + 14, y: cy))
                    p.move(to: CGPoint(x: cx, y: cy - 14)); p.addLine(to: CGPoint(x: cx, y: cy + 14))
                }.stroke(Color.white.opacity(0.7), lineWidth: 1.5)
            }
            if e.guideAspect > 0 {
                let ratios: [CGFloat] = [0, 16/9, 9/16, 2.39, 4/3, 1]
                let r = ratios[min(e.guideAspect, ratios.count - 1)]
                let w = min(size.width, size.height * r)
                let h = w / r
                Rectangle().stroke(Color.yellow.opacity(0.7), lineWidth: 1.5).frame(width: w, height: h)
            }
        }
    }

    private func infoToggle(_ title: String, _ binding: Binding<Bool>, _ pros: String, _ cons: String) -> some View {
        HStack {
            Toggle(title, isOn: binding).font(.caption)
            infoBtn(title, pros, cons)
        }
    }

    private func infoBtn(_ title: String, _ pros: String, _ cons: String) -> some View {
        Button(action: { infoPopup = InfoPopup(title: title, pros: pros, cons: cons) }) {
            Image(systemName: "info.circle").foregroundStyle(.white.opacity(0.75)).font(.caption)
        }
    }

    private func slider(_ title: String, _ value: Binding<Double>, _ range: ClosedRange<Double>) -> some View {
        VStack(alignment: .leading, spacing: 0) {
            Text(title).font(.caption2)
            Slider(value: value, in: range)
        }
    }
}
