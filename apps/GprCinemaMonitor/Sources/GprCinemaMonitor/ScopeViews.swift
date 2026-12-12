// SPDX-License-Identifier: Apache-2.0 OR MIT
import CoreGraphics
import Foundation
import GprCinemaCore
import SwiftUI

enum ScopeMode: String, CaseIterable, Sendable {
    case simpleHist = "2D"
    case fullHist = "HIST"
    case waveform = "WAVE"
    case parade = "PARADE"
    case vectorscope = "VEC"

    var needsPixelRaster: Bool { self != .simpleHist }

    var next: ScopeMode {
        let all = ScopeMode.allCases
        let idx = all.firstIndex(of: self) ?? 0
        return all[(idx + 1) % all.count]
    }
}

struct ExposureClipMetrics: Sendable {
    let shadowCrushPct: Double
    let highlightClipPct: Double
    let avgIRE: Int

    static let zero = ExposureClipMetrics(shadowCrushPct: 0, highlightClipPct: 0, avgIRE: 0)

    static func compute(from status: CameraStatus?) -> ExposureClipMetrics {
        guard let s = status, let hr = s.histR, let hg = s.histG, let hb = s.histB, hr.count == 32 else {
            return .zero
        }
        let total = max(1, hr.reduce(0, +) + hg.reduce(0, +) + hb.reduce(0, +))
        let crush = hr[0] + hg[0] + hb[0]
        let clip = hr[31] + hg[31] + hb[31]
        var weighted = 0.0
        for i in 0..<32 {
            weighted += Double(i) * Double(hr[i] + hg[i] + hb[i])
        }
        let avg = Int((weighted / Double(total) / 31.0 * 100.0).rounded())
        return ExposureClipMetrics(
            shadowCrushPct: Double(crush) * 100.0 / Double(total),
            highlightClipPct: Double(clip) * 100.0 / Double(total),
            avgIRE: avg
        )
    }
}

// MARK: - High-Speed Volumetric Phosphor Scope Rasterizer (Real Live Pixel Density)

enum ScopeRasterizer {
    private static let sampleW = 240
    private static let sampleH = 135
    private static let outW = 240
    private static let outH = 128

    /// Computes a real broadcast-grade, volumetric "3D phosphor" scope raster directly from live frame pixels.
    static func render(frame: CGImage, mode: ScopeMode) -> (CGImage?, ExposureClipMetrics) {
        let sW = sampleW
        let sH = sampleH
        var rgba = [UInt8](repeating: 0, count: sW * sH * 4)
        let colorSpace = CGColorSpaceCreateDeviceRGB()

        guard let sampleCtx = CGContext(
            data: &rgba,
            width: sW,
            height: sH,
            bitsPerComponent: 8,
            bytesPerRow: sW * 4,
            space: colorSpace,
            bitmapInfo: CGImageAlphaInfo.premultipliedLast.rawValue
        ) else {
            return (nil, .zero)
        }
        sampleCtx.interpolationQuality = .low
        sampleCtx.draw(frame, in: CGRect(x: 0, y: 0, width: sW, height: sH))

        let totalPixels = sW * sH
        var sumLuma = 0
        var clipCount = 0
        var crushCount = 0

        for i in stride(from: 0, to: totalPixels * 4, by: 4) {
            let r = Int(rgba[i])
            let g = Int(rgba[i + 1])
            let b = Int(rgba[i + 2])
            let y = (54 * r + 183 * g + 19 * b) >> 8
            sumLuma += y
            if r >= 250 || g >= 250 || b >= 250 { clipCount += 1 }
            if r <= 5 && g <= 5 && b <= 5 { crushCount += 1 }
        }

        let metrics = ExposureClipMetrics(
            shadowCrushPct: Double(crushCount) * 100.0 / Double(totalPixels),
            highlightClipPct: Double(clipCount) * 100.0 / Double(totalPixels),
            avgIRE: Int((Double(sumLuma) / Double(totalPixels) / 255.0 * 100.0).rounded())
        )

        var out = [UInt8](repeating: 0, count: outW * outH * 4)

        switch mode {
        case .simpleHist:
            return (nil, metrics)
        case .parade:
            renderParade(rgba: rgba, sW: sW, sH: sH, out: &out)
        case .waveform:
            renderWaveform(rgba: rgba, sW: sW, sH: sH, out: &out)
        case .fullHist:
            renderHistogram(rgba: rgba, sW: sW, sH: sH, out: &out)
        case .vectorscope:
            renderVectorscope(rgba: rgba, sW: sW, sH: sH, out: &out)
        }

        let img: CGImage? = out.withUnsafeMutableBytes { buf in
            guard let base = buf.baseAddress,
                  let ctx = CGContext(
                    data: base,
                    width: outW,
                    height: outH,
                    bitsPerComponent: 8,
                    bytesPerRow: outW * 4,
                    space: colorSpace,
                    bitmapInfo: CGImageAlphaInfo.premultipliedLast.rawValue
                  ) else { return nil }
            return ctx.makeImage()
        }
        return (img, metrics)
    }

