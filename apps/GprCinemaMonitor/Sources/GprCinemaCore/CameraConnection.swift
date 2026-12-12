// SPDX-License-Identifier: Apache-2.0 OR MIT
import CoreGraphics
import Foundation
import ImageIO
import Network

/// Universal macOS + iOS/iPadOS camera client for Wi-Fi, Ethernet, or USB-C tethered Pi HQ / CinePi rigs.
@MainActor
public final class CameraConnection: NSObject, ObservableObject {
    @Published public var endpointText: String {
        didSet { UserDefaults.standard.set(endpointText, forKey: "gpr.lastEndpoint") }
    }
    @Published public private(set) var isConnected: Bool = false
    @Published public private(set) var status: CameraStatus?
    @Published public private(set) var latestFrame: CGImage?
    @Published public private(set) var displayFrame: CGImage?
    @Published public var filmPacks: [FilmLook] = FilmLookEngine.builtInPacks
    @Published public var selectedLook: FilmLook = FilmLookEngine.builtInPacks[0] {
        didSet {
            if let raw = latestFrame {
                displayFrame = lookEngine.apply(selectedLook, to: raw)
            }
        }
    }
    @Published public private(set) var takes: [RecordedTake] = []
    @Published public private(set) var discoveredHosts: [String] = []
    @Published public var lastError: String?
    @Published public var peakFocus: Double = 0.1

    private let lookEngine = FilmLookEngine()
    private var pollTask: Task<Void, Never>?
    private var mjpegDelegate: MjpegStreamClient?
    private var browser: NWBrowser?

    public override init() {
        self.endpointText = UserDefaults.standard.string(forKey: "gpr.lastEndpoint") ?? "192.168.16.67:8080"
        super.init()
        startBonjourDiscovery()
    }

    public var baseURL: URL? {
        CinemaMath.normalizedBaseURL(from: endpointText)
    }

    public func connect() {
        disconnect()
        guard let url = baseURL else {
            lastError = "Invalid camera host/IP"
            return
        }
        lastError = nil
        let streamURL = url.appendingPathComponent("stream.mjpg")
        let client = MjpegStreamClient(url: streamURL) { [weak self] jpegData in
            guard let src = CGImageSourceCreateWithData(jpegData as CFData, nil),
                  let cg = CGImageSourceCreateImageAtIndex(src, 0, nil) else { return }
            Task { @MainActor [weak self] in
                guard let self else { return }
                self.latestFrame = cg
                self.displayFrame = self.lookEngine.apply(self.selectedLook, to: cg)
                self.isConnected = true
            }
        }
        self.mjpegDelegate = client
        client.start()

        pollTask = Task { [weak self] in
            while !Task.isCancelled {
                await self?.refreshStatus()
                try? await Task.sleep(nanoseconds: 350_000_000)
            }
        }
        Task { await refreshTakes() }
    }

    public func disconnect() {
        pollTask?.cancel()
        pollTask = nil
        mjpegDelegate?.stop()
        mjpegDelegate = nil
        isConnected = false
    }

    public func importCubeLUT(from url: URL) {
        let accessed = url.startAccessingSecurityScopedResource()
        defer { if accessed { url.stopAccessingSecurityScopedResource() } }
        do {
            let text = try String(contentsOf: url, encoding: .utf8)
            let fallbackName = url.deletingPathExtension().lastPathComponent
            let look = try CubeLutParser.parse(text, name: fallbackName)
            filmPacks.append(look)
            selectedLook = look
            lastError = nil
        } catch {
            lastError = "LUT import failed: \(error.localizedDescription)"
        }
    }

    public func refreshStatus() async {
        guard let url = baseURL?.appendingPathComponent("status") else { return }
        do {
            var req = URLRequest(url: url, timeoutInterval: 1.5)
            req.cachePolicy = .reloadIgnoringLocalCacheData
            let (data, _) = try await URLSession.shared.data(for: req)
            let decoded = try JSONDecoder().decode(CameraStatus.self, from: data)
            self.status = decoded
            self.isConnected = true
            self.lastError = nil
            if decoded.focusScore > self.peakFocus {
                self.peakFocus = decoded.focusScore
            }
        } catch {
            self.isConnected = false
            self.lastError = error.localizedDescription
        }
    }

