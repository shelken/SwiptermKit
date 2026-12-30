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
            url: "https://github.com/shelken/SwiptermKit/releases/download/binary-test-0.2.2026123101/CLibSwipterm.xcframework.zip",
            checksum: "c02a48d436fe25f0b3f6341e5e525ef0900515e2b5d5e1ee388201dfd16adff9"
        ),
        .binaryTarget(
            name: "LibSwiptermKernel",
            url: "https://github.com/shelken/SwiptermKit/releases/download/binary-test-0.2.2026123101/LibSwiptermKernel.xcframework.zip",
            checksum: "dfd8607f5dacc7ed60c2534ef73386eb3290486e387aaccd4841cca106c9e352"
        ),
        .binaryTarget(
            name: "LibSwiptermDarwin",
            url: "https://github.com/shelken/SwiptermKit/releases/download/binary-test-0.2.2026123101/LibSwiptermDarwin.xcframework.zip",
            checksum: "feb787dbbe6df919160db28c9868f15a81a2bba2bb857dc61afaebd81929aa48"
        ),
        .binaryTarget(
            name: "LibSwiptermDarwinWorker",
            url: "https://github.com/shelken/SwiptermKit/releases/download/binary-test-0.2.2026123101/LibSwiptermDarwinWorker.xcframework.zip",
            checksum: "3989e5067e0455c1a5885a066dcd109dadb9c41afd46e89f44cd82c85caab6fa"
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