    /// Volumetric 3D-Phosphor RGB Parade (3 spatial left-to-right waveforms with hot-core blooming).
    private static func renderParade(rgba: [UInt8], sW: Int, sH: Int, out: inout [UInt8]) {
        let panelW = 78
        let gap = 3
        let h = outH

        var accR = [Float](repeating: 0, count: panelW * h)
        var accG = [Float](repeating: 0, count: panelW * h)
        var accB = [Float](repeating: 0, count: panelW * h)

        for sy in 0..<sH {
            let rowOff = sy * sW * 4
            for sx in 0..<sW {
                let idx = rowOff + sx * 4
                let cx = (sx * panelW) / sW
                let r = Int(rgba[idx])
                let g = Int(rgba[idx + 1])
                let b = Int(rgba[idx + 2])

                let ry = (h - 1) - ((r * (h - 1)) / 255)
                let gy = (h - 1) - ((g * (h - 1)) / 255)
                let by = (h - 1) - ((b * (h - 1)) / 255)

                accR[ry * panelW + cx] += 1.0
                accG[gy * panelW + cx] += 1.0
                accB[by * panelW + cx] += 1.0
            }
        }

        let panels: [([Float], Int, (Float, Float, Float))] = [
            (accR, 0, (1.0, 0.16, 0.16)),
            (accG, panelW + gap, (0.14, 0.98, 0.38)),
            (accB, (panelW + gap) * 2, (0.18, 0.54, 1.0)),
        ]

        let denom = logf(1.0 + 22.0)

        for (acc, xOffset, baseRGB) in panels {
            for y in 0..<h {
                let yUp = max(0, y - 1)
                let yDn = min(h - 1, y + 1)
                for x in 0..<panelW {
                    let xL = max(0, x - 1)
                    let xR = min(panelW - 1, x + 1)
                    // 3D volumetric phosphor micro-bloom kernel
                    let d = acc[y * panelW + x] * 1.0
                        + (acc[yUp * panelW + x] + acc[yDn * panelW + x]) * 0.28
                        + (acc[y * panelW + xL] + acc[y * panelW + xR]) * 0.16
                    if d <= 0.02 { continue }

                    let norm = min(1.0, logf(1.0 + d * 2.1) / denom)
                    // Two-stage incandescent hot-core ramp for 3D depth relief
                    let core = norm > 0.52 ? powf((norm - 0.52) / 0.48, 1.35) : 0.0
                    let intensity = powf(norm, 0.78)

                    var rf = baseRGB.0 * intensity + (1.0 - baseRGB.0) * core * 0.88
                    var gf = baseRGB.1 * intensity + (1.0 - baseRGB.1) * core * 0.88
                    var bf = baseRGB.2 * intensity + (1.0 - baseRGB.2) * core * 0.88

                    // Crisp highlight clip glint at 99-100 IRE
                    if y <= 1 && norm > 0.25 {
                        rf = min(1.0, rf + 0.45)
                        gf = min(1.0, gf + 0.35)
                        bf = min(1.0, bf + 0.35)
                    }

                    let alpha = min(1.0, intensity * 1.15)
                    let oi = (y * outW + (xOffset + x)) * 4
                    out[oi] = UInt8(min(255, Int(rf * alpha * 255.0)))
                    out[oi + 1] = UInt8(min(255, Int(gf * alpha * 255.0)))
                    out[oi + 2] = UInt8(min(255, Int(bf * alpha * 255.0)))
                    out[oi + 3] = UInt8(min(255, Int(alpha * 255.0)))
                }
            }
        }
    }

