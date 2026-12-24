# DCapture CoreMediaIO Camera Extension (macOS)

This directory contains a CoreMediaIO (`CMIOExtensionProviderSource`) camera extension template that reads top-down `BGRA32` frames published by `dcapture::VirtualCameraSink` via POSIX shared memory (`/dcapture_vcam_v1`).

## Shared Memory Contract

`DCaptureCameraProvider.swift` maps `/dcapture_vcam_v1` and reads the 64-byte `dcapture::VirtualCameraSharedHeader`:

- `magic` (`0x4D414356`, `"VCAM"`)
- `version` (`1`)
- `width`, `height`, `pix_fmt` (`1` = `Bgra32`), `stride`, `fps_num`, `fps_den`
- `seq` (seqlock counter: odd while writing, even when stable)
- `timestamp_ns`
- `active` (`1` while producer is open, `0` when closed)

## Building and Installing with Xcode

1. Create a macOS App target in Xcode and add a **Camera Extension** target (CoreMediaIO, macOS 12.3+).
2. Replace the generated provider source with `DCaptureCameraProvider.swift`.
3. Enable the `com.apple.developer.system-extension.install` entitlement on the host app and configure the extension bundle identifier (including `dcapture` in the identifier so `VirtualCameraSink::is_system_driver_installed()` detects it).
4. Sign both targets with your Apple Developer certificate, run the host app once to submit an `OSSystemExtensionRequest.activationRequest`, and approve the extension in **System Settings -> Privacy & Security**.
5. Once active, open `dcapture::VirtualCameraSink` in your application to stream frames to any macOS app using `AVFoundation` / CoreMediaIO cameras.
