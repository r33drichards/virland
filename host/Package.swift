// swift-tools-version: 5.9
import PackageDescription

let package = Package(
    name: "Virland",
    platforms: [
        .macOS(.v13)
    ],
    products: [
        .executable(name: "virland-host", targets: ["VirlandHost"])
    ],
    targets: [
        .target(
            name: "CVgpuProtocol",
            path: "Sources/CVgpuProtocol",
            publicHeadersPath: "include"
        ),
        .target(
            name: "CVgpuVulkan",
            path: "Sources/CVgpuVulkan",
            publicHeadersPath: "include",
            cxxSettings: [
                .unsafeFlags([
                    "-std=c++20",
                    "-I/opt/homebrew/opt/vulkan-headers/include",
                    "-I/usr/local/include",
                    "-Wno-unused-parameter"
                ])
            ]
        ),
        .executableTarget(
            name: "VirlandHost",
            dependencies: ["CVgpuProtocol", "CVgpuVulkan"],
            path: "Sources/VgpuHost",
            linkerSettings: [
                .linkedFramework("AppKit"),
                .linkedFramework("Metal"),
                .linkedFramework("QuartzCore"),
                .unsafeFlags([
                    "-Xlinker", "-rpath",
                    "-Xlinker", "/Applications/UTM.app/Contents/Frameworks",
                    "-Xlinker", "-rpath",
                    "-Xlinker", "/opt/homebrew/opt/molten-vk/lib",
                    "-Xlinker", "-rpath",
                    "-Xlinker", "/opt/homebrew/lib"
                ])
            ]
        )
    ],
    cxxLanguageStandard: .cxx20
)