    /// Volumetric 3D-Phosphor Luma Waveform (full spatial left-to-right).
    private static func renderWaveform(rgba: [UInt8], sW: Int, sH: Int, out: inout [UInt8]) {
        let w = outW
        let h = outH
        var acc = [Float](repeating: 0, count: w * h)

        for sy in 0..<sH {
            let rowOff = sy * sW * 4
            for sx in 0..<sW {
                let idx = rowOff + sx * 4
                let r = Int(rgba[idx])
                let g = Int(rgba[idx + 1])
                let b = Int(rgba[idx + 2])
                let luma = (54 * r + 183 * g + 19 * b) >> 8
                let wy = (h - 1) - ((luma * (h - 1)) / 255)
                acc[wy * w + sx] += 1.0
            }
        }

        let denom = logf(1.0 + 16.0)
        for y in 0..<h {
            let yUp = max(0, y - 1)
            let yDn = min(h - 1, y + 1)
            let isClipZone = y <= 5
            let isWarnZone = y > 5 && y <= 13
            for x in 0..<w {
                let xL = max(0, x - 1)
                let xR = min(w - 1, x + 1)
                let d = acc[y * w + x]
                    + (acc[yUp * w + x] + acc[yDn * w + x]) * 0.30
                    + (acc[y * w + xL] + acc[y * w + xR]) * 0.18
                if d <= 0.02 { continue }

                let norm = min(1.0, logf(1.0 + d * 2.4) / denom)
                let core = norm > 0.50 ? powf((norm - 0.50) / 0.50, 1.3) : 0.0
                let intensity = powf(norm, 0.76)

                let baseR: Float = isClipZone ? 1.0 : (isWarnZone ? 1.0 : 0.14)
                let baseG: Float = isClipZone ? 0.22 : (isWarnZone ? 0.82 : 0.96)
                let baseB: Float = isClipZone ? 0.18 : (isWarnZone ? 0.16 : 0.52)

                let rf = baseR * intensity + (1.0 - baseR) * core * 0.90
                let gf = baseG * intensity + (1.0 - baseG) * core * 0.90
                let bf = baseB * intensity + (1.0 - baseB) * core * 0.90
                let alpha = min(1.0, intensity * 1.15)

                let oi = (y * w + x) * 4
                out[oi] = UInt8(min(255, Int(rf * alpha * 255.0)))
                out[oi + 1] = UInt8(min(255, Int(gf * alpha * 255.0)))
                out[oi + 2] = UInt8(min(255, Int(bf * alpha * 255.0)))
                out[oi + 3] = UInt8(min(255, Int(alpha * 255.0)))
            }
        }
    }

