# CloudeCam Studio

Turn your iPhone into a professional low-latency camera and microphone studio for Windows 11 (and macOS preview receiver).

```
iPhone (SwiftUI / AVFoundation / VideoToolbox)        Windows 11 PC (D3D11 / Dear ImGui v1.93.1)
  AVCaptureSession -> Vision / CoreImage (optional)     CloudeCam.exe
    -> VideoToolbox HEVC (Main / Main10) or H.264         -> Media Foundation Decoder (NV12 / P010->NV12, GPU DXVA)
    -> AVAudioEngine PCM16 + Bonjour _cloudecam._tcp      -> VcamBridge (decoupled raw, composed & preview paths)
    == USB (usbmuxd) / Wi-Fi ==>                          -> cloudecam_vcam.dll (MF Virtual Camera, 8-bit NV12)
                                                          -> softcam.dll (optional DirectShow OBS cam)
                                                          -> Zoom / Teams / Meet / OBS / Local MP4 / RTMP
```

## Implemented Features

### iPhone App (`ios/`)
* **Camera & Optics:** Main, Ultra Wide, Telephoto, and Front lenses; runtime-queried resolutions & FPS (up to 4K/120 where reported); zoom presets; tap-to-focus; manual ISO / shutter / focus / white balance; exposure bias; AE/AF lock; torch; stabilization modes; Center Stage.
* **Framing & Orientation:** `RotationCoordinator` horizon-level orientation across `16:9`, `9:16`, `1:1`, `4:3`, and `3:4` with hardware dynamic aspect ratio when supported and automatic software center-crop fallback when unsupported.
* **Cinematic Mode:** Uses `isCinematicVideoCaptureSupported`, configures `requiredMetadataObjectTypesForCinematicVideoCapture`, reads back `isCinematicVideoCaptureEnabled` after commit, defaults simulated aperture to `f/2.0` (clamped to device limits), and falls back cleanly to center-crop when dynamic ratio is restricted.
* **Honest Color Profiles & 10-Bit Pipeline:**
  * `Standard SDR (sRGB 8-bit)`
  * `Standard HDR (Video HDR, non-Log)` using `isVideoHDREnabled` where supported
  * `HDR (HLG BT.2020 10-bit)` — real BT.2100 HLG + HEVC Main10
  * `Apple Log (10-bit)` — BT.2020 primaries/matrix + HEVC Main10
  * `Apple Log 2 (10-bit)` — preserves native Apple Wide Gamut buffer attachments + HEVC Main10
  * Live **Dolby Vision 8.4** is intentionally **not** falsely advertised because VideoToolbox live streams do not emit Dolby RPU dynamic metadata (legacy `"dv"` requests map cleanly to HLG with a status note).
  * Capture/encoder 10-bit depth is decoupled from `Raw Passthrough` (`Raw Passthrough` only bypasses phone-side grading/LUT/retouch/blur).
  * Serialized transactional reconfiguration with rollback on error and exact per-(lens, mode, fps, cinematic) capability filtering.
* **Effects & Retouch:** Vision person segmentation (blur, replace, green key, blue key), frequency-separation portrait retouch (protects eyes/brows/lips/teeth & pore micro-texture), `.cube` 3D LUT import, native Log -> Rec.709 preview curve, local `.mov` recording.
* **Audio:** Built-in, USB-C/Lightning, and Bluetooth mic selection; capsule & polar pattern selection; 44.1 / 48 kHz; Mono / Stereo / Dual Mono; gain; 80 Hz HPF; voice isolation; live VU meters.
* **OLED Auto-Blank:** Blanks only the iPhone display after 1 min while PC is connected (tap to wake); separate from the PC desktop idle pause.

### Windows Desktop Studio (`windows/`)
* **Camo Studio-inspired D3D11 + Dear ImGui UI:** Crisp `Segoe UI` fonts, DPI-independent vector icons, **Per-Monitor DPI Awareness V2** (`WM_DPICHANGED` live font & style rebuild for 100%–200%), responsive/collapsible inspector, 7 tabs (`Camera`, `Color`, `Audio`, `Scenes`, `Scopes`, `Record`, `Presets`), clickable `(i)` pros/cons popups.
* **Full-Res Pipeline & Diagnostics:** Fixed `0x00` alpha invisibility bug in `VcamBridge::BuildPreview()`; decoupled raw decoded NV12, composed virtual camera output, and local preview (up to 1920px bilinear, BT.709/BT.2020 aware, optional preview-only Log tone-map); P010 -> NV12 support in `VideoDecoder`; 7-stage diagnostics drawer (`Capture`, `Encoder`, `Transport`, `Decoder`, `Bridge`, `Preview`, `Renderer`) + `CloudeCam.log`.
* **Automatic 60s PC Preview Pause:** Suspends only local preview conversion & rendering after inactivity (ON by default, `30/60/90/120s` or custom `5–600s`). Streaming, decode, virtual camera, audio, and recording remain completely uninterrupted. Resumes immediately on mouse move, click, wheel, keyboard, or touch.
* **Scenes, Scopes, Audio & Recording:** Text, lower-third, and logo overlays (Unicode paths supported), privacy card, PC webcam fallback/PIP, histogram, waveform, focus peaking, zebra stripes, false color, frame guides, timecode, anamorphic desqueeze, WASAPI Live Listen mixer, local MP4 (H.264 + AAC) recording, full-res PNG snapshots, optional ffmpeg RTMP streaming, factory & user presets.

### macOS Receiver (`macos/`)
* USB (`usbmuxd`) and Wi-Fi live preview receiver using `AVSampleBufferDisplayLayer`.

## Known Limitations
* **Virtual Camera Bit Depth:** Windows `cloudecam_vcam.dll` outputs **8-bit NV12** even when the iPhone-to-PC stream is 10-bit HEVC Main10.
* **Live Dolby Vision 8.4:** Not emitted by live VideoToolbox encoding (plain HLG is accurately labeled HLG BT.2020).
* **HEVC Decode on Windows:** Requires a hardware decoder or Microsoft Store *HEVC Video Extensions*; falls back automatically to H.264 if unavailable.
* **iOS Hardware Verification:** CI validates compilation (`generic/platform=iOS`, Release device SDK) and unit logic; real-world camera behavior, thermal load, and Apple Log 2 / Cinematic combinations require physical testing on an iPhone 17 Pro Max.
* **macOS Virtual Camera:** Not yet implemented (requires a CoreMediaIO camera extension).

## Download & Install
* **Windows 11:** Install *Apple Devices* from the Microsoft Store (for USB), extract `CloudeCam-windows.zip`, run `CloudeCam.exe` (first run requests admin once to register `cloudecam_vcam.dll` and optional `softcam.dll`). Select **Cloude Camera** in Zoom/Teams/Meet/OBS.
* **iPhone:** Sideload `CloudeCam-unsigned.ipa` with Sideloadly or AltStore. Grant Camera, Microphone, and Local Network permissions. Connect via USB (tap Trust) or same Wi-Fi.
* **Troubleshooting:** Open the **Diagnostics** icon in the top bar (or `Record` tab) to inspect all 7 pipeline stages and click **Copy Diagnostic Report**. Logs are saved to `%LOCALAPPDATA%\CloudeCam\CloudeCam.log`.

## Build from Source
* **Windows:** `cmake -S windows -B build -A x64 && cmake --build build --config Release --parallel && ctest --test-dir build -C Release`
* **iOS / macOS:** Run `xcodegen generate` inside `ios/` or `macos/` and build with Xcode (`macos-26-intel` runner in CI).

See [`docs/PROTOCOL.md`](docs/PROTOCOL.md) for wire protocol details.
