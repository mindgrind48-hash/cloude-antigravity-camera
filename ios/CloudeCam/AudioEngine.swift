import AVFoundation
import Foundation

struct AudioInputOption: Identifiable, Hashable {
    let uid: String
    let name: String
    let portType: String
    var id: String { uid }
}

/// Reliable Blackmagic-grade microphone selector & audio capture engine.
/// Fixes from Round 5 root-cause audit:
/// 1. Pairs with `AVCaptureSession.automaticallyConfiguresApplicationAudioSession = false` so
///    the camera NEVER hijacks or resets AVAudioSession underneath AVAudioEngine!
/// 2. Removes output-only `.allowBluetoothA2DP` from capture category options (uses `.allowBluetoothHFP`).
/// 3. Uses `.videoRecording` mode (compatible across built-in, USB-C, Lightning & BT mics; switches
///    to `.voiceChat` only when Voice Isolation is enabled).
/// 4. Observes `AVAudioEngineConfigurationChange` and auto-rebuilds the tap on route switches.
/// 5. Exposes explicit `statusMessage`, `isRunning`, and `packetsCaptured` telemetry.
final class AudioEngine {
    var onAudio: ((Data, UInt32, UInt16, UInt64) -> Void)?
    var onDevicesChanged: (() -> Void)?

    private let engine = AVAudioEngine()
    private let audioQueue = DispatchQueue(label: "cloudecam.audio.cfg")
    private let lock = NSLock()
    private var started = false
    private var tapInstalled = false
    private var observersInstalled = false
    private var reconfiguring = false
    private var hpStateL: Float = 0, hpPrevL: Float = 0
    private var hpStateR: Float = 0, hpPrevR: Float = 0
    private var startTime: UInt64 = 0

    // Settings
    var enabled = true
    var muted = false
    var gain: Float = 1.0
    var highPass = false
    var voiceIsolation = false
    var targetSampleRate: Double = 48000
    var channelMode = 0 // 0 Mono, 1 Stereo, 2 Dual Mono
    var selectedInputUID = ""
    var selectedDataSource = ""
    var selectedPolarPattern = ""

    // Telemetry
    private var _peakL: Float = -60, _peakR: Float = -60
    private var _rmsL: Float = -60, _rmsR: Float = -60
    private var _packetsCaptured: UInt64 = 0
    private var _statusMessage = "Initializing mic..."

    var peakL: Float { lock.lock(); defer { lock.unlock() }; return _peakL }
    var peakR: Float { lock.lock(); defer { lock.unlock() }; return _peakR }
    var rmsL: Float { lock.lock(); defer { lock.unlock() }; return _rmsL }
    var rmsR: Float { lock.lock(); defer { lock.unlock() }; return _rmsR }
    var packetsCaptured: UInt64 { lock.lock(); defer { lock.unlock() }; return _packetsCaptured }
    var isRunning: Bool { lock.lock(); defer { lock.unlock() }; return started }
    var statusMessage: String { lock.lock(); defer { lock.unlock() }; return _statusMessage }

    private func setStatus(_ msg: String) {
        lock.lock(); _statusMessage = msg; lock.unlock()
    }

    var activeRate: UInt32 {
        let r = AVAudioSession.sharedInstance().sampleRate
        return r > 0 ? UInt32(r.rounded()) : UInt32(targetSampleRate)
    }
    var activeChannels: UInt16 { channelMode == 0 ? 1 : 2 }

    var availableInputs: [AudioInputOption] {
        (AVAudioSession.sharedInstance().availableInputs ?? []).map {
            AudioInputOption(uid: $0.uid, name: $0.portName, portType: $0.portType.rawValue)
        }
    }

    var availableDataSources: [String] {
        guard let port = currentInputPort else { return [] }
        return (port.dataSources ?? []).map(\.dataSourceName)
    }

    var availablePolarPatterns: [String] {
        guard let ds = currentDataSource else { return [] }
        return (ds.supportedPolarPatterns ?? []).map(Self.polarLabel)
    }

    var activeInputName: String {
        AVAudioSession.sharedInstance().currentRoute.inputs.first?.portName ?? "Default Mic"
    }

    var isGainSettable: Bool { AVAudioSession.sharedInstance().isInputGainSettable }

    private var currentInputPort: AVAudioSessionPortDescription? {
        let s = AVAudioSession.sharedInstance()
        if !selectedInputUID.isEmpty,
           let match = (s.availableInputs ?? []).first(where: { $0.uid == selectedInputUID }) {
            return match
        }
        return s.preferredInput ?? s.currentRoute.inputs.first ?? s.availableInputs?.first
    }

    private var currentDataSource: AVAudioSessionDataSourceDescription? {
        guard let port = currentInputPort, let sources = port.dataSources, !sources.isEmpty else { return nil }
        if !selectedDataSource.isEmpty,
           let match = sources.first(where: { $0.dataSourceName == selectedDataSource }) {
            return match
        }
        return port.selectedDataSource ?? sources.first
    }

