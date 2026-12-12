// SPDX-License-Identifier: Apache-2.0 OR MIT
import GprCinemaCore
import SwiftUI

struct CinemaMonitorView: View {
    @ObservedObject var cam: CameraConnection
    @State private var showZones = false
    @State private var showWaveform = false
    @State private var selectedAngle: Double = 0
    @State private var selectedGain: Double = 0
    @State private var selectedCodec: String = "an02"
    @State private var downloadMessage: String?

    private let shutterAngles: [(String, Double)] = [
        ("Auto AE", 0),
        ("180° Cinema", 180.0),
        ("172.8° 50Hz", 172.8),
        ("144° 60Hz", 144.0),
        ("90° Crisp", 90.0),
        ("360° Low-Light", 360.0),
    ]

    private let isoStops: [(String, Double)] = [
        ("Auto ISO", 0),
        ("ISO 100 (1×)", 1.0),
        ("ISO 200 (2×)", 2.0),
        ("ISO 400 (4×)", 4.0),
        ("ISO 800 (8×)", 8.0),
        ("ISO 1600 (16×)", 16.0),
    ]

    var body: some View {
        VStack(spacing: 0) {
            topStatusBar
            Divider()
            #if os(macOS)
            HSplitView {
                viewfinderPane
                    .frame(minWidth: 520, maxWidth: .infinity, maxHeight: .infinity)
                controlSidebar
                    .frame(minWidth: 320, maxWidth: 360)
            }
            #else
            ScrollView {
                VStack(spacing: 12) {
                    viewfinderPane
                        .aspectRatio(4.0 / 3.0, contentMode: .fit)
                    controlSidebar
                }
                .padding(10)
            }
            #endif
        }
        .background(Color(red: 0.043, green: 0.047, blue: 0.055))
        .foregroundStyle(.white)
        .onAppear { cam.connect() }
    }

    private var topStatusBar: some View {
        HStack(spacing: 10) {
            let rec = cam.status?.recording ?? false
            Text(rec ? "● REC" : (cam.isConnected ? "STANDBY" : "OFFLINE"))
                .font(.caption.bold())
                .padding(.horizontal, 8)
                .padding(.vertical, 4)
                .background(rec ? Color.red : (cam.isConnected ? Color.green.opacity(0.25) : Color.gray.opacity(0.3)))
                .clipShape(RoundedRectangle(cornerRadius: 5))

            if let s = cam.status {
                Text("\(s.width)×\(s.height) \(s.sampleBits)b @ \(s.fps)p · \(s.codec)")
                    .font(.caption.monospacedDigit().bold())
                Text("\(s.shutterFractionLabel) · ISO \(s.isoEstimate) · \(s.colourTemperatureK)K")
                    .font(.caption.monospacedDigit())
                    .foregroundStyle(.secondary)
                Spacer()
                Text(String(format: "SSD %.1f GB (~%.0fm)", s.diskFreeGB, s.estMinutesRemaining))
                    .font(.caption.monospacedDigit())
                    .foregroundStyle(.secondary)
            } else {
                Spacer()
            }

            HStack(spacing: 6) {
                TextField("Pi IP:8080 (Wi-Fi or USB)", text: $cam.endpointText)
                    .textFieldStyle(.roundedBorder)
                    .frame(width: 175)
                Button(cam.isConnected ? "Reconnect" : "Connect") {
                    cam.connect()
                }
                .buttonStyle(.borderedProminent)
                .controlSize(.small)
            }
        }
        .padding(.horizontal, 12)
        .padding(.vertical, 8)
        .background(Color(red: 0.08, green: 0.09, blue: 0.11))
    }

