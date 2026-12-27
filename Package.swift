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
        .package(url: "https://github.com/swipt-automation/swipterm-darwin-system", exact: "0.1.2026122701"),
    ],
    targets: [
        .binaryTarget(
            name: "CLibSwipterm",
            url: "https://github.com/swipt-automation/SwiptermKit/releases/download/binary.744bc0feeb8f/CLibSwipterm.xcframework.zip",
            checksum: "b28d87031a9bc432bef9e6e9611ce68d2b5e4d6400f4da3f4780086a1ef8675d"
        ),
        .binaryTarget(
            name: "LibSwiptermKernel",
            url: "https://github.com/swipt-automation/SwiptermKit/releases/download/binary.744bc0feeb8f/LibSwiptermKernel.xcframework.zip",
            checksum: "9ca03b1ed4fab7635ded2e25d0bbb288097bbacc9fd3b2ba7aff3c9ff33e30a1"
        ),
        .binaryTarget(
            name: "LibSwiptermDarwin",
            url: "https://github.com/swipt-automation/SwiptermKit/releases/download/binary.744bc0feeb8f/LibSwiptermDarwin.xcframework.zip",
            checksum: "44f5d6234375262f6ab0165384f0fa8db1c3c89eb5fba6e48a9b0e9a64e3eb62"
        ),
        .binaryTarget(
            name: "LibSwiptermDarwinWorker",
            url: "https://github.com/swipt-automation/SwiptermKit/releases/download/binary.744bc0feeb8f/LibSwiptermDarwinWorker.xcframework.zip",
            checksum: "a63c9654e054ab5b159d16bb6f7492eb888966b5321207182dc2eca20839d37f"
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
