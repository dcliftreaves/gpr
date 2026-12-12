// SPDX-License-Identifier: Apache-2.0 OR MIT
import GprCinemaCore
import SwiftUI
import UniformTypeIdentifiers

private enum ActiveDrawer: Equatable {
    case none
    case shutter
    case iso
    case codec
    case filmPack
    case connect
}

public struct CinemaMonitorView: View {
    @ObservedObject var cam: CameraConnection
    @State private var activeDrawer: ActiveDrawer = .none
    @State private var showCleanFeed: Bool = false
    @State private var showFiveZones: Bool = false
    @State private var showWaveform: Bool = true
    @State private var showTakesSheet: Bool = false
    @State private var showCubeImporter: Bool = false
    @State private var downloadMessage: String?

    public init(cam: CameraConnection) {
        self.cam = cam
    }

    private var fps: Int { cam.status?.fps ?? 24 }
    private var isRec: Bool { cam.status?.recording == true }

    public var body: some View {
        ZStack {
            Color.black.ignoresSafeArea()

            // 1. Full-Bleed Live Cinema Viewfinder
            liveFeedLayer

            // 2. 5-Zone Corner Focus / Tilt Overlay
            if showFiveZones, let zones = cam.status?.focusZones, zones.count == 5 {
                fiveZoneOverlay(zones: zones, balance: cam.status?.focusBalance ?? 0)
            }

            // 3. Blackmagic-Style Edge HUD (hidden in clean-feed mode)
            if !showCleanFeed {
                VStack(spacing: 0) {
                    topBlackmagicBar
                        .padding(.horizontal, 14)
                        .padding(.top, 10)

                    if activeDrawer != .none {
                        drawerOverlay
                            .padding(.top, 8)
                            .padding(.horizontal, 14)
                            .transition(.opacity.combined(with: .move(edge: .top)))
                    }

                    Spacer()

                    bottomDock
                        .padding(.horizontal, 14)
                        .padding(.bottom, 12)
                }

                // Right-edge Blackmagic Transport Rail (REC + 1:1 + FILM + MEDIA)
                HStack {
                    Spacer()
                    rightTransportRail
                        .padding(.trailing, 14)
                }
            } else {
                // Subtle clean-feed indicator
                VStack {
                    HStack {
                        Spacer()
                        Text("CLEAN FEED · TAP TO SHOW HUD")
                            .font(.system(size: 10, weight: .semibold, design: .monospaced))
                            .foregroundStyle(.white.opacity(0.45))
                            .padding(.horizontal, 10).padding(.vertical, 4)
                            .background(.black.opacity(0.35), in: Capsule())
                            .padding(12)
                    }
                    Spacer()
                }
            }

            if let msg = downloadMessage ?? cam.lastError {
                VStack {
                    Spacer()
                    Text(msg)
                        .font(.system(size: 11, weight: .medium, design: .monospaced))
                        .foregroundStyle(.white)
                        .padding(.horizontal, 12).padding(.vertical, 6)
                        .background(.black.opacity(0.85), in: Capsule())
                        .padding(.bottom, 96)
                }
                .allowsHitTesting(false)
            }
        }
        .preferredColorScheme(.dark)
        .onAppear {
            if !cam.isConnected { cam.connect() }
        }
        .sheet(isPresented: $showTakesSheet) {
            takesSheet
        }
        .fileImporter(
            isPresented: $showCubeImporter,
            allowedContentTypes: [UTType(filenameExtension: "cube") ?? .plainText, .plainText],
            allowsMultipleSelection: false
        ) { result in
            if case .success(let urls) = result, let url = urls.first {
                cam.importCubeLUT(from: url)
            }
        }
    }

    // MARK: - Live Feed

