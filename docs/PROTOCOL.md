# CloudeCam wire protocol (v2)

All integers are little-endian. One TCP stream, phone = server (port 5586), PC = client.

```
+------+-------+----------+-----------+------------------+
| type | flags | reserved | length    | payload (length) |
| u8   | u8    | u16      | u32       |                  |
+------+-------+----------+-----------+------------------+
```

| type | name    | direction     | payload |
|------|---------|---------------|---------|
| 1    | HELLO   | phone -> PC   | JSON: `{"v":2,"name":"...","width":3840,"height":2160,"fps":30,"codec":"hevc","bitDepth":8,"colorProfile":"srgb","sourceProfile":"srgb","toneMappedOnPhone":false,"pcOffload":false,"colorActive":"Standard SDR (sRGB)","standardHDR":false,"cinematic":true,"rawPass":false,"audioRate":48000,"audioCh":1}` |
| 2    | VIDEO   | phone -> PC   | `u64 pts_us` + one H.264/HEVC access unit in Annex-B. flags bit0 = keyframe (VPS/SPS/PPS prepended on every keyframe) |
| 3    | CONTROL | PC -> phone   | JSON commands: `{"cmd":"keyframe"}`, `{"cmd":"codec","value":"h264"}`, `{"cmd":"set","key":"...","value":...}`, `{"cmd":"focus","x":0.5,"y":0.5}`, `{"cmd":"state"}`, `{"cmd":"reset"}`, `{"cmd":"record","value":true}` |
| 4    | STATE   | phone -> PC   | JSON snapshot of all camera, color (`colorProfiles`, `colorProfileNotes`, `standardHDR`, `standardHDRSupported`), audio, retouch, recording, Cinematic (`cinematicSupported`, `cinematicActive`), and error state (`lastConfigError`) |
| 5    | AUDIO   | phone -> PC   | `u64 pts_us \| u32 sampleRate \| u16 channels \| u16 bitsPerSample (16)` + interleaved PCM int16 samples |

`codec` in HELLO is `"hevc"` (Main or Main10) or `"h264"`.
`colorProfile` values:
* `"srgb"` — Standard SDR (sRGB 8-bit)
* `"hdr"` — Standard HDR (non-Log `isVideoHDREnabled`, P3_D65 or sRGB where supported)
* `"hlg"` — HDR HLG BT.2020 (10-bit HEVC Main10)
* `"log"` — Apple Log (10-bit HEVC Main10, BT.2020 primaries/matrix)
* `"log2"` — Apple Log 2 (10-bit HEVC Main10, inherits native Apple Wide Gamut buffer attachments)

When `toneMappedOnPhone` is `true`, the iPhone has already converted HDR/HLG/Apple Log/Log 2 into 8-bit Rec.709; `colorProfile` in `HELLO` is set to `"srgb"` (with `sourceProfile` preserving the original capture profile) so receivers never apply a second Rec.709 tone-map pass.

When `pcOffload` is `true`, the iPhone disables on-device Cinematic depth processing and all GPU effects (zero-copy hardware pass-through for locked FPS and lowest latency), and Windows runs multi-threaded simulated portrait Cinematic bokeh, skin retouch, background blur, Rec.709 conversion, and grading locally.

Default startup configuration is Back `Main`, `3840x2160` (4K), `30 fps`, Cinematic enabled (`f/2.0`), with fallback chain `Main 4K30 Cinematic -> Main 1080p30 Cinematic -> Main 4K30 Standard -> Main 1080p30 Standard`.

Legacy `"dv"` control commands are accepted for backward compatibility and map to `"hlg"` with an explanatory status note, because live VideoToolbox streams do not emit Dolby Vision Profile 8.4 RPU dynamic metadata.

HELLO is sent on connect and whenever resolution, fps, codec, bit depth, or color profile changes.

## Transports

* **USB**: Apple `usbmuxd` (`127.0.0.1:27015`), Connect to port 5586.
* **Wi-Fi**: Bonjour `_cloudecam._tcp`, or direct LAN scan / manual IP on port 5586.

## PC internal: decoder -> virtual camera

Loopback TCP `127.0.0.1:5587`:

```
u32 magic 'LLK1' | u32 width | u32 height | u32 reserved | u64 pts | NV12 (width*height*3/2)
```

Note: The encoded phone-to-PC stream supports 10-bit HEVC Main10; Windows Media Foundation outputs NV12 or P010 (converted to NV12), and the virtual camera (`cloudecam_vcam.dll`) delivers 8-bit NV12 to Zoom/Teams/OBS.
