// SPDX-License-Identifier: Apache-2.0 OR MIT
import GprCinemaCore
import SwiftUI
#if os(macOS)
import AppKit
#endif

@main
struct GprCinemaMonitorApp: App {
    @StateObject private var cam = CameraConnection()

    init() {
        #if os(macOS)
        NSApplication.shared.setActivationPolicy(.regular)
        DispatchQueue.main.async {
            NSApplication.shared.activate(ignoringOtherApps: true)
        }
        #endif
    }

    var body: some Scene {
        WindowGroup("GPR Cinema Monitor") {
            CinemaMonitorView(cam: cam)
                #if os(macOS)
                .frame(minWidth: 900, minHeight: 620)
                #endif
        }
    }
}
