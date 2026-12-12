// swift-tools-version: 5.9
// SPDX-License-Identifier: Apache-2.0 OR MIT
import PackageDescription

let package = Package(
    name: "GprCinemaMonitor",
    platforms: [
        .macOS(.v14),
        .iOS(.v17),
    ],
    products: [
        .library(name: "GprCinemaCore", targets: ["GprCinemaCore"]),
        .executable(name: "GprCinemaMonitor", targets: ["GprCinemaMonitor"]),
    ],
    targets: [
        .target(
            name: "GprCinemaCore",
            path: "Sources/GprCinemaCore"
        ),
        .executableTarget(
            name: "GprCinemaMonitor",
            dependencies: ["GprCinemaCore"],
            path: "Sources/GprCinemaMonitor"
        ),
        .testTarget(
            name: "GprCinemaCoreTests",
            dependencies: ["GprCinemaCore"],
            path: "Tests/GprCinemaCoreTests"
        ),
    ]
)
