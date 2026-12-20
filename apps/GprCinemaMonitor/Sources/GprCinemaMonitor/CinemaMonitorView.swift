// SPDX-License-Identifier: Apache-2.0 OR MIT
import GprCinemaCore
import SwiftUI
import UniformTypeIdentifiers

private enum ActiveDrawer: Equatable {
    case none
    case cameras
    case resolution
    case fps
    case shutter
    case iso
    case wb
    case lens
    case codec
    case filmPack
    case guides
}

private enum AspectGuide: String, CaseIterable, Identifiable {
    case openGate = "OPEN GATE"
    case scope239 = "2.39:1"
    case flat185 = "1.85:1"
    case uhd169 = "16:9"
    case open43 = "4:3"
    case vertical916 = "9:16"
    case off = "OFF"

    var id: String { rawValue }

    var ratio: CGFloat? {
        switch self {
        case .openGate, .off: return nil
        case .scope239: return 2.39
        case .flat185: return 1.85
        case .uhd169: return 16.0 / 9.0
        case .open43: return 4.0 / 3.0
        case .vertical916: return 9.0 / 16.0
        }
    }
}

public struct CinemaMonitorView: View {
    @ObservedObject var cam: CameraConnection
    @State private var activeDrawer: ActiveDrawer = .none
    @State private var aspectGuide: AspectGuide = .scope239
    @State private var showThirds: Bool = false
    @State private var showCrosshair: Bool = false
    @State private var showCleanFeed: Bool = false
    @State private var showFiveZones: Bool = false
    @State private var scopeMode: ScopeMode = .simpleHist
    @StateObject private var scopeEngine = LiveScopeEngine()
    @State private var expandScope: Bool = false
    @State private var showTakesSheet: Bool = false
    @State private var showSettingsSheet: Bool = false
    @State private var showCubeImporter: Bool = false
    @State private var toastText: String?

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

            // 2. Pro Red Recording Tally Border (visible from 6 feet away)
            if isRec {
                RoundedRectangle(cornerRadius: 4)
                    .strokeBorder(Color.red, lineWidth: 3.5)
                    .ignoresSafeArea()
                    .allowsHitTesting(false)
            }

            // 3. 5-Zone Corner Focus / Tilt Overlay
            if showFiveZones, let zones = cam.status?.focusZones, zones.count == 5 {
                fiveZoneOverlay(zones: zones, balance: cam.status?.focusBalance ?? 0)
            }

            // 4. Blackmagic-Style Edge HUD
            if !showCleanFeed {
                VStack(spacing: 0) {
                    topBlackmagicBar
                        .padding(.horizontal, 12)
                        .padding(.top, 8)

                    if activeDrawer != .none {
                        drawerOverlay
                            .padding(.top, 8)
                            .padding(.horizontal, 12)
                            .transition(.opacity.combined(with: .move(edge: .top)))
                    }

                    Spacer()

                    bottomDock
                        .padding(.horizontal, 12)
                        .padding(.bottom, 10)
                }

                // Right-edge Blackmagic Transport Rail
                HStack {
                    Spacer()
                    rightTransportRail
                        .padding(.trailing, 12)
                }
            } else {
                // Dedicated clean-feed restore button (no accidental single-tap traps)
                VStack {
                    HStack {
                        Spacer()
                        Button {
                            withAnimation(.easeOut(duration: 0.16)) { showCleanFeed = false }
                        } label: {
                            Label("SHOW HUD", systemImage: "eye")
                                .font(.system(size: 10, weight: .bold, design: .monospaced))
                                .foregroundStyle(.white.opacity(0.75))
                                .padding(.horizontal, 10).padding(.vertical, 6)
                                .background(.black.opacity(0.55), in: Capsule())
                        }
                        .buttonStyle(.plain)
                        .padding(14)
                    }
                    Spacer()
                }
            }

