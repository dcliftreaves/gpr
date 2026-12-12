// SPDX-License-Identifier: Apache-2.0 OR MIT
import CoreGraphics
import Foundation
import ImageIO
import Network

public enum CameraTransport: String, Sendable {
    case usb = "USB-C"
    case bonjour = "Local"
    case manual = "Manual IP"
}

public struct DiscoveredCamera: Identifiable, Equatable, Sendable {
    public let id: String
    public let displayName: String
    public let endpoint: String
    public let transport: CameraTransport
    public let modelHint: String

    public init(displayName: String, endpoint: String, transport: CameraTransport, modelHint: String = "Pi HQ / CinePi") {
        self.id = endpoint.lowercased()
        self.displayName = displayName
        self.endpoint = endpoint
        self.transport = transport
        self.modelHint = modelHint
    }
}

/// Universal macOS + iOS/iPadOS camera client with zero-config auto-discovery
/// (USB-C gadget -> Bonjour `_gprcam._tcp` / `.local` -> last known), auto-reconnect,
/// off-main-thread CoreImage 3D LUT GPU preview, and persistent `.cube` LUT storage.
@MainActor
public final class CameraConnection: NSObject, ObservableObject {
    @Published public var manualEndpointText: String {
        didSet { UserDefaults.standard.set(manualEndpointText, forKey: "gpr.manualEndpoint") }
    }
    @Published public private(set) var activeCamera: DiscoveredCamera?
    @Published public private(set) var discoveredCameras: [DiscoveredCamera] = []
    @Published public private(set) var isScanning: Bool = false
    @Published public private(set) var isConnected: Bool = false
    @Published public private(set) var status: CameraStatus?
    @Published public private(set) var latestFrame: CGImage?
    @Published public private(set) var displayFrame: CGImage?
    @Published public var filmPacks: [FilmLook] = FilmLookEngine.builtInPacks
    @Published public var isLookBypassed: Bool = false {
        didSet { regradeLatestFrame() }
    }
    @Published public var selectedLook: FilmLook = FilmLookEngine.builtInPacks[0] {
        didSet {
            UserDefaults.standard.set(selectedLook.id, forKey: "gpr.selectedLookId")
            regradeLatestFrame()
            if isConnected {
                sendControl([("look", selectedLook.id)])
            }
        }
    }
    @Published public private(set) var takes: [RecordedTake] = []
    @Published public var lastError: String?
    @Published public var peakFocus: Double = 0.1

    private let lookEngine = FilmLookEngine()
    private let gpuQueue = DispatchQueue(label: "gpr.cinema.gpu.lut", qos: .userInteractive)
    private var pollTask: Task<Void, Never>?
    private var scanTask: Task<Void, Never>?
    private var mjpegDelegate: MjpegStreamClient?
    private var gprBrowser: NWBrowser?
    private var httpBrowser: NWBrowser?
    private var lastWorkingEndpoint: String? {
        get { UserDefaults.standard.string(forKey: "gpr.lastWorkingEndpoint") }
        set { UserDefaults.standard.set(newValue, forKey: "gpr.lastWorkingEndpoint") }
    }

    public override init() {
        self.manualEndpointText = UserDefaults.standard.string(forKey: "gpr.manualEndpoint") ?? ""
        super.init()
        loadPersistedCubeLUTs()
        if let savedId = UserDefaults.standard.string(forKey: "gpr.selectedLookId"),
           let match = filmPacks.first(where: { $0.id == savedId }) {
            self.selectedLook = match
        }
        startBonjourDiscovery()
    }

    public var baseURL: URL? {
        guard let ep = activeCamera?.endpoint else { return nil }
        return CinemaMath.normalizedBaseURL(from: ep)
    }