    private var liveFeedLayer: some View {
        GeometryReader { geo in
            ZStack {
                if let img = cam.displayFrame ?? cam.latestFrame {
                    Image(decorative: img, scale: 1.0)
                        .resizable()
                        .scaledToFit()
                        .frame(width: geo.size.width, height: geo.size.height)
                } else {
                    VStack(spacing: 12) {
                        Image(systemName: "video.slash")
                            .font(.system(size: 40, weight: .light))
                            .foregroundStyle(.white.opacity(0.35))
                        Text(cam.isConnected ? "WAITING FOR CAMERA STREAM..." : "TAP CONNECT TO LINK PI HQ / CINEPI")
                            .font(.system(size: 12, weight: .semibold, design: .monospaced))
                            .foregroundStyle(.white.opacity(0.55))
                        Button("CONNECT  \(cam.endpointText)") {
                            cam.connect()
                        }
                        .buttonStyle(.borderedProminent)
                        .tint(.orange)
                    }
                }

                // Subtle 2.39:1 / 16:9 cinema frame guides when connected
                if cam.isConnected && !showCleanFeed {
                    Rectangle()
                        .strokeBorder(.white.opacity(0.14), lineWidth: 1)
                        .padding(.horizontal, 28)
                        .padding(.vertical, 18)
                        .allowsHitTesting(false)
                }

                if cam.status?.focusZoom == true {
                    VStack {
                        HStack {
                            Text("1:1 RAW FOCUS ZOOM")
                                .font(.system(size: 11, weight: .bold, design: .monospaced))
                                .foregroundStyle(.black)
                                .padding(.horizontal, 10).padding(.vertical, 4)
                                .background(Color.yellow, in: Capsule())
                                .padding(.leading, 16)
                                .padding(.top, 64)
                            Spacer()
                        }
                        Spacer()
                    }
                }
            }
            .contentShape(Rectangle())
            .onTapGesture(count: 2) {
                let next = (cam.status?.focusZoom ?? false) ? "0" : "1"
                cam.sendControl([("zoom", next)])
            }
            .onTapGesture(count: 1) {
                if activeDrawer != .none {
                    withAnimation(.easeOut(duration: 0.16)) { activeDrawer = .none }
                } else {
                    withAnimation(.easeOut(duration: 0.16)) { showCleanFeed.toggle() }
                }
            }
        }
        .ignoresSafeArea()
    }

    // MARK: - Top Blackmagic Telemetry Bar

    private var topBlackmagicBar: some View {
        HStack(spacing: 8) {
            // Connection LED + Endpoint
            telemetryPill(
                label: cam.isConnected ? "LINK" : "OFFLINE",
                value: cam.status?.width != nil ? "\(cam.status!.width)×\(cam.status!.height)" : "CONNECT",
                accent: cam.isConnected ? .green : .red,
                active: activeDrawer == .connect
            ) {
                toggleDrawer(.connect)
            }

            telemetryPill(label: "FPS", value: "\(fps)", accent: .white, active: false) {}

            telemetryPill(
                label: "SHUTTER",
                value: cam.status?.shutterFractionLabel ?? "180°",
                accent: .white,
                active: activeDrawer == .shutter
            ) {
                toggleDrawer(.shutter)
            }

            telemetryPill(
                label: "ISO",
                value: "\(cam.status?.isoEstimate ?? 100)",
                accent: .white,
                active: activeDrawer == .iso
            ) {
                toggleDrawer(.iso)
            }

            telemetryPill(
                label: "WB",
                value: "\(cam.status?.colourTemperatureK ?? 5600)K",
                accent: cam.status?.awbLocked == true ? .cyan : .white,
                active: false
            ) {
                let next = (cam.status?.awbLocked ?? false) ? "0" : "1"
                cam.sendControl([("awb_lock", next)])
            }

            telemetryPill(
                label: "CODEC",
                value: cam.status?.codec ?? "AN02",
                accent: .orange,
                active: activeDrawer == .codec
            ) {
                toggleDrawer(.codec)
            }

            telemetryPill(
                label: "FILM",
                value: cam.selectedLook.badge,
                accent: Color(hex: cam.selectedLook.accentHex),
                active: activeDrawer == .filmPack
            ) {
                toggleDrawer(.filmPack)
            }

            Spacer()

            // Blackmagic Timecode / Storage Counter
            HStack(spacing: 12) {
                if isRec {
                    HStack(spacing: 5) {
                        Circle().fill(.red).frame(width: 8, height: 8)
                        Text(formatTimecode(frames: cam.status?.recordedFrames ?? 0, fps: fps))
                            .font(.system(size: 14, weight: .bold, design: .monospaced))
                            .foregroundStyle(.red)
                    }
                } else {
                    Text(formatTimecode(frames: 0, fps: fps))
                        .font(.system(size: 13, weight: .semibold, design: .monospaced))
                        .foregroundStyle(.white.opacity(0.75))
                }

                VStack(alignment: .trailing, spacing: 1) {
                    Text("SSD")
                        .font(.system(size: 8, weight: .bold, design: .monospaced))
                        .foregroundStyle(.white.opacity(0.55))
                    Text(String(format: "%.0fm", cam.status?.estMinutesRemaining ?? 0))
                        .font(.system(size: 12, weight: .bold, design: .monospaced))
                        .foregroundStyle(.white)
                }
            }
            .padding(.horizontal, 12).padding(.vertical, 6)
            .background(.black.opacity(0.68), in: RoundedRectangle(cornerRadius: 8))
            .overlay(RoundedRectangle(cornerRadius: 8).strokeBorder(.white.opacity(0.14), lineWidth: 1))
        }
    }