            if let msg = toastText ?? cam.lastError {
                VStack {
                    Spacer()
                    Text(msg)
                        .font(.system(size: 11, weight: .medium, design: .monospaced))
                        .foregroundStyle(.white)
                        .padding(.horizontal, 12).padding(.vertical, 6)
                        .background(.black.opacity(0.85), in: Capsule())
                        .padding(.bottom, 86)
                }
                .allowsHitTesting(false)
            }
        }
        .preferredColorScheme(.dark)
        .onAppear {
            if !cam.isConnected {
                cam.scanAndAutoConnect()
            }
        }
        .sheet(isPresented: $showTakesSheet) {
            takesSheet
        }
        .sheet(isPresented: $showSettingsSheet) {
            settingsSheet
        }
        .fileImporter(
            isPresented: $showCubeImporter,
            allowedContentTypes: [UTType(filenameExtension: "cube") ?? .plainText, .plainText],
            allowsMultipleSelection: false
        ) { result in
            if case .success(let urls) = result, let url = urls.first {
                cam.importCubeLUT(from: url)
                showToast("Loaded LUT: \(cam.selectedLook.name)")
            }
        }
        // Hidden macOS Keyboard Shortcuts (Space REC, Z Zoom, L LUT Bypass, H Clean Feed, Esc)
        .background(keyboardShortcutsLayer)
    }

    @ViewBuilder
    private var keyboardShortcutsLayer: some View {
        #if os(macOS)
        Group {
            Button("") { cam.sendControl([("rec", isRec ? "0" : "1")]) }
                .keyboardShortcut(.space, modifiers: [])
            Button("") {
                let next = (cam.status?.focusZoom ?? false) ? "0" : "1"
                cam.sendControl([("zoom", next)])
            }
            .keyboardShortcut("z", modifiers: [])
            Button("") {
                cam.isLookBypassed.toggle()
                showToast(cam.isLookBypassed ? "LUT BYPASSED (RAW/FILMIC)" : "LUT ACTIVE: \(cam.selectedLook.name)")
            }
            .keyboardShortcut("l", modifiers: [])
            Button("") {
                withAnimation(.easeOut(duration: 0.16)) { showCleanFeed.toggle() }
            }
            .keyboardShortcut("h", modifiers: [])
            Button("") {
                withAnimation(.easeOut(duration: 0.15)) { activeDrawer = .none }
            }
            .keyboardShortcut(.escape, modifiers: [])
        }
        .opacity(0)
        .frame(width: 0, height: 0)
        #else
        EmptyView()
        #endif
    }

    // MARK: - Live Feed & Calm Camera Radar Empty State

    private var liveFeedLayer: some View {
        GeometryReader { geo in
            ZStack {
                if let img = cam.displayFrame ?? cam.latestFrame {
                    Image(decorative: img, scale: 1.0)
                        .resizable()
                        .scaledToFit()
                        .frame(width: geo.size.width, height: geo.size.height)

                    // True aspect-ratio cinema matte & composition guides (Thirds/Crosshair work even in Open Gate / OFF!)
                    if aspectGuide.ratio != nil || showThirds || showCrosshair {
                        aspectGuideOverlay(
                            containerSize: geo.size,
                            videoAspect: CGFloat(img.width) / max(1, CGFloat(img.height)),
                            guideRatio: aspectGuide.ratio
                        )
                    }
                } else {
                    cameraRadarEmptyState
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
                // Single tap ONLY dismisses drawers — never accidentally hides the HUD mid-take!
                if activeDrawer != .none {
                    withAnimation(.easeOut(duration: 0.15)) { activeDrawer = .none }
                }
            }
        }
        .ignoresSafeArea()
    }

    private var cameraRadarEmptyState: some View {
        VStack(spacing: 16) {
            ZStack {
                Circle()
                    .strokeBorder(Color.orange.opacity(0.25), lineWidth: 1.5)
                    .frame(width: 84, height: 84)
                Image(systemName: cam.isScanning ? "dot.radiowaves.left.and.right" : "video")
                    .font(.system(size: 32, weight: .light))
                    .foregroundStyle(.orange)
            }

            VStack(spacing: 5) {
                Text(cam.isScanning ? "Searching for Cinema Camera…" : "No Camera Connected")
                    .font(.system(size: 16, weight: .bold))
                    .foregroundStyle(.white)
                Text("Plug in via USB-C or join your camera's local network.")
                    .font(.system(size: 12))
                    .foregroundStyle(.white.opacity(0.6))
            }

            if !cam.discoveredCameras.isEmpty {
                VStack(spacing: 8) {
                    ForEach(cam.discoveredCameras) { found in
                        Button {
                            cam.connect(to: found)
                        } label: {
                            HStack(spacing: 10) {
                                Image(systemName: found.transport == .usb ? "cable.connector" : "wifi")
                                    .foregroundStyle(.orange)
                                VStack(alignment: .leading, spacing: 2) {
                                    Text(found.displayName)
                                        .font(.system(size: 13, weight: .bold))
                                        .foregroundStyle(.white)
                                    Text("\(found.transport.rawValue) · \(found.modelHint)")
                                        .font(.system(size: 10, design: .monospaced))
                                        .foregroundStyle(.white.opacity(0.65))
                                }
                                Spacer()
                                Text("CONNECT")
                                    .font(.system(size: 10, weight: .bold, design: .monospaced))
                                    .foregroundStyle(.black)
                                    .padding(.horizontal, 10).padding(.vertical, 5)
                                    .background(Color.orange, in: Capsule())
                            }
                            .padding(.horizontal, 14).padding(.vertical, 10)
                            .frame(maxWidth: 340)
                            .background(.white.opacity(0.08), in: RoundedRectangle(cornerRadius: 12))
                        }
                        .buttonStyle(.plain)
                    }
                }
            }

            HStack(spacing: 12) {
                Button {
                    cam.scanAndAutoConnect()
                } label: {
                    Label(cam.isScanning ? "Scanning…" : "Scan Again", systemImage: "arrow.clockwise")
                        .font(.system(size: 12, weight: .semibold))
                }
                .buttonStyle(.borderedProminent)
                .tint(.orange)
                .disabled(cam.isScanning)

                Button {
                    showSettingsSheet = true
                } label: {
                    Text("Manual IP…")
                        .font(.system(size: 12, weight: .medium))
                        .foregroundStyle(.white.opacity(0.75))
                }
                .buttonStyle(.bordered)
            }
        }
        .padding(24)
    }

    // MARK: - Top Blackmagic Telemetry Bar (Horizontally Scrollable on Compact iPhone)

    private var topBlackmagicBar: some View {
        HStack(spacing: 8) {
            ScrollView(.horizontal, showsIndicators: false) {
                HStack(spacing: 7) {
                    telemetryPill(
                        label: cam.isConnected ? (cam.activeCamera?.transport.rawValue.uppercased() ?? "CAM") : "SEARCH",
                        value: cam.isConnected ? (cam.activeCamera?.displayName ?? "PI HQ") : (cam.isScanning ? "SCAN…" : "OFFLINE"),
                        accent: cam.isConnected ? .green : .orange,
                        active: activeDrawer == .cameras
                    ) {
                        toggleDrawer(.cameras)
                    }

                    telemetryPill(
                        label: "RES",
                        value: cam.status.map { "\($0.width)×\($0.height)" } ?? "2028×1520",
                        accent: .white,
                        active: activeDrawer == .resolution
                    ) {
                        toggleDrawer(.resolution)
                    }

                    telemetryPill(
                        label: "FPS",
                        value: "\(fps)",
                        accent: .white,
                        active: activeDrawer == .fps
                    ) {
                        toggleDrawer(.fps)
                    }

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
                        label: cam.status?.awbLocked == true ? "WB MAN" : "WB AWB",
                        value: "\(cam.status?.colourTemperatureK ?? 5600)K",
                        accent: cam.status?.awbLocked == true ? .cyan : .white,
                        active: activeDrawer == .wb
                    ) {
                        toggleDrawer(.wb)
                    }

                    telemetryPill(
                        label: "LENS",
                        value: cam.status?.lens ?? "16mm f/1.4",
                        accent: .white,
                        active: activeDrawer == .lens
                    ) {
                        toggleDrawer(.lens)
                    }

                    telemetryPill(
                        label: "CODEC",
                        value: cam.status?.codec ?? "AN03",
                        accent: .orange,
                        active: activeDrawer == .codec
                    ) {
                        toggleDrawer(.codec)
                    }

                    telemetryPill(
                        label: cam.isLookBypassed ? "LUT OFF" : "FILM",
                        value: cam.isLookBypassed ? "RAW" : cam.selectedLook.badge,
                        accent: cam.isLookBypassed ? .white.opacity(0.6) : Color(hex: cam.selectedLook.accentHex),
                        active: activeDrawer == .filmPack
                    ) {
                        toggleDrawer(.filmPack)
                    }
                }
            }

            // Timecode + SSD + Settings Gear
            HStack(spacing: 10) {
                HStack(spacing: 5) {
                    if isRec {
                        Circle().fill(.red).frame(width: 8, height: 8)
                    }
                    Text(formatTimecode(frames: isRec ? (cam.status?.recordedFrames ?? 0) : 0, fps: fps))
                        .font(.system(size: 13, weight: .bold, design: .monospaced))
                        .foregroundStyle(isRec ? .red : .white.opacity(0.85))
                }

                VStack(alignment: .trailing, spacing: 1) {
                    Text("SSD")
                        .font(.system(size: 8, weight: .bold, design: .monospaced))
                        .foregroundStyle(.white.opacity(0.55))
                    Text(String(format: "%.0fm", cam.status?.estMinutesRemaining ?? 0))
                        .font(.system(size: 11, weight: .bold, design: .monospaced))
                        .foregroundStyle(.white)
                }

                Button {
                    showSettingsSheet = true
                } label: {
                    Image(systemName: "gearshape")
                        .font(.system(size: 13, weight: .semibold))
                        .foregroundStyle(.white.opacity(0.8))
                        .frame(width: 28, height: 28)
                }
                .buttonStyle(.plain)
            }
            .padding(.horizontal, 10).padding(.vertical, 5)
            .background(.black.opacity(0.68), in: RoundedRectangle(cornerRadius: 8))
            .overlay(RoundedRectangle(cornerRadius: 8).strokeBorder(.white.opacity(0.14), lineWidth: 1))
        }
    }

    private func telemetryStatus(label: String, value: String) -> some View {
        VStack(alignment: .leading, spacing: 1) {
            Text(label)
                .font(.system(size: 8, weight: .bold, design: .monospaced))
                .foregroundStyle(.white.opacity(0.5))
            Text(value)
                .font(.system(size: 13, weight: .bold, design: .monospaced))
                .foregroundStyle(.white.opacity(0.9))
        }
        .padding(.horizontal, 9).padding(.vertical, 5)
        .background(Color.black.opacity(0.55), in: RoundedRectangle(cornerRadius: 8))
        .overlay(RoundedRectangle(cornerRadius: 8).strokeBorder(.white.opacity(0.10), lineWidth: 1))
    }

    private func telemetryPill(label: String, value: String, accent: Color, active: Bool, action: @escaping () -> Void) -> some View {
        Button(action: action) {
            VStack(alignment: .leading, spacing: 1) {
                Text(label)
                    .font(.system(size: 8, weight: .bold, design: .monospaced))
                    .foregroundStyle(active ? .black.opacity(0.75) : .white.opacity(0.55))
                Text(value)
                    .font(.system(size: 13, weight: .bold, design: .monospaced))
                    .foregroundStyle(active ? .black : accent)
                    .lineLimit(1)
            }
            .padding(.horizontal, 10).padding(.vertical, 6)
            .frame(minHeight: 38)
            .background(active ? Color.orange : Color.black.opacity(0.68), in: RoundedRectangle(cornerRadius: 8))
            .overlay(RoundedRectangle(cornerRadius: 8).strokeBorder(active ? Color.orange : .white.opacity(0.14), lineWidth: 1))
        }
        .buttonStyle(.plain)
    }

    // MARK: - Inline Blackmagic Quick-Select Drawers & Fuji Film-Pack Dial

    @ViewBuilder
    private var drawerOverlay: some View {
        switch activeDrawer {
        case .cameras:
            drawerShell(title: "DISCOVERED CAMERAS (AUTO-DISCOVERY VIA USB-C & BONJOUR)") {
                HStack(spacing: 10) {
                    if cam.discoveredCameras.isEmpty {
                        Text(cam.isScanning ? "Scanning for cameras…" : "No cameras found yet.")
                            .font(.system(size: 12, design: .monospaced))
                            .foregroundStyle(.white.opacity(0.65))
                    } else {
                        ForEach(cam.discoveredCameras) { found in
                            let isCur = cam.activeCamera?.id == found.id && cam.isConnected
                            Button {
                                cam.connect(to: found)
                                activeDrawer = .none
                            } label: {
                                HStack(spacing: 8) {
                                    Image(systemName: found.transport == .usb ? "cable.connector" : "wifi")
                                        .foregroundStyle(isCur ? .black : .orange)
                                    VStack(alignment: .leading, spacing: 1) {
                                        Text(found.displayName)
                                            .font(.system(size: 12, weight: .bold))
                                            .foregroundStyle(isCur ? .black : .white)
                                        Text(found.transport.rawValue)
                                            .font(.system(size: 9, design: .monospaced))
                                            .foregroundStyle(isCur ? .black.opacity(0.7) : .white.opacity(0.6))
                                    }
                                }
                                .padding(.horizontal, 12).padding(.vertical, 8)
                                .background(isCur ? Color.green : Color.white.opacity(0.10), in: RoundedRectangle(cornerRadius: 8))
                            }
                            .buttonStyle(.plain)
                        }
                    }

                    Spacer()

                    pillChoice(cam.isScanning ? "SCANNING…" : "RESCAN") {
                        cam.scanAndAutoConnect()
                    }
                    pillChoice("MANUAL IP…") {
                        activeDrawer = .none
                        showSettingsSheet = true
                    }
                }
            }

        case .resolution:
            drawerShell(title: "SENSOR RESOLUTION & READOUT MODE (RECONFIGURES CAMERA IN ~1s)") {
                HStack(spacing: 8) {
                    let curW = cam.status?.width ?? 2028
                    let curH = cam.status?.height ?? 1520
                    ForEach([
                        ("2K OPEN GATE (2028×1520)", 2028, 1520),
                        ("2K 16:9 50P (2028×1080)", 2028, 1080),
                        ("4K 12MP 10P (4056×3040)", 4056, 3040),
                    ], id: \.0) { lbl, rw, rh in
                        pillChoice(lbl, selected: curW == rw && curH == rh) {
                            cam.sendControl([("res", "\(rw)x\(rh)")])
                            showToast("Switching sensor to \(rw)×\(rh)…")
                            activeDrawer = .none
                        }
                    }
                }
            }

        case .fps:
            drawerShell(title: "PROJECT FRAME RATE (LIVE SENSOR TIMING)") {
                HStack(spacing: 8) {
                    let maxFps = (cam.status?.width ?? 2028) > 2400 ? 10 : ((cam.status?.height ?? 1520) <= 1080 ? 50 : 35)
                    let rates = maxFps <= 10 ? [5, 10] : (maxFps >= 50 ? [24, 25, 30, 48, 50] : [24, 25, 30])
                    ForEach(rates, id: \.self) { rate in
                        pillChoice("\(rate) FPS", selected: fps == rate) {
                            cam.sendControl([("fps", "\(rate)")])
                            showToast("Frame rate set to \(rate) fps")
                            activeDrawer = .none
                        }
                    }
                }
            }

        case .guides:
            drawerShell(title: "CINEMA ASPECT-RATIO GUIDES & COMPOSITION OVERLAYS") {
                HStack(spacing: 7) {
                    ForEach(AspectGuide.allCases) { g in
                        pillChoice(g.rawValue, selected: aspectGuide == g) {
                            aspectGuide = g
                        }
                    }
                    Divider().frame(height: 18)
                    pillChoice("3×3 THIRDS", selected: showThirds) { showThirds.toggle() }
                    pillChoice("CROSSHAIR", selected: showCrosshair) { showCrosshair.toggle() }
                }
            }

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
            drawerShell(title: "ISO / ANALOGUE GAIN (1/3-STOP INCREMENTS)") {
                ScrollView(.horizontal, showsIndicators: false) {
                    HStack(spacing: 7) {
                        ForEach([
                            ("AUTO", 0.0), ("100", 1.0), ("160", 1.6), ("200", 2.0), ("320", 3.2),
                            ("400", 4.0), ("640", 6.4), ("800", 8.0), ("1250", 12.5), ("1600", 16.0),
                        ], id: \.0) { lbl, g in
                            pillChoice(lbl) {
                                cam.sendControl([("gain", String(format: "%.2f", g))])
                                activeDrawer = .none
                            }
                        }
                    }
                }
            }

        case .wb:
            drawerShell(title: "WHITE BALANCE (KELVIN PRESETS · NON-DESTRUCTIVE IN RAW)") {
                ScrollView(.horizontal, showsIndicators: false) {
                    HStack(spacing: 7) {
                        pillChoice("AWB", selected: cam.status?.awbLocked == false) {
                            cam.sendControl([("wb_k", "0")])
                            showToast("Auto White Balance")
                            activeDrawer = .none
                        }
                        pillChoice("LOCK", selected: cam.status?.awbLocked == true) {
                            cam.sendControl([("awb_lock", "1")])
                            showToast("White Balance Locked")
                            activeDrawer = .none
                        }
                        ForEach([
                            ("2800K", 2800), ("3200K", 3200), ("4300K", 4300),
                            ("5600K", 5600), ("6500K", 6500), ("7500K", 7500),
                        ], id: \.1) { lbl, k in
                            pillChoice(lbl) {
                                cam.sendControl([("wb_k", "\(k)")])
                                showToast("WB set to \(k)K")
                                activeDrawer = .none
                            }
                        }
                    }
                }
            }

        case .lens:
            let sensorName = cam.status?.sensorModel ?? "Sony IMX477 (12.3MP)"
            let curLens = cam.status?.lens ?? "16mm f/1.4"
            let curFstop = cam.status?.fstop ?? "1.4"
            let corrOn = cam.status?.psfIntent ?? true
            drawerShell(title: "LENS ANNOTATION & CORRECTION  ·  SENSOR: \(sensorName.uppercased())") {
                VStack(alignment: .leading, spacing: 8) {
                    ScrollView(.horizontal, showsIndicators: false) {
                        HStack(spacing: 7) {
                            ForEach(["6mm f/1.2", "16mm f/1.4", "25mm f/1.4", "35mm f/1.6", "50mm f/1.8"], id: \.self) { l in
                                pillChoice(l, selected: curLens == l) {
                                    cam.sendControl([("lens", l)])
                                    showToast("Lens tagged in .gvid: \(l)")
                                }
                            }
                            pillChoice(corrOn ? "LENS CORRECTION: ON" : "LENS CORRECTION: OFF", selected: corrOn) {
                                cam.sendControl([("psf", corrOn ? "0" : "1")])
                                showToast(corrOn ? "Lens correction tag OFF" : "Lens correction tag ON")
                            }
                        }
                    }
                    HStack(spacing: 6) {
                        Text("APERTURE:")
                            .font(.system(size: 9, weight: .bold, design: .monospaced))
                            .foregroundStyle(.white.opacity(0.55))
                        ForEach(["1.4", "2.0", "2.8", "4.0", "5.6", "8.0", "11"], id: \.self) { f in
                            pillChoice("f/\(f)", selected: curFstop == f) {
                                cam.sendControl([("fstop", f)])
                            }
                        }
                        Spacer()
                        Text("Applies calibrated distortion, shading & optical sharpness in post (RAW untouched).")
                            .font(.system(size: 9))
                            .foregroundStyle(.white.opacity(0.5))
                    }
                }
            }

        case .codec:
            drawerShell(title: "GVID RAW CODEC") {
                VStack(alignment: .leading, spacing: 8) {
                    HStack(spacing: 8) {
                        ForEach([("AN03", "an03"), ("AN02", "an02"), ("AN01", "an01"), ("BL01", "bl01"), ("VC-5", "vc5")], id: \.0) { lbl, code in
                            pillChoice(lbl, selected: cam.status?.codec.lowercased() == code) {
                                cam.sendControl([("codec", code)])
                                activeDrawer = .none
                            }
                        }
                    }
                    if (cam.status?.codec.lowercased() ?? "an03") == "an03" {
                        Text("AN03 CHROMA / RATIO (CAQ)")
                            .font(.system(size: 9, weight: .bold, design: .monospaced))
                            .foregroundColor(.secondary)
                        HStack(spacing: 8) {
                            let curCaq = (cam.status?.caq ?? "off").lowercased()
                            ForEach([("4:4:4 (OFF)", "off"), ("MED (~10:1)", "medium"), ("4:2:0 (~13:1)", "high")], id: \.0) { lbl, mode in
                                pillChoice(lbl, selected: curCaq == mode) {
                                    cam.sendControl([("caq", mode)])
                                    activeDrawer = .none
                                }
                            }
                        }
                    }
                }
            }

        case .filmPack:
            drawerShell(title: "FILM SIMULATION PACKS & 3D .CUBE LUT (GPU PREVIEW · RAW RECORDING UNTOUCHED)") {
                VStack(alignment: .leading, spacing: 8) {
                    HStack(spacing: 8) {
                        pillChoice(cam.isLookBypassed ? "A/B: BYPASSED (TAP TO ENABLE)" : "A/B: LUT ACTIVE (TAP TO BYPASS)",
                                   selected: cam.isLookBypassed) {
                            cam.isLookBypassed.toggle()
                        }
                        Spacer()
                        Text("Shortcut: L")
                            .font(.system(size: 9, design: .monospaced))
                            .foregroundStyle(.white.opacity(0.45))
                    }

                    ScrollView(.horizontal, showsIndicators: false) {
                        HStack(spacing: 10) {
                            ForEach(cam.filmPacks) { pack in
                                let isSel = pack.id == cam.selectedLook.id && !cam.isLookBypassed
                                let accent = Color(hex: pack.accentHex)
                                Button {
                                    cam.isLookBypassed = false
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
        .background(.black.opacity(0.86), in: RoundedRectangle(cornerRadius: 12))
        .overlay(RoundedRectangle(cornerRadius: 12).strokeBorder(.white.opacity(0.16), lineWidth: 1))
    }

    private func pillChoice(_ title: String, selected: Bool = false, action: @escaping () -> Void) -> some View {
        Button(action: action) {
            Text(title)
                .font(.system(size: 11, weight: .bold, design: .monospaced))
                .foregroundStyle(selected ? .black : .white)
                .padding(.horizontal, 12).padding(.vertical, 8)
                .background(selected ? Color.orange : Color.white.opacity(0.10), in: Capsule())
        }
        .buttonStyle(.plain)
    }

    // MARK: - Right Blackmagic Transport Rail

    private var rightTransportRail: some View {
        VStack(spacing: 12) {
            Button {
                cam.sendControl([("rec", isRec ? "0" : "1")])
            } label: {
                ZStack {
                    Circle()
                        .strokeBorder(.white.opacity(0.85), lineWidth: 3)
                        .frame(width: 60, height: 60)
                    if isRec {
                        RoundedRectangle(cornerRadius: 6)
                            .fill(Color.red)
                            .frame(width: 24, height: 24)
                            .shadow(color: .red.opacity(0.75), radius: 8)
                    } else {
                        Circle()
                            .fill(Color.red)
                            .frame(width: 44, height: 44)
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
                label: cam.isLookBypassed ? "OFF" : cam.selectedLook.badge,
                active: activeDrawer == .filmPack || (!cam.isLookBypassed && cam.selectedLook.cubeData != nil)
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

            railIconButton(
                icon: "eye.slash",
                label: "HUD",
                active: false
            ) {
                withAnimation(.easeOut(duration: 0.16)) { showCleanFeed = true }
            }
        }
        .padding(.vertical, 10).padding(.horizontal, 7)
        .background(.black.opacity(0.58), in: RoundedRectangle(cornerRadius: 16))
        .overlay(RoundedRectangle(cornerRadius: 16).strokeBorder(.white.opacity(0.12), lineWidth: 1))
    }

    private func railIconButton(icon: String, label: String, active: Bool, action: @escaping () -> Void) -> some View {
        Button(action: action) {
            VStack(spacing: 2) {
                Image(systemName: icon)
                    .font(.system(size: 15, weight: .semibold))
                    .foregroundStyle(active ? .orange : .white)
                Text(label)
                    .font(.system(size: 8, weight: .bold, design: .monospaced))
                    .foregroundStyle(active ? .orange : .white.opacity(0.8))
            }
            .frame(width: 44, height: 40)
            .background(active ? Color.orange.opacity(0.18) : Color.white.opacity(0.08), in: RoundedRectangle(cornerRadius: 9))
        }
        .buttonStyle(.plain)
    }

    // MARK: - Bottom Floating Scope & Monitor Assist Dock

    private var bottomDock: some View {
        HStack(alignment: .bottom, spacing: 10) {
            let clipM = (scopeMode.needsPixelRaster && scopeEngine.scopeImage != nil)
                ? scopeEngine.metrics
                : ExposureClipMetrics.compute(from: cam.status)
            VStack(alignment: .leading, spacing: 5) {
                HStack(spacing: 4) {
                    ForEach(ScopeMode.allCases, id: \.self) { m in
                        Button {
                            scopeMode = m
                            scopeEngine.ingest(frame: cam.displayFrame ?? cam.latestFrame, mode: m, force: true)
                        } label: {
                            Text(m.rawValue)
                                .font(.system(size: 7.5, weight: .bold, design: .monospaced))
                                .lineLimit(1)
                                .fixedSize(horizontal: true, vertical: false)
                                .foregroundStyle(scopeMode == m ? .black : .white.opacity(0.65))
                                .padding(.horizontal, 5).padding(.vertical, 2)
                                .background(scopeMode == m ? Color.orange : Color.white.opacity(0.08), in: RoundedRectangle(cornerRadius: 4))
                        }
                        .buttonStyle(.plain)
                    }
                    Spacer(minLength: 4)
                    if expandScope {
                        Text("AVG \(clipM.avgIRE)%")
                            .font(.system(size: 8, weight: .semibold, design: .monospaced))
                            .lineLimit(1)
                            .fixedSize(horizontal: true, vertical: false)
                            .foregroundStyle(.white.opacity(0.55))
                    }
                    if clipM.highlightClipPct > 0.2 {
                        Text(String(format: "CLIP %.1f%%", clipM.highlightClipPct))
                            .font(.system(size: 8, weight: .bold, design: .monospaced))
                            .lineLimit(1)
                            .fixedSize(horizontal: true, vertical: false)
                            .foregroundStyle(.red)
                    } else if clipM.shadowCrushPct > 1.5 {
                        Text(String(format: "BLK %.1f%%", clipM.shadowCrushPct))
                            .font(.system(size: 8, weight: .bold, design: .monospaced))
                            .lineLimit(1)
                            .fixedSize(horizontal: true, vertical: false)
                            .foregroundStyle(.cyan)
                    } else {
                        Text("OK")
                            .font(.system(size: 8, weight: .bold, design: .monospaced))
                            .lineLimit(1)
                            .fixedSize(horizontal: true, vertical: false)
                            .foregroundStyle(.green)
                    }
                    Button {
                        withAnimation(.easeOut(duration: 0.16)) { expandScope.toggle() }
                    } label: {
                        Image(systemName: expandScope ? "arrow.down.right.and.arrow.up.left" : "arrow.up.left.and.arrow.down.right")
                            .font(.system(size: 9, weight: .bold))
                            .foregroundStyle(.white.opacity(0.75))
                    }
                    .buttonStyle(.plain)
                }
                .frame(width: expandScope ? 380 : 244)
                ScopeCanvasView(
                    status: cam.status,
                    scopeImage: scopeEngine.scopeImage,
                    metrics: clipM,
                    mode: scopeMode,
                    showLabels: expandScope
                )
                .frame(width: expandScope ? 380 : 244, height: expandScope ? 164 : 80)
                .onTapGesture {
                    let next = scopeMode.next
                    scopeMode = next
                    scopeEngine.ingest(frame: cam.displayFrame ?? cam.latestFrame, mode: next, force: true)
                }
            }
            .padding(8)
            .background(.black.opacity(0.82), in: RoundedRectangle(cornerRadius: 10))
            .overlay(RoundedRectangle(cornerRadius: 10).strokeBorder(.white.opacity(0.18), lineWidth: 1))
            .onReceive(cam.$displayFrame) { img in
                scopeEngine.ingest(frame: img ?? cam.latestFrame, mode: scopeMode)
            }
            .onReceive(cam.$latestFrame) { img in
                if cam.displayFrame == nil {
                    scopeEngine.ingest(frame: img, mode: scopeMode)
                }
            }
            .onChange(of: cam.status?.ettrHint) { _, newHint in
                if let h = newHint, !h.isEmpty {
                    showToast(h)
                }
            }

            ScrollView(.horizontal, showsIndicators: false) {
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
                    assistPill("ETTR", active: cam.status?.ettr == true) {
                        cam.sendControl([("ettr", "lock")])
                        showToast("METERING 12-BIT RAW ETTR…")
                    }
                    assistPill("5-ZONE", active: showFiveZones) {
                        showFiveZones.toggle()
                    }
                    assistPill(aspectGuide == .off ? "GUIDE" : aspectGuide.rawValue, active: aspectGuide != .off) {
                        toggleDrawer(.guides)
                    }
                    let curView = (cam.status?.viewMode ?? "filmic").lowercased()
                    assistPill(curView.uppercased(), active: curView != "rec709") {
                        let next = (curView == "filmic") ? "logc" : (curView == "logc" ? "rec709" : "filmic")
                        cam.sendControl([("view", next)])
                    }
                }
                .padding(5)
            }
            .background(.black.opacity(0.68), in: RoundedRectangle(cornerRadius: 10))
            .overlay(RoundedRectangle(cornerRadius: 10).strokeBorder(.white.opacity(0.14), lineWidth: 1))

            Spacer(minLength: 68)
        }
    }

    private func assistPill(_ title: String, active: Bool, action: @escaping () -> Void) -> some View {
        Button(action: action) {
            Text(title)
                .font(.system(size: 10, weight: .bold, design: .monospaced))
                .foregroundStyle(active ? .black : .white.opacity(0.85))
                .padding(.horizontal, 10).padding(.vertical, 8)
                .frame(minHeight: 34)
                .background(active ? Color.orange : Color.white.opacity(0.08), in: RoundedRectangle(cornerRadius: 7))
        }
        .buttonStyle(.plain)
    }

    // MARK: - 5-Zone Overlay, Settings (Buried Manual IP), & Takes Sheet

    private func aspectGuideOverlay(containerSize: CGSize, videoAspect: CGFloat, guideRatio: CGFloat?) -> some View {
        let contAspect = containerSize.width / max(1, containerSize.height)
        let vidW = contAspect > videoAspect ? containerSize.height * videoAspect : containerSize.width
        let vidH = contAspect > videoAspect ? containerSize.height : containerSize.width / max(0.01, videoAspect)
        let effectiveRatio = guideRatio ?? videoAspect
        let guideW = min(vidW, vidH * effectiveRatio)
        let guideH = min(vidH, vidW / max(0.01, effectiveRatio))
        let padX = max(0, (vidW - guideW) * 0.5)
        let padY = max(0, (vidH - guideH) * 0.5)

        return ZStack {
            VStack(spacing: 0) {
                if padY > 0.5 {
                    Color.black.opacity(0.62).frame(width: vidW, height: padY)
                }
                HStack(spacing: 0) {
                    if padX > 0.5 {
                        Color.black.opacity(0.62).frame(width: padX, height: guideH)
                    }
                    ZStack {
                        if guideRatio != nil {
                            Rectangle()
                                .strokeBorder(Color.white.opacity(0.45), lineWidth: 1)
                        }
                        if showThirds {
                            HStack(spacing: 0) {
                                Spacer()
                                Rectangle().fill(Color.white.opacity(0.24)).frame(width: 0.7)
                                Spacer()
                                Rectangle().fill(Color.white.opacity(0.24)).frame(width: 0.7)
                                Spacer()
                            }
                            VStack(spacing: 0) {
                                Spacer()
                                Rectangle().fill(Color.white.opacity(0.24)).frame(height: 0.7)
                                Spacer()
                                Rectangle().fill(Color.white.opacity(0.24)).frame(height: 0.7)
                                Spacer()
                            }
                        }
                        if showCrosshair {
                            Rectangle().fill(Color.white.opacity(0.6)).frame(width: 16, height: 1)
                            Rectangle().fill(Color.white.opacity(0.6)).frame(width: 1, height: 16)
                        }
                    }
                    .frame(width: guideW, height: guideH)
                    if padX > 0.5 {
                        Color.black.opacity(0.62).frame(width: padX, height: guideH)
                    }
                }
                if padY > 0.5 {
                    Color.black.opacity(0.62).frame(width: vidW, height: padY)
                }
            }
            .frame(width: vidW, height: vidH)
        }
        .allowsHitTesting(false)
    }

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

    private var settingsSheet: some View {
        VStack(alignment: .leading, spacing: 14) {
            HStack {
                Text("CAMERA SETTINGS & MANUAL CONNECTION")
                    .font(.system(size: 13, weight: .bold, design: .monospaced))
                Spacer()
                Button("DONE") { showSettingsSheet = false }
            }
            Divider()

            VStack(alignment: .leading, spacing: 4) {
                Text("DETECTED SENSOR HARDWARE (READ-ONLY)")
                    .font(.system(size: 10, weight: .bold, design: .monospaced))
                    .foregroundStyle(.secondary)
                Text(cam.status?.sensorModel ?? "Sony IMX477 (12.3MP)")
                    .font(.system(size: 13, weight: .bold, design: .monospaced))
                if let prof = cam.status?.calibratedProfile, !prof.isEmpty {
                    Text("Calibrated Profile: \(prof)")
                        .font(.system(size: 11))
                        .foregroundStyle(.secondary)
                }
            }

            Divider()

            VStack(alignment: .leading, spacing: 6) {
                Text("AUTOMATIC DISCOVERY")
                    .font(.system(size: 10, weight: .bold, design: .monospaced))
                    .foregroundStyle(.secondary)
                Text("Cameras connected over USB-C, Ethernet, or local Wi-Fi (Bonjour / .local) are detected and connected automatically.")
                    .font(.system(size: 12))
                    .foregroundStyle(.secondary)
                Button {
                    cam.scanAndAutoConnect()
                    showSettingsSheet = false
                } label: {
                    Label("Scan & Auto-Connect Now", systemImage: "dot.radiowaves.left.and.right")
                }
                .buttonStyle(.borderedProminent)
                .tint(.orange)
            }

            Divider()

            VStack(alignment: .leading, spacing: 8) {
                Text("ADVANCED: MANUAL HOST / IP ADDRESS")
                    .font(.system(size: 10, weight: .bold, design: .monospaced))
                    .foregroundStyle(.secondary)
                HStack(spacing: 8) {
                    TextField("e.g. gpr-pi.local:8080 or 192.168.1.50:8080", text: $cam.manualEndpointText)
                        .textFieldStyle(.roundedBorder)
                        .font(.system(size: 12, design: .monospaced))
                    Button("Connect") {
                        cam.connectManual(endpoint: cam.manualEndpointText)
                        showSettingsSheet = false
                    }
                    .buttonStyle(.borderedProminent)
                    .tint(.orange)
                    .disabled(cam.manualEndpointText.trimmingCharacters(in: .whitespaces).isEmpty)
                }
            }

            Spacer()
        }
        .padding(18)
        .frame(minWidth: 380, minHeight: 260)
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
                            showToast("Downloading \(take.name)…")
                            Task {
                                do {
                                    let dest = FileManager.default.urls(for: .downloadsDirectory, in: .userDomainMask).first ?? FileManager.default.temporaryDirectory
                                    let saved = try await cam.downloadTake(take, to: dest)
                                    showToast("Saved: \(saved.lastPathComponent)")
                                } catch {
                                    showToast("Failed: \(error.localizedDescription)")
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
        .frame(minWidth: 360, minHeight: 300)
    }

    private func toggleDrawer(_ d: ActiveDrawer) {
        withAnimation(.easeOut(duration: 0.16)) {
            activeDrawer = (activeDrawer == d) ? .none : d
        }
    }

    private func showToast(_ text: String) {
        toastText = text
        Task {
            try? await Task.sleep(nanoseconds: 3_000_000_000)
            if toastText == text { toastText = nil }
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
