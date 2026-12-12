// SPDX-License-Identifier: Apache-2.0 OR MIT
import GprCinemaCore
import SwiftUI

enum ScopeMode: String, CaseIterable {
    case waveform = "WAVEFORM"
    case histogram = "HISTOGRAM"
    case parade = "RGB PARADE"

    var next: ScopeMode {
        switch self {
        case .waveform: return .histogram
        case .histogram: return .parade
        case .parade: return .waveform
        }
    }
}

struct ExposureClipMetrics {
    let shadowCrushPct: Double
    let highlightClipPct: Double
    let avgIRE: Int

    static func compute(from status: CameraStatus?) -> ExposureClipMetrics {
        guard let s = status, let hr = s.histR, let hg = s.histG, let hb = s.histB, hr.count == 32 else {
            return ExposureClipMetrics(shadowCrushPct: 0, highlightClipPct: 0, avgIRE: 0)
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

/// Pro Cinema Scopes: Phosphor Luma Waveform, Smooth Luma+RGB Histogram with Clip Indicators, and RGB Parade.
struct ScopeCanvasView: View {
    let status: CameraStatus?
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
        Canvas { ctx, size in
            let leftPad: CGFloat = showLabels ? 24 : 0
            let w = max(1, size.width - leftPad)
            let h = max(1, size.height)

            // Graticule: 95% red clip, 75%, 50% mid-grey, 25%, 5% blue crush
            let lines: [(CGFloat, Color, String)] = [
                (0.05, Color.red.opacity(0.48), "95"),
                (0.25, Color.white.opacity(0.14), "75"),
                (0.50, Color.white.opacity(0.22), "50"),
                (0.75, Color.white.opacity(0.14), "25"),
                (0.95, Color.cyan.opacity(0.35), "5"),
            ]
            for (frac, col, lbl) in lines {
                let y = h * frac
                var p = Path()
                p.move(to: CGPoint(x: leftPad, y: y))
                p.addLine(to: CGPoint(x: size.width, y: y))
                ctx.stroke(p, with: .color(col), lineWidth: frac == 0.50 ? 0.9 : 0.65)
                if showLabels {
                    let txt = Text(lbl)
                        .font(.system(size: 8, weight: .bold, design: .monospaced))
                        .foregroundStyle(col.opacity(1.8))
                    ctx.draw(txt, at: CGPoint(x: leftPad - 12, y: y))
                }
            }

            guard let s = status else { return }

            switch mode {
            case .waveform:
                if let lo = s.wfMin, let av = s.wfAvg, let hi = s.wfMax, lo.count == 32 {
                    let cw = w / 32.0
                    var env = Path()
                    for i in 0..<32 {
                        let x = leftPad + (CGFloat(i) + 0.5) * cw
                        let yHi = h - (CGFloat(hi[i]) / 255.0) * h
                        if i == 0 { env.move(to: CGPoint(x: x, y: yHi)) }
                        else { env.addLine(to: CGPoint(x: x, y: yHi)) }
                    }
                    for i in stride(from: 31, through: 0, by: -1) {
                        let x = leftPad + (CGFloat(i) + 0.5) * cw
                        let yLo = h - (CGFloat(lo[i]) / 255.0) * h
                        env.addLine(to: CGPoint(x: x, y: yLo))
                    }
                    env.closeSubpath()
                    ctx.fill(env, with: .linearGradient(
                        Gradient(colors: [Color.yellow.opacity(0.36), Color.green.opacity(0.30), Color.teal.opacity(0.18)]),
                        startPoint: CGPoint(x: 0, y: 0),
                        endPoint: CGPoint(x: 0, y: h)
                    ))

                    for i in 0..<32 {
                        let x0 = leftPad + CGFloat(i) * cw + 1
                        let bw = max(1.2, cw - 2)
                        let yHi = h - (CGFloat(hi[i]) / 255.0) * h
                        let yLo = h - (CGFloat(lo[i]) / 255.0) * h
                        ctx.fill(Path(CGRect(x: x0, y: yHi, width: bw, height: max(1.5, yLo - yHi))),
                                 with: .color(Color.green.opacity(0.28)))
                        if hi[i] >= 242 {
                            ctx.fill(Path(CGRect(x: x0, y: max(0, yHi - 1), width: bw, height: 2.5)),
                                     with: .color(Color.red))
                        } else if hi[i] >= 218 {
                            ctx.fill(Path(CGRect(x: x0, y: max(0, yHi - 1), width: bw, height: 2.0)),
                                     with: .color(Color.yellow.opacity(0.92)))
                        }
                    }

                    let avgPts = (0..<32).map { i in
                        CGPoint(x: leftPad + (CGFloat(i) + 0.5) * cw, y: h - (CGFloat(av[i]) / 255.0) * h)
                    }
                    let avgPath = smoothCurvePath(points: avgPts, closeAtBottom: nil, leftX: leftPad, rightX: size.width)
                    ctx.stroke(avgPath, with: .color(Color.green.opacity(0.96)), lineWidth: 1.7)
                }

            case .histogram:
                if let hr = s.histR, let hg = s.histG, let hb = s.histB, hr.count == 32 {
                    // Compute combined luminance histogram behind smooth RGB curves (Blackmagic/Resolve style)
                    let luma = (0..<32).map { i in (hr[i] * 3 + hg[i] * 6 + hb[i]) / 10 }
                    let maxV = max(1, max((hr + hg + hb).max() ?? 1, luma.max() ?? 1))

                    let lumaPts = (0..<32).map { i in
                        CGPoint(x: leftPad + (CGFloat(i) + 0.5) / 32.0 * w,
                                y: h - (CGFloat(luma[i]) / CGFloat(maxV)) * (h - 4))
                    }
                    let lumaFill = smoothCurvePath(points: lumaPts, closeAtBottom: h, leftX: leftPad, rightX: size.width)
                    ctx.fill(lumaFill, with: .color(Color.white.opacity(0.22)))

                    let channels: [([Int], Color)] = [
                        (hr, Color(red: 1.0, green: 0.30, blue: 0.28)),
                        (hg, Color(red: 0.28, green: 0.92, blue: 0.45)),
                        (hb, Color(red: 0.32, green: 0.62, blue: 1.0)),
                    ]
                    for (bins, col) in channels {
                        let pts = (0..<32).map { i in
                            CGPoint(x: leftPad + (CGFloat(i) + 0.5) / 32.0 * w,
                                    y: h - (CGFloat(bins[i]) / CGFloat(maxV)) * (h - 4))
                        }
                        let fill = smoothCurvePath(points: pts, closeAtBottom: h, leftX: leftPad, rightX: size.width)
                        let stroke = smoothCurvePath(points: pts, closeAtBottom: nil, leftX: leftPad, rightX: size.width)
                        ctx.fill(fill, with: .color(col.opacity(0.18)))
                        ctx.stroke(stroke, with: .color(col.opacity(0.95)), lineWidth: 1.35)
                    }

                    // Highlight clip & shadow crush warning ticks on left/right edges
                    let m = ExposureClipMetrics.compute(from: s)
                    if m.highlightClipPct > 0.5 {
                        ctx.fill(Path(CGRect(x: size.width - 3, y: 0, width: 3, height: h)),
                                 with: .color(Color.red.opacity(0.85)))
                    }
                    if m.shadowCrushPct > 2.0 {
                        ctx.fill(Path(CGRect(x: leftPad, y: 0, width: 3, height: h)),
                                 with: .color(Color.cyan.opacity(0.8)))
                    }
                }

            case .parade:
                if let hr = s.histR, let hg = s.histG, let hb = s.histB, hr.count == 32 {
                    let maxV = max(1, (hr + hg + hb).max() ?? 1)
                    let segW = (w - 8) / 3.0
                    let channels: [([Int], Color, Int)] = [
                        (hr, Color(red: 1.0, green: 0.30, blue: 0.28), 0),
                        (hg, Color(red: 0.28, green: 0.92, blue: 0.45), 1),
                        (hb, Color(red: 0.32, green: 0.62, blue: 1.0), 2),
                    ]
                    for (bins, col, idx) in channels {
                        let sx = leftPad + CGFloat(idx) * (segW + 4)
                        if idx > 0 {
                            var sep = Path()
                            sep.move(to: CGPoint(x: sx - 2, y: 0))
                            sep.addLine(to: CGPoint(x: sx - 2, y: h))
                            ctx.stroke(sep, with: .color(.white.opacity(0.14)), lineWidth: 0.8)
                        }
                        let pts = (0..<32).map { i in
                            CGPoint(x: sx + (CGFloat(i) + 0.5) / 32.0 * segW,
                                    y: h - (CGFloat(bins[i]) / CGFloat(maxV)) * (h - 4))
                        }
                        let fill = smoothCurvePath(points: pts, closeAtBottom: h, leftX: sx, rightX: sx + segW)
                        let stroke = smoothCurvePath(points: pts, closeAtBottom: nil, leftX: sx, rightX: sx + segW)
                        ctx.fill(fill, with: .color(col.opacity(0.30)))
                        ctx.stroke(stroke, with: .color(col.opacity(0.95)), lineWidth: 1.3)
                    }
                }
            }
        }
        .background(Color.black.opacity(0.58))
        .clipShape(RoundedRectangle(cornerRadius: 5))
    }
}