    private func telemetryPill(label: String, value: String, accent: Color, active: Bool, action: @escaping () -> Void) -> some View {
        Button(action: action) {
            VStack(alignment: .leading, spacing: 1) {
                Text(label)
                    .font(.system(size: 8, weight: .bold, design: .monospaced))
                    .foregroundStyle(.white.opacity(0.55))
                Text(value)
                    .font(.system(size: 13, weight: .bold, design: .monospaced))
                    .foregroundStyle(active ? .black : accent)
            }
            .padding(.horizontal, 10).padding(.vertical, 5)
            .background(active ? Color.orange : Color.black.opacity(0.68), in: RoundedRectangle(cornerRadius: 8))
            .overlay(RoundedRectangle(cornerRadius: 8).strokeBorder(active ? Color.orange : .white.opacity(0.14), lineWidth: 1))
        }
        .buttonStyle(.plain)
    }

    // MARK: - Inline Blackmagic Quick-Select Drawers & Fuji Film-Pack Dial

    @ViewBuilder
    private var drawerOverlay: some View {
        switch activeDrawer {
        case .shutter:
            drawerShell(title: "SHUTTER ANGLE (\(fps) FPS)") {
                HStack(spacing: 8) {
                    ForEach([("AUTO", 0.0), ("45°", 45.0), ("90°", 90.0), ("144°", 144.0), ("172.8°", 172.8), ("180°", 180.0), ("360°", 360.0)], id: \.0) { lbl, deg in
                        pillChoice(lbl) {
                            let us = CinemaMath.shutterMicroseconds(angleDegrees: deg, fps: fps)
                            cam.sendControl([("shutter_us", "\(us)")])
                            activeDrawer = .none
                        }
                    }
                }
            }

        case .iso:
            drawerShell(title: "ISO / ANALOGUE GAIN") {
                HStack(spacing: 8) {
                    ForEach([("AUTO", 0.0), ("100", 1.0), ("200", 2.0), ("400", 4.0), ("800", 8.0), ("1600", 16.0)], id: \.0) { lbl, g in
                        pillChoice(lbl) {
                            cam.sendControl([("gain", String(format: "%.1f", g))])
                            activeDrawer = .none
                        }
                    }
                }
            }

        case .codec:
            drawerShell(title: "GVID RAW CODEC") {
                HStack(spacing: 8) {
                    ForEach([("AN02", "an02"), ("AN01", "an01"), ("BL01", "bl01"), ("VC-5", "vc5")], id: \.0) { lbl, code in
                        pillChoice(lbl, selected: cam.status?.codec.lowercased() == code) {
                            cam.sendControl([("codec", code)])
                            activeDrawer = .none
                        }
                    }
                }
            }

        case .filmPack:
            drawerShell(title: "FILM SIMULATION PACKS & 3D .CUBE LUT (LIVE GPU PREVIEW · RAW RECORDING UNTOUCHED)") {
                ScrollView(.horizontal, showsIndicators: false) {
                    HStack(spacing: 10) {
                        ForEach(cam.filmPacks) { pack in
                            let isSel = pack.id == cam.selectedLook.id
                            let accent = Color(hex: pack.accentHex)
                            Button {
                                cam.selectedLook = pack
                            } label: {
                                VStack(alignment: .leading, spacing: 4) {
                                    HStack {
                                        Text(pack.badge)
                                            .font(.system(size: 11, weight: .black, design: .monospaced))
                                            .foregroundStyle(isSel ? .black : accent)
                                            .padding(.horizontal, 6).padding(.vertical, 2)
                                            .background(isSel ? accent : accent.opacity(0.2), in: RoundedRectangle(cornerRadius: 4))
                                        Spacer()
                                        if isSel {
                                            Image(systemName: "checkmark.circle.fill")
                                                .font(.system(size: 11))
                                                .foregroundStyle(accent)
                                        }
                                    }
                                    Text(pack.name)
                                        .font(.system(size: 12, weight: .bold))
                                        .foregroundStyle(.white)
                                    Text(pack.subtitle)
                                        .font(.system(size: 9, weight: .medium, design: .monospaced))
                                        .foregroundStyle(.white.opacity(0.6))
                                }
                                .frame(width: 124, alignment: .leading)
                                .padding(9)
                                .background(isSel ? accent.opacity(0.22) : Color.white.opacity(0.06), in: RoundedRectangle(cornerRadius: 10))
                                .overlay(RoundedRectangle(cornerRadius: 10).strokeBorder(isSel ? accent : .white.opacity(0.14), lineWidth: isSel ? 1.5 : 1))
                            }
                            .buttonStyle(.plain)
                        }

                        // Import custom .cube 3D LUT
                        Button {
                            showCubeImporter = true
                        } label: {
                            VStack(spacing: 6) {
                                Image(systemName: "plus.circle")
                                    .font(.system(size: 18, weight: .semibold))
                                    .foregroundStyle(.cyan)
                                Text("IMPORT .CUBE")
                                    .font(.system(size: 10, weight: .bold, design: .monospaced))
                                    .foregroundStyle(.cyan)
                            }
                            .frame(width: 106, height: 64)
                            .background(Color.cyan.opacity(0.10), in: RoundedRectangle(cornerRadius: 10))
                            .overlay(RoundedRectangle(cornerRadius: 10).strokeBorder(Color.cyan.opacity(0.45), style: StrokeStyle(lineWidth: 1, dash: [4, 3])))
                        }
                        .buttonStyle(.plain)
                    }
                }
            }

        case .connect:
            drawerShell(title: "CAMERA CONNECTION (WI-FI / ETHERNET / USB-C)") {
                HStack(spacing: 8) {
                    TextField("192.168.16.67:8080", text: $cam.endpointText)
                        .textFieldStyle(.roundedBorder)
                        .font(.system(size: 12, design: .monospaced))
                        .frame(maxWidth: 220)
                    Button(cam.isConnected ? "RECONNECT" : "CONNECT") {
                        cam.connect()
                        activeDrawer = .none
                    }
                    .buttonStyle(.borderedProminent)
                    .tint(.orange)
                    ForEach(cam.discoveredHosts, id: \.self) { host in
                        pillChoice(host) {
                            cam.endpointText = host
                            cam.connect()
                            activeDrawer = .none
                        }
                    }
                }
            }

        case .none:
            EmptyView()
        }
    }

