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
        .package(url: "https://github.com/swipt-automation/swipterm-darwin-system", exact: "0.1.2026122704"),
    ],
    targets: [
        .binaryTarget(
            name: "CLibSwipterm",
            url: "https://github.com/swipt-automation/SwiptermKit/releases/download/binary.27a8b5f4f572/CLibSwipterm.xcframework.zip",
            checksum: "9572e18001566a28122cd6d7358d0dd9ae378f66435ceb78410bb4dd3b1bb601"
        ),
        .binaryTarget(
            name: "LibSwiptermKernel",
            url: "https://github.com/swipt-automation/SwiptermKit/releases/download/binary.27a8b5f4f572/LibSwiptermKernel.xcframework.zip",
            checksum: "2ee11746507d53e09d5e79076c77d1933dec61ee87b51b4a0d4e010723173fdd"
        ),
        .binaryTarget(
            name: "LibSwiptermDarwin",
            url: "https://github.com/swipt-automation/SwiptermKit/releases/download/binary.27a8b5f4f572/LibSwiptermDarwin.xcframework.zip",
            checksum: "7de7b32a624e1fc43cc27fb140ea1644f7d11744e6096880d40dba47b2a81948"
        ),
        .binaryTarget(
            name: "LibSwiptermDarwinWorker",
            url: "https://github.com/swipt-automation/SwiptermKit/releases/download/binary.27a8b5f4f572/LibSwiptermDarwinWorker.xcframework.zip",
            checksum: "920c5c380566fe3232a9e727bd49767c4004c893acaf20c0bb7ffbe27a821507"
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
