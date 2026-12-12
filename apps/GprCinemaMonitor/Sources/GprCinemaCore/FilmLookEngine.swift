// SPDX-License-Identifier: Apache-2.0 OR MIT
import CoreGraphics
import CoreImage
import Foundation

/// A 3D RGB lookup table (built-in Fuji/Cinema Film Pack or user-imported `.cube` LUT)
/// applied on the Apple GPU via CoreImage `CIColorCubeWithColorSpace`.
public struct FilmLook: Identifiable, Equatable, Sendable {
    public let id: String
    public let badge: String
    public let name: String
    public let subtitle: String
    public let accentHex: UInt32
    public let dimension: Int
    /// Tightly packed RGBA float32 cube data (`dimension^3 * 4` floats), nil for neutral passthrough.
    public let cubeData: Data?

    public static func == (lhs: FilmLook, rhs: FilmLook) -> Bool {
        lhs.id == rhs.id && lhs.dimension == rhs.dimension && lhs.name == rhs.name
    }
}

public enum CubeLutError: Error, LocalizedError {
    case invalidHeader
    case invalidSize(Int)
    case dataCountMismatch(expected: Int, actual: Int)

    public var errorDescription: String? {
        switch self {
        case .invalidHeader: return "Missing LUT_3D_SIZE in .cube file"
        case .invalidSize(let n): return "Unsupported 3D LUT size \(n) (expected 2..65)"
        case .dataCountMismatch(let e, let a): return "Expected \(e) RGB entries in .cube file, found \(a)"
        }
    }
}

public enum CubeLutParser {
    /// Parse a standard Adobe / DaVinci Resolve `.cube` 3D LUT into CoreImage RGBA float32 cube data.
    public static func parse(_ text: String, name: String = "Custom LUT") throws -> FilmLook {
        var size = 0
        var title = name
        var triples: [(Float, Float, Float)] = []
        triples.reserveCapacity(33 * 33 * 33)

        for rawLine in text.split(whereSeparator: \.isNewline) {
            let line = rawLine.trimmingCharacters(in: .whitespacesAndNewlines)
            if line.isEmpty || line.hasPrefix("#") { continue }
            if line.hasPrefix("TITLE") {
                let parts = line.split(separator: "\"", maxSplits: 2)
                if parts.count >= 2 && !parts[1].isEmpty {
                    title = String(parts[1])
                }
                continue
            }
            if line.hasPrefix("LUT_3D_SIZE") {
                let comps = line.split(whereSeparator: \.isWhitespace)
                if comps.count >= 2, let n = Int(comps[1]) {
                    size = n
                }
                continue
            }
            if line.hasPrefix("DOMAIN_MIN") || line.hasPrefix("DOMAIN_MAX") || line.hasPrefix("LUT_1D_SIZE") {
                continue
            }
            let comps = line.split(whereSeparator: \.isWhitespace)
            if comps.count >= 3,
               let r = Float(comps[0]),
               let g = Float(comps[1]),
               let b = Float(comps[2]) {
                triples.append((r, g, b))
            }
        }

        guard size > 0 else { throw CubeLutError.invalidHeader }
        guard size >= 2 && size <= 65 else { throw CubeLutError.invalidSize(size) }
        let expected = size * size * size
        guard triples.count == expected else {
            throw CubeLutError.dataCountMismatch(expected: expected, actual: triples.count)
        }

        // Standard .cube order: R varies fastest, then G, then B — identical to CIColorCube!
        var rgba = [Float](repeating: 1.0, count: expected * 4)
        for i in 0..<expected {
            rgba[i * 4 + 0] = min(max(triples[i].0, 0.0), 1.0)
            rgba[i * 4 + 1] = min(max(triples[i].1, 0.0), 1.0)
            rgba[i * 4 + 2] = min(max(triples[i].2, 0.0), 1.0)
            rgba[i * 4 + 3] = 1.0
        }
        let data = rgba.withUnsafeBufferPointer { Data(buffer: $0) }
        return FilmLook(
            id: "custom-\(UUID().uuidString.prefix(8))",
            badge: "CUBE",
            name: title,
            subtitle: "\(size)³ Custom 3D LUT",
            accentHex: 0x38BDF8,
            dimension: size,
            cubeData: data
        )
    }
}