    static func polarLabel(_ p: AVAudioSession.PolarPattern) -> String {
        switch p {
        case .omnidirectional: return "Omni"
        case .cardioid: return "Cardioid"
        case .subcardioid: return "Subcardioid"
        case .stereo: return "Stereo"
        default: return p.rawValue
        }
    }

    static func polarFromLabel(_ s: String) -> AVAudioSession.PolarPattern? {
        switch s {
        case "Omni": return .omnidirectional
        case "Cardioid": return .cardioid
        case "Subcardioid": return .subcardioid
        case "Stereo": return .stereo
        default: return nil
        }
    }

    func requestAccess(_ done: @escaping (Bool) -> Void) {
        AVAudioApplication.requestRecordPermission { ok in
            DispatchQueue.main.async { done(ok) }
        }
    }

    func start() {
        audioQueue.async {
            if !self.observersInstalled {
                self.observersInstalled = true
                NotificationCenter.default.addObserver(
                    self, selector: #selector(self.routeChanged),
                    name: AVAudioSession.routeChangeNotification, object: nil
                )
                NotificationCenter.default.addObserver(
                    self, selector: #selector(self.engineConfigChanged),
                    name: .AVAudioEngineConfigurationChange, object: self.engine
                )
                NotificationCenter.default.addObserver(
                    self, selector: #selector(self.sessionInterrupted),
                    name: AVAudioSession.interruptionNotification, object: nil
                )
            }
            self.configureAndStartLocked()
            DispatchQueue.main.async { [weak self] in self?.onDevicesChanged?() }
        }
    }

    func stop() {
        audioQueue.async {
            if self.observersInstalled {
                NotificationCenter.default.removeObserver(self)
                self.observersInstalled = false
            }
            if self.tapInstalled {
                self.engine.inputNode.removeTap(onBus: 0)
                self.tapInstalled = false
            }
            self.engine.stop()
            self.lock.lock(); self.started = false; self.lock.unlock()
            self.setStatus("Stopped")
        }
    }

    func applySettings() {
        audioQueue.async {
            self.configureAndStartLocked()
            DispatchQueue.main.async { [weak self] in self?.onDevicesChanged?() }
        }
    }

    @objc private func routeChanged() {
        audioQueue.async { [weak self] in
            guard let self, self.enabled, !self.reconfiguring else { return }
            self.configureAndStartLocked()
            DispatchQueue.main.async { [weak self] in self?.onDevicesChanged?() }
        }
    }

    @objc private func engineConfigChanged() {
        audioQueue.async { [weak self] in
            guard let self, self.enabled, !self.reconfiguring else { return }
            self.configureAndStartLocked()
            DispatchQueue.main.async { [weak self] in self?.onDevicesChanged?() }
        }
    }

    @objc private func sessionInterrupted(_ note: Notification) {
        guard let typeVal = note.userInfo?[AVAudioSessionInterruptionTypeKey] as? UInt,
              let type = AVAudioSession.InterruptionType(rawValue: typeVal),
              type == .ended else { return }
        audioQueue.async { [weak self] in
            guard let self, self.enabled else { return }
            self.configureAndStartLocked()
        }
    }

