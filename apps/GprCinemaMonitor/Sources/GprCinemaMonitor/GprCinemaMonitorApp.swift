// SPDX-License-Identifier: Apache-2.0 OR MIT
import GprCinemaCore
import SwiftUI

@main
struct GprCinemaMonitorApp: App {
    @StateObject private var cam = CameraConnection()

    var body: some Scene {
        WindowGroup("GPR Cinema Monitor") {
            CinemaMonitorView(cam: cam)
                #if os(macOS)
                .frame(minWidth: 900, minHeight: 620)
                #endif
        }
    }
}