    public func refreshTakes() async {
        guard let url = baseURL?.appendingPathComponent("takes") else { return }
        do {
            let (data, _) = try await URLSession.shared.data(from: url)
            self.takes = try JSONDecoder().decode([RecordedTake].self, from: data)
        } catch {
            // Non-fatal in single-clip mode
        }
    }

    public func sendControl(_ params: [(String, String)]) {
        guard let base = baseURL,
              var comps = URLComponents(url: base.appendingPathComponent("control"), resolvingAgainstBaseURL: false) else { return }
        comps.queryItems = params.map { URLQueryItem(name: $0.0, value: $0.1) }
        guard let url = comps.url else { return }
        Task {
            var req = URLRequest(url: url, timeoutInterval: 2.0)
            req.httpMethod = "POST"
            _ = try? await URLSession.shared.data(for: req)
            await self.refreshStatus()
            if params.contains(where: { $0.0 == "action" && $0.1 == "stop" }) {
                try? await Task.sleep(nanoseconds: 400_000_000)
                await self.refreshTakes()
            }
        }
    }

    public func downloadTake(_ take: RecordedTake, to directory: URL) async throws -> URL {
        guard let url = baseURL?.appendingPathComponent("download").appendingPathComponent(take.name) else {
            throw URLError(.badURL)
        }
        try FileManager.default.createDirectory(at: directory, withIntermediateDirectories: true)
        let (tmpURL, _) = try await URLSession.shared.download(from: url)
        let dest = directory.appendingPathComponent(take.name)
        if FileManager.default.fileExists(atPath: dest.path) {
            try FileManager.default.removeItem(at: dest)
        }
        try FileManager.default.moveItem(at: tmpURL, to: dest)
        return dest
    }

    private func startBonjourDiscovery() {
        let params = NWParameters()
        params.includePeerToPeer = true
        let br = NWBrowser(for: .bonjour(type: "_http._tcp", domain: nil), using: params)
        br.browseResultsChangedHandler = { [weak self] results, _ in
            var names: [String] = []
            for r in results {
                if case let .service(name, _, _, _) = r.endpoint {
                    let low = name.lowercased()
                    if low.contains("gpr") || low.contains("pi") || low.contains("cine") {
                        names.append("\(name).local:8080")
                    }
                }
            }
            Task { @MainActor [weak self] in
                self?.discoveredHosts = Array(Set(names)).sorted()
            }
        }
        br.start(queue: .global(qos: .utility))
        self.browser = br
    }
}

private final class MjpegStreamClient: NSObject, URLSessionDataDelegate, @unchecked Sendable {
    private let url: URL
    private let onFrame: @Sendable (Data) -> Void
    private let accumulator = MjpegFrameAccumulator()
    private var session: URLSession?
    private var task: URLSessionDataTask?

    init(url: URL, onFrame: @escaping @Sendable (Data) -> Void) {
        self.url = url
        self.onFrame = onFrame
    }

    func start() {
        let cfg = URLSessionConfiguration.ephemeral
        cfg.timeoutIntervalForRequest = 10
        cfg.timeoutIntervalForResource = 0
        let s = URLSession(configuration: cfg, delegate: self, delegateQueue: nil)
        self.session = s
        let t = s.dataTask(with: url)
        self.task = t
        t.resume()
    }

    func stop() {
        task?.cancel()
        session?.invalidateAndCancel()
        task = nil
        session = nil
        accumulator.reset()
    }

    func urlSession(_ session: URLSession, dataTask: URLSessionDataTask, didReceive data: Data) {
        for jpg in accumulator.append(data) {
            onFrame(jpg)
        }
    }
}
