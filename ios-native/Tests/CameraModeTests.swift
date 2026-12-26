import XCTest
@testable import GemCameraNative

final class CameraModeTests: XCTestCase {
    func testCaptureModesAreDistinctAndStable() {
        XCTAssertEqual(CameraCaptureMode.photo.rawValue, "PHOTO")
        XCTAssertEqual(CameraCaptureMode.video.rawValue, "VIDEO")
        XCTAssertEqual(Set(CameraCaptureMode.allCases.map(\.rawValue)).count, 2)
    }

    func testFlashCycle() {
        XCTAssertEqual(CameraFlashMode.off.next, .auto)
        XCTAssertEqual(CameraFlashMode.auto.next, .on)
        XCTAssertEqual(CameraFlashMode.on.next, .off)
    }
}