    private func configureAndStartLocked() {
        reconfiguring = true
        defer { reconfiguring = false }

        guard enabled else {
            if tapInstalled {
                engine.inputNode.removeTap(onBus: 0)
                tapInstalled = false
            }
            engine.stop()
            lock.lock(); started = false; lock.unlock()
            setStatus("Audio disabled")
            return
        }

        let s = AVAudioSession.sharedInstance()
        do {
            // Use .playAndRecord + .videoRecording (works reliably across built-in, USB-C & BT HFP mics).
            // Never mix output-only .allowBluetoothA2DP into live mic capture!
            let mode: AVAudioSession.Mode = voiceIsolation ? .voiceChat : .videoRecording
            try s.setCategory(.playAndRecord, mode: mode, options: [.allowBluetoothHFP, .defaultToSpeaker, .mixWithOthers])
            try? s.setPreferredSampleRate(targetSampleRate)
            try? s.setPreferredIOBufferDuration(0.01)
            try s.setActive(true, options: [])

            if !selectedInputUID.isEmpty,
               let match = (s.availableInputs ?? []).first(where: { $0.uid == selectedInputUID }) {
                try? s.setPreferredInput(match)
            } else if selectedInputUID.isEmpty {
                try? s.setPreferredInput(nil)
            }

            if let port = currentInputPort, let sources = port.dataSources, !sources.isEmpty {
                let ds = (!selectedDataSource.isEmpty
                    ? sources.first(where: { $0.dataSourceName == selectedDataSource })
                    : port.selectedDataSource) ?? sources.first
                if let ds {
                    try? port.setPreferredDataSource(ds)
                    if let p = Self.polarFromLabel(selectedPolarPattern),
                       ds.supportedPolarPatterns?.contains(p) == true {
                        try? ds.setPreferredPolarPattern(p)
                    }
                }
            }

            let wantCh = (channelMode == 0) ? 1 : min(2, max(1, s.maximumInputNumberOfChannels))
            if s.maximumInputNumberOfChannels >= wantCh {
                try? s.setPreferredInputNumberOfChannels(wantCh)
            }
            if s.isInputGainSettable {
                try? s.setInputGain(min(1.0, max(0.0, gain / 2.0)))
            }
        } catch {
            // Safe fallback on restricted audio routes
            do {
                try s.setCategory(.record, mode: .default, options: [])
                try s.setActive(true, options: [])
            } catch {
                lock.lock(); started = false; lock.unlock()
                setStatus("Mic session error: \(error.localizedDescription)")
                return
            }
        }

        if tapInstalled {
            engine.inputNode.removeTap(onBus: 0)
            tapInstalled = false
        }
        engine.stop()
        engine.reset()

        let input = engine.inputNode
        let hwFmt = input.outputFormat(forBus: 0)
        guard hwFmt.sampleRate > 0, hwFmt.channelCount > 0 else {
            lock.lock(); started = false; lock.unlock()
            setStatus("No active mic input format (grant mic permission?)")
            return
        }

        startTime = DispatchTime.now().uptimeNanoseconds
        let frames: AVAudioFrameCount = 512
        var tapErr: NSError?
        let okTap = CloudeTryObjC({
            input.installTap(onBus: 0, bufferSize: frames, format: nil) { [weak self] buffer, _ in
                self?.process(buffer)
            }
        }, &tapErr)
        guard okTap else {
            lock.lock(); started = false; lock.unlock()
            setStatus("Mic tap error: \(tapErr?.localizedDescription ?? "failed")")
            return
        }
        tapInstalled = true

        do {
            engine.prepare()
            try engine.start()
            lock.lock(); started = true; lock.unlock()
            setStatus("Live: \(activeInputName) (\(Int(hwFmt.sampleRate)) Hz, \(hwFmt.channelCount)ch)")
        } catch {
            input.removeTap(onBus: 0)
            tapInstalled = false
            lock.lock(); started = false; lock.unlock()
            setStatus("Mic engine start failed: \(error.localizedDescription)")
        }
    }

    private func process(_ buf: AVAudioPCMBuffer) {
        guard let chData = buf.floatChannelData else { return }
        let n = Int(buf.frameLength)
        guard n > 0 else { return }
        let srcCh = Int(buf.format.channelCount)
        let sr = Float(buf.format.sampleRate)
        let outCh = Int(activeChannels)
        let g: Float = muted ? 0 : gain
        let hpf = highPass

        let rc: Float = 1.0 / (2.0 * .pi * 80.0)
        let dt: Float = 1.0 / max(1.0, sr)
        let alpha: Float = rc / (rc + dt)

        var maxL: Float = 0, maxR: Float = 0
        var sumL: Float = 0, sumR: Float = 0
        var pcm = Data(capacity: n * outCh * 2)

        for i in 0..<n {
            var sL = chData[0][i] * g
            var sR = (srcCh > 1 ? chData[1][i] : chData[0][i]) * g
            if hpf {
                let yL = alpha * (hpStateL + sL - hpPrevL)
                hpPrevL = sL; hpStateL = yL; sL = yL
                let yR = alpha * (hpStateR + sR - hpPrevR)
                hpPrevR = sR; hpStateR = yR; sR = yR
            }
            if channelMode == 0 {
                let m = (srcCh > 1) ? 0.5 * (sL + sR) : sL
                sL = m; sR = m
            } else if channelMode == 2 {
                sR = sL
            }
            sL = tanh(sL)
            sR = tanh(sR)

            maxL = max(maxL, abs(sL)); maxR = max(maxR, abs(sR))
            sumL += sL * sL; sumR += sR * sR

            var iL = Int16(max(-32767.0, min(32767.0, sL * 32767.0))).littleEndian
            withUnsafeBytes(of: &iL) { pcm.append(contentsOf: $0) }
            if outCh == 2 {
                var iR = Int16(max(-32767.0, min(32767.0, sR * 32767.0))).littleEndian
                withUnsafeBytes(of: &iR) { pcm.append(contentsOf: $0) }
            }
        }

        func toDb(_ v: Float) -> Float { v <= 0.0001 ? -60 : max(-60, 20.0 * log10(v)) }
        let pL = toDb(maxL), pR = toDb(maxR)
        let rL = toDb(sqrt(sumL / Float(n))), rR = toDb(sqrt(sumR / Float(n)))
        lock.lock()
        _peakL = max(pL, _peakL - 2.0)
        _peakR = max(pR, _peakR - 2.0)
        _rmsL = rL; _rmsR = rR
        _packetsCaptured &+= 1
        lock.unlock()

        let ptsUs = (DispatchTime.now().uptimeNanoseconds - startTime) / 1000
        onAudio?(pcm, UInt32(buf.format.sampleRate.rounded()), UInt16(outCh), ptsUs)
    }
}
