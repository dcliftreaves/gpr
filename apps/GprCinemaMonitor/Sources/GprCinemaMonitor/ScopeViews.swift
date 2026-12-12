// SPDX-License-Identifier: Apache-2.0 OR MIT
import GprCinemaCore
import SwiftUI

struct ScopeCanvasView: View {
    let status: CameraStatus?
    @Binding var showWaveform: Bool

    var body: some View {
        VStack(alignment: .leading, spacing: 4) {
            HStack {
                Text(showWaveform ? "LUMA WAVEFORM" : "RGB HISTOGRAM")
                    .font(.caption2.bold())
                    .foregroundStyle(.secondary)
                Spacer()
                Button(showWaveform ? "Switch: Hist" : "Switch: Wave") {
                    showWaveform.toggle()
                }
                .buttonStyle(.plain)
                .font(.caption2.bold())
                .foregroundStyle(.blue)
            }
            Canvas { ctx, size in
                if showWaveform,
                   let lo = status?.wfMin, let avg = status?.wfAvg, let hi = status?.wfMax,
                   lo.count == 32, avg.count == 32, hi.count == 32 {
                    for frac in [0.25, 0.5, 0.75] {
                        var grid = Path()
                        let y = size.height * frac
                        grid.move(to: CGPoint(x: 0, y: y))
                        grid.addLine(to: CGPoint(x: size.width, y: y))
                        ctx.stroke(grid, with: .color(.white.opacity(0.14)), lineWidth: 0.7)
                    }
                    let colW = size.width / 32.0
                    for i in 0..<32 {
                        let yHi = size.height * (1.0 - Double(hi[i]) / 255.0)
                        let yLo = size.height * (1.0 - Double(lo[i]) / 255.0)
                        let yAv = size.height * (1.0 - Double(avg[i]) / 255.0)
                        let spanRect = CGRect(x: Double(i) * colW + 1, y: yHi, width: max(2, colW - 2), height: max(2, yLo - yHi))
                        ctx.fill(Path(spanRect), with: .color(.green.opacity(0.36)))
                        let avgRect = CGRect(x: Double(i) * colW + 1, y: yAv - 1, width: max(2, colW - 2), height: 2.2)
                        ctx.fill(Path(avgRect), with: .color(.green))
                    }
                } else if let hr = status?.histR, let hg = status?.histG, let hb = status?.histB,
                          hr.count == 32, hg.count == 32, hb.count == 32 {
                    let maxVal = max(1, (hr + hg + hb).max() ?? 1)
                    let colW = size.width / 32.0
                    let channels: [([Int], Color)] = [
                        (hr, .red.opacity(0.55)),
                        (hg, .green.opacity(0.55)),
                        (hb, .blue.opacity(0.55)),
                    ]
                    for (bins, col) in channels {
                        for i in 0..<32 {
                            let h = (Double(bins[i]) / Double(maxVal)) * size.height
                            let rect = CGRect(x: Double(i) * colW, y: size.height - h, width: max(1.5, colW - 1), height: h)
                            ctx.fill(Path(rect), with: .color(col))
                        }
                    }
                }
            }
            .frame(height: 76)
            .background(Color.black.opacity(0.65))
            .clipShape(RoundedRectangle(cornerRadius: 6))
            .overlay(RoundedRectangle(cornerRadius: 6).stroke(Color.white.opacity(0.12), lineWidth: 1))
            .onTapGesture { showWaveform.toggle() }
        }
    }
}

struct FiveZoneOverlayView: View {
    let zones: [Double]
    let balance: Double

    var body: some View {
        GeometryReader { geo in
            let cMax = max(0.5, [zones[0], zones[1], zones[3], zones[4]].max() ?? 1.0)
            let boxW = geo.size.width * 0.25
            let boxH = geo.size.height * 0.25
            let positions: [(String, CGPoint, Int)] = [
                ("TL", CGPoint(x: geo.size.width * 0.18, y: geo.size.height * 0.18), 0),
                ("TR", CGPoint(x: geo.size.width * 0.82, y: geo.size.height * 0.18), 1),
                ("CTR", CGPoint(x: geo.size.width * 0.50, y: geo.size.height * 0.50), 2),
                ("BL", CGPoint(x: geo.size.width * 0.18, y: geo.size.height * 0.82), 3),
                ("BR", CGPoint(x: geo.size.width * 0.82, y: geo.size.height * 0.82), 4),
            ]
            ForEach(positions, id: \.2) { label, pt, idx in
                let ok = (idx == 2) || (zones[idx] >= 0.72 * cMax)
                VStack {
                    HStack {
                        Text(label).font(.caption2.bold())
                        Spacer()
                        Text(String(format: "%.1f", zones[idx])).font(.caption2.monospacedDigit().bold())
                    }
                    Spacer()
                }
                .padding(6)
                .frame(width: boxW, height: boxH)
                .background(Color.black.opacity(0.35))
                .overlay(RoundedRectangle(cornerRadius: 6).stroke(ok ? Color.green : Color.orange, lineWidth: 1.5))
                .foregroundStyle(ok ? Color.green : Color.orange)
                .position(pt)
            }
        }
        .allowsHitTesting(false)
    }
}