/// GPU-accelerated Film-Pack & 3D LUT preview engine (CoreImage / Metal).
public final class FilmLookEngine: @unchecked Sendable {
    public static let builtInPacks: [FilmLook] = [
        FilmLook(
            id: "filmic",
            badge: "STD",
            name: "Filmic",
            subtitle: "Neutral Cinema",
            accentHex: 0x94A3B8,
            dimension: 0,
            cubeData: nil
        ),
        makePack(id: "2383", badge: "2383", name: "2383 Print", subtitle: "Warm Cinema S-Curve", accentHex: 0xF59E0B) { r, g, b in
            let s: (Float) -> Float = { x in
                let c = x * x * (3.0 - 2.0 * x)
                return x * 0.62 + c * 0.38
            }
            var rr = s(r), gg = s(g), bb = s(b)
            let lum = 0.2126 * rr + 0.7152 * gg + 0.0722 * bb
            // Subtle teal shadows + warm golden sunlit highlights
            let sh = max(0.0, 1.0 - lum * 1.8)
            let hi = max(0.0, (lum - 0.45) * 1.6)
            rr = rr - 0.025 * sh + 0.040 * hi
            gg = gg + 0.006 * sh + 0.015 * hi
            bb = bb + 0.032 * sh - 0.030 * hi
            let sat: Float = 1.12
            let l2 = 0.2126 * rr + 0.7152 * gg + 0.0722 * bb
            return (l2 + sat * (rr - l2), l2 + sat * (gg - l2), l2 + sat * (bb - l2))
        },
        makePack(id: "chrome", badge: "CC", name: "Classic Chrome", subtitle: "Documentary Crisp", accentHex: 0x60A5FA) { r, g, b in
            let c: (Float) -> Float = { x in
                let sc = x * x * (3.0 - 2.0 * x)
                return x * 0.55 + sc * 0.45
            }
            var rr = c(r), gg = c(g), bb = c(b)
            let lum = 0.2126 * rr + 0.7152 * gg + 0.0722 * bb
            // Fuji Classic Chrome: muted saturation, deeper cyan skies, subtle warm earth
            let sat: Float = 0.80
            rr = lum + sat * (rr - lum) + 0.010 * lum
            gg = lum + sat * (gg - lum) + 0.004 * (1.0 - lum)
            bb = lum + sat * (bb - lum) - 0.012 * lum + 0.014 * (1.0 - lum)
            return (rr, gg, bb)
        },
        makePack(id: "eterna", badge: "ET", name: "Eterna Soft", subtitle: "Low-Con Cinema", accentHex: 0x34D399) { r, g, b in
            // Lifted blacks, soft highlight roll, creamy skin tones
            let lift: Float = 0.035
            let gain: Float = 0.93
            let rr = lift + r * gain
            let gg = lift + g * gain
            let bb = lift + b * gain + 0.008 * (1.0 - b)
            let lum = 0.2126 * rr + 0.7152 * gg + 0.0722 * bb
            let sat: Float = 0.84
            return (lum + sat * (rr - lum), lum + sat * (gg - lum), lum + sat * (bb - lum))
        },
        makePack(id: "800t", badge: "800T", name: "Night 800T", subtitle: "Tungsten Halation", accentHex: 0xF43F5E) { r, g, b in
            let lum = 0.2126 * r + 0.7152 * g + 0.0722 * b
            let sh = max(0.0, 1.0 - lum * 1.6)
            let hi = max(0.0, (lum - 0.50) * 1.8)
            var rr = r - 0.045 * sh + 0.065 * hi
            var gg = g + 0.005 * sh + 0.018 * hi
            var bb = b + 0.065 * sh - 0.045 * hi
            let s: (Float) -> Float = { x in
                let cx = min(max(x, 0), 1)
                return cx * 0.72 + (cx * cx * (3 - 2 * cx)) * 0.28
            }
            rr = s(rr); gg = s(gg); bb = s(bb)
            return (rr, gg, bb)
        },
        makePack(id: "trix", badge: "BW", name: "Tri-X 400", subtitle: "Panchromatic B&W", accentHex: 0xE2E8F0) { r, g, b in
            // Red-weighted panchromatic response (flattering skin, dramatic dark skies)
            let mono = min(max(0.36 * r + 0.54 * g + 0.10 * b, 0.0), 1.0)
            let sc = mono * mono * (3.0 - 2.0 * mono)
            let out = mono * 0.42 + sc * 0.58
            return (out, out, out)
        },
    ]

    private let ciContext = CIContext(options: [.useSoftwareRenderer: false])
    private let colorSpace = CGColorSpaceCreateDeviceRGB()

    public init() {}

    public func apply(_ look: FilmLook, to image: CGImage) -> CGImage {
        guard let data = look.cubeData, look.dimension >= 2 else { return image }
        let ciIn = CIImage(cgImage: image)
        guard let filter = CIFilter(name: "CIColorCubeWithColorSpace") else { return image }
        filter.setValue(ciIn, forKey: kCIInputImageKey)
        filter.setValue(look.dimension, forKey: "inputCubeDimension")
        filter.setValue(data, forKey: "inputCubeData")
        filter.setValue(colorSpace, forKey: "inputColorSpace")
        guard let ciOut = filter.outputImage,
              let cgOut = ciContext.createCGImage(ciOut, from: ciIn.extent) else {
            return image
        }
        return cgOut
    }

    private static func makePack(
        id: String, badge: String, name: String, subtitle: String, accentHex: UInt32,
        dimension: Int = 17,
        transform: (Float, Float, Float) -> (Float, Float, Float)
    ) -> FilmLook {
        let n = dimension
        let inv = 1.0 / Float(n - 1)
        var rgba = [Float](repeating: 1.0, count: n * n * n * 4)
        var idx = 0
        for bi in 0..<n {
            let b = Float(bi) * inv
            for gi in 0..<n {
                let g = Float(gi) * inv
                for ri in 0..<n {
                    let r = Float(ri) * inv
                    let (or_, og, ob) = transform(r, g, b)
                    rgba[idx + 0] = min(max(or_, 0.0), 1.0)
                    rgba[idx + 1] = min(max(og, 0.0), 1.0)
                    rgba[idx + 2] = min(max(ob, 0.0), 1.0)
                    rgba[idx + 3] = 1.0
                    idx += 4
                }
            }
        }
        let data = rgba.withUnsafeBufferPointer { Data(buffer: $0) }
        return FilmLook(id: id, badge: badge, name: name, subtitle: subtitle,
                        accentHex: accentHex, dimension: n, cubeData: data)
    }
}
