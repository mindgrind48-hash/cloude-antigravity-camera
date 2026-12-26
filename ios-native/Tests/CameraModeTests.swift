import XCTest
@testable import GemCameraNative

final class CameraModeTests: XCTestCase {
    func testCaptureModesAreDistinctAndStable() {
        XCTAssertEqual(CameraCaptureMode.photo.rawValue, "PHOTO")
        XCTAssertEqual(CameraCaptureMode.portrait.rawValue, "PORTRAIT")
        XCTAssertEqual(CameraCaptureMode.cinematic.rawValue, "CINEMATIC")
        XCTAssertEqual(CameraCaptureMode.video.rawValue, "VIDEO")
        XCTAssertEqual(Set(CameraCaptureMode.allCases.map(\.rawValue)).count, CameraCaptureMode.allCases.count)
    }

    func testVideoModesRecordVideo() {
        XCTAssertFalse(CameraCaptureMode.photo.recordsVideo)
        XCTAssertFalse(CameraCaptureMode.portrait.recordsVideo)
        XCTAssertTrue(CameraCaptureMode.video.recordsVideo)
        XCTAssertTrue(CameraCaptureMode.cinematic.recordsVideo)
    }

    func testFlashCycle() {
        XCTAssertEqual(CameraFlashMode.off.next, .auto)
        XCTAssertEqual(CameraFlashMode.auto.next, .on)
        XCTAssertEqual(CameraFlashMode.on.next, .off)
    }
}
