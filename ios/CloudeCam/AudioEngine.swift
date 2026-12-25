import AVFoundation
import Foundation

struct AudioInputOption: Identifiable, Hashable {
    let uid: String
    let name: String
    let portType: String
    var id: String { uid }
}

/// Blackmagic-grade microphone selector & audio capture engine.
/// Supports built-in mics (Bottom/Front/Back), USB-C/Lightning external mics, Bluetooth/AirPods,
/// polar patterns, sample rate (44.1 / 48 kHz), Mono/Stereo/Dual-Mono, gain, 80Hz HPF,
/// voice isolation / raw measurement mode, live VU/PPM metering, and PCM streaming to PC.
final class AudioEngine {
    var onAudio: ((Data, UInt32, UInt16, UInt64) -> Void)?
    var onSampleBuffer: ((CMSampleBuffer) -> Void)?
    var onDevicesChanged: (() -> Void)?

    private let engine = AVAudioEngine()
    private let audioQueue = DispatchQueue(label: "cloudecam.audio.cfg")
    private let lock = NSLock()
    private var started = false
    private var tapInstalled = false
    private var observerInstalled = false
    private var hpStateL: Float = 0, hpPrevL: Float = 0
    private var hpStateR: Float = 0, hpPrevR: Float = 0
    private var startTime: UInt64 = 0

    // Settings
    var enabled = true
    var muted = false
    var gain: Float = 1.0            // 0.0 ... 4.0 linear (up to +12 dB)
    var highPass = false             // 80 Hz rumble filter
    var voiceIsolation = false       // false = raw measurement mode
    var targetSampleRate: Double = 48000
    var channelMode = 0              // 0 Mono, 1 Stereo, 2 Dual Mono
    var selectedInputUID = ""
    var selectedDataSource = ""
    var selectedPolarPattern = ""

    // Live meters (dBFS: -60 ... 0)
    private var _peakL: Float = -60
    private var _peakR: Float = -60
    private var _rmsL: Float = -60
    private var _rmsR: Float = -60

    var peakL: Float { lock.lock(); defer { lock.unlock() }; return _peakL }
    var peakR: Float { lock.lock(); defer { lock.unlock() }; return _peakR }
    var rmsL: Float { lock.lock(); defer { lock.unlock() }; return _rmsL }
    var rmsR: Float { lock.lock(); defer { lock.unlock() }; return _rmsR }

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
            if !self.observerInstalled {
                self.observerInstalled = true
                NotificationCenter.default.addObserver(
                    self, selector: #selector(self.routeChanged),
                    name: AVAudioSession.routeChangeNotification, object: nil
                )
            }
            self.configureAndStartLocked()
        }
    }

    func stop() {
        audioQueue.async {
            if self.observerInstalled {
                NotificationCenter.default.removeObserver(self, name: AVAudioSession.routeChangeNotification, object: nil)
                self.observerInstalled = false
            }
            if self.tapInstalled {
                self.engine.inputNode.removeTap(onBus: 0)
                self.tapInstalled = false
            }
            self.engine.stop()
            self.started = false
        }
    }

    func applySettings() {
        audioQueue.async {
            self.configureAndStartLocked()
        }
    }

    @objc private func routeChanged() {
        audioQueue.async { [weak self] in
            guard let self, self.enabled else { return }
            self.configureAndStartLocked()
            DispatchQueue.main.async { [weak self] in self?.onDevicesChanged?() }
        }
    }

    private func configureAndStartLocked() {
        let s = AVAudioSession.sharedInstance()
        do {
            let mode: AVAudioSession.Mode = voiceIsolation ? .voiceChat : .measurement
            try s.setCategory(
                .playAndRecord,
                mode: mode,
                options: [.allowBluetoothHFP, .allowBluetoothA2DP, .defaultToSpeaker, .mixWithOthers]
            )
            try s.setPreferredSampleRate(targetSampleRate)
            try s.setPreferredIOBufferDuration(0.01) // ~10ms low-latency buffer

            if !selectedInputUID.isEmpty,
               let match = (s.availableInputs ?? []).first(where: { $0.uid == selectedInputUID }) {
                try? s.setPreferredInput(match)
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
            try s.setActive(true, options: [])
        } catch {
            // Fallback cleanly on devices refusing measurement mode with BT mic
            try? s.setCategory(.playAndRecord, mode: .videoRecording, options: [.allowBluetoothHFP, .defaultToSpeaker, .mixWithOthers])
            try? s.setActive(true, options: [])
        }

        if tapInstalled {
            engine.inputNode.removeTap(onBus: 0)
            tapInstalled = false
        }
        engine.stop()
        engine.reset()

        guard enabled else { started = false; return }

        let input = engine.inputNode
        let hwFmt = input.outputFormat(forBus: 0)
        guard hwFmt.sampleRate > 0, hwFmt.channelCount > 0 else { return }

        startTime = DispatchTime.now().uptimeNanoseconds
        let frames: AVAudioFrameCount = 512 // ~10.6 ms at 48 kHz
        // Passing format: nil lets AVAudioEngine match the live hardware bus format safely,
        // preventing NSException crashes during USB/Bluetooth mic route changes!
        input.installTap(onBus: 0, bufferSize: frames, format: nil) { [weak self] buffer, _ in
            self?.process(buffer)
        }
        tapInstalled = true
        do {
            try engine.start()
            started = true
        } catch {
            input.removeTap(onBus: 0)
            tapInstalled = false
            started = false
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

        // Simple 1-pole 80 Hz high-pass filter coefficient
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
                // Dual mono copies primary mic cleanly to both L and R
                sR = sL
            }
            // Soft limiter (prevents harsh digital clipping)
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
        lock.unlock()

        let ptsUs = (DispatchTime.now().uptimeNanoseconds - startTime) / 1000
        onAudio?(pcm, UInt32(buf.format.sampleRate.rounded()), UInt16(outCh), ptsUs)
    }
}
