// swift-tools-version: 5.9
import PackageDescription

let package = Package(
    name: "VgpuHost",
    platforms: [
        .macOS(.v13)
    ],
    products: [
        .executable(name: "VgpuHost", targets: ["VgpuHost"])
    ],
    targets: [
        .target(
            name: "CVgpuProtocol",
            path: "Sources/CVgpuProtocol",
            publicHeadersPath: "include"
        ),
        .executableTarget(
            name: "VgpuHost",
            dependencies: ["CVgpuProtocol"],
            path: "Sources/VgpuHost",
            linkerSettings: [
                .linkedFramework("AppKit"),
                .linkedFramework("Metal"),
                .linkedFramework("QuartzCore")
            ]
        )
    ]
)
