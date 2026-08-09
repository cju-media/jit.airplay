// swift-tools-version:5.10
import PackageDescription

let package = Package(
    name: "scap-poc",
    platforms: [.macOS(.v14)],
    targets: [
        .executableTarget(
            name: "scap-poc",
            path: "Sources/scap-poc"
        )
    ]
)