    /// Zero-config entry point: probes USB-C gadget, Bonjour/mDNS `.local` hosts, and last-known camera
    /// in parallel and automatically connects to the first reachable camera.
    public func scanAndAutoConnect() {
        scanTask?.cancel()
        isScanning = true
        lastError = nil

        var candidates: [(name: String, endpoint: String, transport: CameraTransport)] = [
            ("Pi Cinema (USB-C)", "10.55.0.1:8080", .usb),
            ("Pi Cinema (USB-C)", "192.168.7.2:8080", .usb),
            ("GPR Pi Camera", "gpr-pi.local:8080", .bonjour),
            ("CinePi Camera", "cinepi.local:8080", .bonjour),
            ("Raspberry Pi Camera", "raspberrypi.local:8080", .bonjour),
        ]
        for cam in discoveredCameras {
            if !candidates.contains(where: { $0.endpoint.lowercased() == cam.endpoint.lowercased() }) {
                candidates.append((cam.displayName, cam.endpoint, cam.transport))
            }
        }
        if let last = lastWorkingEndpoint, !last.isEmpty,
           !candidates.contains(where: { $0.endpoint.lowercased() == last.lowercased() }) {
            candidates.append(("Last Camera", last, .bonjour))
        }

        scanTask = Task { [weak self] in
            guard let self else { return }
            var found: [DiscoveredCamera] = []
            await withTaskGroup(of: DiscoveredCamera?.self) { group in
                for cand in candidates {
                    group.addTask {
                        await Self.probeCandidate(name: cand.name, endpoint: cand.endpoint, transport: cand.transport)
                    }
                }
                for await res in group {
                    if let cam = res {
                        found.append(cam)
                    }
                }
            }
            if Task.isCancelled { return }
            // Prioritize USB-C first, then Bonjour/.local, then manual
            found.sort { a, b in
                let rank: (CameraTransport) -> Int = { $0 == .usb ? 0 : ($0 == .bonjour ? 1 : 2) }
                return rank(a.transport) < rank(b.transport)
            }
            for cam in found {
                self.registerDiscovered(cam)
            }
            self.isScanning = false
            if !self.isConnected, let first = found.first ?? self.discoveredCameras.first {
                self.connect(to: first)
            }
        }
    }

    public func connect(to camera: DiscoveredCamera) {
        disconnect()
        activeCamera = camera
        lastWorkingEndpoint = camera.endpoint
        lastError = nil
        guard let url = CinemaMath.normalizedBaseURL(from: camera.endpoint) else {
            lastError = "Invalid camera address"
            return
        }
        startStreamAndPolling(url: url)
    }

    public func connectManual(endpoint: String) {
        let trimmed = endpoint.trimmingCharacters(in: .whitespacesAndNewlines)
        guard !trimmed.isEmpty, CinemaMath.normalizedBaseURL(from: trimmed) != nil else {
            lastError = "Enter a valid camera host or IP"
            return
        }
        manualEndpointText = trimmed
        let cam = DiscoveredCamera(displayName: "Manual Camera", endpoint: trimmed, transport: .manual)
        registerDiscovered(cam)
        connect(to: cam)
    }

    public func disconnect() {
        pollTask?.cancel()
        pollTask = nil
        mjpegDelegate?.stop()
        mjpegDelegate = nil
        isConnected = false
    }

    private func startStreamAndPolling(url: URL) {
        let streamURL = url.appendingPathComponent("stream.mjpg")
        let client = MjpegStreamClient(url: streamURL) { [weak self] jpegData in
            guard let self else { return }
            guard let src = CGImageSourceCreateWithData(jpegData as CFData, nil),
                  let cg = CGImageSourceCreateImageAtIndex(src, 0, nil) else { return }
            Task { @MainActor [weak self] in
                guard let self else { return }
                self.latestFrame = cg
                self.isConnected = true
                let look = self.isLookBypassed ? FilmLookEngine.builtInPacks[0] : self.selectedLook
                self.applyLookAsync(look, to: cg)
            }
        }
        mjpegDelegate = client
        client.start()

        pollTask = Task { [weak self] in
            guard let self else { return }
            await self.refreshTakes()
            while !Task.isCancelled {
                await self.refreshStatus()
                try? await Task.sleep(nanoseconds: 250_000_000)
            }
        }
    }

    private func regradeLatestFrame() {
        guard let raw = latestFrame else { return }
        let look = isLookBypassed ? FilmLookEngine.builtInPacks[0] : selectedLook
        applyLookAsync(look, to: raw)
    }

    private func applyLookAsync(_ look: FilmLook, to image: CGImage) {
        if look.cubeData == nil {
            displayFrame = image
            return
        }
        let engine = lookEngine
        gpuQueue.async { [weak self] in
            let graded = engine.apply(look, to: image)
            Task { @MainActor [weak self] in
                self?.displayFrame = graded
            }
        }
    }

