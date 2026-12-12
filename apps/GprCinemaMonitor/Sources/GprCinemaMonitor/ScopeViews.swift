// SPDX-License-Identifier: Apache-2.0 OR MIT
import GprCinemaCore
import SwiftUI

enum ScopeMode: String, CaseIterable {
    case waveform = "WAVEFORM"
    case parade = "RGB PARADE"
    case histogram = "RGB HIST"

    var next: ScopeMode {
        switch self {
        case .waveform: return .parade
        case .parade: return .histogram
        case .histogram: return .waveform
        }
    }
}

/// Pro SmallHD/Resolve-style Luma Waveform, RGB Parade, and RGB Overlay Histogram.
struct ScopeCanvasView: View {
    let status: CameraStatus?
    let mode: ScopeMode
    var showLabels: Bool = false

    var body: some View {
        Canvas { ctx, size in
            let leftPad: CGFloat = showLabels ? 24 : 0
            let w = max(1, size.width - leftPad)
            let h = max(1, size.height)

            // Graticule: 95% red clip, 75%, 50%, 25%, 5% blue crush
            let lines: [(CGFloat, Color, String)] = [
                (0.05, Color.red.opacity(0.45), "95"),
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
                    // 1. Filled phosphor min..max envelope ribbon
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
                        Gradient(colors: [Color.yellow.opacity(0.35), Color.green.opacity(0.30), Color.teal.opacity(0.18)]),
                        startPoint: CGPoint(x: 0, y: 0),
                        endPoint: CGPoint(x: 0, y: h)
                    ))

                    // 2. Per-column phosphor bars + amber/red highlight clip caps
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
                                     with: .color(Color.yellow.opacity(0.9)))
                        }
                    }

                    // 3. Crisp phosphor-green average trace curve
                    var avgPath = Path()
                    for i in 0..<32 {
                        let x = leftPad + (CGFloat(i) + 0.5) * cw
                        let yAv = h - (CGFloat(av[i]) / 255.0) * h
                        if i == 0 { avgPath.move(to: CGPoint(x: x, y: yAv)) }
                        else { avgPath.addLine(to: CGPoint(x: x, y: yAv)) }
                    }
                    ctx.stroke(avgPath, with: .color(Color.green.opacity(0.95)), lineWidth: 1.6)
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
                        var fill = Path()
                        var stroke = Path()
                        fill.move(to: CGPoint(x: sx, y: h))
                        for i in 0..<32 {
                            let x = sx + (CGFloat(i) + 0.5) / 32.0 * segW
                            let y = h - (CGFloat(bins[i]) / CGFloat(maxV)) * (h - 3)
                            fill.addLine(to: CGPoint(x: x, y: y))
                            if i == 0 { stroke.move(to: CGPoint(x: x, y: y)) }
                            else { stroke.addLine(to: CGPoint(x: x, y: y)) }
                        }
                        fill.addLine(to: CGPoint(x: sx + segW, y: h))
                        fill.closeSubpath()
                        ctx.fill(fill, with: .color(col.opacity(0.32)))
                        ctx.stroke(stroke, with: .color(col.opacity(0.95)), lineWidth: 1.2)
                    }
                }

            case .histogram:
                if let hr = s.histR, let hg = s.histG, let hb = s.histB, hr.count == 32 {
                    let maxV = max(1, (hr + hg + hb).max() ?? 1)
                    let channels: [([Int], Color)] = [
                        (hr, Color(red: 1.0, green: 0.30, blue: 0.28)),
                        (hg, Color(red: 0.28, green: 0.92, blue: 0.45)),
                        (hb, Color(red: 0.32, green: 0.62, blue: 1.0)),
                    ]
                    for (bins, col) in channels {
                        var fill = Path()
                        var stroke = Path()
                        fill.move(to: CGPoint(x: leftPad, y: h))
                        for i in 0..<32 {
                            let x = leftPad + (CGFloat(i) + 0.5) / 32.0 * w
                            let y = h - (CGFloat(bins[i]) / CGFloat(maxV)) * (h - 3)
                            fill.addLine(to: CGPoint(x: x, y: y))
                            if i == 0 { stroke.move(to: CGPoint(x: x, y: y)) }
                            else { stroke.addLine(to: CGPoint(x: x, y: y)) }
                        }
                        fill.addLine(to: CGPoint(x: size.width, y: h))
                        fill.closeSubpath()
                        ctx.fill(fill, with: .color(col.opacity(0.24)))
                        ctx.stroke(stroke, with: .color(col.opacity(0.92)), lineWidth: 1.25)
                    }
                }
            }
        }
        .background(Color.black.opacity(0.55))
        .clipShape(RoundedRectangle(cornerRadius: 5))
    }
}