    private func drawerShell<Content: View>(title: String, @ViewBuilder content: () -> Content) -> some View {
        VStack(alignment: .leading, spacing: 8) {
            HStack {
                Text(title)
                    .font(.system(size: 9, weight: .bold, design: .monospaced))
                    .foregroundStyle(.white.opacity(0.6))
                Spacer()
                Button {
                    withAnimation(.easeOut(duration: 0.15)) { activeDrawer = .none }
                } label: {
                    Image(systemName: "xmark.circle.fill")
                        .foregroundStyle(.white.opacity(0.5))
                }
                .buttonStyle(.plain)
            }
            content()
        }
        .padding(12)
        .background(.black.opacity(0.84), in: RoundedRectangle(cornerRadius: 12))
        .overlay(RoundedRectangle(cornerRadius: 12).strokeBorder(.white.opacity(0.16), lineWidth: 1))
    }

    private func pillChoice(_ title: String, selected: Bool = false, action: @escaping () -> Void) -> some View {
        Button(action: action) {
            Text(title)
                .font(.system(size: 12, weight: .bold, design: .monospaced))
                .foregroundStyle(selected ? .black : .white)
                .padding(.horizontal, 12).padding(.vertical, 6)
                .background(selected ? Color.orange : Color.white.opacity(0.10), in: Capsule())
        }
        .buttonStyle(.plain)
    }

    // MARK: - Right Blackmagic Transport Rail