    private var viewfinderPane: some View {
        ZStack {
            Color.black
            if let cg = cam.latestFrame {
                Image(decorative: cg, scale: 1.0)
                    .resizable()
                    .scaledToFit()
            } else {
                VStack(spacing: 8) {
                    ProgressView()
                    Text(cam.lastError ?? "Connecting to Pi HQ RAW stream...")
                        .font(.caption)
                        .foregroundStyle(.secondary)
                }
            }
            if showZones, let z = cam.status?.focusZones, z.count == 5 {
                FiveZoneOverlayView(zones: z, balance: cam.status?.focusBalance ?? 0)
            }
            if cam.status?.focusZoom == true {
                VStack {
                    HStack {
                        Text("1:1 RAW FOCUS ZOOM")
                            .font(.caption2.bold())
                            .padding(.horizontal, 8)
                            .padding(.vertical, 4)
                            .background(Color.orange)
                            .foregroundStyle(.black)
                            .clipShape(RoundedRectangle(cornerRadius: 4))
                        Spacer()
                    }
                    Spacer()
                }
                .padding(10)
            }
        }
        .contentShape(Rectangle())
        .onTapGesture {
            let z = cam.status?.focusZoom ?? false
            cam.sendControl([("zoom", z ? "0" : "1")])
        }
    }