    public func importCubeLUT(from url: URL) {
        let accessed = url.startAccessingSecurityScopedResource()
        defer { if accessed { url.stopAccessingSecurityScopedResource() } }
        do {
            let text = try String(contentsOf: url, encoding: .utf8)
            let fallbackName = url.deletingPathExtension().lastPathComponent
            let look = try CubeLutParser.parse(text, name: fallbackName)
            persistCubeFile(text: text, name: fallbackName)
            filmPacks.append(look)
            isLookBypassed = false
            selectedLook = look
            lastError = nil
        } catch {
            lastError = "LUT import failed: \(error.localizedDescription)"
        }
    }

    private func lutStorageDirectory() -> URL? {
        guard let appSup = FileManager.default.urls(for: .applicationSupportDirectory, in: .userDomainMask).first else {
            return nil
        }
        let dir = appSup.appendingPathComponent("GprCinemaMonitor/LUTs", isDirectory: true)
        try? FileManager.default.createDirectory(at: dir, withIntermediateDirectories: true)
        return dir
    }

    private func persistCubeFile(text: String, name: String) {
        guard let dir = lutStorageDirectory() else { return }
        let safe = name.replacingOccurrences(of: "/", with: "_")
        let dst = dir.appendingPathComponent("\(safe).cube")
        try? text.write(to: dst, atomically: true, encoding: .utf8)
    }

    private func loadPersistedCubeLUTs() {
        guard let dir = lutStorageDirectory(),
              let files = try? FileManager.default.contentsOfDirectory(at: dir, includingPropertiesForKeys: nil) else {
            return
        }
        for file in files where file.pathExtension.lowercased() == "cube" {
            if let text = try? String(contentsOf: file, encoding: .utf8),
               let look = try? CubeLutParser.parse(text, name: file.deletingPathExtension().lastPathComponent) {
                filmPacks.append(look)
            }
        }
    }

    public func refreshStatus() async {
        guard let url = baseURL?.appendingPathComponent("status") else { return }
        var req = URLRequest(url: url)
        req.timeoutInterval = 1.5
        do {
            let (data, _) = try await URLSession.shared.data(for: req)
            let decoded = try JSONDecoder().decode(CameraStatus.self, from: data)
            status = decoded
            isConnected = true
            if decoded.focusScore > peakFocus {
                peakFocus = decoded.focusScore
            }
            if !decoded.calibratedProfile.isEmpty,
               let cur = activeCamera, cur.modelHint != decoded.calibratedProfile {
                activeCamera = DiscoveredCamera(displayName: cur.displayName, endpoint: cur.endpoint,
                                                transport: cur.transport, modelHint: decoded.calibratedProfile)
            }
        } catch {
            isConnected = false
        }
    }

    public func refreshTakes() async {
        guard let url = baseURL?.appendingPathComponent("takes") else { return }
        do {
            let (data, _) = try await URLSession.shared.data(from: url)
            takes = try JSONDecoder().decode([RecordedTake].self, from: data)
        } catch {
            // Optional endpoint
        }
    }

    public func sendControl(_ params: [(String, String)]) {
        guard let base = baseURL,
              var comps = URLComponents(url: base.appendingPathComponent("control"), resolvingAgainstBaseURL: false) else {
            return
        }
        comps.queryItems = params.map { URLQueryItem(name: $0.0, value: $0.1) }
        guard let url = comps.url else { return }
        var req = URLRequest(url: url)
        req.httpMethod = "POST"
        Task {
            _ = try? await URLSession.shared.data(for: req)
            await self.refreshStatus()
            await self.refreshTakes()
        }
    }

    public func downloadTake(_ take: RecordedTake, to directory: URL) async throws -> URL {
        guard let base = baseURL else { throw URLError(.badURL) }
        let srcURL = base.appendingPathComponent("download").appendingPathComponent(take.name)
        let (tmpURL, _) = try await URLSession.shared.download(from: srcURL)
        let destURL = directory.appendingPathComponent(take.name)
        if FileManager.default.fileExists(atPath: destURL.path) {
            try FileManager.default.removeItem(at: destURL)
        }
        try FileManager.default.moveItem(at: tmpURL, to: destURL)
        return destURL
    }

    private func registerDiscovered(_ cam: DiscoveredCamera) {
        if let idx = discoveredCameras.firstIndex(where: { $0.id == cam.id }) {
            discoveredCameras[idx] = cam
        } else {
            discoveredCameras.append(cam)
        }
    }