    /// 240-Bin True Additive RGB + Luma Histogram (DaVinci Resolve / Lightroom style).
    private static func renderHistogram(rgba: [UInt8], sW: Int, sH: Int, out: inout [UInt8]) {
        let bins = outW
        let h = outH
        var hr = [Float](repeating: 0, count: bins)
        var hg = [Float](repeating: 0, count: bins)
        var hb = [Float](repeating: 0, count: bins)
        var hy = [Float](repeating: 0, count: bins)

        for i in stride(from: 0, to: sW * sH * 4, by: 4) {
            let r = Int(rgba[i])
            let g = Int(rgba[i + 1])
            let b = Int(rgba[i + 2])
            let y = (54 * r + 183 * g + 19 * b) >> 8
            hr[(r * (bins - 1)) / 255] += 1
            hg[(g * (bins - 1)) / 255] += 1
            hb[(b * (bins - 1)) / 255] += 1
            hy[(y * (bins - 1)) / 255] += 1
        }

        func smooth(_ arr: [Float]) -> [Float] {
            var res = [Float](repeating: 0, count: arr.count)
            for i in 0..<arr.count {
                let a = arr[max(0, i - 2)]
                let b = arr[max(0, i - 1)]
                let c = arr[i]
                let d = arr[min(arr.count - 1, i + 1)]
                let e = arr[min(arr.count - 1, i + 2)]
                res[i] = (a + 4 * b + 6 * c + 4 * d + e) / 16.0
            }
            return res
        }

        let sr = smooth(hr)
        let sg = smooth(hg)
        let sb = smooth(hb)
        let sy = smooth(hy)

        // Ignore extreme 0/255 clip spikes when auto-scaling peak so midtones fill the scope richly
        var peak: Float = 1.0
        for i in 4..<(bins - 4) {
            peak = max(peak, sr[i], sg[i], sb[i], sy[i])
        }
        peak *= 1.08

        for x in 0..<bins {
            let topR = h - 1 - min(h - 2, Int((sr[x] / peak) * Float(h - 4)))
            let topG = h - 1 - min(h - 2, Int((sg[x] / peak) * Float(h - 4)))
            let topB = h - 1 - min(h - 2, Int((sb[x] / peak) * Float(h - 4)))
            let topY = h - 1 - min(h - 2, Int((sy[x] / peak) * Float(h - 4)))

            for y in 0..<h {
                var rf: Float = 0
                var gf: Float = 0
                var bf: Float = 0

                if y >= topY {
                    rf += 0.22; gf += 0.22; bf += 0.22
                }
                if y >= topR {
                    let ridge: Float = (y <= topR + 1) ? 0.98 : 0.68
                    rf = min(1.0, rf + ridge)
                    gf = min(1.0, gf + (y <= topR + 1 ? 0.22 : 0.04))
                    bf = min(1.0, bf + (y <= topR + 1 ? 0.22 : 0.04))
                }
                if y >= topG {
                    let ridge: Float = (y <= topG + 1) ? 0.98 : 0.68
                    gf = min(1.0, gf + ridge)
                    rf = min(1.0, rf + (y <= topG + 1 ? 0.16 : 0.04))
                    bf = min(1.0, bf + (y <= topG + 1 ? 0.22 : 0.06))
                }
                if y >= topB {
                    let ridge: Float = (y <= topB + 1) ? 1.0 : 0.72
                    bf = min(1.0, bf + ridge)
                    rf = min(1.0, rf + (y <= topB + 1 ? 0.20 : 0.05))
                    gf = min(1.0, gf + (y <= topB + 1 ? 0.42 : 0.16))
                }

                let m = max(rf, max(gf, bf))
                if m <= 0.01 { continue }
                let alpha = min(1.0, m * 1.05)
                let oi = (y * outW + x) * 4
                out[oi] = UInt8(min(255, Int(rf * 255.0)))
                out[oi + 1] = UInt8(min(255, Int(gf * 255.0)))
                out[oi + 2] = UInt8(min(255, Int(bf * 255.0)))
                out[oi + 3] = UInt8(min(255, Int(alpha * 255.0)))
            }
        }
    }

