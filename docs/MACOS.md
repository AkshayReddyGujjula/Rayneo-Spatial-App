# macOS: initial capture preview, not yet a spatial desktop

This experimental branch preserves the Windows implementation. Its macOS application is a desktop-capture preview only. **Head tracking, virtual monitors and world-locked rendering are not implemented.** It is not a substitute for the Windows app yet.

## Build and check

Requirements for this tested configuration: Apple Silicon Mac, macOS 27, Xcode Command Line Tools with Swift 6. No third-party packages, drivers or full Xcode installation are needed.

From the repository root:

```sh
sh macos/build.sh
```

This compiles with warnings treated as errors, creates `build/RayNeoSpatial.app`, validates its checked-in bundle metadata and runs the actual executable's headless `--selftest`. The test covers selection of a connected display ID and rejection of missing/stale IDs only. It does not test capture, rendering, tracking or quaternion fusion. Build outputs are ignored by Git.

## Try it manually

```sh
open build/RayNeoSpatial.app
```

1. Allow Screen Recording access if macOS requests it. Display enumeration itself can require permission.
2. Refresh displays and explicitly select the **source desktop** to capture, normally the MacBook display, not the glasses.
3. Press **Start capture**. The app displays the captured desktop in its ordinary window. Its own windows are excluded from capture to prevent recursive preview.
4. You may manually move this window to the connected glasses display using macOS. There is no automatic glasses detection, output routing or fullscreen spatial renderer.
5. Press **Stop** to end capture; quitting ends the process. No audio capture is configured.

The `--list-displays` CLI uses ScreenCaptureKit and can invoke privacy handling. Do not use it as an unattended test. GUI and capture were not exercised during automated validation; an initial enumeration attempt was denied by macOS TCC.

## Status and limits

- Native AppKit window, explicit display picker, manual Start/Stop and 30-fps capture configuration.
- Actual capture performance, permission UX and GT optical output remain unverified. No glasses display was detected during development.
- No HID/IMU transport, sensor calibration, fusion, recentering or pose-driven renderer is implemented. No claim of GT head-tracking compatibility is made.
- No virtual display creation or display-topology modification. Windows Parsec VDD and Direct3D cannot be used directly on macOS.
- Only Apple system frameworks are used. No new package dependency was introduced; this is not a security audit of the upstream C++ dependencies.
- Local development bundle, not Developer ID signed or notarized for distribution. Compatibility with older macOS or Intel Macs was not tested.

## Next functional milestones

1. With the GT connected, identify the macOS HID interface and validate the upstream 66/99 protocol against real reports. Do not guess axes or calibration.
2. Reuse the upstream fusion/calibration invariants with native macOS HID transport and regression evidence.
3. Add a pose-driven Metal renderer targeting an explicitly selected output, separate from the captured source.
4. Consider independent virtual desktops only after capture, tracking and rendering work on the hardware.

The Apache-2.0 license and upstream notices remain applicable.