    private static func probeCandidate(name: String, endpoint: String, transport: CameraTransport) async -> DiscoveredCamera? {
        guard let url = CinemaMath.normalizedBaseURL(from: endpoint)?.appendingPathComponent("status") else {
            return nil
        }
        var req = URLRequest(url: url)
        req.timeoutInterval = 0.9
        do {
            let (data, resp) = try await URLSession.shared.data(for: req)
            guard let http = resp as? HTTPURLResponse, http.statusCode == 200 else { return nil }
            let st = try JSONDecoder().decode(CameraStatus.self, from: data)
            let hint = !st.calibratedProfile.isEmpty ? st.calibratedProfile : "\(st.width)×\(st.height) \(st.codec)"
            return DiscoveredCamera(displayName: name, endpoint: endpoint, transport: transport, modelHint: hint)
        } catch {
            return nil
        }
    }

    private func startBonjourDiscovery() {
        let handleResults: (Set<NWBrowser.Result>, Bool) -> Void = { [weak self] results, isDedicated in
            var candidates: [(String, String)] = []
            for r in results {
                if case .service(let name, _, _, _) = r.endpoint {
                    let lower = name.lowercased()
                    if isDedicated || lower.contains("gpr") || lower.contains("pi") || lower.contains("cine") {
                        // Extract hostname from "GPR Cinema (gpr-pi)" if present
                        let host: String
                        if let open = name.firstIndex(of: "("), let close = name.lastIndex(of: ")"), open < close {
                            host = "\(name[name.index(after: open)..<close]).local:8080"
                        } else {
                            host = "\(name).local:8080"
                        }
                        candidates.append((name, host))
                    }
                }
            }
            Task { @MainActor [weak self] in
                guard let self else { return }
                for (name, ep) in candidates {
                    if let cam = await Self.probeCandidate(name: name, endpoint: ep, transport: .bonjour) {
                        self.registerDiscovered(cam)
                        if !self.isConnected && self.activeCamera == nil {
                            self.connect(to: cam)
                        }
                    }
                }
            }
        }

        let b1 = NWBrowser(for: .bonjour(type: "_gprcam._tcp", domain: nil), using: .tcp)
        b1.browseResultsChangedHandler = { results, _ in handleResults(results, true) }
        b1.start(queue: .global(qos: .utility))
        gprBrowser = b1

        let b2 = NWBrowser(for: .bonjour(type: "_http._tcp", domain: nil), using: .tcp)
        b2.browseResultsChangedHandler = { results, _ in handleResults(results, false) }
        b2.start(queue: .global(qos: .utility))
        httpBrowser = b2
    }
}

/// Auto-reconnecting URLSession streaming delegate for multipart/x-mixed-replace MJPEG frames.
final class MjpegStreamClient: NSObject, URLSessionDataDelegate, @unchecked Sendable {
    private let url: URL
    private let onFrame: (Data) -> Void
    private var session: URLSession?
    private var task: URLSessionDataTask?
    private let accumulator = MjpegFrameAccumulator()
    private var stopped = false
    private var backoffSec: Double = 0.5

    init(url: URL, onFrame: @escaping (Data) -> Void) {
        self.url = url
        self.onFrame = onFrame
    }

    func start() {
        stopped = false
        connectOnce()
    }

    private func connectOnce() {
        guard !stopped else { return }
        let cfg = URLSessionConfiguration.default
        cfg.timeoutIntervalForRequest = 10
        cfg.timeoutIntervalForResource = 0
        cfg.requestCachePolicy = .reloadIgnoringLocalCacheData
        let s = URLSession(configuration: cfg, delegate: self, delegateQueue: nil)
        session = s
        let t = s.dataTask(with: url)
        task = t
        t.resume()
    }

    func stop() {
        stopped = true
        task?.cancel()
        session?.invalidateAndCancel()
        task = nil
        session = nil
    }

    func urlSession(_ session: URLSession, dataTask: URLSessionDataTask, didReceive data: Data) {
        backoffSec = 0.5
        for frame in accumulator.append(data) {
            onFrame(frame)
        }
    }

    func urlSession(_ session: URLSession, task: URLSessionTask, didCompleteWithError error: Error?) {
        guard !stopped else { return }
        let delay = backoffSec
        backoffSec = min(backoffSec * 1.8, 5.0)
        session.invalidateAndCancel()
        DispatchQueue.global(qos: .utility).asyncAfter(deadline: .now() + delay) { [weak self] in
            self?.connectOnce()
        }
    }
}
