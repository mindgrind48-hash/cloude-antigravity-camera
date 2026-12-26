import SwiftUI

@main
struct GemCameraNativeApp: App {
    @StateObject private var camera = CameraManager()

    var body: some Scene {
        WindowGroup {
            CameraView()
                .environmentObject(camera)
                .preferredColorScheme(.dark)
        }
    }
}
