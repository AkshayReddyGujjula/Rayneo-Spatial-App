#!/bin/sh
set -eu
cd "$(dirname "$0")/.."
APP=build/RayNeoSpatial.app
mkdir -p "$APP/Contents/MacOS"
swiftc -warnings-as-errors -framework AppKit -framework ScreenCaptureKit \
  -framework CoreMedia -framework CoreVideo -framework QuartzCore \
  macos/main.swift -o "$APP/Contents/MacOS/RayNeoSpatial"
cp macos/Info.plist "$APP/Contents/Info.plist"
plutil -lint "$APP/Contents/Info.plist"
"$APP/Contents/MacOS/RayNeoSpatial" --selftest
printf 'Built %s\n' "$APP"
