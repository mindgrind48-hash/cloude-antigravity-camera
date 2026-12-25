import Foundation

/// Wire format: see docs/PROTOCOL.md (v2)
enum PacketType: UInt8 {
    case hello = 1
    case video = 2
    case control = 3
    case state = 4
    case audio = 5
}

enum VideoCodec: String, CaseIterable, Identifiable {
    case hevc = "HEVC"
    case h264 = "H.264"
    var id: String { rawValue }
    var wire: String { self == .hevc ? "hevc" : "h264" }
}

enum ColorProfile: String, CaseIterable, Identifiable {
    case srgb = "srgb"
    case hlg = "hlg"
    case dv = "dv"
    case log = "log"
    case log2 = "log2"

    var id: String { rawValue }
    var label: String {
        switch self {
        case .srgb: return "Standard (sRGB)"
        case .hlg: return "HDR (HLG BT.2020)"
        case .dv: return "Dolby Vision 8.4"
        case .log: return "Apple Log"
        case .log2: return "Apple Log 2"
        }
    }
    var is10Bit: Bool { self != .srgb }
}

func makePacket(type: PacketType, flags: UInt8 = 0, payload: Data) -> Data {
    var d = Data(capacity: 8 + payload.count)
    d.append(type.rawValue)
    d.append(flags)
    d.append(contentsOf: [0, 0])
    var len = UInt32(payload.count).littleEndian
    withUnsafeBytes(of: &len) { d.append(contentsOf: $0) }
    d.append(payload)
    return d
}

func makeVideoPacket(annexB: Data, isKey: Bool, ptsUs: UInt64) -> Data {
    var payload = Data(capacity: 8 + annexB.count)
    var pts = ptsUs.littleEndian
    withUnsafeBytes(of: &pts) { payload.append(contentsOf: $0) }
    payload.append(annexB)
    return makePacket(type: .video, flags: isKey ? 1 : 0, payload: payload)
}

func makeAudioPacket(pcm16: Data, sampleRate: UInt32, channels: UInt16, ptsUs: UInt64) -> Data {
    var payload = Data(capacity: 16 + pcm16.count)
    var pts = ptsUs.littleEndian
    var sr = sampleRate.littleEndian
    var ch = channels.littleEndian
    var bits = UInt16(16).littleEndian
    withUnsafeBytes(of: &pts) { payload.append(contentsOf: $0) }
    withUnsafeBytes(of: &sr) { payload.append(contentsOf: $0) }
    withUnsafeBytes(of: &ch) { payload.append(contentsOf: $0) }
    withUnsafeBytes(of: &bits) { payload.append(contentsOf: $0) }
    payload.append(pcm16)
    return makePacket(type: .audio, flags: 0, payload: payload)
}