    /// Volumetric Phosphor Chrominance Vectorscope (Cb/Cr nebula with true pixel hue).
    private static func renderVectorscope(rgba: [UInt8], sW: Int, sH: Int, out: inout [UInt8]) {
        let w = outW
        let h = outH
        let cx = Float(w) * 0.5
        let cy = Float(h) * 0.5
        let radius = Float(h) * 0.46

        var accD = [Float](repeating: 0, count: w * h)
        var accR = [Float](repeating: 0, count: w * h)
        var accG = [Float](repeating: 0, count: w * h)
        var accB = [Float](repeating: 0, count: w * h)

        for i in stride(from: 0, to: sW * sH * 4, by: 4) {
            let r = Float(rgba[i]) / 255.0
            let g = Float(rgba[i + 1]) / 255.0
            let b = Float(rgba[i + 2]) / 255.0
            // Rec.709 Cb, Cr in [-0.5, +0.5]
            let cb = -0.1146 * r - 0.3854 * g + 0.5 * b
            let cr = 0.5 * r - 0.4542 * g - 0.0458 * b
            let px = Int((cx + cb * 2.0 * radius).rounded())
            let py = Int((cy - cr * 2.0 * radius).rounded())
            if px >= 1 && px < w - 1 && py >= 1 && py < h - 1 {
                let k = py * w + px
                accD[k] += 1.0
                accR[k] += r
                accG[k] += g
                accB[k] += b
            }
        }

        let denom = logf(1.0 + 28.0)
        for y in 0..<h {
            for x in 0..<w {
                let k = y * w + x
                let d = accD[k]
                if d <= 0.01 { continue }
                let norm = min(1.0, logf(1.0 + d * 2.2) / denom)
                let core = norm > 0.55 ? powf((norm - 0.55) / 0.45, 1.3) : 0.0

                // Boost saturation slightly so vectorscope cloud reads vibrantly
                let avgR = accR[k] / d
                let avgG = accG[k] / d
                let avgB = accB[k] / d
                let maxC = max(0.05, max(avgR, max(avgG, avgB)))
                let rf = min(1.0, (avgR / maxC) * (0.45 + 0.55 * norm) + core * 0.55)
                let gf = min(1.0, (avgG / maxC) * (0.45 + 0.55 * norm) + core * 0.55)
                let bf = min(1.0, (avgB / maxC) * (0.45 + 0.55 * norm) + core * 0.55)
                let alpha = min(1.0, powf(norm, 0.72) * 1.15)

                let oi = k * 4
                out[oi] = UInt8(min(255, Int(rf * alpha * 255.0)))
                out[oi + 1] = UInt8(min(255, Int(gf * alpha * 255.0)))
                out[oi + 2] = UInt8(min(255, Int(bf * alpha * 255.0)))
                out[oi + 3] = UInt8(min(255, Int(alpha * 255.0)))
            }
        }
    }
}

// MARK: - Throttled Background Scope Engine

@MainActor
final class LiveScopeEngine: ObservableObject {
    @Published var scopeImage: CGImage?
    @Published var metrics: ExposureClipMetrics = .zero

    private let queue = DispatchQueue(label: "gpr.cinema.scope.raster", qos: .userInteractive)
    private var lastDispatch: CFAbsoluteTime = 0
    private var inFlight = false

    func ingest(frame: CGImage?, mode: ScopeMode, force: Bool = false) {
        guard mode.needsPixelRaster, let frame else { return }
        let now = CFAbsoluteTimeGetCurrent()
        if !force && (inFlight || (now - lastDispatch) < 0.055) { return }
        lastDispatch = now
        inFlight = true

        queue.async { [weak self] in
            let (img, m) = ScopeRasterizer.render(frame: frame, mode: mode)
            Task { @MainActor [weak self] in
                guard let self else { return }
                self.scopeImage = img
                self.metrics = m
                self.inFlight = false
            }
        }
    }
}

// MARK: - Cinema Scope View (Volumetric Raster + Crisp IRE / Vectorscope Graticule)

struct ScopeCanvasView: View {
    let status: CameraStatus?
    let scopeImage: CGImage?
    let metrics: ExposureClipMetrics
    let mode: ScopeMode
    var showLabels: Bool = false

    private func smoothCurvePath(points: [CGPoint], closeAtBottom bottomY: CGFloat?, leftX: CGFloat, rightX: CGFloat) -> Path {
        var path = Path()
        guard points.count >= 2 else { return path }
        if let by = bottomY {
            path.move(to: CGPoint(x: leftX, y: by))
            path.addLine(to: points[0])
        } else {
            path.move(to: points[0])
        }
        for i in 0..<(points.count - 1) {
            let p0 = points[i]
            let p1 = points[i + 1]
            let mid = CGPoint(x: (p0.x + p1.x) * 0.5, y: (p0.y + p1.y) * 0.5)
            path.addQuadCurve(to: mid, control: p0)
        }
        if let last = points.last {
            path.addLine(to: last)
        }
        if let by = bottomY {
            path.addLine(to: CGPoint(x: rightX, y: by))
            path.closeSubpath()
        }
        return path
    }