    private var controlSidebar: some View {
        ScrollView {
            VStack(alignment: .leading, spacing: 12) {
                Button {
                    let rec = cam.status?.recording ?? false
                    cam.sendControl([("action", rec ? "stop" : "start")])
                } label: {
                    Text((cam.status?.recording ?? false) ? "■ STOP RECORDING" : "● START RECORDING")
                        .font(.headline.bold())
                        .frame(maxWidth: .infinity)
                        .padding(.vertical, 10)
                }
                .buttonStyle(.borderedProminent)
                .tint((cam.status?.recording ?? false) ? .gray : .red)

                // Focus Peak + 4-Corner Tilt Balance
                VStack(alignment: .leading, spacing: 4) {
                    HStack {
                        Text("FOCUS SHARPNESS").font(.caption2.bold()).foregroundStyle(.secondary)
                        Spacer()
                        Text(String(format: "%.1f / %.1f", cam.status?.focusScore ?? 0, cam.peakFocus))
                            .font(.caption.monospacedDigit().bold())
                    }
                    ProgressView(value: min(1.0, (cam.status?.focusScore ?? 0) / max(40.0, cam.peakFocus * 1.15)))
                        .tint(.green)
                    if let bal = cam.status?.focusBalance {
                        let pct = Int((bal * 100.0).rounded())
                        HStack {
                            Text("4-CORNER TILT BALANCE").font(.caption2.bold()).foregroundStyle(.secondary)
                            Spacer()
                            Text("\(pct)% (\(pct >= 72 ? "SQUARED" : "TILT / SOFT"))")
                                .font(.caption2.bold())
                                .foregroundStyle(pct >= 72 ? .green : .orange)
                        }
                    }
                }

                ScopeCanvasView(status: cam.status, showWaveform: $showWaveform)

                // Quick Assist Toggles
                LazyVGrid(columns: [GridItem(.adaptive(minimum: 84), spacing: 6)], spacing: 6) {
                    assistButton("1:1 ZOOM", active: cam.status?.focusZoom == true) {
                        cam.sendControl([("zoom", (cam.status?.focusZoom ?? false) ? "0" : "1")])
                    }
                    assistButton("5-ZONE", active: showZones) {
                        showZones.toggle()
                    }
                    assistButton("PEAKING", active: cam.status?.peaking == true) {
                        cam.sendControl([("peaking", (cam.status?.peaking ?? false) ? "0" : "1")])
                    }
                    assistButton("FALSE COL", active: cam.status?.falseColor == true) {
                        cam.sendControl([("false_color", (cam.status?.falseColor ?? false) ? "0" : "1")])
                    }
                    let curView = (cam.status?.viewMode ?? "filmic").lowercased()
                    assistButton(curView.uppercased(), active: curView != "rec709") {
                        let next = (curView == "filmic") ? "logc" : (curView == "logc" ? "rec709" : "filmic")
                        cam.sendControl([("view", next)])
                    }
                    assistButton("ZEBRAS", active: cam.status?.zebras == true) {
                        cam.sendControl([("zebras", (cam.status?.zebras ?? false) ? "0" : "1")])
                    }
                    assistButton("ETTR -0.7", active: cam.status?.ettr == true) {
                        cam.sendControl([("ettr", (cam.status?.ettr ?? false) ? "0" : "1")])
                    }
                    assistButton("AWB LOCK", active: cam.status?.awbLocked == true) {
                        cam.sendControl([("awb_lock", (cam.status?.awbLocked ?? false) ? "0" : "1")])
                    }
                }

                // Exposure & Codec
                VStack(alignment: .leading, spacing: 8) {
                    Picker("Shutter", selection: $selectedAngle) {
                        ForEach(shutterAngles, id: \.1) { item in
                            Text(item.0).tag(item.1)
                        }
                    }
                    .onChange(of: selectedAngle) { _, newVal in
                        let us = CinemaMath.shutterMicroseconds(angleDegrees: newVal, fps: cam.status?.fps ?? 24)
                        cam.sendControl([("shutter_us", String(us)), ("gain", String(format: "%.1f", selectedGain))])
                    }

                    Picker("ISO / Gain", selection: $selectedGain) {
                        ForEach(isoStops, id: \.1) { item in
                            Text(item.0).tag(item.1)
                        }
                    }
                    .onChange(of: selectedGain) { _, newVal in
                        let us = CinemaMath.shutterMicroseconds(angleDegrees: selectedAngle, fps: cam.status?.fps ?? 24)
                        cam.sendControl([("shutter_us", String(us)), ("gain", String(format: "%.1f", newVal))])
                    }

                    Picker("RAW Codec", selection: $selectedCodec) {
                        Text("AN02 (Wavelet Photon-Optimal)").tag("an02")
                        Text("AN01 (Photon-Optimal)").tag("an01")
                        Text("BL01 (Bit-Exact Lossless)").tag("bl01")
                        Text("VC-5 Q3 (Fast Wavelet)").tag("vc5")
                    }
                    .onChange(of: selectedCodec) { _, newVal in
                        cam.sendControl([("codec", newVal)])
                    }
                }

                if let prof = cam.status?.calibratedProfile, !prof.isEmpty {
                    Text("Profile: \(prof)")
                        .font(.caption2)
                        .foregroundStyle(.green)
                }

                // Recorded Takes Drawer
                VStack(alignment: .leading, spacing: 6) {
                    HStack {
                        Text("RECORDED TAKES (\(cam.takes.count))").font(.caption2.bold()).foregroundStyle(.secondary)
                        Spacer()
                        Button("Refresh") { Task { await cam.refreshTakes() } }
                            .buttonStyle(.plain)
                            .font(.caption2.bold())
                            .foregroundStyle(.blue)
                    }
                    if let msg = downloadMessage {
                        Text(msg).font(.caption2).foregroundStyle(.green)
                    }
                    ForEach(cam.takes.prefix(8)) { take in
                        HStack {
                            Text(take.name).font(.caption2).lineLimit(1)
                            Spacer()
                            Text(String(format: "%.1f MB", take.sizeMB)).font(.caption2.monospacedDigit()).foregroundStyle(.secondary)
                            Button("Save") {
                                Task {
                                    let dir = FileManager.default.urls(for: .moviesDirectory, in: .userDomainMask).first!
                                        .appendingPathComponent("GPR_Takes")
                                    do {
                                        let saved = try await cam.downloadTake(take, to: dir)
                                        downloadMessage = "Saved \(saved.lastPathComponent)"
                                    } catch {
                                        downloadMessage = "Error: \(error.localizedDescription)"
                                    }
                                }
                            }
                            .controlSize(.mini)
                        }
                    }
                }
            }
            .padding(12)
        }
        .background(Color(red: 0.08, green: 0.09, blue: 0.11))
    }

    private func assistButton(_ title: String, active: Bool, action: @escaping () -> Void) -> some View {
        Button(action: action) {
            Text(title)
                .font(.caption2.bold())
                .frame(maxWidth: .infinity)
                .padding(.vertical, 6)
        }
        .buttonStyle(.borderedProminent)
        .tint(active ? .blue : Color(white: 0.20))
    }
}
