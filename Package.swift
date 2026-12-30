// swift-tools-version: 6.2

import PackageDescription

let package = Package(
    name: "SwiptermKit",
    platforms: [.iOS(.v15), .macOS(.v14)],
    products: [
        .library(name: "SwiptermKit", targets: ["SwiptermKit"]),
        .library(name: "SwiptermRuntime", type: .dynamic, targets: ["SwiptermKit", "SwiptermKernel"]),
        .library(name: "SwiptermKernel", targets: ["SwiptermKernel"]),
        .library(name: "SwiptermDarwin", targets: ["SwiptermDarwin"]),
        // For the app extension that runs the processes of containers. Frameworks/libdarwin_runner.dylib of the
        // extension is a copy of the one in the framework.
        .library(name: "SwiptermDarwinWorker", targets: ["LibSwiptermDarwinWorker"]),
    ],
    dependencies: [
        .package(url: "https://github.com/swipt-automation/swipterm-darwin-system", exact: "0.1.2026123001"),
    ],
    targets: [
        .binaryTarget(
            name: "CLibSwipterm",
            url: "https://github.com/swipt-automation/SwiptermKit/releases/download/binary.b6e1c008e699/CLibSwipterm.xcframework.zip",
            checksum: "c02a48d436fe25f0b3f6341e5e525ef0900515e2b5d5e1ee388201dfd16adff9"
        ),
        .binaryTarget(
            name: "LibSwiptermKernel",
            url: "https://github.com/swipt-automation/SwiptermKit/releases/download/binary.b6e1c008e699/LibSwiptermKernel.xcframework.zip",
            checksum: "dfd8607f5dacc7ed60c2534ef73386eb3290486e387aaccd4841cca106c9e352"
        ),
        .binaryTarget(
            name: "LibSwiptermDarwin",
            url: "https://github.com/swipt-automation/SwiptermKit/releases/download/binary.b6e1c008e699/LibSwiptermDarwin.xcframework.zip",
            checksum: "e6b12298a3b7c08e69feaf7ad78092eedfd00496b2cba673a79069e827e141f2"
        ),
        .binaryTarget(
            name: "LibSwiptermDarwinWorker",
            url: "https://github.com/swipt-automation/SwiptermKit/releases/download/binary.b6e1c008e699/LibSwiptermDarwinWorker.xcframework.zip",
            checksum: "c00138204b0fee8742c13593a8e25f7a0665376ee2c1e00cbc23044329704892"
        ),
        .target(
            name: "LibSwipterm",
            dependencies: ["CLibSwipterm"],
            path: "Frameworks/Sources/LibSwipterm"
        ),
        .target(
            name: "CSwiptermKit",
            dependencies: ["CLibSwipterm"],
            path: "VMM/include/CSwiptermKit",
            publicHeadersPath: "."
        ),
        .target(name: "SwiptermSupport"),
        .target(
            name: "SwiptermKit",
            dependencies: ["CSwiptermKit", "LibSwipterm", "SwiptermSupport"]
        ),
        .target(
            name: "SwiptermKernel",
            dependencies: ["SwiptermKit", "LibSwiptermKernel"]
        ),
        .target(
            name: "SwiptermDarwin",
            dependencies: [
                "LibSwiptermDarwin",
                "SwiptermSupport",
                .product(name: "SwiptermDarwinSystem", package: "swipterm-darwin-system"),
            ],
            linkerSettings: [
                .linkedFramework("CoreFoundation"),
                .linkedFramework("Security"),
                .linkedLibrary("archive"),
            ]
        ),
    ]
)