    private var rightTransportRail: some View {
        VStack(spacing: 16) {
            // Iconic Blackmagic Circular Red Record Button
            Button {
                cam.sendControl([("rec", isRec ? "0" : "1")])
            } label: {
                ZStack {
                    Circle()
                        .strokeBorder(.white.opacity(0.85), lineWidth: 3)
                        .frame(width: 64, height: 64)
                    if isRec {
                        RoundedRectangle(cornerRadius: 6)
                            .fill(Color.red)
                            .frame(width: 26, height: 26)
                            .shadow(color: .red.opacity(0.7), radius: 8)
                    } else {
                        Circle()
                            .fill(Color.red)
                            .frame(width: 48, height: 48)
                    }
                }
            }
            .buttonStyle(.plain)

            railIconButton(
                icon: "plus.magnifyingglass",
                label: "1:1",
                active: cam.status?.focusZoom == true
            ) {
                let next = (cam.status?.focusZoom ?? false) ? "0" : "1"
                cam.sendControl([("zoom", next)])
            }

            railIconButton(
                icon: "camera.filters",
                label: cam.selectedLook.badge,
                active: activeDrawer == .filmPack || cam.selectedLook.cubeData != nil
            ) {
                toggleDrawer(.filmPack)
            }

            railIconButton(
                icon: "film.stack",
                label: "\(cam.takes.count)",
                active: showTakesSheet
            ) {
                Task { await cam.refreshTakes() }
                showTakesSheet = true
            }
        }
        .padding(.vertical, 12).padding(.horizontal, 8)
        .background(.black.opacity(0.55), in: RoundedRectangle(cornerRadius: 18))
        .overlay(RoundedRectangle(cornerRadius: 18).strokeBorder(.white.opacity(0.12), lineWidth: 1))
    }

    private func railIconButton(icon: String, label: String, active: Bool, action: @escaping () -> Void) -> some View {
        Button(action: action) {
            VStack(spacing: 3) {
                Image(systemName: icon)
                    .font(.system(size: 17, weight: .semibold))
                    .foregroundStyle(active ? .orange : .white)
                Text(label)
                    .font(.system(size: 9, weight: .bold, design: .monospaced))
                    .foregroundStyle(active ? .orange : .white.opacity(0.8))
            }
            .frame(width: 46, height: 44)
            .background(active ? Color.orange.opacity(0.18) : Color.white.opacity(0.08), in: RoundedRectangle(cornerRadius: 10))
        }
        .buttonStyle(.plain)
    }

    // MARK: - Bottom Floating Scope & Monitor Assist Dock

    private var bottomDock: some View {
        HStack(alignment: .bottom, spacing: 10) {
            // Compact floating Waveform / Histogram scope (tap to switch)
            VStack(alignment: .leading, spacing: 3) {
                HStack {
                    Text(showWaveform ? "WAVEFORM" : "RGB HIST")
                        .font(.system(size: 8, weight: .bold, design: .monospaced))
                        .foregroundStyle(.white.opacity(0.65))
                    Spacer()
                    Text(String(format: "F %.1f", cam.status?.focusScore ?? 0))
                        .font(.system(size: 8, weight: .bold, design: .monospaced))
                        .foregroundStyle(.green)
                }
                if let s = cam.status {
                    ScopeCanvasView(status: s, showWaveform: $showWaveform)
                        .frame(width: 175, height: 56)
                } else {
                    Color.white.opacity(0.05)
                        .frame(width: 175, height: 56)
                        .clipShape(RoundedRectangle(cornerRadius: 4))
                }
            }
            .padding(8)
            .background(.black.opacity(0.72), in: RoundedRectangle(cornerRadius: 10))
            .overlay(RoundedRectangle(cornerRadius: 10).strokeBorder(.white.opacity(0.14), lineWidth: 1))
            .onTapGesture { showWaveform.toggle() }

            // Monitoring Assist Pills
            HStack(spacing: 6) {
                assistPill("PEAK", active: cam.status?.peaking == true) {
                    cam.sendControl([("peaking", (cam.status?.peaking ?? false) ? "0" : "1")])
                }
                assistPill("FALSE", active: cam.status?.falseColor == true) {
                    cam.sendControl([("false_color", (cam.status?.falseColor ?? false) ? "0" : "1")])
                }
                assistPill("ZEBRA", active: cam.status?.zebras == true) {
                    cam.sendControl([("zebras", (cam.status?.zebras ?? false) ? "0" : "1")])
                }
                assistPill("5-ZONE", active: showFiveZones) {
                    showFiveZones.toggle()
                }
                assistPill("ETTR", active: cam.status?.ettr == true) {
                    cam.sendControl([("ettr", (cam.status?.ettr ?? false) ? "0" : "1")])
                }
                let curView = (cam.status?.viewMode ?? "filmic").lowercased()
                assistPill(curView.uppercased(), active: curView != "rec709") {
                    let next = (curView == "filmic") ? "logc" : (curView == "logc" ? "rec709" : "filmic")
                    cam.sendControl([("view", next)])
                }
            }
            .padding(6)
            .background(.black.opacity(0.68), in: RoundedRectangle(cornerRadius: 10))
            .overlay(RoundedRectangle(cornerRadius: 10).strokeBorder(.white.opacity(0.14), lineWidth: 1))

            Spacer()
        }
    }

