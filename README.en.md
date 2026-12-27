# USBCam — iPhone as a Windows webcam over USB

[Русская версия](README.md)

[![Release](https://img.shields.io/github/v/release/for1lord/usbcam-iphone?label=release&color=blue)](../../releases)
[![License](https://img.shields.io/badge/license-MIT-green.svg)](LICENSE)
[![Platform](https://img.shields.io/badge/platform-Windows%2010%2F11%20x64%20%7C%20iOS%2015%2B-blue)](#requirements)

Turns an iPhone into a regular Windows webcam for Zoom, Discord, Chrome, OBS and any other app. Video goes over the USB cable through Apple Mobile Device Service (usbmuxd), with no Wi-Fi, Python, `pymobiledevice3` or OBS Virtual Cam.

## Features

- Camera **"USB Cam (iPhone)"** appears in Zoom, Discord, Chrome, OBS and other x64 Windows apps.
- Hardware H.264 encoding on iPhone (VideoToolbox) and Media Foundation decoding on PC; when D3D11 is available, decoding, NV12 → RGB24 conversion and rotation run on the GPU, otherwise on the CPU.
- Up to 240 fps (depends on camera format), real FPS shown in the app and web panel.
- Resolutions up to 4K, chosen from dropdowns on iPhone and in the web panel.
- Front/back camera, zoom, ISO, shutter, autofocus. JPEG quality and H.264 bitrate are configured separately.
- Web panel preview uses a separate `/preview` stream (640×360, 10 fps) with minimal encoder load.
- Auto-rotation for device orientation plus manual `0/90/180/270°` rotation offset for flat/horizontal positions (default `90°`).
- **Mount** angle compensation on the PC for H.264 and MJPEG; the choice persists in `%LOCALAPPDATA%\USBCam.ini`.
- Settings persist in `NSUserDefaults` on iPhone.
- PC binaries need no third-party DLLs, only standard Windows libraries.
- Tray icon, Windows autostart, diagnostics and single-instance guard in `USBCamPC.exe`.
- Local web API protection: `Host`/`Origin` checks and a session cookie.
- MJPEG fallback for older iPhone app builds.

## Requirements

- Windows 10/11 x64.
- Apple Mobile Device Service installed (comes with iTunes / Apple Devices).
- iPhone with iOS 15+ and a USB cable.
- No administrator rights required.
- The iPhone app must stay open on screen; iOS suspends capture when locked or backgrounded.

Tested on iPhone 11 (`iPhone12,1`, iOS 18.7.1) and Windows 10 22H2 x64.

## Download

Get the single release archive `USBCam-vX.Y.Z.zip` from [Releases](../../releases):

- `USBCamPC.exe` and `USBCamVirtualCam.dll` — put both in one folder and run `USBCamPC.exe`.
- `USBCamPC.exe` falls back to MJPEG `/stream` automatically when the Media Foundation H.264 decoder is unavailable (for example on Windows N).
- The control proxy uses `127.0.0.1:17777`, or any free loopback port if it is busy; the actual address is shown in the window.
- `USBCam.ipa` — unsigned package. Install it with Sideloadly using your own signing/Apple ID; this project never asks for or stores credentials.
- `README.txt` — quick instructions.

## Usage

1. Connect the iPhone by USB.
2. Open `USBCam` on the iPhone and keep it on screen. While active, the app minimizes brightness and prevents auto-lock. Both settings are restored when you leave the app. **Preview** and **Hide** toggle the phone preview without stopping the PC stream. The preview turns off when the app enters the background.
3. Run `USBCamPC.exe`; install `USBCam.ipa` via Sideloadly if not installed yet.
4. Select **"USB Cam (iPhone)"** in your app.
5. Use **Open settings** in `USBCamPC.exe` or open `http://127.0.0.1:17777/control` to control the camera.
6. **Autostart** toggles Windows startup; **Diagnostics** copies diagnostic info to the clipboard. Minimizing hides the window to the tray.

**Codec** defaults to **Auto**. If H.264 decoding fails, the PC switches to MJPEG and retries H.264 after 15 seconds. Repeated failures increase the interval up to five minutes. If Windows lacks the decoder, availability checks keep MJPEG running. Selecting **H.264** or **MJPEG** reconnects the stream and locks the codec until you change it or exit.

**Mount** compensates for the physical phone mount (for example, `90° CW` for a horizontal mount while the iPhone shows `Rotate: 0°`). It is applied on the PC before the shared-memory frame and works for both H.264 and MJPEG. The selection persists in `%LOCALAPPDATA%\USBCam.ini`.

The virtual camera repeats the cached frame for up to one second, then shows “Reconnecting…” until video resumes. The window shows input bitrate and average PC decode and publish time per packet. End-to-end latency is not measured. In **Diagnostics**, the maximum frame gap includes disconnects. Packets without immediate output may reflect decoder buffering.

## Architecture

- iPhone app listens on `127.0.0.1:7777`; the port is reachable only over USB through usbmuxd.
- `USBCamPC.exe` connects to `127.0.0.1:27015` (usbmuxd), resolves `DeviceID` and port `7777`.
- `GET /h264` streams H.264 Annex B in packets: 20-byte header (`magic "USH1"`, length, width, height, keyframe flag) + access unit. Every keyframe carries SPS/PPS.
- `GET /preview` is the throttled web panel MJPEG stream (up to 640×360, 10 fps); `GET /stream` is the full-rate MJPEG fallback.
- `GET /params`, `GET /set?...`, `GET /control` expose parameters, control and the HTML panel. The PC proxy accepts only `GET`, validates `Host`/`Origin`, rejects cross-site requests and requires the `usbcam_session` cookie issued by `/control`.
- Media Foundation H.264 decoder runs in low-latency mode. With D3D11 it decodes into a GPU texture and a compute shader converts NV12 to RGB24 with the Mount rotation; otherwise the software path is used. All decoder outputs are queued (bounded to 12 frames) and delivered one per input, so IDR batches do not drop frames and output stays at 60 fps. FramePacer publishes frames to shared memory at a steady 60 Hz, and DirectShow waits up to 5 ms for a fresh frame instead of repeating it.
- Capture, encoder callbacks and socket I/O are decoupled: each client has a queue drained on its own GCD worker. Slow or dead clients never block VideoToolbox.
- Portrait frames are encoded at portrait resolution (720p → 720×1280, 1080p → 1080×1920, 4K → 2160×3840) and letterboxed into the selected virtual camera output (640×480, 1280×720, 1920×1080, 720×1280, 1080×1920, RGB32, 60 fps).

## Rounded camera corners in OBS

Ready masks live in `masks\`:

- `rounded_1920x1080_r48.png`, `rounded_1280x720_r32.png`, `rounded_640x480_r24.png` for 16:9 and 4:3;
- `rounded_1080x1920_r48.png`, `rounded_720x1280_r32.png` for vertical video.

In OBS: right-click the camera source → **Filters** → **+** → **Image Mask/Blend** → choose the PNG matching the source aspect → type **Mask (Alpha Channel)**. If corners and center are swapped, use inverted alpha or color channel. Corners become transparent and show the scene background.

Custom radius: `powershell -ExecutionPolicy Bypass -File .\tools\make-rounded-mask.ps1 -Width 1920 -Height 1080 -Radius 64 -OutFile .\masks\rounded_1920x1080_r64.png`.

## Build

Requires [llvm-mingw](https://github.com/mstorsjo/llvm-mingw) with `clang++`/`clang`. Tested with clang 23 (llvm-mingw, UCRT x86_64).

### PC (Windows)

```powershell
cd pc
powershell -ExecutionPolicy Bypass -File .\build.ps1
```

If `clang++` is not on `PATH`, pass `-Clang <path-to-clang++>`.

Output: `dist\USBCamPC.exe`, `dist\USBCamVirtualCam.dll`.

Decoder and stream tests:

```powershell
clang++ --target=x86_64-w64-windows-gnu -std=c++17 -O2 -static -o test_h264dec.exe test_h264dec.cpp `
  -ld3d11 -ld3dcompiler_47 -lmfplat -lmfuuid -lwmcodecdspuuid -lstrmiids -lole32
.\test_h264dec.exe testdata\test_608x1080.264 frame.ppm 608 1080
clang++ --target=x86_64-w64-windows-gnu -std=c++17 -O2 -static -o test_stream.exe test_stream.cpp -lwinmm
.\test_stream.exe
```

### iPhone

Requires an iOS SDK (for example from Theos / Xcode; the SDK is not in this repository). `build.ps1` searches `-Sdk`, `IOS_SDK`, `THEOS\sdks`, `sdk\iPhoneOS*.sdk` and `xcrun`. Minimum iOS version and app name come from `Info.plist`.

```powershell
cd iphone
powershell -ExecutionPolicy Bypass -File .\build.ps1
```

If `clang` is not on `PATH`, pass `-Clang <path-to-clang>`.

Output: `dist\USBCam.ipa` (arm64, unsigned). Install with Sideloadly.

### Release package and CI

```powershell
powershell -ExecutionPolicy Bypass -File .\tools\check-version.ps1
powershell -ExecutionPolicy Bypass -File .\tools\package.ps1
```

`package.ps1` builds the exe, DLL and IPA, creates `dist\USBCam-vX.Y.Z.zip` and writes a `.sha256` next to it. CI in `.github/workflows/ci.yml` builds the PC binaries and runs the decoder, rotation, FramePacer and stream recovery tests.

## Troubleshooting

- **Camera not listed.** Start `USBCamPC.exe`, then restart the app or reopen the capture source. The filter is x64 only.
- **Rotated image.** Reinstall `USBCam.ipa` from the latest release; for a flat/horizontal phone use the **Rotate** button or web panel rotation selector, or compensate the mount with **Mount** in `USBCamPC.exe` (for example, `90° CW` at `Rotate: 0°`).
- **Low FPS or stutter.** Use the latest PC binaries; v1.2.6 fixed 5 dropped frames per keyframe. Check `fpsActual` in `/params`.
- **Black frames.** Keep the iPhone app open and unlocked; `USBCamPC.exe` reconnects automatically.
- **Windows does not see the iPhone.** Check the cable and Apple Mobile Device Service.
- **`/params` or `/set` return 403.** Open `http://127.0.0.1:17777/control` in a browser to get the session cookie. Requests with a foreign `Host` or from other sites are rejected on purpose.

## Limitations

- iPhone app must stay in the foreground.
- x64 Windows apps only; 32-bit apps are unsupported.
- Lightning USB 2.0 bandwidth limits high resolution/fps combinations.
- Unsigned IPA requires re-signing with your Apple ID; signature lifetime depends on your account.
- No Wi-Fi or Bluetooth transport.
- The decoder queue is bounded to 12 frames (up to ~200 ms at 60 fps) and normally holds about 5 frames. Old frames are dropped on overflow.
- FramePacer keeps 2–3 frames (up to ~50 ms at 60 fps) to absorb USB jitter and drops old frames on overflow.
- The session cookie lives until the browser closes; after restarting `USBCamPC.exe`, open `/control` again.

## Contributing and security

See [CONTRIBUTING.md](CONTRIBUTING.md), [SECURITY.md](SECURITY.md), [CODE_OF_CONDUCT.md](CODE_OF_CONDUCT.md) and [CHANGELOG.md](CHANGELOG.md).

## License

MIT, see [LICENSE](LICENSE).