    var body: some View {
        ZStack {
            // Deep obsidian glass backing with subtle depth gradient
            LinearGradient(
                colors: [Color(red: 0.03, green: 0.04, blue: 0.06), Color.black],
                startPoint: .top,
                endPoint: .bottom
            )

            // Volumetric 3D-phosphor raster (only active when mode.needsPixelRaster is true)
            if mode.needsPixelRaster, let img = scopeImage {
                Image(decorative: img, scale: 1.0)
                    .resizable()
                    .interpolation(.medium)
                    .padding(.leading, showLabels && mode != .vectorscope ? 22 : 0)
            }

            // Crisp broadcast graticule + lightweight 2D histogram overlay
            Canvas { ctx, size in
                let leftPad: CGFloat = (showLabels && mode != .vectorscope) ? 22 : 0
                let w = max(1, size.width - leftPad)
                let h = max(1, size.height)

                // Lightweight zero-rasterization 2D Luma + RGB Histogram from camera /status
                if mode == .simpleHist, let s = status,
                   let hr = s.histR, let hg = s.histG, let hb = s.histB, hr.count == 32 {
                    let luma = (0..<32).map { i in (hr[i] * 3 + hg[i] * 6 + hb[i]) / 10 }
                    let maxV = CGFloat(max(1, max((hr + hg + hb).max() ?? 1, luma.max() ?? 1)))
                    let usableH = h - 4

                    var lumaPts: [CGPoint] = []
                    lumaPts.reserveCapacity(32)
                    for i in 0..<32 {
                        let px = leftPad + (CGFloat(i) + 0.5) / 32.0 * w
                        let py = h - (CGFloat(luma[i]) / maxV) * usableH
                        lumaPts.append(CGPoint(x: px, y: py))
                    }
                    let lumaFill = smoothCurvePath(points: lumaPts, closeAtBottom: h, leftX: leftPad, rightX: size.width)
                    ctx.fill(lumaFill, with: .color(Color.white.opacity(0.24)))

                    let channels: [([Int], Color)] = [
                        (hr, Color(red: 1.0, green: 0.30, blue: 0.28)),
                        (hg, Color(red: 0.28, green: 0.92, blue: 0.45)),
                        (hb, Color(red: 0.32, green: 0.62, blue: 1.0)),
                    ]
                    for (bins, col) in channels {
                        var pts: [CGPoint] = []
                        pts.reserveCapacity(32)
                        for i in 0..<32 {
                            let px = leftPad + (CGFloat(i) + 0.5) / 32.0 * w
                            let py = h - (CGFloat(bins[i]) / maxV) * usableH
                            pts.append(CGPoint(x: px, y: py))
                        }
                        let fill = smoothCurvePath(points: pts, closeAtBottom: h, leftX: leftPad, rightX: size.width)
                        let stroke = smoothCurvePath(points: pts, closeAtBottom: nil, leftX: leftPad, rightX: size.width)
                        ctx.fill(fill, with: .color(col.opacity(0.18)))
                        ctx.stroke(stroke, with: .color(col.opacity(0.95)), lineWidth: 1.35)
                    }
                }

                if mode == .vectorscope {
                    let cx = size.width * 0.5
                    let cy = size.height * 0.5
                    let r = min(size.width, size.height) * 0.45

                    for scale in [CGFloat(1.0), 0.75, 0.5, 0.25] {
                        let rr = r * scale
                        let rect = CGRect(x: cx - rr, y: cy - rr, width: rr * 2, height: rr * 2)
                        ctx.stroke(Path(ellipseIn: rect),
                                   with: .color(.white.opacity(scale == 1.0 ? 0.26 : 0.12)),
                                   lineWidth: scale == 1.0 ? 1.0 : 0.6)
                    }
                    // Crosshair
                    var ch = Path()
                    ch.move(to: CGPoint(x: cx - r, y: cy))
                    ch.addLine(to: CGPoint(x: cx + r, y: cy))
                    ch.move(to: CGPoint(x: cx, y: cy - r))
                    ch.addLine(to: CGPoint(x: cx, y: cy + r))
                    ctx.stroke(ch, with: .color(.white.opacity(0.16)), lineWidth: 0.7)

                    // Skin-tone I-line (~123° in Cb/Cr space)
                    var skin = Path()
                    let ang = CGFloat(123.0 * .pi / 180.0)
                    skin.move(to: CGPoint(x: cx, y: cy))
                    skin.addLine(to: CGPoint(x: cx + cos(ang) * r, y: cy - sin(ang) * r))
                    ctx.stroke(skin, with: .color(.orange.opacity(0.55)), lineWidth: 1.0)

                    // Standard color target labels (R, Mg, B, Cy, G, Yl)
                    let targets: [(String, CGFloat, CGFloat, Color)] = [
                        ("R", -0.25, -0.78, .red),
                        ("Mg", 0.52, -0.60, .pink),
                        ("B", 0.78, 0.25, .blue),
                        ("Cy", 0.25, 0.78, .cyan),
                        ("G", -0.52, 0.60, .green),
                        ("Yl", -0.78, -0.25, .yellow),
                    ]
                    for (lbl, dx, dy, col) in targets {
                        let pt = CGPoint(x: cx + dx * r * 0.85, y: cy + dy * r * 0.85)
                        ctx.stroke(Path(CGRect(x: pt.x - 3, y: pt.y - 3, width: 6, height: 6)),
                                   with: .color(col.opacity(0.65)), lineWidth: 0.9)
                        if showLabels {
                            let t = Text(lbl)
                                .font(.system(size: 7, weight: .bold, design: .monospaced))
                                .foregroundStyle(col.opacity(0.9))
                            ctx.draw(t, at: CGPoint(x: pt.x + 8, y: pt.y))
                        }
                    }
                    return
                }

                // IRE graticule for Parade / Waveform / Histogram
                let lines: [(CGFloat, Color, String)] = [
                    (0.05, Color.red.opacity(0.45), "95"),
                    (0.25, Color.white.opacity(0.14), "75"),
                    (0.50, Color.white.opacity(0.22), "50"),
                    (0.75, Color.white.opacity(0.14), "25"),
                    (0.95, Color.cyan.opacity(0.32), "5"),
                ]
                for (frac, col, lbl) in lines {
                    let y = h * frac
                    var p = Path()
                    p.move(to: CGPoint(x: leftPad, y: y))
                    p.addLine(to: CGPoint(x: size.width, y: y))
                    ctx.stroke(p, with: .color(col), lineWidth: frac == 0.50 ? 0.85 : 0.6)
                    if showLabels {
                        let txt = Text(lbl)
                            .font(.system(size: 7.5, weight: .bold, design: .monospaced))
                            .foregroundStyle(col.opacity(1.8))
                        ctx.draw(txt, at: CGPoint(x: leftPad - 11, y: y))
                    }
                }

                // Parade panel dividers & subtle R / G / B badges
                if mode == .parade {
                    let segW = w / 3.0
                    let badges: [(String, Color, Int)] = [
                        ("R", Color(red: 1.0, green: 0.35, blue: 0.32), 0),
                        ("G", Color(red: 0.30, green: 0.95, blue: 0.48), 1),
                        ("B", Color(red: 0.35, green: 0.68, blue: 1.0), 2),
                    ]
                    for (lbl, col, idx) in badges {
                        let sx = leftPad + CGFloat(idx) * segW
                        if idx > 0 {
                            var sep = Path()
                            sep.move(to: CGPoint(x: sx, y: 0))
                            sep.addLine(to: CGPoint(x: sx, y: h))
                            ctx.stroke(sep, with: .color(.white.opacity(0.18)), lineWidth: 0.8)
                        }
                        let t = Text(lbl)
                            .font(.system(size: 7, weight: .black, design: .monospaced))
                            .foregroundStyle(col.opacity(0.85))
                        ctx.draw(t, at: CGPoint(x: sx + 8, y: 8))
                    }
                }

                // Highlight clip & shadow crush edge warning bars on Histogram modes
                if mode == .simpleHist || mode == .fullHist {
                    if metrics.highlightClipPct > 0.2 {
                        ctx.fill(Path(CGRect(x: size.width - 3, y: 0, width: 3, height: h)),
                                 with: .color(Color.red.opacity(0.9)))
                    }
                    if metrics.shadowCrushPct > 1.5 {
                        ctx.fill(Path(CGRect(x: leftPad, y: 0, width: 3, height: h)),
                                 with: .color(Color.cyan.opacity(0.85)))
                    }
                }
            }
            .allowsHitTesting(false)
        }
        .clipShape(RoundedRectangle(cornerRadius: 6))
        .overlay(RoundedRectangle(cornerRadius: 6).strokeBorder(.white.opacity(0.12), lineWidth: 0.8))
    }
}
