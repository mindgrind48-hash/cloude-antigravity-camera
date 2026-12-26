# Gem Camera — Native-style iPhone camera

This is a separate iOS app target in `ios-native/`. It does not replace or edit the existing CloudeCam iPhone-to-Windows webcam app.

## Current foundation

- Live AVFoundation preview.
- Rear triple-camera and TrueDepth front-camera selection when available.
- Rotation coordinated independently for the preview and captured media.
- Matching 3:4 viewfinder framing to avoid a misleading full-screen crop.
- Photo capture saved to Photos.
- Video recording with microphone audio when permission is granted, saved to Photos.
- Device-supported zoom presets, flash, tap-to-focus, exposure compensation, grid overlay.
- Depth-data and Portrait Effects matte delivery enabled only when the active camera/output supports them; Portrait mode requests the matte with the still photo.
- RAW capture is enabled only when the connected camera exposes RAW pixel formats; Apple ProRAW is preferred when the output supports it, otherwise the available Bayer RAW format is used.
- Manual exposure controls for ISO and shutter duration use the active camera format's supported ranges; manual lens focus is exposed only when custom lens-position locking is available.
- Live Photo capture writes the companion movie and saves the still plus paired video as one Photos asset; the toggle is shown only when the current camera supports Live Photos.
- Native Cinematic video capture on iOS 26+ when the active camera input reports support, including a real simulated-aperture control.

## Hardware-specific limits

The app targets the user's iPhone 17 Pro Max. Its hardware supports a 48MP main camera with 24MP/48MP capture, an ultrawide camera, and 4x/8x optical-quality telephoto framing; available options are read from the active camera at runtime. See Apple's technical specifications: https://support.apple.com/en-in/125091

Some iPhone 18 Pro features require iPhone 18 Pro hardware and cannot be recreated by software alone (for example, the variable-aperture main lens and Apple Reference Image sensor signing). We will show only controls that have a real implementation on the connected device.

## Build

The GitHub Actions workflow in `.github/workflows/gem-camera-native.yml` generates the Xcode project with XcodeGen, builds for iOS Simulator and device, and packages an unsigned IPA artifact. Install the IPA using a sideloading/signing tool; unsigned builds are not directly installable.

## Next milestones

1. Verify live preview orientation, front-camera mirroring, and photo framing on the physical iPhone 17 Pro Max.
2. Add Slo-mo, Time-lapse and Panorama, each gated by runtime capability. Portrait still capture now requests Apple's Portrait Effects matte and depth data when supported. Cinematic is implemented through the iOS 26+ AVFoundation capture-input API and remains capability-gated.
3. Add white balance, histogram, focus-distance readouts and a polished Pro control panel. Manual ISO, shutter duration and lens focus controls are now implemented and capability-gated. RAW/ProRAW capture uses Apple's available pixel-format list.
4. Add Photographic Styles, macro, night capture, manual format/FPS selection, and a polished settings panel. Live Photo capture is implemented with the paired video resource.
5. Add automated device-side capture tests and compare the saved image/video geometry against the viewfinder.

Cinematic capture uses Apple's iOS 26+ AVCaptureDeviceInput API; it is only enabled when the active input and format report support. The simulated aperture is constrained to the active format's real minimum and maximum values.

No hardware-specific feature should be represented by a decorative or fake control.
