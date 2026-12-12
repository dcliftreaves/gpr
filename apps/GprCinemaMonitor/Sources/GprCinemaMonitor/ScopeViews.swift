// SPDX-License-Identifier: Apache-2.0 OR MIT
import GprCinemaCore
import SwiftUI

/// Clean Canvas-only Luma Waveform / RGB Histogram renderer (chrome owned by parent dock).
struct ScopeCanvasView: View {
    let status: CameraStatus?
    let showWaveform: Bool

    var body: some View {
        Canvas { ctx, size in
            // 25% / 50% / 75% IRE graticule lines
            for frac in [0.25, 0.5, 0.75] {
                let y = size.height * frac
                var p = Path()
                p.move(to: CGPoint(x: 0, y: y))
                p.addLine(to: CGPoint(x: size.width, y: y))
                ctx.stroke(p, with: .color(.white.opacity(0.14)), lineWidth: 0.7)
            }

            guard let s = status else { return }
            if showWaveform, let lo = s.wfMin, let av = s.wfAvg, let hi = s.wfMax, lo.count == 32 {
                let cw = size.width / 32.0
                for i in 0..<32 {
                    let yHi = size.height - (CGFloat(hi[i]) / 255.0) * size.height
                    let yLo = size.height - (CGFloat(lo[i]) / 255.0) * size.height
                    let yAv = size.height - (CGFloat(av[i]) / 255.0) * size.height
                    let rect = CGRect(x: CGFloat(i) * cw + 1, y: yHi, width: max(1, cw - 2), height: max(2, yLo - yHi))
                    ctx.fill(Path(rect), with: .color(Color.green.opacity(0.32)))
                    let avgRect = CGRect(x: CGFloat(i) * cw + 1, y: yAv - 1, width: max(1, cw - 2), height: 2.2)
                    ctx.fill(Path(avgRect), with: .color(Color.green.opacity(0.95)))
                }
            } else if let hr = s.histR, let hg = s.histG, let hb = s.histB, hr.count == 32 {
                let maxV = max(1, (hr + hg + hb).max() ?? 1)
                for (bins, color) in [(hr, Color.red), (hg, Color.green), (hb, Color.blue)] {
                    var path = Path()
                    path.move(to: CGPoint(x: 0, y: size.height))
                    for i in 0..<32 {
                        let x = (CGFloat(i) + 0.5) / 32.0 * size.width
                        let y = size.height - (CGFloat(bins[i]) / CGFloat(maxV)) * (size.height - 3)
                        path.addLine(to: CGPoint(x: x, y: y))
                    }
                    path.addLine(to: CGPoint(x: size.width, y: size.height))
                    path.closeSubpath()
                    ctx.fill(path, with: .color(color.opacity(0.38)))
                }
            }
        }
        .background(Color.black.opacity(0.45))
        .clipShape(RoundedRectangle(cornerRadius: 4))
    }
}
