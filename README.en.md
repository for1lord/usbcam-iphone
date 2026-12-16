# USBCam — iPhone as a Windows webcam over USB

[Русская версия](README.md)

[![Release](https://img.shields.io/github/v/release/for1lord/usbcam-iphone?label=release&color=blue)](../../releases)
[![License](https://img.shields.io/badge/license-MIT-green.svg)](LICENSE)
[![Platform](https://img.shields.io/badge/platform-Windows%2010%2F11%20x64%20%7C%20iOS%2015%2B-blue)](#requirements)

Turns an iPhone into a regular Windows webcam for Zoom, Discord, Chrome, OBS and any other app. Video goes over the USB cable through Apple Mobile Device Service (usbmuxd), with no Wi-Fi, Python, `pymobiledevice3` or OBS Virtual Cam.

## Features

- Camera **"USB Cam (iPhone)"** appears in Zoom, Discord, Chrome, OBS and other x64 Windows apps.
- Hardware H.264 encoding on iPhone (VideoToolbox) and Media Foundation decoding on PC.
- Up to 240 fps (depends on camera format), real FPS shown in the app and web panel.
- Resolutions up to 4K, chosen from dropdowns on iPhone and in the web panel.
- Front/back camera, zoom, ISO, shutter, autofocus, quality/bitrate.
- Auto-rotation for device orientation plus manual `0/90/180/270°` rotation offset for flat/horizontal positions (`0°` is upright).
- Settings persist in `NSUserDefaults` on iPhone.
- PC binaries need no third-party DLLs, only standard Windows libraries.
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
- `USBCam.ipa` — unsigned package. Install it with Sideloadly using your own signing/Apple ID; this project never asks for or stores credentials.
- `README.txt` — quick instructions.

## Usage

1. Connect the iPhone by USB.
2. Open `USBCam` on the iPhone and keep it on screen.
3. Run `USBCamPC.exe`; install `USBCam.ipa` via Sideloadly if not installed yet.
4. Select **"USB Cam (iPhone)"** in your app.
5. Use **Open settings** in `USBCamPC.exe` or open `http://127.0.0.1:17777/control` to control the camera.

## Architecture

- iPhone app listens on `127.0.0.1:7777`; the port is reachable only over USB through usbmuxd.
- `USBCamPC.exe` connects to `127.0.0.1:27015` (usbmuxd), resolves `DeviceID` and port `7777`.
- `GET /h264` streams H.264 Annex B in packets: 20-byte header (`magic "USH1"`, length, width, height, keyframe flag) + access unit. Every keyframe carries SPS/PPS.
- `GET /stream` is MJPEG (web panel and legacy fallback).
- `GET /params`, `GET /set?...`, `GET /control` expose parameters, control and the HTML panel.
- Media Foundation H.264 decoder runs in low-latency mode. All decoder outputs are queued and delivered one per input, so IDR batches do not drop frames and output stays at 60 fps.
- Portrait frames are scaled and letterboxed into the virtual camera's landscape RGB32 output (640×480, 1280×720, 1920×1080 at 60 fps).

## Build

Requires [llvm-mingw](https://github.com/mstorsjo/llvm-mingw) with `clang++`/`clang`. Tested with clang 23 (llvm-mingw, UCRT x86_64).

### PC (Windows)

```powershell
cd pc
powershell -ExecutionPolicy Bypass -File .\build.ps1 -Clang "C:\path\to\llvm-mingw\bin\clang++.exe"
```

Output: `dist\USBCamPC.exe`, `dist\USBCamVirtualCam.dll`.

### iPhone

Requires an iOS SDK (for example from Theos / Xcode; the SDK is not in this repository). Place it at `sdk\iPhoneOS16.5.sdk` or pass `-Sdk`.

```powershell
cd iphone
powershell -ExecutionPolicy Bypass -File .\build.ps1 -Clang "C:\path\to\llvm-mingw\bin\clang.exe" -Sdk "C:\path\to\iPhoneOS16.5.sdk"
```

Output: `dist\USBCam.ipa` (arm64, unsigned). Install with Sideloadly.

## Troubleshooting

- **Camera not listed.** Start `USBCamPC.exe`, then restart the app or reopen the capture source. The filter is x64 only.
- **Rotated image.** Reinstall `USBCam.ipa` from the latest release; for a flat/horizontal phone use the **Rotate** button or web panel rotation selector.
- **Low FPS or stutter.** Use the latest PC binaries; v1.2.6 fixed 5 dropped frames per keyframe. Check `fpsActual` in `/params`.
- **Black frames.** Keep the iPhone app open and unlocked; `USBCamPC.exe` reconnects automatically.
- **Windows does not see the iPhone.** Check the cable and Apple Mobile Device Service.

## Limitations

- iPhone app must stay in the foreground.
- x64 Windows apps only; 32-bit apps are unsupported.
- Lightning USB 2.0 bandwidth limits high resolution/fps combinations.
- Unsigned IPA requires re-signing with your Apple ID; signature lifetime depends on your account.
- No Wi-Fi or Bluetooth transport.
- Decoder queue adds about 5 frames of latency (~80 ms at 60 fps).

## Contributing and security

See [CONTRIBUTING.md](CONTRIBUTING.md), [SECURITY.md](SECURITY.md), [CODE_OF_CONDUCT.md](CODE_OF_CONDUCT.md) and [CHANGELOG.md](CHANGELOG.md).

## License

MIT, see [LICENSE](LICENSE).