    private func assistPill(_ title: String, active: Bool, action: @escaping () -> Void) -> some View {
        Button(action: action) {
            Text(title)
                .font(.system(size: 10, weight: .bold, design: .monospaced))
                .foregroundStyle(active ? .black : .white.opacity(0.85))
                .padding(.horizontal, 9).padding(.vertical, 6)
                .background(active ? Color.orange : Color.white.opacity(0.08), in: RoundedRectangle(cornerRadius: 6))
        }
        .buttonStyle(.plain)
    }

    // MARK: - 5-Zone Overlay & Takes Sheet

    private func fiveZoneOverlay(zones: [Double], balance: Double) -> some View {
        let maxZ = max(0.01, zones.max() ?? 1.0)
        return VStack {
            HStack {
                zoneBadge("TL", zones[0], maxZ)
                Spacer()
                zoneBadge("TR", zones[1], maxZ)
            }
            Spacer()
            zoneBadge("CTR · BAL \(Int(balance * 100))%", zones[2], maxZ)
            Spacer()
            HStack {
                zoneBadge("BL", zones[3], maxZ)
                Spacer()
                zoneBadge("BR", zones[4], maxZ)
            }
        }
        .padding(56)
        .allowsHitTesting(false)
    }

    private func zoneBadge(_ label: String, _ score: Double, _ maxZ: Double) -> some View {
        let color: Color = score >= maxZ * 0.85 ? .green : (score >= maxZ * 0.60 ? .yellow : .red)
        return Text("\(label) \(String(format: "%.1f", score))")
            .font(.system(size: 11, weight: .bold, design: .monospaced))
            .foregroundStyle(color)
            .padding(.horizontal, 8).padding(.vertical, 4)
            .background(.black.opacity(0.75), in: RoundedRectangle(cornerRadius: 6))
            .overlay(RoundedRectangle(cornerRadius: 6).strokeBorder(color.opacity(0.7), lineWidth: 1))
    }

    private var takesSheet: some View {
        VStack(alignment: .leading, spacing: 12) {
            HStack {
                Text("RECORDED .GVID TAKES")
                    .font(.system(size: 13, weight: .bold, design: .monospaced))
                Spacer()
                Button("REFRESH") { Task { await cam.refreshTakes() } }
                Button("DONE") { showTakesSheet = false }
            }
            Divider()
            if cam.takes.isEmpty {
                Text("No takes found on camera SSD.")
                    .foregroundStyle(.secondary)
                    .padding(.vertical, 20)
            } else {
                List(cam.takes, id: \.name) { take in
                    HStack {
                        VStack(alignment: .leading, spacing: 2) {
                            Text(take.name).font(.system(size: 12, weight: .semibold, design: .monospaced))
                            Text(String(format: "%.1f MB", take.sizeMB)).font(.system(size: 10, design: .monospaced)).foregroundStyle(.secondary)
                        }
                        Spacer()
                        Button("Download") {
                            downloadMessage = "Downloading \(take.name)..."
                            Task {
                                do {
                                    let dest = FileManager.default.urls(for: .downloadsDirectory, in: .userDomainMask).first ?? FileManager.default.temporaryDirectory
                                    let saved = try await cam.downloadTake(take, to: dest)
                                    downloadMessage = "Saved: \(saved.lastPathComponent)"
                                } catch {
                                    downloadMessage = "Failed: \(error.localizedDescription)"
                                }
                            }
                        }
                        .buttonStyle(.borderedProminent)
                        .tint(.orange)
                    }
                }
            }
        }
        .padding(16)
        .frame(minWidth: 420, minHeight: 340)
    }

    private func toggleDrawer(_ d: ActiveDrawer) {
        withAnimation(.easeOut(duration: 0.16)) {
            activeDrawer = (activeDrawer == d) ? .none : d
        }
    }

    private func formatTimecode(frames: Int, fps: Int) -> String {
        let f = max(1, fps)
        let ff = frames % f
        let totalSec = frames / f
        let ss = totalSec % 60
        let mm = (totalSec / 60) % 60
        let hh = totalSec / 3600
        return String(format: "%02d:%02d:%02d:%02d", hh, mm, ss, ff)
    }
}

private extension Color {
    init(hex: UInt32) {
        let r = Double((hex >> 16) & 0xFF) / 255.0
        let g = Double((hex >> 8) & 0xFF) / 255.0
        let b = Double(hex & 0xFF) / 255.0
        self.init(red: r, green: g, blue: b)
    }
}
