// SPDX-License-Identifier: Apache-2.0 OR MIT
import Foundation

public struct CameraStatus: Codable, Equatable, Sendable {
    public var recording: Bool
    public var codec: String
    public var caq: String?
    public var currentClip: String
    public var width: Int
    public var height: Int
    public var sampleBits: Int
    public var fps: Int
    public var recordedFrames: Int
    public var overruns: Int
    public var exposureUs: Int
    public var analogueGain: Double
    public var colourTemperatureK: Int
    public var focusScore: Double
    public var focusZones: [Double]?
    public var focusBalance: Double?
    public var focusZoom: Bool
    public var peaking: Bool
    public var falseColor: Bool?
    public var viewMode: String?
    public var look: String?
    public var lens: String?
    public var fstop: String?
    public var psfIntent: Bool?
    public var sensorModel: String?
    public var zebras: Bool
    public var awbLocked: Bool
    public var ettr: Bool
    public var rawHighlightPct: Double?
    public var ettrHint: String?
    public var cinepiRedis: Bool?
    public var calibratedProfile: String
    public var diskFreeBytes: UInt64
    public var estMinutesRemaining: Double
    public var histR: [Int]?
    public var histG: [Int]?
    public var histB: [Int]?
    public var wfMin: [Int]?
    public var wfAvg: [Int]?
    public var wfMax: [Int]?

    enum CodingKeys: String, CodingKey {
        case recording, codec, caq, width, height, fps, overruns, peaking, zebras, ettr
        case currentClip = "current_clip"
        case sampleBits = "sample_bits"
        case recordedFrames = "recorded_frames"
        case exposureUs = "exposure_us"
        case analogueGain = "analogue_gain"
        case colourTemperatureK = "colour_temperature_k"
        case focusScore = "focus_score"
        case focusZones = "focus_zones"
        case focusBalance = "focus_balance"
        case focusZoom = "focus_zoom"
        case falseColor = "false_color"
        case viewMode = "view_mode"
        case look, lens, fstop
        case psfIntent = "psf_intent"
        case sensorModel = "sensor_model"
        case awbLocked = "awb_locked"
        case rawHighlightPct = "raw_highlight_pct"
        case ettrHint = "ettr_hint"
        case cinepiRedis = "cinepi_redis"
        case calibratedProfile = "calibrated_profile"
        case diskFreeBytes = "disk_free_bytes"
        case estMinutesRemaining = "est_minutes_remaining"
        case histR = "hist_r"
        case histG = "hist_g"
        case histB = "hist_b"
        case wfMin = "wf_min"
        case wfAvg = "wf_avg"
        case wfMax = "wf_max"
    }

    public var isoEstimate: Int {
        max(50, Int((analogueGain * 100.0).rounded()))
    }

    public var shutterFractionLabel: String {
        guard exposureUs > 0 else { return "Auto" }
        let denom = max(1, Int((1_000_000.0 / Double(exposureUs)).rounded()))
        return "1/\(denom)s"
    }

    public var diskFreeGB: Double {
        Double(diskFreeBytes) / 1_073_741_824.0
    }
}

public struct RecordedTake: Codable, Identifiable, Equatable, Sendable {
    public var id: String { name }
    public let name: String
    public let bytes: UInt64

    public var sizeMB: Double {
        Double(bytes) / 1_048_576.0
    }
}

public enum CinemaMath {
    /// Convert a cinema shutter angle in degrees (e.g. 180.0, 172.8, 144.0) at a given FPS to microseconds.
    public static func shutterMicroseconds(angleDegrees: Double, fps: Int) -> Int {
        guard angleDegrees > 0, fps > 0 else { return 0 }
        return Int(((angleDegrees / 360.0) * (1_000_000.0 / Double(fps))).rounded())
    }

    /// Normalize a user-typed camera endpoint ("192.168.16.67", "gpr-pi.local:8080", or full URL) to base URL.
    public static func normalizedBaseURL(from input: String) -> URL? {
        let trimmed = input.trimmingCharacters(in: .whitespacesAndNewlines)
        guard !trimmed.isEmpty else { return nil }
        let withScheme = trimmed.contains("://") ? trimmed : "http://\(trimmed)"
        guard var comps = URLComponents(string: withScheme) else { return nil }
        if comps.port == nil { comps.port = 8080 }
        comps.path = ""
        return comps.url
    }
}

/// Incremental multipart/x-mixed-replace MJPEG parser extracting complete JPEG frames (SOI 0xFFD8 .. EOI 0xFFD9).
public final class MjpegFrameAccumulator {
    private var buffer = Data()
    private static let soi = Data([0xFF, 0xD8])
    private static let eoi = Data([0xFF, 0xD9])

    public init() {}

    public func reset() {
        buffer.removeAll(keepingCapacity: true)
    }

    public func append(_ chunk: Data) -> [Data] {
        buffer.append(chunk)
        var frames: [Data] = []
        while true {
            guard let startRange = buffer.range(of: Self.soi) else {
                if buffer.count > 64 { buffer.removeAll(keepingCapacity: true) }
                break
            }
            if startRange.lowerBound > buffer.startIndex {
                buffer.removeSubrange(buffer.startIndex..<startRange.lowerBound)
            }
            guard let endRange = buffer.range(of: Self.eoi, in: buffer.index(buffer.startIndex, offsetBy: 2)..<buffer.endIndex) else {
                if buffer.count > 2_000_000 { buffer.removeAll(keepingCapacity: true) }
                break
            }
            let frame = Data(buffer[buffer.startIndex..<endRange.upperBound])
            frames.append(frame)
            buffer.removeSubrange(buffer.startIndex..<endRange.upperBound)
        }
        return frames
    }
}
